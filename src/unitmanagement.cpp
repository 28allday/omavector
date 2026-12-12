#include "backend.h"
#include "core/commands.h"
#include "core/svgio.h"
#include <QRegularExpression>
#include <cmath>
#include <limits>

qreal Backend::unitFactor(const QString &unit) const {
    if (unit == QLatin1String("custom")) return m_doc->units.customScale;
    if (!QStringList{"px", "pt", "pc", "mm", "cm", "in"}.contains(unit)) return std::numeric_limits<qreal>::quiet_NaN();
    return SvgIo::parseLength(QLatin1Char('1') + unit);
}

qreal Backend::parseUnitLength(const QString &text, const QString &unit) const {
    static const QRegularExpression expression(QStringLiteral("^([-+]?(?:\\d+\\.?\\d*|\\.\\d+)(?:[eE][-+]?\\d+)?)\\s*([A-Za-z]*)$"));
    const auto match = expression.match(text.trimmed());
    if (!match.hasMatch()) return std::numeric_limits<qreal>::quiet_NaN();
    QString suffix = match.captured(2).toLower();
    if (suffix.isEmpty()) suffix = unit.isEmpty() ? documentUnit() : unit;
    if (suffix == m_doc->units.customName.toLower()) suffix = QStringLiteral("custom");
    bool ok = false; const qreal value = match.captured(1).toDouble(&ok) * unitFactor(suffix);
    return ok && std::isfinite(value) ? value : std::numeric_limits<qreal>::quiet_NaN();
}

QPointF Backend::unitOrigin() const {
    QPointF origin = m_doc->units.origin;
    if (!m_doc->units.originArtboard.isEmpty()) for (const auto &board : m_doc->artboards)
        if (board.id == m_doc->units.originArtboard) return origin + board.rect.topLeft();
    return origin;
}

QVariantMap Backend::documentUnits() const {
    const auto &u = m_doc->units;
    return {{"unit", u.unit}, {"decimals", u.decimals}, {"customName", u.customName}, {"customScale", u.customScale},
            {"originArtboard", u.originArtboard}, {"originX", u.origin.x()}, {"originY", u.origin.y()}};
}

bool Backend::setDocumentUnits(const QVariantMap &settings) {
    if (m_doc->isolating()) { setStatus(tr("Finish definition editing before changing document units.")); return false; }
    auto after = m_doc->units;
    if (settings.contains("unit")) after.unit = settings.value("unit").toString();
    if (settings.contains("customName")) after.customName = settings.value("customName").toString().trimmed();
    if (settings.contains("originArtboard")) after.originArtboard = settings.value("originArtboard").toString();
    bool valid = true;
    const auto number = [&](const QString &key, qreal fallback) {
        if (!settings.contains(key)) return fallback;
        bool ok = false; const qreal v = settings.value(key).toDouble(&ok); valid = valid && ok && std::isfinite(v); return v;
    };
    after.customScale = number(QStringLiteral("customScale"), after.customScale);
    const qreal decimals = number(QStringLiteral("decimals"), after.decimals);
    after.origin = QPointF(number(QStringLiteral("originX"), after.origin.x()), number(QStringLiteral("originY"), after.origin.y()));
    const QStringList standard{"px", "pt", "pc", "mm", "cm", "in"};
    if (!valid || (!standard.contains(after.unit) && after.unit != QLatin1String("custom")) || decimals < 0 || decimals > 6 || decimals != std::floor(decimals)
        || after.customScale < 0.000001 || after.customScale > 1000000
        || (after.unit == QLatin1String("custom") && (!QRegularExpression(QStringLiteral("^[A-Za-z]{1,8}$")).match(after.customName).hasMatch()
        || standard.contains(after.customName.toLower()) || after.customName.compare(QLatin1String("custom"), Qt::CaseInsensitive) == 0))
        || std::abs(after.origin.x()) > 1e12 || std::abs(after.origin.y()) > 1e12) { setStatus(QStringLiteral("Units need px, pt, pc, mm, cm, in or a custom label of 1–8 letters, 0–6 decimals and a scale between 0.000001 and 1000000")); return false; }
    if (!after.originArtboard.isEmpty()) {
        bool found = false; for (const auto &board : m_doc->artboards) if (board.id == after.originArtboard) found = true;
        if (!found && after.originArtboard != m_doc->units.originArtboard) { setStatus(tr("The origin artboard %1 is not in this document").arg(after.originArtboard)); return false; }
    }
    after.decimals = int(decimals);
    if (after == m_doc->units) return true;
    m_doc->undoStack()->push(new SetUnitsCommand(m_doc, after, tr("Document Units"))); return true;
}
