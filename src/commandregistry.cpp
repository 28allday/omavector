#include "commandregistry.h"
#include "backend.h"
#include <QMetaMethod>
#include <QMetaProperty>
#include <QSet>
#include <cmath>
#include <limits>

namespace {
bool exposed(const QMetaMethod &m) {
    return m.access() == QMetaMethod::Public && (m.methodType() == QMetaMethod::Method || m.methodType() == QMetaMethod::Slot);
}
QVariantMap failure(const QString &error) { return {{"ok", false}, {"error", error}}; }
bool convert(QVariant &v, QMetaType type) {
    if (type == QMetaType::fromType<QVariant>()) return true;
    if (v.metaType() == type && (type == QMetaType::fromType<QList<qreal>>() || type == QMetaType::fromType<QList<int>>())) return true;
    const auto map = v.toMap();
    if (type == QMetaType::fromType<QPointF>() && map.contains("x") && map.contains("y")) v = QPointF(map["x"].toDouble(), map["y"].toDouble());
    if (type == QMetaType::fromType<QRectF>() && map.contains("width") && map.contains("height")) v = QRectF(map["x"].toDouble(), map["y"].toDouble(), map["width"].toDouble(), map["height"].toDouble());
    if (type == QMetaType::fromType<QList<QPointF>>()) {
        // A drag for the knife, eraser, blob brush and smooth tool: [{x, y}, …].
        if (v.metaType() != QMetaType::fromType<QVariantList>() && !v.canConvert<QVariantList>()) return false;
        QList<QPointF> points;
        for (const QVariant &item : v.toList()) {
            const auto m = item.toMap();
            if (!m.contains("x") || !m.contains("y")) return false;
            points << QPointF(m["x"].toDouble(), m["y"].toDouble());
        }
        v = QVariant::fromValue(points);
        return true;
    }
    if (type == QMetaType::fromType<QList<qreal>>() || type == QMetaType::fromType<QList<int>>()) {
        if (v.metaType() != QMetaType::fromType<QVariantList>()) return false;
        QList<qreal> numbers; QList<int> integers;
        for (const auto &item : v.toList()) {
            bool ok = false; const double number = item.toDouble(&ok);
            if (!ok || !std::isfinite(number)) return false;
            if (type == QMetaType::fromType<QList<int>>()) {
                if (std::floor(number) != number || number < std::numeric_limits<int>::min() || number > std::numeric_limits<int>::max()) return false;
                integers << int(number);
            } else numbers << number;
        }
        v = type == QMetaType::fromType<QList<int>>() ? QVariant::fromValue(integers) : QVariant::fromValue(numbers);
        return true;
    }
    if (!v.convert(type)) return false;
    if (type == QMetaType::fromType<QColor>() && !v.value<QColor>().isValid()) return false;
    if ((type.id() == QMetaType::Double || type.id() == QMetaType::Float) && !std::isfinite(v.toDouble())) return false;
    return true;
}
}

QVariant CommandRegistry::plainValue(const QVariant &v) {
    if (v.metaType() == QMetaType::fromType<QColor>()) return v.value<QColor>().name(QColor::HexArgb);
    if (v.metaType() == QMetaType::fromType<QUrl>()) return v.toUrl().toString();
    if (v.metaType() == QMetaType::fromType<QPointF>()) { const auto p = v.toPointF(); return QVariantMap{{"x", p.x()}, {"y", p.y()}}; }
    if (v.metaType() == QMetaType::fromType<QRectF>()) { const auto r = v.toRectF(); return QVariantMap{{"x", r.x()}, {"y", r.y()}, {"width", r.width()}, {"height", r.height()}}; }
    if (v.metaType().flags().testFlag(QMetaType::PointerToQObject)) return QVariant();
    if (v.metaType() == QMetaType::fromType<QVariantMap>()) { auto map = v.toMap(); for (auto &item : map) item = plainValue(item); return map; }
    if (v.metaType() == QMetaType::fromType<QVariantList>()) { auto list = v.toList(); for (auto &item : list) item = plainValue(item); return list; }
    return v;
}

bool CommandRegistry::recordable(const QString &name) {
    // Kept in sync with CommandScope sites. Unsupported mutations stop the
    // recorder visibly; they never silently disappear from a saved macro.
    static const QSet<QString> names = {
        QStringLiteral("insertRecordedArtwork"),
        QStringLiteral("applyRecordedTransform"),
        QStringLiteral("deleteSelection"),
        QStringLiteral("duplicateSelection"),
        QStringLiteral("groupSelection"),
        QStringLiteral("ungroupSelection"),
        QStringLiteral("arrange"),
        QStringLiteral("align"),
        QStringLiteral("distribute"),
        QStringLiteral("flip"),
        QStringLiteral("rotateSelection"),
        QStringLiteral("nudge"),
        QStringLiteral("setSelectionBounds"),
        QStringLiteral("transformSelection"),
        QStringLiteral("reversePath"),
        QStringLiteral("convertToPath"),
        QStringLiteral("outlineStroke"),
        QStringLiteral("pathfinder"),
        QStringLiteral("makeCompound"),
        QStringLiteral("makeLivePaint"),
        QStringLiteral("mergeLivePaint"),
        QStringLiteral("paintLivePaintEdge"),
        QStringLiteral("makeFreeform"),
        QStringLiteral("makeSolid3D"),
        QStringLiteral("setSolid3DSetting"),
        QStringLiteral("setSolid3DMaterial"),
        QStringLiteral("releaseSolid3D"),
        QStringLiteral("expandSolid3D"),
        QStringLiteral("setPaintOverprint"),
        QStringLiteral("setPaintInkTint"),
        QStringLiteral("setPaintInkChannel"),
        QStringLiteral("makePerspectiveGrid"),
        QStringLiteral("setPerspectiveSetting"),
        QStringLiteral("makePuppetWarp"),
        QStringLiteral("addPuppetPin"),
        QStringLiteral("movePuppetPin"),
        QStringLiteral("setPuppetPinSetting"),
        QStringLiteral("removePuppetPin"),
        QStringLiteral("resetPuppetPose"),
        QStringLiteral("releasePuppetWarp"),
        QStringLiteral("expandPuppetWarp"),
        QStringLiteral("addFreeformPoint"),
        QStringLiteral("removeFreeformPoint"),
        QStringLiteral("connectFreeformPoints"),
        QStringLiteral("disconnectFreeformPoint"),
        QStringLiteral("setFreeformPointPosition"),
        QStringLiteral("setFreeformPointColor"),
        QStringLiteral("setFreeformPointSpread"),
        QStringLiteral("expandLivePaint"),
        QStringLiteral("releaseLivePaint"),
        QStringLiteral("releaseCompound"),
        QStringLiteral("expandCompound"),
        QStringLiteral("joinPaths"),
        QStringLiteral("simplifyPath"),
        QStringLiteral("repairSelfIntersections"),
        QStringLiteral("swapFillStroke"),
        QStringLiteral("setPaintKind"),
        QStringLiteral("setPaintColor"),
        QStringLiteral("setPaintNone"),
        QStringLiteral("setStopColor"),
        QStringLiteral("setStopOffset"),
        QStringLiteral("removeStop"),
        QStringLiteral("setGradientAngle"),
        QStringLiteral("setGradientSpread"),
        QStringLiteral("addFill"),
        QStringLiteral("addStroke"),
        QStringLiteral("removeExtra"),
        QStringLiteral("duplicateExtra"),
        QStringLiteral("moveExtra"),
        QStringLiteral("clearAppearance"),
        QStringLiteral("reduceToBasicAppearance"),
        QStringLiteral("expandAppearance"),
        QStringLiteral("addEffect"),
        QStringLiteral("removeEffect"),
        QStringLiteral("duplicateEffect"),
        QStringLiteral("setEffectEnabled"),
        QStringLiteral("setEffectParam"),
        QStringLiteral("setEffectColor"),
        QStringLiteral("setEffectOpacity"),
        QStringLiteral("setSelectionTextKind"),
        QStringLiteral("fill"),
        QStringLiteral("fillNone"),
        QStringLiteral("stroke"),
        QStringLiteral("strokeNone"),
        QStringLiteral("strokeWidth"),
        QStringLiteral("opacity"),
        QStringLiteral("strokeCap"),
        QStringLiteral("strokeJoin"),
        QStringLiteral("blend"),
        QStringLiteral("dashed"),
        QStringLiteral("cornerRadius"),
        QStringLiteral("setArc"),
        QStringLiteral("setMarkers"),
        QStringLiteral("selectionText"),
        QStringLiteral("selectionFontSize"),
        QStringLiteral("selectionFontFamily"),
        QStringLiteral("selectionFontWeight"),
        QStringLiteral("selectionItalic"),
        QStringLiteral("selectionLeading"),
        QStringLiteral("selectionTracking"),
        QStringLiteral("selectionWordSpacing"),
        QStringLiteral("selectionBaselineShift"),
        QStringLiteral("selectionScaleX"),
        QStringLiteral("selectionScaleY"),
        QStringLiteral("selectionCharacterScaleX"),
        QStringLiteral("selectionCharacterScaleY"),
        QStringLiteral("selectionTextAlign"),
        QStringLiteral("selectionDecoration"),
        QStringLiteral("selectionCase"),
        QStringLiteral("selectionLanguage"),
        QStringLiteral("selectionStartOffset"),
        QStringLiteral("selectionIndentLeft"),
        QStringLiteral("selectionIndentRight"),
        QStringLiteral("selectionIndentFirst"),
        QStringLiteral("selectionSpaceBefore"),
        QStringLiteral("selectionSpaceAfter"),
        QStringLiteral("selectionHyphenate"),
        QStringLiteral("selectionDirection"),
        QStringLiteral("createOutlines"),
        QStringLiteral("selectionVertical")
    };
    return names.contains(name);
}

QVariantList CommandRegistry::entries(const Backend *b) {
    QVariantList out;
    const auto *mo = b->metaObject();
    for (int i = QObject::staticMetaObject.methodCount(); i < mo->methodCount(); ++i) {
        const auto m = mo->method(i);
        if (!exposed(m) || (m.attributes() & QMetaMethod::Cloned)) continue;
        out << QVariantMap{{"name", QString::fromLatin1(m.name())}, {"kind", "call"}, {"signature", QString::fromLatin1(m.methodSignature())}, {"recordable", recordable(QString::fromLatin1(m.name()))}};
    }
    for (int i = QObject::staticMetaObject.propertyCount(); i < mo->propertyCount(); ++i) {
        const auto p = mo->property(i);
        if (p.metaType().flags().testFlag(QMetaType::PointerToQObject)) continue;
        out << QVariantMap{{"name", QString::fromLatin1(p.name())}, {"kind", "property"}, {"writable", p.isWritable()}, {"recordable", recordable(QString::fromLatin1(p.name()))}};
    }
    return out;
}

QVariantMap CommandRegistry::invoke(Backend *b, const QString &kind, const QString &name, const QVariantList &args) {
    const auto *mo = b->metaObject(); const QByteArray key = name.toLatin1();
    if (kind == "get" || kind == "set") {
        const int index = mo->indexOfProperty(key.constData());
        if (index < QObject::staticMetaObject.propertyCount()) return failure("Unknown property: " + name);
        const auto p = mo->property(index);
        if (p.metaType().flags().testFlag(QMetaType::PointerToQObject)) return failure("Object properties are unavailable in scripts: " + name);
        if (kind == "get" && args.isEmpty()) return {{"ok", true}, {"value", plainValue(p.read(b))}};
        if (kind != "set" || !p.isWritable() || args.size() != 1) return failure("Property is not writable or needs one value: " + name);
        QVariant value = args.first();
        if ((name == QLatin1String("selectionCharacterScaleX") || name == QLatin1String("selectionCharacterScaleY"))
            && !TextData::validCharacterScale(value)) return failure("Invalid character scale for " + name);
        if (!convert(value, p.metaType()) || !p.write(b, value)) return failure("Invalid value for " + name);
        return {{"ok", true}};
    }
    if (kind != "call" || args.size() > 10) return failure("Invalid command: " + name);
    for (int i = QObject::staticMetaObject.methodCount(); i < mo->methodCount(); ++i) {
        const auto m = mo->method(i);
        if (!exposed(m) || m.name() != key || m.parameterCount() != args.size()) continue;
        QVariantList values = args; QGenericArgument a[10]; QByteArray typeNames[10]; bool valid = true;
        for (int j = 0; j < values.size(); ++j) {
            const auto type = m.parameterMetaType(j);
            if (!convert(values[j], type)) { valid = false; break; }
            // moc can retain typedef spellings such as QList<qreal> even
            // when the metatype's canonical name is QList<double>.
            typeNames[j] = m.parameterTypeName(j);
            a[j] = QGenericArgument(typeNames[j].constData(), type == QMetaType::fromType<QVariant>() ? &values[j] : values[j].constData());
        }
        if (!valid) continue;
        QVariant result(m.returnMetaType());
        QGenericReturnArgument ret;
        if (m.returnMetaType().id() != QMetaType::Void) ret = QGenericReturnArgument(m.typeName(), m.returnMetaType() == QMetaType::fromType<QVariant>() ? &result : result.data());
        if (m.invoke(b, Qt::DirectConnection, ret, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9])) return {{"ok", true}, {"value", plainValue(result)}};
    }
    return failure("Unknown command or invalid arguments: " + name);
}

QStringList CommandRegistry::descriptions(const Backend *backend) {
    QStringList out;
    const QMetaObject *mo = backend->metaObject();
    for (int i = QObject::staticMetaObject.methodCount(); i < mo->methodCount(); ++i) {
        const QMetaMethod m = mo->method(i); if (!exposed(m)) continue;
        QStringList params;
        for (int k = 0; k < m.parameterCount(); ++k) params << QString::fromLatin1(m.parameterTypeName(k)) + QLatin1Char(' ') + QString::fromLatin1(m.parameterNames().value(k));
        out << QStringLiteral("%1(%2) → %3").arg(QString::fromLatin1(m.name()), params.join(QStringLiteral(", ")), QString::fromLatin1(m.typeName()));
    }
    for (const auto &entry : entries(backend)) {
        const auto e = entry.toMap(); if (e["kind"] != "property") continue;
        const auto p = mo->property(mo->indexOfProperty(e["name"].toString().toLatin1()));
        out << QStringLiteral("%1 : %2%3").arg(e["name"].toString(), QString::fromLatin1(p.typeName()), p.isWritable() ? QStringLiteral(" (writable)") : QString());
    }
    out.sort(Qt::CaseInsensitive); return out;
}
