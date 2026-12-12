#include "agentcli.h"
#include "backend.h"
#include "commandregistry.h"
#include "nativeoperations.h"
#include "scripting.h"
#include "macrorecorder.h"
#include "core/svgio.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QImageWriter>
#include <QMetaMethod>
#include <QMetaProperty>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>
#include <QUuid>
#include <cmath>
#include <climits>
#include <limits>
#include <stdexcept>

namespace {
struct Problem { QString code, message; int exitCode = 1; };
void require(bool valid, const QString &message, const QString &code = "INVALID_REQUEST", int exitCode = 2) {
    if (!valid) throw Problem{code, message, exitCode};
}
void keys(const QJsonObject &o, const QStringList &allowed) {
    for (auto it = o.begin(); it != o.end(); ++it) require(allowed.contains(it.key()), "Unknown field: " + it.key());
}
QString string(const QJsonObject &o, const QString &key, bool optional = false) {
    if (optional && !o.contains(key)) return {};
    require(o.value(key).isString() && (optional || !o.value(key).toString().isEmpty()), key + " must be a nonempty string.");
    return o.value(key).toString();
}
double number(const QJsonObject &o, const QString &key, double fallback, double low, double high, bool integer = false) {
    if (!o.contains(key)) return fallback;
    const auto v = o.value(key);
    require(v.isDouble() && std::isfinite(v.toDouble()) && v.toDouble() >= low && v.toDouble() <= high &&
        (!integer || std::floor(v.toDouble()) == v.toDouble()), "Invalid numeric " + key);
    return v.toDouble();
}
bool boolean(const QJsonObject &o, const QString &key, bool fallback = false) {
    if (!o.contains(key)) return fallback;
    require(o.value(key).isBool(), key + " must be boolean.");
    return o.value(key).toBool();
}
QJsonObject object(const QJsonObject &o, const QString &key) {
    require(o.value(key).isObject(), key + " must be an object."); return o.value(key).toObject();
}
QString localPath(const QString &value, const QJsonObject &request) {
    const QUrl url(value);
    require(url.scheme().isEmpty() || url.isLocalFile(), "Only local file paths are supported.");
    QString path = url.isLocalFile() ? url.toLocalFile() : value;
    if (QDir::isRelativePath(path)) path = QDir(request.value("cwd").toString(QDir::currentPath())).absoluteFilePath(path);
    return QDir::cleanPath(path);
}
bool busy(Backend &b) {
    return b.saving() || b.nativeRunning() || b.packageRunning() || b.scriptRunning() || b.exportRunning() || b.editing();
}
QString revision(Backend &b) {
    if (!b.property("_agentTracked").toBool()) {
        b.setProperty("_agentTracked", true); b.setProperty("_agentRevision", qulonglong(1));
        auto change = [&b] { b.setProperty("_agentRevision", b.property("_agentRevision").toULongLong() + 1); };
        QObject::connect(&b, &Backend::sceneChanged, &b, change);
        QObject::connect(&b, &Backend::selectionChanged, &b, change);
        QObject::connect(&b, &Backend::activeDocumentChanged, &b, change);
    }
    return b.activeDocumentId() + ":" + QString::number(b.property("_agentRevision").toULongLong());
}
QJsonObject rect(const QRectF &r) { return {{"x",r.x()},{"y",r.y()},{"width",r.width()},{"height",r.height()}}; }
QJsonArray matrix(const QTransform &t) { return {t.m11(),t.m12(),t.m21(),t.m22(),t.dx(),t.dy()}; }
QString typeName(NodeType type) {
    static const QStringList names{"layer","group","rect","ellipse","path","line","text","image","use","unknown"};
    return names.value(int(type), "unknown");
}
QJsonObject nodeData(const Node *n, bool geometry = false) {
    QJsonArray children; for (const auto &c : n->children) children.append(c->id);
    QJsonObject result{{"id",n->id},{"parent",n->parent ? n->parent->id : QString()},{"type",typeName(n->type)},
        {"name",n->name},{"visible",n->visible},{"locked",n->locked},{"children",children},
        {"transform",matrix(n->transform)},{"rect",rect(n->rect)},{"fill",n->style.fill.toSvg()},
        {"stroke",n->style.stroke.paint.toSvg()},{"strokeWidth",n->style.stroke.width},{"opacity",n->style.opacity}};
    if (n->type == NodeType::Text) {
        const auto &text = n->text;
        result["text"] = text.text;
        if (text.autoLeading || text.autoLeadingPercent != 120 || text.leadingType != 1 || text.terminalProps || !text.paragraphStyles.isEmpty() || !text.paragraphStyleBindings.isEmpty() || text.usesReferencePointLayout()) {
            QJsonObject formatting{{"lineHeight", text.lineHeight}, {"autoLeadingPercent", text.autoLeadingPercent}, {"leadingType", text.leadingType}};
            if (text.pointLayoutVersion != 0) formatting["pointLayoutVersion"] = text.pointLayoutVersion;
            if (text.autoLeading) formatting["autoLeading"] = *text.autoLeading;
            if (text.terminalProps) formatting["terminalProps"] = QJsonObject::fromVariantMap(*text.terminalProps);
            QJsonArray paragraphs;
            for (auto it = text.paragraphStyles.cbegin(); it != text.paragraphStyles.cend(); ++it)
                paragraphs << QJsonObject{{"start", it.key()}, {"props", QJsonObject::fromVariantMap(it.value().toMap())}};
            formatting["paragraphStyles"] = paragraphs;
            if (!text.paragraphStyleBindings.isEmpty()) formatting["paragraphStyleBindings"] = ParagraphStyles::bindingData(text);
            if (text.hasCharacterScaleFormatting()) {
                formatting["characterScaleX"] = text.characterScaleX;
                formatting["characterScaleY"] = text.characterScaleY;
                QJsonArray scales;
                for (const auto &run : text.runs) {
                    QJsonObject props;
                    for (const auto &key : {QStringLiteral("characterScaleX"), QStringLiteral("characterScaleY")})
                        if (run.props.contains(key)) props[key] = QJsonValue::fromVariant(run.props.value(key));
                    if (!props.isEmpty()) scales << QJsonObject{{"start", run.start}, {"length", run.length}, {"props", props}};
                }
                formatting["characterScaleRuns"] = scales;
            }
            result["textFormatting"] = formatting;
        }
    }
    if (n->type == NodeType::Image || n->type == NodeType::Use) result["href"] = n->href;
    if (geometry) {
        result["path"] = QJsonArray::fromVariantList(NativeOperations::encodePath(n->path));
        result["p1"] = QJsonObject{{"x",n->p1.x()},{"y",n->p1.y()}};
        result["p2"] = QJsonObject{{"x",n->p2.x()},{"y",n->p2.y()}};
        result["rx"] = n->rx; result["ry"] = n->ry;
        result["svg"] = SvgIo::writeFragment({n}, n->document());
    }
    return result;
}
// A live request the desktop user (Escape) or a vanished client cancelled.
bool cancelRequested(Backend &b) { return b.property("_agentCancel").toBool(); }
void wait(Backend &b, int milliseconds) {
    // Saves cannot be interrupted midway through atomic publication: after
    // cancelling, allow what is running this long to reach a definite result.
    constexpr qint64 grace = 30000;
    QElapsedTimer clock; clock.start(); bool cancelled = false; qint64 cancelledAt = 0;
    while (busy(b)) {
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 10);
        if ((clock.elapsed() >= milliseconds || cancelRequested(b)) && !cancelled) {
            cancelled = true; cancelledAt = clock.elapsed();
            b.cancelImport(); b.cancelNativeJob(); b.cancelExportQueue(); b.cancelPackage(); b.cancelScript();
        }
        if (cancelled && clock.elapsed() - cancelledAt > grace) break;   // it finishes in the background
        QEventLoop turn; QTimer::singleShot(2, &turn, &QEventLoop::quit); turn.exec(QEventLoop::ExcludeUserInputEvents);
    }
    require(!cancelled || !cancelRequested(b), "The request was cancelled.", "CANCELLED", 1);
    require(!cancelled, busy(b)
        ? "The operation exceeded its deadline and could not be stopped yet; it finishes in the background. Check the document state before retrying."
        : "The operation exceeded its deadline. Check the returned document state before retrying.", "TIMEOUT", 5);
}
bool isQuery(const QMetaMethod &m) {
    static const QSet<QByteArray> queries{"canPlacePdf","canPlaceEps","isInterchangeFile","effectHasColor"};
    return m.isConst() || queries.contains(m.name());
}
QString unavailable(const QString &name) {
    static const QSet<QString> lifecycle{"finishSession","prepareSessionCheckpoint","quitApplication",
        "cancelApplicationQuit","moveDocumentToWindow","moveDocumentAt"};
    if (lifecycle.contains(name)) return "Desktop lifecycle callback; use document new/open/activate/close and session quit.";
    if (name == "executeCommand") return "Use call or set directly so argument and result checks apply.";
    if (name == "previewTrace" || name == "previewPathfinder" || name == "previewPathfinderAsync")
        return "Interactive preview callback; use startNativeJob with preview=false and undo to review.";
    return {};
}
void validateRequest(const QJsonObject &r) {
    require(!r.contains("version") || r["version"]==QJsonValue(1),"Unsupported protocol version.");
    const auto op=string(r,"op");
    static const QHash<QString,QStringList> fields{
        {"ops",{"name"}}, {"inspect",{"node","offset","limit","svg"}}, {"documents",{}},
        {"get",{"name"}}, {"set",{"name","value"}}, {"call",{"name","args"}},
        {"patch",{"node","changes"}}, {"new",{"width","height","preset","unit"}},
        {"open",{"path"}}, {"activate",{}}, {"close",{"discard"}},
        {"undo",{"count"}}, {"redo",{"count"}}, {"save",{"path"}},
        {"export",{"path","job","format"}}, {"validate",{"job"}}, {"apply",{"operations"}},
        {"script",{"source","args","maxCalls"}}, {"quit",{"discard"}}};
    require(fields.contains(op),"Unknown operation: "+op,"UNKNOWN_OPERATION",2);
    keys(r,QStringList{"version","id","op","cwd","timeoutMs","document","window","ifRevision"}+fields.value(op));
    for(const auto &key:QStringList{"cwd","document","window","ifRevision"})if(r.contains(key))string(r,key);
    number(r,"timeoutMs",300000,1,86400000,true);
}
void typed(const QJsonValue &value, QMetaType type, const QString &where) {
    const int id = type.id(); const QByteArray name(type.name());
    if (id == QMetaType::QVariant) return;
    if (id == QMetaType::Bool) { require(value.isBool(), where + " must be boolean."); return; }
    if (id == QMetaType::QString || id == QMetaType::QUrl || id == QMetaType::QColor) {
        require(value.isString(), where + " must be a string.");
        if (id == QMetaType::QColor) require(QColor(value.toString()).isValid(), where + " is not a colour.");
        return;
    }
    if (id == QMetaType::Double || id == QMetaType::Float || id == QMetaType::Int || id == QMetaType::UInt ||
        id == QMetaType::LongLong || id == QMetaType::ULongLong) {
        require(value.isDouble() && std::isfinite(value.toDouble()), where + " must be a finite number.");
        const double n = value.toDouble();
        if (id != QMetaType::Double && id != QMetaType::Float) {
            require(std::floor(n) == n && std::abs(n) <= 9007199254740991.0, where + " must be an exact JSON integer.");
            if (id == QMetaType::Int) require(n >= INT_MIN && n <= INT_MAX, where + " is outside the integer range.");
            if (id == QMetaType::UInt) require(n >= 0 && n <= UINT_MAX, where + " is outside the unsigned range.");
            if (id == QMetaType::ULongLong) require(n >= 0, where + " must be nonnegative.");
        }
        return;
    }
    if (id == QMetaType::QPointF || id == QMetaType::QRectF) {
        require(value.isObject(), where + " must be an object.");
        const auto o = value.toObject();
        const QStringList fields = id == QMetaType::QPointF ? QStringList{"x","y"} : QStringList{"x","y","width","height"};
        keys(o,fields); for (const auto &k : fields) { require(o.contains(k), where + " needs " + k); typed(o[k], QMetaType::fromType<double>(), where + "." + k); }
        return;
    }
    if (id == QMetaType::QVariantMap) { require(value.isObject(), where + " must be an object."); return; }
    if (id == QMetaType::QVariantList || id == QMetaType::QStringList || name.startsWith("QList<")) {
        require(value.isArray(), where + " must be an array.");
        QMetaType element;
        if (id == QMetaType::QStringList) element = QMetaType::fromType<QString>();
        else if (name == "QList<QPointF>") element = QMetaType::fromType<QPointF>();
        else if (name == "QList<double>" || name == "QList<qreal>") element = QMetaType::fromType<double>();
        else if (name == "QList<int>") element = QMetaType::fromType<int>();
        if (element.isValid()) for (const auto &v : value.toArray()) typed(v, element, where + "[]");
        return;
    }
    throw Problem{"UNSUPPORTED_TYPE", "No JSON representation for " + QString::fromLatin1(type.name()), 2};
}
QMetaMethod method(Backend &b, const QString &name, const QJsonArray &args) {
    QString why;
    for (int i = QObject::staticMetaObject.methodCount(); i < b.metaObject()->methodCount(); ++i) {
        const auto m = b.metaObject()->method(i);
        if (m.access() != QMetaMethod::Public || m.methodType() == QMetaMethod::Signal || m.name() != name.toUtf8() || m.parameterCount() != args.size()) continue;
        try { for (int j = 0; j < args.size(); ++j) typed(args[j],m.parameterMetaType(j),QString::fromLatin1(m.parameterNames().value(j))); return m; }
        catch (const Problem &p) { why = p.message; }
    }
    throw Problem{"INVALID_ARGUMENTS", why.isEmpty() ? "Unknown command or wrong argument count: " + name : why, 2};
}
QJsonValue invoke(Backend &b, const QJsonObject &r, int timeout) {
    const QString op = r["op"].toString(), name = string(r,"name");
    QVariantList args;
    QMetaMethod m;
    if (op == "call") {
        require(!r.contains("args") || r["args"].isArray(), "args must be an array.");
        const auto array = r["args"].toArray(); m = method(b,name,array);
        require(unavailable(name).isEmpty(), unavailable(name), "UNAVAILABLE_COMMAND",2);
        if(name=="startNativeJob") require(array.size()<3 || !array[2].toBool(),"CLI native jobs must use preview=false.");
        args = array.toVariantList();
        for (int i = 0; i < args.size(); ++i)
            if (m.parameterMetaType(i).id() == QMetaType::QUrl && !args[i].toString().isEmpty())
                args[i] = QUrl::fromLocalFile(localPath(args[i].toString(),r)).toString();
    } else {
        const int index = b.metaObject()->indexOfProperty(name.toUtf8().constData());
        require(index >= QObject::staticMetaObject.propertyCount(), "Unknown property: " + name);
        const auto p = b.metaObject()->property(index);
        require(!p.metaType().flags().testFlag(QMetaType::PointerToQObject), "Object handles are not CLI values.");
        if (op == "set") {
            require(r.contains("value") && p.isWritable(), "A writable property and value are required.");
            typed(r["value"],p.metaType(),name); args << r["value"].toVariant();
        }
    }
    // File/native workers are awaited, including errors emitted on completion.
    QStringList errors; QObject scope; bool nativeApplied=false;
    QObject::connect(&b,&Backend::error,&scope,[&](const QString &e) { errors << e; });
    QObject::connect(&b,&Backend::nativeFinished,&scope,[&](bool applied,const QString &e,bool cancelled) { nativeApplied=applied; if (!e.isEmpty()) errors << e; else if (cancelled) errors << "Operation cancelled."; });
    QObject::connect(&b,&Backend::exportFinished,&scope,[&](const QStringList &,const QString &e,bool cancelled) { if (!e.isEmpty()) errors << e; else if (cancelled) errors << "Export cancelled."; });
    QObject::connect(&b,&Backend::saveFinished,&scope,[&](bool ok,const QString &e) { if(!ok)errors << (e.isEmpty()?"Save failed.":e); });
    QObject::connect(&b,&Backend::packageFinished,&scope,[&](const QString &path,bool cancelled) { if(cancelled || path.isEmpty())errors << "Package failed or was cancelled."; });
    QVariantMap result;
    if(op=="call" && (name=="pathfinder" || name=="simplifyPath" || name=="vectorizeImage")) {
        const auto operation=name=="pathfinder"?"pathfinder":name=="simplifyPath"?"simplify":"trace";
        const QVariantMap options=name=="pathfinder"?QVariantMap{{"op",args.value(0)}}:
            name=="simplifyPath"?QVariantMap{{"tolerance",args.isEmpty()?QVariant(2.0):args[0]}}:args.value(0).toMap();
        const bool started=b.startNativeJob(operation,options);
        require(started,b.statusMessage(),"COMMAND_FAILED",1);
        result={{"ok",true},{"value",QVariantMap{{"started",true}}}};
    } else {
        // A refusal must not be reported with an earlier command's status:
        // start from an empty status and restore it if the call set none.
        const QString previous=b.statusMessage(); if(op=="call")b.setStatus(QString());
        result = CommandRegistry::invoke(&b,op,name,args);
        if(op=="call" && b.statusMessage().isEmpty()) {
            const QVariant v=result.value("value");
            if(result.value("ok").toBool() && v.metaType().id()==QMetaType::Bool && !v.toBool() && !isQuery(m)) result={{"ok",false},{"error",name+" was refused without a reason."}};
            b.setStatus(previous);
        }
    }
    require(result.value("ok").toBool(),result.value("error").toString(),"COMMAND_FAILED",1);
    wait(b,timeout);
    require(errors.isEmpty(),errors.join("\n"),"COMMAND_FAILED",1);
    if(op=="call" && (name=="pathfinder" || name=="simplifyPath" || name=="vectorizeImage"))
        return QJsonObject{{"completed",true},{"applied",nativeApplied}};
    const QVariant value = result.value("value");
    if (op == "call" && !isQuery(m) && value.metaType().id() == QMetaType::Bool)
        require(value.toBool(),b.statusMessage().isEmpty() ? name + " returned false." : b.statusMessage(),"COMMAND_FAILED",1);
    if (value.metaType().id() == QMetaType::QVariantMap && value.toMap().contains("ok"))
        require(value.toMap()["ok"].toBool(),value.toMap().value("error").toString(),"COMMAND_FAILED",1);
    return QJsonValue::fromVariant(value);
}
QJsonValue resolve(const QJsonValue &value, const QJsonObject &variables, int depth = 0) {
    require(depth < 64,"References are nested too deeply.");
    if (value.isObject()) {
        const auto o = value.toObject();
        if (o.size() == 1 && o.contains("$ref")) {
            const auto key = string(o,"$ref"); require(variables.contains(key),"Unknown result reference: " + key); return variables[key];
        }
        QJsonObject result; for (auto i = o.begin(); i != o.end(); ++i) result[i.key()] = resolve(i.value(),variables,depth+1); return result;
    }
    if (value.isArray()) { QJsonArray out; for (const auto &v : value.toArray()) out.append(resolve(v,variables,depth+1)); return out; }
    return value;
}
QJsonObject inspect(Backend &b, const QJsonObject &r) {
    QJsonObject result{{"path",b.filePath()},{"title",b.title()},{"dirty",b.dirty()},{"objectCount",b.objectCount()},
        {"selectedIds",QJsonArray::fromStringList(b.selectedIds())},{"artboards",QJsonArray::fromVariantList(b.artboardList())},
        {"undo",QJsonObject{{"canUndo",b.document()->undoStack()->canUndo()},{"canRedo",b.document()->undoStack()->canRedo()},
            {"index",b.document()->undoStack()->index()},{"count",b.document()->undoStack()->count()}}},
        {"importReport",QJsonObject::fromVariantMap(b.importReport())}};
    if (!b.document()->paragraphStyleResources.isEmpty())
        result["paragraphStyleResources"] = ParagraphStyles::toJson(b.document()->paragraphStyleResources);
    if (r.contains("node")) {
        const auto *n = b.document()->find(string(r,"node")); require(n,"Object not found.","NOT_FOUND",3);
        result["node"] = nodeData(n,true);
    } else {
        const int offset = int(number(r,"offset",0,0,INT_MAX,true)), limit = int(number(r,"limit",200,1,5000,true));
        QJsonArray nodes; std::vector<const Node *> stack{b.document()->root()}; int index = 0;
        while (!stack.empty()) {
            const auto *n = stack.back(); stack.pop_back();
            if (index >= offset && qint64(index) < qint64(offset)+limit) nodes.append(nodeData(n));
            ++index; for (auto i = n->children.rbegin(); i != n->children.rend(); ++i) stack.push_back(i->get());
        }
        result["objects"] = nodes; result["totalNodes"] = index; result["offset"] = offset;
        result["nextOffset"] = offset+nodes.size() < index ? QJsonValue(offset+nodes.size()) : QJsonValue(QJsonValue::Null);
    }
    if (boolean(r,"svg")) result["svg"] = b.svgText();
    return result;
}
QVariantMap exportSettings(Backend &b, const QJsonObject &settings) {
    keys(settings,b.defaultExportJob().keys()+QStringList{"artboardId","artboardIds","pdfX4","pdfPlates"});
    for(auto i=settings.begin();i!=settings.end();++i) {
        if(QStringList{"transparent","outlineText","minify","cropMarks","pdfX4","pdfPlates","aiLegacy"}.contains(i.key()))typed(i.value(),QMetaType::fromType<bool>(),i.key());
        else if(QStringList{"scale","quality","pdfDpi","bleed","artboardIndex"}.contains(i.key()))typed(i.value(),QMetaType::fromType<double>(),i.key());
        else if(i.key()=="artboardIds")typed(i.value(),QMetaType::fromType<QStringList>(),i.key());
        else typed(i.value(),QMetaType::fromType<QString>(),i.key());
    }
    if(settings.contains("target"))require(QStringList{"document","selection","artboard","artboards","slices"}.contains(string(settings,"target")),"Unknown export target.");
    if(settings.contains("pdfColor"))require(QStringList{"rgb","cmyk"}.contains(string(settings,"pdfColor")),"pdfColor must be rgb or cmyk.");
    if(settings.contains("pdfFonts"))require(QStringList{"embed","outline"}.contains(string(settings,"pdfFonts")),"pdfFonts must be embed or outline.");
    number(settings,"artboardIndex",0,0,INT_MAX,true);
    return settings.toVariantMap();
}
QJsonValue patch(Backend &b, const QJsonObject &r) {
    const auto id = string(r,"node"); auto *n = b.document()->find(id);
    require(n && n != b.document()->root(),"Object not found.","NOT_FOUND",3);
    const auto changes = object(r,"changes");
    keys(changes,{"rect","transform","path","p1","p2","rx","ry","text","name","visible","locked","href","aspect"});
    require(!n->effectivelyLocked() || (changes.size()==1 && changes.contains("locked")),"Unlock the object before changing its geometry.","LOCKED",4);
    const auto before = n->props(); auto after = before;
    for (auto it = changes.begin(); it != changes.end(); ++it) {
        const auto k = it.key(); const auto v = it.value();
        if (k == "rect") {
            require(n->type==NodeType::Rect || n->type==NodeType::Ellipse || n->type==NodeType::Image || n->type==NodeType::Use,"This object has no rectangle geometry.");
            typed(v,QMetaType::fromType<QRectF>(),k); const auto o = v.toObject();
            require(o["width"].toDouble()>=0 && o["height"].toDouble()>=0,"Rectangle dimensions must be nonnegative.");
            after.rect = QRectF(o["x"].toDouble(),o["y"].toDouble(),o["width"].toDouble(),o["height"].toDouble());
        } else if (k == "transform") {
            require(v.isArray() && v.toArray().size()==6,"transform needs six affine matrix numbers.");
            const auto a=v.toArray(); for(const auto &x:a) typed(x,QMetaType::fromType<double>(),k);
            after.transform=QTransform(a[0].toDouble(),a[1].toDouble(),a[2].toDouble(),a[3].toDouble(),a[4].toDouble(),a[5].toDouble());
        } else if (k == "path") {
            require(n->type==NodeType::Path && v.isArray(),"path needs an array of typed subpaths on a path object.");
            int budget=1000000; require(NativeOperations::decodePath(v.toArray().toVariantList(),&after.path,&budget),"Invalid path/anchor geometry.");
        } else if (k == "p1" || k == "p2") {
            require(n->type==NodeType::Line,"Endpoints require a line object."); typed(v,QMetaType::fromType<QPointF>(),k);
            const auto o=v.toObject(); (k=="p1"?after.p1:after.p2)=QPointF(o["x"].toDouble(),o["y"].toDouble());
        } else if (k == "rx" || k == "ry") {
            require(n->type==NodeType::Rect,"Corner radii require a rectangle."); typed(v,QMetaType::fromType<double>(),k);
            require(v.toDouble()>=0,"Corner radii must be nonnegative."); (k=="rx"?after.rx:after.ry)=v.toDouble();
        } else if (k == "visible" || k == "locked") {
            typed(v,QMetaType::fromType<bool>(),k); (k=="visible"?after.visible:after.locked)=v.toBool();
        } else {
            typed(v,QMetaType::fromType<QString>(),k);
            if(k=="text") { require(n->type==NodeType::Text,"text requires a text object."); after.text.replaceText(v.toString()); }
            else if(k=="name") after.name=v.toString();
            else if(k=="href") { require(n->type==NodeType::Image || n->type==NodeType::Use,"href requires an image or use."); after.href=v.toString(); }
            else { require(n->type==NodeType::Image,"aspect requires an image."); after.aspect=v.toString(); }
        }
    }
    b.commitProps(id,before,after,"CLI geometry");
    return nodeData(b.document()->find(id),true);
}
}

QJsonObject AgentCli::failure(const QString &code, const QString &message, int exitCode) {
    return {{"version",1},{"ok",false},{"error",QJsonObject{{"code",code},{"message",message}}},{"exitCode",exitCode}};
}

QJsonObject AgentCli::validate(const QJsonObject &request) {
    try { validateRequest(request); return {}; }
    catch(const Problem &p) { return failure(p.code,p.message,p.exitCode); }
}

QJsonObject AgentCli::catalogue(Backend &b) {
    QJsonArray commands, properties;
    const auto *meta=b.metaObject();
    for(int i=QObject::staticMetaObject.methodCount();i<meta->methodCount();++i) {
        const auto m=meta->method(i);
        if(m.access()!=QMetaMethod::Public || m.methodType()==QMetaMethod::Signal) continue;
        QJsonArray args;
        for(int j=0;j<m.parameterCount();++j) args.append(QJsonObject{{"name",QString::fromLatin1(m.parameterNames().value(j))},{"type",QString::fromLatin1(m.parameterTypeName(j))}});
        commands.append(QJsonObject{{"name",QString::fromLatin1(m.name())},{"signature",QString::fromLatin1(m.methodSignature())},
            {"arguments",args},{"returns",QString::fromLatin1(m.typeName())},{"query",isQuery(m)},
            {"available",unavailable(QString::fromLatin1(m.name())).isEmpty()},{"note",unavailable(QString::fromLatin1(m.name()))}});
    }
    for(int i=QObject::staticMetaObject.propertyCount();i<meta->propertyCount();++i) {
        const auto p=meta->property(i); if(p.metaType().flags().testFlag(QMetaType::PointerToQObject))continue;
        properties.append(QJsonObject{{"name",QString::fromLatin1(p.name())},{"type",QString::fromLatin1(p.typeName())},{"writable",p.isWritable()}});
    }
    return {{"protocol",1},{"operations",QJsonArray{"ops","new","open","documents","activate","close","inspect","get","set","call","patch","apply","save","export","validate","undo","redo","script","quit"}},
        {"commands",commands},{"properties",properties},{"requestLimit",double(requestLimit)},{"responseLimit",double(responseLimit)},
        {"exportFormats",QJsonArray{"png","jpg","webp","tif","svg","svgz","pdf","ai","eps","dxf","psd","ora"}},
        {"batchFailure","Completed operations remain in session history; no automatic save follows a failure."}};
}

QJsonObject AgentCli::dispatch(Backend &b, const QJsonObject &request, bool live) {
    revision(b); QJsonObject response;
    const auto oldDocument = b.activeDocumentId(); const int oldUndo=b.document()->undoStack()->index();
    try {
        validateRequest(request);
        const auto op = string(request,"op");
        require(!busy(b),"The document is busy. Retry after the current operation finishes.","BUSY",4);
        require(!b.macroRecorder()->recording(),"Stop macro recording before using the CLI.","BUSY",4);
        require(live || !request.contains("window"),"window targets require the live endpoint.");
        if(request.contains("document") && op!="activate" && op!="close")
            require(b.activateDocument(string(request,"document")),"Target document not found or cannot be activated.","NOT_FOUND",3);
        if(request.contains("ifRevision")) require(string(request,"ifRevision")==revision(b),"The document changed since it was inspected.","CONFLICT",4);
        const int timeout=int(number(request,"timeoutMs",300000,1,86400000,true));
        QJsonValue value;
        if(op=="ops") {
            auto catalog=catalogue(b);
            if(request.contains("name")) {
                const auto name=string(request,"name");QJsonArray commands,properties;
                for(const auto &v:catalog["commands"].toArray())if(v.toObject()["name"]==name)commands.append(v);
                for(const auto &v:catalog["properties"].toArray())if(v.toObject()["name"]==name)properties.append(v);
                require(!commands.isEmpty() || !properties.isEmpty(),"Command/property not found.","NOT_FOUND",3);
                catalog["commands"]=commands;catalog["properties"]=properties;
            }
            value=catalog;
        }
        else if(op=="inspect") value=inspect(b,request);
        else if(op=="documents") value=QJsonArray::fromVariantList(b.documents());
        else if(op=="get" || op=="set" || op=="call") value=invoke(b,request,timeout);
        else if(op=="patch") value=patch(b,request);
        else if(op=="new") {
            QString unit=string(request,"unit",true),name;
            if(request.contains("unit"))require(QStringList{"px","mm","cm","in","pt","pc"}.contains(unit),"Unknown document unit.");
            // A preset gives the size, its unit and the artboard name; width,
            // height and unit given as well override it. Sizes are in unit.
            double width=1920,height=1080;
            if(request.contains("preset")) {
                const auto preset=Backend::documentPreset(string(request,"preset"));
                QStringList known;for(const auto &p:Backend::documentPresets())known<<p.toMap()["id"].toString();
                require(!preset.isEmpty(),"Unknown preset: "+string(request,"preset")+". Known presets: "+known.join(", ")+".");
                width=preset["width"].toDouble();height=preset["height"].toDouble();name=preset["label"].toString();
                if(unit.isEmpty())unit=preset["unit"].toString();
            }
            if(unit.isEmpty())unit="px";
            const double factor=b.unitFactor(unit);
            if(request.contains("width"))width=number(request,"width",0,0.001,1000000)*factor;
            if(request.contains("height"))height=number(request,"height",0,0.001,1000000)*factor;
            require(width<=1000000 && height<=1000000,"The document is larger than 1,000,000 px on a side.");
            b.newDocument(width,height,name,unit);
            require(b.activeDocumentId()!=oldDocument,"The new document could not be created.","COMMAND_FAILED",1);
            value=inspect(b,{{"limit",1}});
        } else if(op=="open") {
            const auto path=localPath(string(request,"path"),request);
            // Run the call before building the message: argument evaluation
            // order is unspecified, and the status only holds the reason afterwards.
            const bool opened=b.openPath(path);
            require(opened, "Cannot open " + path + ": " + b.statusMessage(),"OPEN_FAILED",3);
            value=inspect(b,{{"limit",1}});
        } else if(op=="activate") {
            require(b.activateDocument(string(request,"document")),"Document not found or cannot be activated.","NOT_FOUND",3);
            value=inspect(b,{{"limit",1}});
        } else if(op=="close") {
            const auto id=string(request,"document",true).isEmpty()?b.activeDocumentId():string(request,"document");
            require(b.closeDocument(id,boolean(request,"discard")),"Document has unsaved changes, is busy or was not found. Save it or explicitly use discard.","CONFLICT",4);
            value=QJsonArray::fromVariantList(b.documents());
        } else if(op=="undo" || op=="redo") {
            const int count=int(number(request,"count",1,1,100000,true));
            auto *stack=b.document()->undoStack();
            require(op=="undo"?stack->index()>=count:stack->count()-stack->index()>=count,"Not enough history steps.","HISTORY_EMPTY",4);
            for(int i=0;i<count;++i) { if(op=="undo")b.undo();else b.redo(); }
            value=inspect(b,{{"limit",1}});
        } else if(op=="save") {
            const auto path=request.contains("path")?localPath(string(request,"path"),request):b.filePath();
            require(!path.isEmpty(),"Save needs a path for an untitled document.");
            require(path.endsWith(".svg",Qt::CaseInsensitive)||path.endsWith(".svgz",Qt::CaseInsensitive),"Editable documents must be saved as SVG or SVGZ; use export for other formats.");
            bool complete=false; QString error; QStringList warnings; QObject scope;
            QObject::connect(&b,&Backend::saveFinished,&scope,[&](bool ok,const QString &e){complete=ok;error=e;});
            QObject::connect(&b,&Backend::warning,&scope,[&](const QString &w){warnings<<w;});
            const bool saving=b.saveAsync(QUrl::fromLocalFile(path));
            require(saving,"Save could not start: "+b.statusMessage(),"SAVE_FAILED",3);
            wait(b,timeout); require(complete,error.isEmpty()?b.statusMessage():error,"SAVE_FAILED",3);
            QJsonObject saved{{"path",b.filePath()},{"bytes",double(QFileInfo(b.filePath()).size())}};
            // Saved, but too large to open again: the file is kept, the caller told.
            if(!warnings.isEmpty())saved["warnings"]=QJsonArray::fromStringList(warnings);
            value=saved;
        } else if(op=="export") {
            QVariantMap job=b.defaultExportJob();
            if(request.contains("job")) { const auto settings=exportSettings(b,object(request,"job"));for(auto i=settings.begin();i!=settings.end();++i)job[i.key()]=i.value(); }
            if(request.contains("path")) {
                const QFileInfo output(localPath(string(request,"path"),request));
                const QString format=request.value("format").toString(output.suffix()).toLower();
                require(!format.isEmpty() && output.suffix()==format,"Output extension must match the export format (jpg/tif, not jpeg/tiff).");
                require(!output.completeBaseName().contains('{') && !output.completeBaseName().contains('}') &&
                    output.completeBaseName()==output.completeBaseName().trimmed(),"Use job.folder and job.pattern for token-based export filenames.");
                job["folder"]=output.absolutePath();job["format"]=format;job["pattern"]=output.completeBaseName();
            } else if(request.contains("format")) job["format"]=string(request,"format");
            require(QStringList{"svg","svgz","pdf","ai","eps","dxf","psd","ora"}.contains(job.value("format").toString()) ||
                QImageWriter::supportedImageFormats().contains(job.value("format").toString().toLatin1()),"Unsupported export format.");
            const auto settings=QJsonObject::fromVariantMap(job);
            number(settings,"scale",1,0.01,1000);number(settings,"quality",92,0,100,true);
            number(settings,"pdfDpi",300,1,9600);number(settings,"bleed",0,0,100000);
            require(!job.value("folder").toString().isEmpty(),"Export needs a destination path or job.folder.");
            job["folder"]=localPath(job.value("folder").toString(),request);
            QStringList files; QString error; bool done=false; QObject scope;
            QObject::connect(&b,&Backend::exportFinished,&scope,[&](const QStringList &f,const QString &e,bool cancelled){files=f;error=cancelled?"Export cancelled.":e;done=true;});
            const bool exporting=b.startExportJob(job);
            require(exporting,"Export could not start: "+b.statusMessage(),"EXPORT_FAILED",3);
            wait(b,timeout); require(done && error.isEmpty() && !files.isEmpty(),error.isEmpty()?b.statusMessage():error,"EXPORT_FAILED",3);
            value=QJsonObject{{"files",QJsonArray::fromStringList(files)},{"warnings",QJsonArray::fromStringList(b.validateExport(job))}};
        } else if(op=="validate") {
            auto job=b.defaultExportJob();
            if(request.contains("job")) {const auto settings=exportSettings(b,object(request,"job"));for(auto i=settings.begin();i!=settings.end();++i)job[i.key()]=i.value();}
            if(!job.value("folder").toString().isEmpty())job["folder"]=localPath(job.value("folder").toString(),request);
            // Errors are what would make the export itself fail.
            const auto errors=b.exportBlockers(job);auto warnings=b.validateExport(job);
            for(const auto &e:errors)warnings.removeAll(e);
            value=QJsonObject{{"errors",QJsonArray::fromStringList(errors)},{"warnings",QJsonArray::fromStringList(warnings)},{"importReport",QJsonObject::fromVariantMap(b.importReport())}};
            if(!errors.isEmpty()) {response=failure("EXPORT_INVALID",errors.join("\n"),1);response["result"]=value;}
        } else if(op=="apply") {
            require(request["operations"].isArray(),"operations must be an array.");
            const auto operations=request["operations"].toArray(); require(operations.size()<=100000,"Split batches larger than 100,000 operations.");
            QJsonArray results; QJsonObject variables; qsizetype resultBytes=0;
            for(int i=0;i<operations.size();++i) {
                if(cancelRequested(b)) {
                    response=failure("CANCELLED","The request was cancelled.");response["completed"]=i;response["failedOperation"]=i;
                    response["results"]=results;response["partial"]=i>0;break;
                }
                QJsonObject result; QString alias;
                try {
                    require(operations[i].isObject(),"Every operation must be an object.");
                    auto nested=resolve(operations[i],variables).toObject();
                    require(nested["op"]!="apply" && nested["op"]!="quit","Nested apply/quit is not supported.");
                    alias=string(nested,"as",true);nested.remove("as");
                    if(request.contains("cwd"))nested["cwd"]=request["cwd"];
                    if(!nested.contains("timeoutMs"))nested["timeoutMs"]=timeout;
                    result=dispatch(b,nested,live);
                } catch(const Problem &p) { result=failure(p.code,p.message,p.exitCode); }
                resultBytes+=QJsonDocument(result).toJson(QJsonDocument::Compact).size();
                if(resultBytes>responseLimit/2) {
                    response=failure("RESPONSE_TOO_LARGE","Batch results exceeded 32 MiB. Inspect the session and use smaller batches.");
                    response["completed"]=i+(result["ok"].toBool()?1:0);response["partial"]=true;
                    response["failedOperation"]=i;response["lastResult"]=result;break;
                }
                results.append(result);
                if(!result["ok"].toBool()) {
                    response=result;response["completed"]=i;response["failedOperation"]=i;response["results"]=results;
                    response["partial"]=i>0;break;
                }
                if(!alias.isEmpty())variables[alias]=result["result"];
            }
            if(response.isEmpty())value=QJsonObject{{"completed",operations.size()},{"results",results},{"variables",variables}};
        } else if(op=="script") {
            const auto source=string(request,"source");
            const int calls=int(number(request,"maxCalls",1000000,1,INT_MAX,true));
            if(request.contains("args"))typed(request["args"],QMetaType::fromType<QStringList>(),"args");
            const auto args=request["args"].toArray().toVariantList();QStringList strings;
            for(const auto &a:args)strings<<a.toString();
            const auto result=Scripting::run(&b,source,"cli",strings,{timeout,calls});
            require(result.ok,result.error,result.timedOut?"TIMEOUT":"SCRIPT_FAILED",result.timedOut?5:1);value=QJsonObject::fromVariantMap(result.toMap());
        } else if(op=="quit") {
            require(!live,"The desktop is not terminated by a CLI session quit.","INVALID_REQUEST",2);
            bool dirty=false;for(const auto &v:b.documents())dirty|=v.toMap()["dirty"].toBool();
            require(!dirty || boolean(request,"discard"),"Save unsaved documents or explicitly discard before quitting.","CONFLICT",4);
            value=QJsonObject{{"quit",true}};
        } else throw Problem{"UNKNOWN_OPERATION","Unknown operation: "+op,2};
        if(response.isEmpty())response={{"version",1},{"ok",true},{"result",value},{"exitCode",0}};
    } catch(const Problem &p) { response=failure(p.code,p.message,p.exitCode); }
    catch(const std::exception &e) { response=failure("INTERNAL_ERROR",QString::fromUtf8(e.what()),1); }
    response["documentId"]=b.activeDocumentId();response["revision"]=revision(b);
    response["changed"]=b.activeDocumentId()!=oldDocument || b.document()->undoStack()->index()!=oldUndo;
    response["dirty"]=b.dirty();response["status"]=b.statusMessage();
    if(request.contains("id"))response["id"]=request["id"];
    return response;
}
