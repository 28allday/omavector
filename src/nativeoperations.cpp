#include "nativeoperations.h"
#include "backend.h"
#include <QSet>
#include <cmath>

namespace {
Style outlineStyle(Style style) {
    const QColor color = style.fill.kind == Paint::None ? style.stroke.paint.representative() : style.fill.representative();
    style.fill = Paint::none(); style.stroke.paint = Paint::solid(color.isValid() ? color : QColor(Qt::black));
    style.stroke.width = std::max<qreal>(style.stroke.width, 1); style.extras.clear(); style.effects.clear(); return style;
}
QVariantList transformData(const QTransform &t) { return {t.m11(), t.m12(), t.m13(), t.m21(), t.m22(), t.m23(), t.m31(), t.m32(), t.m33()}; }
QVariantMap encodeNode(const Node *node, const QMap<QString, Style> &styles, bool trace, bool outline, QString *error) {
    QVariantMap data{{"id", node->id}, {"name", node->name}, {"transform", transformData(node->transform)}};
    if (node->type == NodeType::Group) {
        data["type"] = "group"; QVariantList children;
        for (const auto &child : node->children) children << encodeNode(child.get(), styles, trace, outline, error);
        data["children"] = children;
    } else if (node->type == NodeType::Path) {
        data["type"] = "path"; data["path"] = NativeOperations::encodePath(node->path);
        if (trace) data["color"] = node->style.fill.color.name(QColor::HexArgb);
        else {
            QString source;
            for (auto it = styles.cbegin(); it != styles.cend(); ++it) if ((outline ? outlineStyle(it.value()) : it.value()) == node->style) { source = it.key(); break; }
            if (source.isEmpty()) *error = QObject::tr("Cannot identify the result's source appearance.");
            data["styleSource"] = source; data["outline"] = outline;
        }
    } else *error = QObject::tr("The operation returned unsupported artwork.");
    return data;
}
}

QVariantList NativeOperations::encodePath(const PathData &path) {
    QVariantList result;
    for (const auto &sub : path.subs) {
        QVariantList points;
        for (const auto &a : sub.anchors) points << QVariant(QVariantList{a.p.x(), a.p.y(), a.in.x(), a.in.y(), a.out.x(), a.out.y(), int(a.type)});
        result << QVariantMap{{"closed", sub.closed}, {"anchors", points}, {"name", sub.name}};
    }
    return result;
}
bool NativeOperations::decodePath(const QVariantList &data, PathData *path, int *budget) {
    if (data.size() > *budget) return false;
    PathData parsed;
    for (const auto &value : data) {
        if (value.metaType().id() != QMetaType::QVariantMap || --*budget < 0) return false;
        const auto map = value.toMap();
        if (!map.contains("closed") || map.value("anchors").metaType().id() != QMetaType::QVariantList) return false;
        SubPath sub; sub.closed = map.value("closed").toBool();
        if (map.contains("name") && map.value("name").metaType().id() != QMetaType::QString) return false;
        sub.name = map.value("name").toString();
        const auto points = map.value("anchors").toList(); if (points.size() > *budget) return false;
        *budget -= points.size();
        for (const auto &point : points) {
            const auto values = point.toList(); if (values.size() != 7) return false;
            qreal v[6]; for (int i = 0; i < 6; ++i) { bool ok; v[i] = values[i].toDouble(&ok); if (!ok || !std::isfinite(v[i])) return false; }
            bool ok; const double typeValue = values[6].toDouble(&ok);
            if (!ok || !std::isfinite(typeValue) || typeValue != std::floor(typeValue)) return false;
            const int type = typeValue >= 0 && typeValue <= 2 ? int(typeValue) : -1; if (type < 0 || type > 2) return false;
            sub.anchors << Anchor{{v[0], v[1]}, {v[2], v[3]}, {v[4], v[5]}, Anchor::Type(type)};
        }
        parsed.subs << sub;
    }
    *path = parsed; return true;
}
std::unique_ptr<Node> NativeOperations::decodeNode(const QVariantMap &data, Document *source, QString *error, int *budget, int depth) {
    if (depth > 128 || --*budget < 0) { *error = QObject::tr("The result exceeds the operation size limit."); return {}; }
    const QString type = data.value("type").toString(), id = data.value("id").toString();
    if ((type != "group" && type != "path") || id.isEmpty() || source->idInUse(id)) { *error = QObject::tr("The result contains an invalid or conflicting object."); return {}; }
    auto node = std::make_unique<Node>(type == "group" ? NodeType::Group : NodeType::Path);
    node->id = id; node->name = data.value("name").toString();
    const auto transform = data.value("transform").toList(); if (transform.size() != 9) { *error = QObject::tr("Invalid result transform."); return {}; }
    qreal v[9]; for (int i = 0; i < 9; ++i) { bool ok; v[i] = transform[i].toDouble(&ok); if (!ok || !std::isfinite(v[i])) { *error = QObject::tr("Invalid result transform."); return {}; } }
    node->transform = QTransform(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]);
    if (type == "group") {
        for (const auto &child : data.value("children").toList()) { auto n = decodeNode(child.toMap(), source, error, budget, depth + 1); if (!n) return {}; node->appendChild(std::move(n)); }
    } else {
        if (!decodePath(data.value("path").toList(), &node->path, budget)) { *error = QObject::tr("Invalid result path."); return {}; }
        if (data.contains("color")) {
            const QColor color(data.value("color").toString()); if (!color.isValid()) { *error = QObject::tr("Invalid trace colour."); return {}; }
            node->style.fill = Paint::solid(color); node->style.fillRule = Qt::OddEvenFill; node->style.stroke.paint = Paint::none();
        } else {
            const auto *original = source->find(data.value("styleSource").toString());
            if (!original) { *error = QObject::tr("The source appearance is no longer available."); return {}; }
            node->style = data.value("outline").toBool() ? outlineStyle(original->style) : original->style;
        }
    }
    return node;
}
QVariantMap NativeOperations::run(Backend &backend, const QVariantMap &request) {
    const QString operation = request.value("operation").toString(); const auto options = request.value("options").toMap();
    auto failure = [](const QString &message) { return QVariantMap{{"error", message}}; };
    if (operation != "trace" && operation != "pathfinder" && operation != "simplify") return failure(QObject::tr("Unknown native operation."));
    std::vector<Node *> nodes; backend.document()->root()->collect(nodes);
    if (nodes.size() > 100000) return failure(QObject::tr("The operation exceeds 100,000 objects."));
    QMap<QString, QString> parents; QMap<QString, Style> styles; QMap<QString, QVariantList> paths;
    qint64 anchors = 0;
    for (const auto *node : nodes) {
        parents[node->id] = node->parent ? node->parent->id : QString(); styles[node->id] = node->style;
        anchors += node->path.anchorCount(); if (anchors > 1000000) return failure(QObject::tr("The operation exceeds one million path anchors."));
        if (operation == "simplify" && node->type == NodeType::Path) paths[node->id] = encodePath(node->path);
    }
    const QString op = options.value("op").toString();
    QString error; QObject errorReceiver; QObject::connect(&backend, &Backend::error, &errorReceiver, [&](const QString &message) { error = message; });
    if (operation == "pathfinder") {
        if (!QStringList{"unite", "minusFront", "intersect", "exclude", "divide", "trim", "merge", "crop", "outline", "minusBack"}.contains(op)) return failure(QObject::tr("Unknown pathfinder operation."));
        backend.pathfinder(op);
    } else if (operation == "simplify") {
        const qreal tolerance = options.value("tolerance", 2).toDouble();
        if (!std::isfinite(tolerance) || tolerance <= 0) return failure(QObject::tr("Choose a finite positive simplification tolerance."));
        backend.simplifyPath(tolerance);
    } else {
        if (options.value("detail", 512).toInt() > 1024) return failure(QObject::tr("Background tracing supports up to 1024 pixels of detail."));
        for (const char *key : {"smoothing", "speckle"}) if (options.contains(key) && !std::isfinite(options.value(key).toDouble())) return failure(QObject::tr("Invalid tracing settings."));
        backend.vectorizeImage(options);
    }
    if (!error.isEmpty()) return failure(error);
    QVariantMap result{{"changed", backend.document()->undoStack()->count() > 0}, {"message", backend.statusMessage()}, {"selection", backend.selectedIds()}};
    if (!result.value("changed").toBool()) return result;
    result["label"] = backend.document()->undoStack()->command(0)->text();
    if (operation == "simplify") {
        QVariantList changes;
        for (auto it = paths.cbegin(); it != paths.cend(); ++it) if (const auto *node = backend.document()->find(it.key())) {
            const auto path = encodePath(node->path); if (path != it.value()) changes << QVariantMap{{"id", it.key()}, {"path", path}};
        }
        result["paths"] = changes;
    } else {
        QSet<QString> removed;
        for (auto it = parents.cbegin(); it != parents.cend(); ++it) if (!backend.document()->find(it.key())) removed.insert(it.key());
        QStringList roots; for (const auto &id : removed) if (!removed.contains(parents.value(id))) roots << id;
        result["removed"] = roots;
        const auto selected = backend.selectedNodes();
        if (selected.size() != 1 || parents.contains(selected.front()->id)) return failure(QObject::tr("The operation returned no replacement artwork."));
        const auto *node = selected.front();
        result["parent"] = node->parent->id; result["index"] = node->indexInParent();
        result["node"] = encodeNode(node, styles, operation == "trace", op == "outline", &error);
    }
    if (!error.isEmpty()) return failure(error);
    return result;
}
