#include "importtask.h"
#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <sched.h>
#include <sys/prctl.h>
#include <unistd.h>
#endif
#include "exporttask.h"
#include "core/document.h"
#include "core/readbudget.h"
#include "core/renderer.h"
#include "core/pdfblend.h"
#include "core/artworkimport.h"
#include "core/pdfimport.h"
#include "core/psimport.h"
#include "core/printcolor.h"
#include "core/dxf.h"
#include "core/rasterlayers.h"
#include "core/exporter.h"
#include "core/importverify.h"
#include "core/pngimage.h"
#include <cmath>
#include <thread>
#include <QCoreApplication>
#include <QEventLoop>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QTemporaryDir>
#include <QThread>
#include <atomic>
#include <stdexcept>
#ifdef Q_OS_LINUX
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
namespace {
constexpr qint64 MaxSvg=448LL*1024*1024, MaxMessage=1024*1024;
void report(const QVariantMap &value) {
    QFile out;out.open(stdout,QIODevice::WriteOnly);out.write(QJsonDocument::fromVariant(value).toJson(QJsonDocument::Compact)+'\n');out.flush();
}
bool save(const QString &path,const QByteArray &data) { QSaveFile f(path);return f.open(QIODevice::WriteOnly)&&f.write(data)==data.size()&&f.commit(); }
QByteArray fingerprint(const QString &path) {
    QFile f(path); if(!f.open(QIODevice::ReadOnly)||f.size()>std::max(Document::SvgOpenLimit,Document::SourceOpenLimit))return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while(!f.atEnd()){ReadBudget::checkpoint();auto bytes=f.read(1024*1024);if(bytes.isEmpty())return {};hash.addData(bytes);}return hash.result();
}
ImportReport importReport(const QVariantMap &value) {
    ImportReport report;report.source=value.value("source").toString();report.format=value.value("format").toString();report.pages=value.value("pages").toInt();report.omitted=value.value("omitted").toInt();
    const auto issues=value.value("issues").toList();if(issues.size()>200)throw std::runtime_error("The importer returned too many findings.");
    for(const auto &entry:issues){auto i=entry.toMap();report.add(i.value("code").toString(),i.value("effect").toString(),i.value("page").toInt(),i.value("location").toString(),i.value("message").toString());report.issues.last().count=std::max(1,i.value("count").toInt());}return report;
}
// One page of artwork as SVG text, detected by content like Place Artwork's
// scripting form. Runs only inside the isolated worker.
QByteArray artworkPageSvg(const QString &path,int page,QString *error,ImportReport *report) {
    QFile f(path);if(!f.open(QIODevice::ReadOnly)){*error=f.errorString();return {};}
    if(f.size()>Document::SourceOpenLimit){*error=QStringLiteral("Opening supports source files up to %1 MiB.").arg(Document::SourceOpenLimit>>20);return {};}
    QByteArray data;   // mapped when large; the view lasts as long as `f`
    if(uchar *mapped=f.size()>64*1024*1024?f.map(0,f.size()):nullptr)data=QByteArray::fromRawData(reinterpret_cast<const char *>(mapped),f.size());else data=f.readAll();
    const auto suffix=QFileInfo(path).suffix().toLower(),title=QFileInfo(path).fileName();
    if(suffix=="svgz"||data.startsWith("\x1f\x8b"))return Exporter::gunzip(data,error);
    if(PdfImport::looksLikePdf(data.left(1024)))return PdfImport::toSvg(data,std::max(1,page),error,title,report).toUtf8();
    if(PsImport::looksLikePostScript(data.left(64)))return PsImport::toSvg(data,error,nullptr,title,report).toUtf8();
    if(suffix=="dxf"||DxfIO::looksLikeDxf(data.left(256)))return DxfIO::toSvg(data,error,title,report).toUtf8();
    if(RasterLayers::looksLikePsd(data.left(4)))return RasterLayers::psdToSvg(data,error,title).toUtf8();
    if(suffix=="ora"||RasterLayers::looksLikeOra(data.left(128)))return RasterLayers::oraToSvg(data,error,title).toUtf8();
    return QByteArray(data.constData(),data.size());
}
}
struct ImportTask::Work { std::atomic_bool cancelled{false};std::unique_ptr<Document> document;QString failure;QByteArray svg;ImportReport report; };
qint64 ImportTask::residentBytes(qint64 pid,bool descendants) {
#ifdef Q_OS_LINUX
    qint64 result=0;QList<qint64> todo{pid};int visited=0;
    while(!todo.isEmpty()&&++visited<=64){const auto current=todo.takeFirst();QFile status(QString("/proc/%1/status").arg(current));if(status.open(QIODevice::ReadOnly))for(const auto &line:status.readAll().split('\n'))if(line.startsWith("VmRSS:"))result+=line.simplified().split(' ').value(1).toLongLong()*1024;
        if(descendants){QFile children(QString("/proc/%1/task/%1/children").arg(current));if(children.open(QIODevice::ReadOnly))for(const auto &id:children.readAll().simplified().split(' '))if(id.toLongLong()>0)todo<<id.toLongLong();}}
    return result;
#else
    Q_UNUSED(pid);Q_UNUSED(descendants);return 0;
#endif
}
ImportTask::ImportTask(QObject *parent):QObject(parent),m_process(this),m_work(std::make_shared<Work>()) {
    m_process.setObjectName("importWorkerProcess");m_watchdog.setInterval(100);
    connect(&m_watchdog,&QTimer::timeout,this,[this]{
        const auto now=m_elapsed.elapsed();m_maxDelay=std::max(m_maxDelay,std::max<qint64>(0,now-m_lastPulse-m_watchdog.interval()));m_lastPulse=now;
        const auto rss=m_thread?std::max<qint64>(0,residentBytes(QCoreApplication::applicationPid())-m_parentRss):residentBytes(m_pid,true);m_peakRss=std::max(m_peakRss,rss);
        if(m_elapsed.elapsed()>m_limits.milliseconds)m_failure=tr("Opening exceeded its time limit. The current document is unchanged.");
        else if(rss>m_limits.residentBytes)m_failure=tr("Opening exceeded its memory limit. The current document is unchanged.");
        if(!m_failure.isEmpty()){m_work->cancelled=true;stopProcess();if(!m_thread&&m_process.state()==QProcess::NotRunning)complete();}
    });
    connect(&m_process,&QProcess::started,this,[this]{m_pid=m_process.processId();if(m_work->cancelled){stopProcess();return;}m_process.write(QJsonDocument::fromVariant(QVariantMap{{"path",m_path},{"stage",m_stage->path()},{"expectedSha256",QString::fromLatin1(m_expectedSha256)},{"placementPage",m_placementPage},{"artworkPage",m_artworkPage},{"printProfile",m_printProfile},{"printIntent",m_printIntent}}).toJson(QJsonDocument::Compact)+'\n');m_process.closeWriteChannel();});
    connect(&m_process,&QProcess::readyReadStandardOutput,this,&ImportTask::readOutput);
    connect(&m_process,&QProcess::readyReadStandardError,this,[this]{m_process.readAllStandardError();});
    connect(&m_process,&QProcess::errorOccurred,this,[this](QProcess::ProcessError e){if(e==QProcess::FailedToStart){m_failure=tr("Could not start the artwork reader: %1").arg(m_process.errorString());QTimer::singleShot(0,this,&ImportTask::complete);}});
    connect(&m_process,qOverload<int,QProcess::ExitStatus>(&QProcess::finished),this,[this]{workerFinished();});
}
ImportTask::~ImportTask(){m_watchdog.stop();m_work->cancelled=true;m_process.disconnect(this);stopProcess();if(m_process.state()!=QProcess::NotRunning)m_process.waitForFinished(3000);if(m_thread){m_thread->disconnect(this);m_thread->wait();delete m_thread;}}
void ImportTask::stopProcess(){
#ifdef Q_OS_LINUX
    if(m_pid>0)::kill(-pid_t(m_pid),SIGKILL);
#endif
    if(m_process.state()!=QProcess::NotRunning)m_process.kill();
}
void ImportTask::start(const QString &path,const QString &program,const QByteArray &expectedSha256,const QString &baseDir){
    if(m_started)return;
    m_expectedSha256=expectedSha256; m_baseDir=baseDir;
    // Resolve automatic selection before isolating XDG directories. Workers
    // do not load desktop preferences and must use the parent's press space.
    m_printProfile=PrintColor::profilePath(); m_printIntent=PrintColor::renderingIntent();
    m_started=true;m_path=QFileInfo(path).absoluteFilePath();m_elapsed.start();m_stage=std::make_unique<QTemporaryDir>();
    if(!m_stage->isValid()){m_failure=tr("Could not create an import workspace.");QTimer::singleShot(0,this,&ImportTask::complete);return;}
    auto env=QProcessEnvironment::systemEnvironment();env.insert("OMAVECTOR_EXPORT_PARENT_PID",QString::number(QCoreApplication::applicationPid()));
    for(const auto *name:{"XDG_CONFIG_HOME","XDG_DATA_HOME","XDG_CACHE_HOME"})env.insert(QString("OMAVECTOR_FONT_")+name,env.value(name));
    for(const auto &kind:{QString("config"),QString("data"),QString("cache"),QString("runtime")}){const auto dir=m_stage->path()+"/"+kind;QDir().mkpath(dir);QFile::setPermissions(dir,QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner);env.insert(kind=="runtime"?"XDG_RUNTIME_DIR":"XDG_"+kind.toUpper()+"_HOME",dir);}
    env.insert("QT_QPA_PLATFORM","offscreen");env.insert("QT_QPA_PLATFORMTHEME","");env.insert("QT_QUICK_BACKEND","software");
    // The reader runs offscreen on a file: it is handed no message bus,
    // display, agent or keyring of the session it was started from.
    for(const auto *name:{"DBUS_SESSION_BUS_ADDRESS","DBUS_SYSTEM_BUS_ADDRESS","DBUS_STARTER_ADDRESS","DBUS_STARTER_BUS_TYPE","AT_SPI_BUS_ADDRESS",
        "WAYLAND_DISPLAY","WAYLAND_SOCKET","DISPLAY","XAUTHORITY","HYPRLAND_INSTANCE_SIGNATURE","SWAYSOCK","I3SOCK",
        "SSH_AUTH_SOCK","SSH_AGENT_PID","GPG_AGENT_INFO","GNOME_KEYRING_CONTROL","GNOME_KEYRING_PID","KDE_FULL_SESSION","PULSE_SERVER","PIPEWIRE_REMOTE"})env.remove(name);
    m_process.setProcessEnvironment(env);
#ifdef Q_OS_LINUX
    m_process.setChildProcessModifier([]{::setsid();::setpriority(PRIO_PROCESS,0,10);});
#endif
    m_process.setProgram(program.isEmpty()?QCoreApplication::applicationFilePath():program);m_process.setArguments({"--import-worker"});m_process.start();m_watchdog.start();
    emit progress({{"phase","reading"},{"message",tr("Opening %1…").arg(QFileInfo(m_path).fileName())}});
}
void ImportTask::cancel(){if(m_done)return;m_work->cancelled=true;emit progress({{"phase","cancelling"},{"message",tr("Cancelling opening…")}});stopProcess();if(!m_thread&&m_process.state()==QProcess::NotRunning)QTimer::singleShot(0,this,&ImportTask::complete);}
void ImportTask::readOutput(){
    const auto bytes=m_process.readAllStandardOutput();m_outputBytes+=bytes.size();m_output+=bytes;if(m_outputBytes>MaxMessage){m_failure=tr("The artwork reader returned too much data.");stopProcess();return;}
    while(m_output.contains('\n')){const auto at=m_output.indexOf('\n');const auto row=QJsonDocument::fromJson(m_output.left(at)).object().toVariantMap();m_output.remove(0,at+1);if(row.value("type")=="result")m_result=row;else if(row.value("type")=="progress"&&!m_work->cancelled)emit progress(row);}
}
void ImportTask::workerFinished(){
    if(m_done)return;readOutput();stopProcess();m_pid=0;
    if(!m_work->cancelled&&m_failure.isEmpty()){
        m_failure=m_result.value("error").toString();
        if(m_failure.isEmpty()&&(m_process.exitStatus()!=QProcess::NormalExit||m_process.exitCode()!=0||m_result.value("version").toInt()!=1))m_failure=tr("The artwork reader stopped unexpectedly. The current document is unchanged.");
    }
    if(m_work->cancelled||!m_failure.isEmpty()||m_result.contains("pageCount"))complete();else prepare();
}
void ImportTask::prepare(){
    emit progress({{"phase","preparing"},{"message",tr("Preparing editable artwork…")}});m_parentRss=residentBytes(QCoreApplication::applicationPid());
    const auto work=m_work;const auto path=m_path,svgPath=m_stage->filePath("prepared.svg");const auto result=m_result;const auto baseDir=m_baseDir;auto *target=thread();const bool svgOnly=m_artworkPage>0,warm=m_warmCaches;
    m_thread=QThread::create([work,path,svgPath,result,baseDir,target,svgOnly,warm]{
        try{
            ReadBudget budget(&work->cancelled,240000);QFile f(svgPath);const QFileInfo info(f);
            if(info.isSymLink()||!f.open(QIODevice::ReadOnly)||f.size()<1||f.size()>MaxSvg||f.size()!=result.value("bytes").toLongLong())throw std::runtime_error("The prepared artwork is missing or exceeds its size limit.");
            const auto bytes=f.readAll();if(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()!=result.value("sha256").toByteArray())throw std::runtime_error("The prepared artwork changed before opening.");
            QString error;if(!ReadBudget::validate(bytes,&error))throw std::runtime_error(error.toStdString());
            if(svgOnly){
                auto report=importReport(result.value("report").toMap());
                if(fingerprint(path).toHex()!=result.value("sourceSha256").toByteArray())throw std::runtime_error("The source file changed while opening. Try opening it again.");
                if(!work->cancelled){work->svg=bytes;work->report=std::move(report);}
                return;
            }
            ImportTiming::mark("parent: validated");
            auto doc=std::make_unique<Document>();{QSignalBlocker silence(doc.get());doc->assetBaseDir=baseDir.isEmpty()?QFileInfo(path).absolutePath():baseDir;if(!doc->fromSvg(bytes,&error))throw std::runtime_error(error.toStdString());
                doc->importReport=importReport(result.value("report").toMap());if(!result.value("artwork").toBool()){doc->filePath=path;doc->diskFingerprint=QByteArray::fromHex(result.value("sourceSha256").toByteArray());}}
            ImportTiming::mark("parent: parsed");
            if(warm){SceneRenderer::prepareImages(*doc);ImportTiming::mark("parent: images prepared");PdfBlend::prepareImageSources(*doc);}
            ImportTiming::mark("parent: sources prepared");
            if(fingerprint(path).toHex()!=result.value("sourceSha256").toByteArray())throw std::runtime_error("The source file changed while opening. Try opening it again.");
            ReadBudget::checkpoint();if(!work->cancelled){doc->moveToThread(target);work->document=std::move(doc);}
        }catch(const std::exception &e){work->failure=QString::fromUtf8(e.what());}
    });
    connect(m_thread,&QThread::finished,this,[this]{m_thread->wait();m_thread->deleteLater();m_thread=nullptr;if(!m_work->cancelled&&m_failure.isEmpty())m_failure=m_work->failure;complete();},Qt::QueuedConnection);m_thread->start(m_warmCaches?QThread::LowPriority:QThread::InheritPriority);
}
void ImportTask::complete(){if(m_done||m_thread||m_process.state()!=QProcess::NotRunning)return;m_done=true;m_watchdog.stop();if(m_work->cancelled||!m_failure.isEmpty()){m_work->document.reset();m_work->svg.clear();}m_stage.reset();emit finished(m_failure,m_work->cancelled&&m_failure.isEmpty());}
std::unique_ptr<Document> ImportTask::takeDocument(){return m_done?std::move(m_work->document):nullptr;}
QByteArray ImportTask::takeSvg(){return m_done?std::move(m_work->svg):QByteArray();}
ImportReport ImportTask::svgReport()const{return m_done?m_work->report:ImportReport();}
ImportTask::Isolated ImportTask::readIsolated(const QString &path,int placementPage,int artworkPage){
    Isolated result;QThread *caller=QThread::currentThread();
    // The task and its event loop live on a private thread; the caller only
    // waits, so a synchronous API gains the worker's limits without re-entry.
    std::unique_ptr<QThread> runner(QThread::create([&]{
        QEventLoop loop;QString failure;bool cancelled=false,done=false;
        {
            ImportTask task;task.setPlacementPage(placementPage);task.setArtworkPage(artworkPage);task.setWarmCaches(false);
            connect(&task,&ImportTask::finished,&loop,[&](const QString &f,bool c){failure=f;cancelled=c;done=true;loop.quit();});
            task.start(path);if(!done)loop.exec();
            if(auto document=task.takeDocument()){result.report=document->importReport;document->moveToThread(caller);result.document=std::move(document);}
            else if(artworkPage>0){result.svg=task.takeSvg();result.report=task.svgReport();}
        }
        result.failure=!failure.isEmpty()?failure:cancelled?tr("Opening cancelled."):QString();
        if(result.failure.isEmpty()&&!result.document&&result.svg.isEmpty())result.failure=tr("The file contains no readable artwork.");
    }));
    runner->start();runner->wait();
    return result;
}
QVariantMap ImportTask::statistics()const{return {{"elapsedMs",m_elapsed.elapsed()},{"maximumUiDelayMs",m_maxDelay},{"peakReaderRssBytes",m_peakRss},{"memoryLimitBytes",m_limits.residentBytes},{"timeoutMs",m_limits.milliseconds}};}
void prepareImportWorker(){prepareExportWorker();
#ifdef Q_OS_LINUX
    const struct rlimit cpu{1200,1201};::setrlimit(RLIMIT_CPU,&cpu);const struct rlimit file{2048LL*1024*1024,2048LL*1024*1024};::setrlimit(RLIMIT_FSIZE,&file);
    // A reader never needs the network. Give it a network namespace of its own with nothing in it,
    // so a file that takes over the reader cannot send anything anywhere. The user stays the same
    // user; where the kernel does not allow this (some containers), the reader runs without it.
    const uid_t uid=::getuid();const gid_t gid=::getgid();
    if(::unshare(CLONE_NEWUSER|CLONE_NEWNET)==0){
        const auto put=[](const char *path,const QByteArray &text){const int fd=::open(path,O_WRONLY|O_CLOEXEC);if(fd<0)return;const auto n=::write(fd,text.constData(),size_t(text.size()));Q_UNUSED(n);::close(fd);};
        put("/proc/self/setgroups","deny");
        put("/proc/self/uid_map",QByteArray::number(qulonglong(uid))+' '+QByteArray::number(qulonglong(uid))+" 1");
        put("/proc/self/gid_map",QByteArray::number(qulonglong(gid))+' '+QByteArray::number(qulonglong(gid))+" 1");
    }
    ::prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0);
#endif
}
int runImportWorker(){
    QFile input;input.open(stdin,QIODevice::ReadOnly);const auto header=input.readLine(MaxMessage+1);auto fail=[](const QString &s){report({{"type","result"},{"error",s}});return 1;};
    if(!header.endsWith('\n'))return fail("Invalid import request.");const auto request=QJsonDocument::fromJson(header).object();const auto path=request.value("path").toString(),stage=request.value("stage").toString();
    if(!QDir::isAbsolutePath(path)||!QFileInfo(stage).isDir()||QFileInfo(stage).isSymLink())return fail("Invalid import workspace.");
    try{
        qputenv("OMAVECTOR_IMPORT_STAGE", stage.toLocal8Bit());
        const bool snapshot = request.value("verifySnapshot").toBool();
        const int milliseconds = snapshot ? request.value("milliseconds").toInt(0) : 295000;
        if (milliseconds < 1 || milliseconds > 295000) return fail("Invalid comparison deadline.");
        std::atomic_bool snapshotMemoryExceeded{false};
        std::jthread memoryWatch;
        ReadBudget budget(snapshot ? &snapshotMemoryExceeded : nullptr,milliseconds);Document::Input data;QString error;
        PrintColor::setProfilePath(request.value("printProfile").toString());
        PrintColor::setRenderingIntent(request.value("printIntent").toInt(1));
        if (snapshot) {
            // A speculative render must fail locally, leaving its parent able
            // to finish sequentially or return the already prepared fallback.
            // The ordinary import watchdog still bounds the whole process tree.
            memoryWatch = std::jthread([&](std::stop_token stop) {
                while (!stop.stop_requested()) {
                    if (ImportTask::residentBytes(QCoreApplication::applicationPid()) > 512LL*1024*1024) {
                        snapshotMemoryExceeded = true; return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            });
            const bool supersample = request.value("supersample").toBool(true);
            QRectF area;
            if (request.contains("area") && !request.value("area").toArray().isEmpty()) {
                const auto frame = request.value("area").toArray();
                if (frame.size() != 4) return fail("Invalid comparison frame.");
                for (const auto &value : frame) if (!value.isDouble() || !std::isfinite(value.toDouble()) || std::abs(value.toDouble()) > 1e12) return fail("Invalid comparison frame.");
                area = QRectF(frame[0].toDouble(),frame[1].toDouble(),frame[2].toDouble(),frame[3].toDouble());
                if (!area.isValid()) return fail("Invalid comparison frame.");
            }
            QFile source(path);
            if (source.symLinkTarget().size() || !source.open(QIODevice::ReadOnly) || source.size() < 1 || source.size() > 64LL*1024*1024) return fail("Invalid comparison source.");
            QRectF resolvedArea;
            qint64 parseMs = 0, drawMs = 0;
            const QImage image = ImportVerify::snapshot(source.readAll(), area, &error, supersample, &resolvedArea, &parseMs, &drawMs);
            if (image.isNull()) return fail(error.isEmpty() ? "Cannot render comparison." : error);
            ImportBudget::checkpoint();
            const QByteArray png = fastPng(image);
            ImportBudget::checkpoint();
            if (png.isEmpty() || !save(QDir(stage).filePath("snapshot.png"),png)) return fail("Cannot save comparison.");
            report({{"type","result"},{"snapshot",true},
                    {"area",QJsonArray{resolvedArea.x(),resolvedArea.y(),resolvedArea.width(),resolvedArea.height()}},
                    {"parseMs",double(parseMs)},{"drawMs",double(drawMs)}});
            return 0;
        }
        const int placement = request.value("placementPage").toInt(-1), artworkPage = request.value("artworkPage").toInt(0);
        if (placement == 0) {
            const int pages = ArtworkImport::pageCount(path, &error);
            if (!error.isEmpty() || pages < 1) return fail(error);
            report({{"type","result"},{"version",1},{"pageCount",pages}}); return 0;
        }
        if (placement > 0) {
            data.fingerprint = fingerprint(path); data.artwork = true;
            data.svg = ArtworkImport::placementSvg(path, placement, &error, &data.report).toUtf8();
            if (data.svg.isEmpty()) return fail(error);
        } else if (artworkPage > 0) {
            data.fingerprint = fingerprint(path); data.artwork = true;
            data.svg = artworkPageSvg(path, artworkPage, &error, &data.report);
            if (data.svg.isEmpty()) return fail(error.isEmpty() ? "The file contains no readable artwork." : error);
        } else if(!Document::readInput(path,data,&error))return fail(error.isEmpty()?"The file contains no readable artwork.":error);
        const auto expected=request.value("expectedSha256").toString().toLatin1();
        if(!expected.isEmpty() && QCryptographicHash::hash(data.svg,QCryptographicHash::Sha256).toHex()!=expected)return fail("The saved version is damaged. The current document is unchanged.");
        report({{"type","progress"},{"phase","validating"},{"message","Checking the imported artwork…"}});
        ImportTiming::mark("worker: artwork read");
        // The streaming check bounds the artwork's size, nesting and
        // attributes. The full parse happens once, in the application's own
        // reader thread: parsing it here too would double the opening time of
        // every large document.
        if(!ReadBudget::validate(data.svg,&error))return fail(error);ImportTiming::mark("worker: validated");
        if(fingerprint(path)!=data.fingerprint)return fail("The source file changed while opening. Try opening it again.");
        if(!save(QDir(stage).filePath("prepared.svg"),data.svg))return fail("Could not write the prepared artwork.");
        report({{"type","result"},{"version",1},{"bytes",data.svg.size()},{"sha256",QString::fromLatin1(QCryptographicHash::hash(data.svg,QCryptographicHash::Sha256).toHex())},{"sourceSha256",QString::fromLatin1(data.fingerprint.toHex())},{"artwork",data.artwork},{"report",data.report.toVariant()}});return 0;
    }catch(const std::exception &e){return fail(QString::fromUtf8(e.what()));}
}
