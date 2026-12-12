#include "agentcli.h"
#include "backend.h"
#include "windowmanager.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QKeyEvent>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QQuickItem>
#include <QRegularExpression>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QStandardPaths>
#include <QTimer>
#include <cstdio>
#include <cmath>

namespace {
QStringList verbs() { return {"ops","new","inspect","get","set","call","patch","apply","save","export","validate","script","serve","live","request","skill"}; }
QByteArray encode(QJsonObject result) {
    auto data=QJsonDocument(result).toJson(QJsonDocument::Compact);
    if(data.size()>AgentCli::responseLimit) {
        auto error=AgentCli::failure("RESPONSE_TOO_LARGE","Operation result exceeded 64 MiB. Inspect document state before retrying; use pagination or export.");
        for(const auto &key:QStringList{"id","documentId","revision","changed","dirty","window","completed","partial"})
            if(result.contains(key))error[key]=result[key];
        data=QJsonDocument(error).toJson(QJsonDocument::Compact);
    }
    return data+'\n';
}
QJsonObject decode(const QByteArray &data) {
    QJsonParseError error;const auto d=QJsonDocument::fromJson(data,&error);
    if(error.error!=QJsonParseError::NoError || !d.isObject())
        return AgentCli::failure("INVALID_JSON",error.error==QJsonParseError::NoError?"Expected a JSON request object.":error.errorString(),2);
    return d.object();
}
int printResult(const QJsonObject &result) {
    const auto data=encode(result);
    if(std::fwrite(data.constData(),1,size_t(data.size()),stdout)!=size_t(data.size()) || std::fflush(stdout)!=0)return 3;
    const auto emitted=QJsonDocument::fromJson(data).object();
    return emitted.value("exitCode").toInt(emitted.value("ok").toBool()?0:1);
}
bool busyBackend(Backend *b) {
    return b->saving() || b->nativeRunning() || b->scriptRunning() || b->packageRunning() || b->exportRunning() || b->editing();
}
}

QString AgentCli::endpoint() {
    const auto profile=QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation).toUtf8();
    const auto runtime=QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if(runtime.isEmpty())return {};   // Qt found no usable, private XDG_RUNTIME_DIR
    return runtime+"/omavector-"+
        QString::fromLatin1(QCryptographicHash::hash(profile,QCryptographicHash::Sha256).toHex().left(12))+"-cli";
}
bool AgentCli::requested(const QStringList &args) {
    if(args.size()<2)return false;
    // A lowercase word that names no file is a mistyped command, not a
    // document to open: answer with the CLI's usage error instead of a window.
    static const QRegularExpression word(QStringLiteral("^[a-z][a-z0-9-]*$"));
    return args[1]=="cli" || verbs().contains(args[1]) || (word.match(args[1]).hasMatch() && !QFileInfo::exists(args[1]));
}
namespace {
// What `omavector VERB --help` adds to that verb's lines of the general help.
QString verbDetails(const QString &verb) {
    if(verb=="new") {
        QStringList presets;for(const auto &p:Backend::documentPresets())presets<<p.toMap()["id"].toString();
        return "  --preset NAME   a page or screen size: "+presets.join(", ")+".\n"
               "                  It sets the size, the unit and the artboard name.\n"
               "  --unit UNIT     px, pt, pc, mm, cm or in: the unit of --width and --height\n"
               "                  and of the document's rulers (default: the preset's unit, else px).\n"
               "  --width N --height N   the artboard size in that unit; they override a preset.\n";
    }
    if(verb=="inspect")return "  --node ID gives one object with its geometry and SVG; otherwise the object list\n"
                              "  is paged with --offset and --limit (default 200). --svg adds the document's SVG.\n";
    if(verb=="get" || verb=="set" || verb=="call")return "  'omavector ops --name NAME' lists the argument names and types. Values and\n"
                              "  --args are JSON. A command that returns false fails with its reason (exit 1).\n";
    if(verb=="patch")return "  --changes keys: rect, transform, path, p1, p2, rx, ry, text, name, visible,\n"
                              "  locked, href, aspect. The whole patch is one undo step.\n";
    if(verb=="apply")return "  --ops is a JSON array of requests (or {\"operations\":[...]}); \"as\" names a\n"
                              "  result that a later {\"$ref\":\"name\"} uses. A failed step stops the batch.\n";
    if(verb=="export")return "  The --output extension picks the format: png, jpg, webp, tif, svg, svgz, pdf,\n"
                              "  ai, eps, dxf, psd or ora. --job JSON_FILE sets export options\n"
                              "  (see 'omavector call FILE defaultExportJob').\n";
    if(verb=="validate")return "  Checks an export job without writing files. result.errors lists what would\n"
                              "  make the export fail (then exit 1, EXPORT_INVALID); result.warnings the rest.\n";
    if(verb=="script")return "  --timeout SECONDS (default 300) stops the script and exits 5 (TIMEOUT);\n"
                              "  --max-calls N limits document calls (default 1000000).\n";
    if(verb=="save")return "  Saves an editable copy as SVG or SVGZ; use export for other formats.\n";
    if(verb=="serve")return "  Reads one JSON request per line on stdin and answers one line each.\n";
    if(verb=="live")return "  Targets a document open in the running desktop of this profile.\n"
                              "  Also: live open FILE, activate, close, undo, redo, save, export (--document ID).\n";
    return {};
}
}
QString AgentCli::help(const QStringList &arguments) {
    // The verb is the first word after the program and an optional "cli".
    auto words=arguments.mid(1);if(words.value(0)=="cli")words.removeFirst();
    const QString verb=words.value(0);
    if(!verb.isEmpty() && verbs().contains(verb)) {
        QString out="Usage:\n";
        for(const auto &line:help().split('\n'))
            if(line.startsWith("  omavector "+verb+" ") || line=="  omavector "+verb)out+=line+'\n';
        out+=verbDetails(verb);
        out+="Exit codes: 0 success, 1 operation failure, 2 request/argument error,\n"
             "3 file/connection failure, 4 busy/conflict, 5 timeout.\n";
        return out;
    }
    return QStringLiteral(
        "Structured CLI (JSON output; no window):\n"
        "  omavector skill [--link [--force]]   inspect/register the bundled agent skill\n"
        "  omavector ops [--name COMMAND]\n"
        "  omavector new [--preset NAME] [--width N --height N] [--unit UNIT] --output FILE.svg\n"
        "  omavector inspect FILE [--node ID] [--offset N --limit N] [--svg]\n"
        "  omavector get FILE PROPERTY\n"
        "  omavector set FILE PROPERTY --value JSON [--output FILE.svg]\n"
        "  omavector call FILE COMMAND --args '[...]' [--output FILE.svg]\n"
        "  omavector patch FILE --node ID --changes '{...}' [--output FILE.svg]\n"
        "  omavector save FILE --output FILE.svg|FILE.svgz\n"
        "  omavector apply FILE --ops JSON_FILE_OR_- [--output FILE.svg]\n"
        "  omavector export FILE --output IMAGE_OR_PDF [--job JSON_FILE]\n"
        "  omavector validate FILE [--job JSON_FILE]\n"
        "  omavector script FILE --source SCRIPT.js [--timeout SECONDS --max-calls N]\n"
        "  omavector serve [FILE]      persistent newline-delimited JSON on stdin/stdout\n"
        "  omavector request --json '{...}' | --request-file FILE_OR_-\n"
        "  omavector live documents\n"
        "  omavector live inspect --document ID\n"
        "  omavector live apply --document ID --ops FILE_OR_- [--if-revision TOKEN]\n"
        "Use 'cli' before a verb to explicitly select CLI mode. VERB --help shows that verb's options.\n"
        "set/call/patch/apply save changed file documents in place unless --output is given.\n"
        "Live commands change the chosen open document; save is explicit.\n"
        "Exit codes: 0 success, 1 operation failure, 2 request/argument error,\n"
        "3 file/connection failure, 4 busy/conflict, 5 timeout.\n");
}
QJsonObject AgentCli::remote(const QJsonObject &request,int timeoutMs) {
    if(endpoint().isEmpty())
        return failure("NO_RUNTIME_DIR","The user runtime directory (XDG_RUNTIME_DIR) is missing or unusable, so no desktop can be reached. "
                       "It must be a private (0700) directory you own, as a desktop login provides; the desktop reports the same cause.",3);
    QLocalSocket socket;socket.connectToServer(endpoint());
    if(!socket.waitForConnected(1000)) {
        // Unix socket paths are limited to 107 bytes; a desktop whose runtime
        // folder is too deep cannot create its endpoint and only logs it.
        const auto bytes=endpoint().toLocal8Bit().size();
        return failure("NO_DESKTOP",bytes>107
            ? QString("No desktop endpoint can exist at %1: the path is %2 bytes, over the 107-byte socket limit. Use a shorter XDG_RUNTIME_DIR for both the desktop and the CLI.").arg(endpoint()).arg(bytes)
            : QString("No compatible running desktop was found for this profile at %1. Start the updated app first. If it is running, its log says why the endpoint could not start; a very long XDG_RUNTIME_DIR is one cause.").arg(endpoint()),3);
    }
    const auto data=QJsonDocument(request).toJson(QJsonDocument::Compact)+'\n';
    if(data.size()>requestLimit)return failure("REQUEST_TOO_LARGE","Request exceeds 16 MiB.",2);
    if(socket.write(data)!=data.size())return failure("CONNECTION_FAILED",socket.errorString(),3);
    QElapsedTimer clock;clock.start();QByteArray response;
    while(!response.contains('\n')) {
        while(socket.bytesToWrite()>0) {
            if(clock.elapsed()>timeoutMs+5000 || !socket.waitForBytesWritten(qMax(1,timeoutMs+5000-int(clock.elapsed()))))
                return failure("UNCONFIRMED","The desktop did not acknowledge the request. Inspect document state before retrying a mutation.",5);
        }
        if(socket.bytesAvailable()) response+=socket.readAll();
        if(response.size()>responseLimit)return failure("RESPONSE_TOO_LARGE","The desktop response exceeded 64 MiB.",1);
        if(response.contains('\n'))break;
        if(clock.elapsed()>timeoutMs+5000 || !socket.waitForReadyRead(qMax(1,timeoutMs+5000-int(clock.elapsed()))))
            return failure("UNCONFIRMED","The desktop response was lost or timed out. The operation may have completed; inspect before retrying.",5);
    }
    return decode(response.left(response.indexOf('\n')));
}
AgentServer::AgentServer(WindowManager *desktop) : QObject(desktop),m_desktop(desktop) {
    QCoreApplication::instance()->installEventFilter(this);
}
AgentServer::~AgentServer() { QCoreApplication::instance()->removeEventFilter(this); }
void AgentServer::cancelActive(const QString &why) {
    // Stop what can stop safely. A save or export already publishing still
    // reaches its definite result; the request then answers CANCELLED.
    if(!m_busy || !m_target || m_target->property("_agentCancel").toBool())return;
    m_target->setProperty("_agentCancel",true);
    m_target->cancelScript();m_target->cancelNativeJob();m_target->cancelImport();m_target->cancelExportQueue();m_target->cancelPackage();
    m_target->setStatus(why);
}
bool AgentServer::eventFilter(QObject *object, QEvent *event) {
    // Escape is the desktop user's way out of a live request holding input.
    if(m_busy && event->type()==QEvent::KeyPress && static_cast<QKeyEvent *>(event)->key()==Qt::Key_Escape)
        cancelActive(tr("Cancelled the command-line request."));
    if(m_busy) switch(event->type()) {
        case QEvent::InputMethod: case QEvent::KeyPress: case QEvent::KeyRelease: case QEvent::Shortcut:
        case QEvent::ShortcutOverride: case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease: case QEvent::MouseButtonDblClick:
        case QEvent::MouseMove: case QEvent::Wheel: case QEvent::TabletPress:
        case QEvent::TabletMove: case QEvent::TabletRelease: case QEvent::TouchBegin:
        case QEvent::TouchUpdate: case QEvent::TouchEnd: case QEvent::Close:
        case QEvent::DragEnter: case QEvent::DragMove: case QEvent::Drop:
            event->ignore(); return true;
        default: break;
    }
    return QObject::eventFilter(object,event);
}
bool AgentServer::listen() {
    if(AgentCli::endpoint().isEmpty()) {m_error="XDG_RUNTIME_DIR is missing or not a private folder you own";return false;}
    m_server=std::make_unique<QLocalServer>();m_server->setSocketOptions(QLocalServer::UserAccessOption);
    // Called only by the owner of the desktop profile's session lock.
    QLocalServer::removeServer(AgentCli::endpoint());
    if(!m_server->listen(AgentCli::endpoint())) {
        m_error=m_server->errorString();
        if(const auto bytes=AgentCli::endpoint().toLocal8Bit().size();bytes>107)
            m_error+=QString(" (the path is %1 bytes; Unix sockets allow 107, so use a shorter XDG_RUNTIME_DIR)").arg(bytes);
        return false;
    }
    connect(m_server.get(),&QLocalServer::newConnection,this,[this] {
        while(auto *socket=m_server->nextPendingConnection()) {
            socket->setReadBufferSize(AgentCli::requestLimit+1);
            auto bytes=std::make_shared<QByteArray>();
            auto receive=[this,socket,bytes] {
                if(socket->property("handled").toBool())return;
                *bytes+=socket->readAll();
                if(!bytes->contains('\n') && bytes->size()<=AgentCli::requestLimit)return;
                socket->setProperty("handled",true);
                const auto request=bytes->size()>AgentCli::requestLimit
                    ? AgentCli::failure("REQUEST_TOO_LARGE","Request exceeds 16 MiB.",2)
                    : decode(bytes->left(bytes->indexOf('\n')));
                QPointer<QLocalSocket> guard(socket);
                // Never enter worker event loops from readyRead. A disconnected
                // socket may be deleted in that loop, while Qt's outer read
                // notifier still needs it after emitting readyRead.
                QTimer::singleShot(0,this,[this,guard,request] {
                    // A client that has gone needs no answer; one that goes while
                    // its request runs cancels it (the server itself carries on).
                    if(!guard || guard->state()!=QLocalSocket::ConnectedState)return;
                    const auto orphaned=connect(guard.data(),&QLocalSocket::disconnected,this,[this] {cancelActive(tr("Cancelled a command-line request whose client disconnected."));});
                    auto result=request.contains("op")?handle(request):request.contains("error")?request:AgentCli::failure("INVALID_REQUEST","Request needs op.",2);
                    disconnect(orphaned);
                    if(request.contains("id"))result["id"]=request["id"];
                    if(guard && guard->state()==QLocalSocket::ConnectedState) {
                        guard->write(encode(result));guard->flush();guard->disconnectFromServer();
                    }
                });
            };
            connect(socket,&QLocalSocket::readyRead,this,receive);
            connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);
            QTimer::singleShot(10000,socket,[socket]{if(!socket->property("handled").toBool())socket->disconnectFromServer();});
            if(socket->bytesAvailable())receive();
        }
    });
    return true;
}
QJsonObject AgentServer::handle(const QJsonObject &request) {
    const auto invalid=AgentCli::validate(request);if(!invalid.isEmpty())return invalid;
    if(m_busy || m_desktop->quitting() || m_desktop->busy())return AgentCli::failure("BUSY","Desktop is busy; retry after its operation finishes.",4);
    if(request.value("op")=="documents") {
        QJsonArray docs;
        for(auto *b:m_desktop->backends()) for(const auto &v:b->documents()) {
            auto d=QJsonObject::fromVariantMap(v.toMap());d["window"]=b->windowId();docs.append(d);
        }
        QJsonObject r{{"version",1},{"ok",true},{"result",docs},{"exitCode",0}};if(request.contains("id"))r["id"]=request["id"];return r;
    }
    Backend *b=nullptr;
    const auto id=request.value("document").toString();
    if(!id.isEmpty())b=m_desktop->ownerOf(id);
    else if(request.value("op")=="ops")b=m_desktop->backends().value(0);
    else if(request.contains("window"))for(auto *candidate:m_desktop->backends())if(candidate->windowId()==request.value("window").toString())b=candidate;
    if(!b)return AgentCli::failure("TARGET_REQUIRED","Use live documents, then specify an exact document or window ID.",2);
    if(request.contains("window") && b->windowId()!=request["window"].toString())return AgentCli::failure("CONFLICT","Document does not belong to the requested window.",4);
    if(busyBackend(b))return AgentCli::failure("BUSY","Finish the active document edit before using live commands.",4);
    for(auto *peer:m_desktop->backends()) {
        auto *w=m_desktop->windowFor(peer);
        if(busyBackend(peer) || (w && w->property("documentBusy").toBool()))return AgentCli::failure("BUSY","A desktop window has an active edit or modal operation.",4);
    }
    QScopedValueRollback<bool> guard(m_busy,true);
    // Worker waits service Qt events. Disable user input in every owned window
    // during a request, restoring exactly its preceding enabled state.
    QList<QPair<QPointer<QQuickItem>,bool>> items;
    for(auto *peer:m_desktop->backends()) if(auto *w=m_desktop->windowFor(peer)) {
        items.append({w->contentItem(),w->contentItem()->isEnabled()});w->contentItem()->setEnabled(false);
    }
    auto restore=qScopeGuard([&] {
        for(auto *peer:m_desktop->backends()) if(auto *w=m_desktop->windowFor(peer)) {
            bool enabled=true; // A window created by this request starts enabled.
            for(const auto &p:items)if(p.first==w->contentItem()) {enabled=p.second;break;}
            w->contentItem()->setEnabled(enabled);
        }
    });
    if(!id.isEmpty() && !b->activateDocument(id))return AgentCli::failure("CONFLICT","The target document cannot be activated.",4);
    m_target=b;b->setProperty("_agentCancel",false);
    auto result=AgentCli::dispatch(*b,request,true);
    if(b->property("_agentCancel").toBool() && !result["ok"].toBool()) {
        auto cancelled=AgentCli::failure("CANCELLED","The request was cancelled (Escape in the desktop, or its client disconnected). Inspect the document; completed changes can be undone.",1);
        for(const auto &key:QStringList{"documentId","revision","changed","dirty","status","completed","partial","failedOperation","results"})
            if(result.contains(key))cancelled[key]=result[key];
        result=cancelled;
    }
    b->setProperty("_agentCancel",false);m_target=nullptr;
    result["window"]=b->windowId();return result;
}

namespace {
struct ParseFailure { QString message; };
void check(bool condition,const QString &message) {if(!condition)throw ParseFailure{message};}
QByteArray readFile(const QString &path) {
    QFile file;
    if(path=="-")check(file.open(stdin,QIODevice::ReadOnly),"Cannot read stdin.");
    else {file.setFileName(path);check(file.open(QIODevice::ReadOnly),"Cannot read "+path);}
    const auto bytes=file.read(AgentCli::requestLimit+1);
    check(bytes.size()<=AgentCli::requestLimit,"Input exceeds 16 MiB.");return bytes;
}
QJsonValue parseJson(const QByteArray &bytes) {
    QJsonParseError error;auto d=QJsonDocument::fromJson("["+bytes+"]",&error);
    check(error.error==QJsonParseError::NoError && d.isArray() && d.array().size()==1,"Invalid JSON: "+error.errorString());
    return d.array().first();
}
}
int AgentCli::run(const QStringList &arguments) {
    try {
        auto args=arguments.mid(1);if(args.value(0)=="cli")args.removeFirst();
        if(args.isEmpty() || args.contains("--help") || args.contains("-h")) {
            const auto bytes=help(arguments).toUtf8();std::fwrite(bytes.constData(),1,size_t(bytes.size()),stdout);return 0;
        }
        bool live=args.value(0)=="live";if(live)args.removeFirst();
        check(!args.isEmpty(),"A command is required.");
        const QString verb=args.takeFirst();check(verbs().contains(verb)|| (live && QStringList{"documents","open","activate","close","undo","redo"}.contains(verb)),"Unknown CLI command: "+verb+". Run 'omavector --help' for the commands; to open a file with this name, pass ./"+verb+".");
        if (verb == "skill") {
            check(!live, "skill is a local registration command; omit live.");
            return printResult(skill(args));
        }
        QJsonObject request{{"version",1},{"op",verb},{"cwd",QDir::currentPath()}};
        QStringList positional;QString output;bool rawRequest=false;
        const QHash<QString,QString> texts{{"--document","document"},{"--window","window"},{"--node","node"},{"--name","name"},
            {"--format","format"},{"--unit","unit"},{"--preset","preset"},{"--if-revision","ifRevision"}};
        const QHash<QString,QString> numbers{{"--width","width"},{"--height","height"},{"--offset","offset"},{"--limit","limit"},{"--count","count"},{"--max-calls","maxCalls"}};
        for(int i=0;i<args.size();++i) {
            const auto a=args[i];
            if(a=="--") {positional+=args.mid(i+1);break;}
            if(a=="--svg") {request["svg"]=true;continue;}
            if(a=="--discard") {request["discard"]=true;continue;}
            if(!a.startsWith('-')) {positional<<a;continue;}
            check(i+1<args.size(),"Missing value for "+a);const auto value=args[++i];
            if(texts.contains(a))request[texts[a]]=value;
            else if(numbers.contains(a)) {bool ok=false;const double n=value.toDouble(&ok);check(ok && std::isfinite(n),"Invalid number for "+a);request[numbers[a]]=n;}
            else if(a=="--timeout") {bool ok=false;const double n=value.toDouble(&ok);check(ok && n>0 && n<=86400,"timeout must be 0 < seconds <= 86400.");request["timeoutMs"]=n*1000;}
            else if(a=="--output")output=value;
            else if(a=="--value")request["value"]=parseJson(value.toUtf8());
            else if(a=="--args")request["args"]=parseJson(value.toUtf8());
            else if(a=="--changes")request["changes"]=parseJson(value.toUtf8());
            else if(a=="--ops") {
                const auto payload=parseJson(readFile(value));
                if(payload.isArray())request["operations"]=payload;
                else {check(payload.isObject() && payload.toObject()["operations"].isArray(),"--ops needs an array or {operations:[...]}.");request["operations"]=payload.toObject()["operations"];}
            } else if(a=="--job")request["job"]=parseJson(readFile(value));
            else if(a=="--source")request["source"]=QString::fromUtf8(readFile(value));
            else if(a=="--json" || a=="--request-file") {
                const auto payload=parseJson(a=="--json"?value.toUtf8():readFile(value));
                check(payload.isObject(),"A request must be an object.");request=payload.toObject();request["cwd"]=QDir::currentPath();rawRequest=true;
            } else throw ParseFailure{"Unknown option: "+a};
        }
        check(output.isEmpty() || QStringList{"new","set","call","patch","apply","script","save","export"}.contains(verb),"--output is not valid for this command.");
        const int timeout=request.value("timeoutMs").toInt(300000);
        if(rawRequest) {
            check(verb=="request","--json/--request-file requires the request command.");check(positional.isEmpty(),"Unexpected positional argument.");
            if(live)return printResult(remote(request,timeout));
            Backend b;return printResult(dispatch(b,request));
        }
        if(live) {
            check(output.isEmpty() || verb=="save" || verb=="export","Live edits are not saved implicitly. Use live save.");
            if(verb=="get" || verb=="set" || verb=="call") {check(positional.size()==1,"Specify a property/command and --document ID.");request["name"]=positional.takeFirst();}
            else if(verb=="open") {check(positional.size()==1,"open needs a file path.");request["path"]=QFileInfo(positional.takeFirst()).absoluteFilePath();}
            check(positional.isEmpty(),"Unexpected positional argument.");
            if(!output.isEmpty())request["path"]=QFileInfo(output).absoluteFilePath();
            return printResult(remote(request,timeout));
        }
        Backend b;QString input;
        if(verb=="serve") {
            for(auto i=request.begin();i!=request.end();++i)
                check(QStringList{"version","op","cwd","timeoutMs"}.contains(i.key()),"Invalid serve option: "+i.key());
            check(output.isEmpty() && positional.size()<=1,"serve accepts at most one initial file.");
            if(!positional.isEmpty()) {
                auto opened=dispatch(b,{{"op","open"},{"path",positional[0]}});if(!opened["ok"].toBool())return printResult(opened);
            }
            QFile in;check(in.open(stdin,QIODevice::ReadOnly),"Cannot read stdin.");
            for(;;) {
                const auto line=in.readLine(requestLimit+2);
                if(line.isEmpty()) {
                    const auto closing=dispatch(b,{{"op","quit"}});
                    return closing["ok"].toBool()?0:printResult(closing);
                }
                if(line.size()>requestLimit) {
                    // Answer and carry on: the session keeps its documents. Skip
                    // the rest of the line; end of input still runs the quit check.
                    for(auto rest=line;!rest.endsWith('\n');) {rest=in.readLine(1024*1024);if(rest.isEmpty())break;}
                    const int code=printResult(failure("REQUEST_TOO_LARGE","Request exceeds 16 MiB.",2));
                    if(code==3 && std::ferror(stdout))return code;
                    continue;
                }
                if(line.trimmed().isEmpty())continue;
                auto next=decode(line);
                QJsonObject result;
                if(!next.contains("op"))result=next.contains("error")?next:failure("INVALID_REQUEST","Request needs op.",2);
                else { if(!next.contains("timeoutMs"))next["timeoutMs"]=timeout; result=dispatch(b,next); }
                if(next.contains("id"))result["id"]=next["id"];
                const int code=printResult(result);if(code==3 && std::ferror(stdout))return code;
                if(next["op"]=="quit" && result["ok"].toBool())return 0;
            }
        }
        if(verb!="new" && verb!="ops" && verb!="request") {
            check(!positional.isEmpty(),"This command needs a document file.");input=positional.takeFirst();
            const auto opened=dispatch(b,{{"op","open"},{"path",input},{"timeoutMs",timeout}});
            if(!opened["ok"].toBool())return printResult(opened);
        }
        if(verb=="get" || verb=="set" || verb=="call") {check(positional.size()==1,"Specify exactly one property or command name.");request["name"]=positional.takeFirst();}
        check(positional.isEmpty(),"Unexpected positional argument.");
        if(verb=="new")check(!output.isEmpty(),"new requires --output FILE.svg.");
        if(verb=="save" || verb=="export") {check(!output.isEmpty(),"save/export requires --output.");request["path"]=QFileInfo(output).absoluteFilePath();}
        auto result=dispatch(b,request);
        const bool edits=QStringList{"new","set","call","patch","apply","script"}.contains(verb);
        if(result["ok"].toBool() && edits && (b.dirty() || !output.isEmpty() || verb=="new")) {
            const auto path=output.isEmpty()?input:output;
            auto saved=dispatch(b,{{"op","save"},{"path",path},{"timeoutMs",timeout}});
            if(!saved["ok"].toBool()) {saved["operationResult"]=result;return printResult(saved);}
            result["saved"]=saved["result"];result["dirty"]=false;result["revision"]=saved["revision"];
        }
        return printResult(result);
    } catch(const ParseFailure &e) {return printResult(failure("INVALID_ARGUMENTS",e.message,2));}
}
