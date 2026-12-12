#include "backend.h"
#include "macrorecorder.h"
#include "core/pdfdevicen.h"
#include "core/pdfblend.h"

void Backend::setPaintOverprint(const QString &target, bool overprint) {
    CommandScope record(this, QStringLiteral("setPaintOverprint"), {target, overprint});
    if (target != QLatin1String("fill") && target != QLatin1String("stroke") &&
        !target.startsWith(QLatin1String("extra:")))
        return;
    mutatePaint(target, [&](Paint &p) { p.overprint = overprint; }, tr("Paint Overprint"));
}
void Backend::setPaintInkTint(const QString &target, qreal tint) {
    CommandScope record(this, QStringLiteral("setPaintInkTint"), {target, tint});
    if (!std::isfinite(tint) || tint < 0 || tint > 1)
        return;
    if (target != QLatin1String("fill") && target != QLatin1String("stroke") &&
        !target.startsWith(QLatin1String("extra:")))
        return;
    mutatePaint(
        target,
        [&](Paint &p) {
            if (p.isGradient()) {
                const int count=PdfBlend::gradientStopSamples(p,m_doc->defsXml).size();
                PdfBlend::retintGradientStop(p,std::clamp(m_selectedStop,0,std::max(0,count-1)),tint,m_doc->defsXml);return;
            }
            const int i = m_doc->globalColorIndex(p.global);
            if (p.kind == Paint::Color && i >= 0) {
                if(m_doc->globalColors[i].spot || !PdfBlend::retintProcess(p,tint,m_doc->defsXml))p.inkTint=tint;
            }
        },
        tr("Colour Tint"));
}

void Backend::setPaintInkChannel(const QString &target, const QString &ink, qreal tint, int sample) {
    bool validExtra = false;
    const int extra = target.startsWith("extra:") ? target.mid(6).toInt(&validExtra) : -1;
    if (!std::isfinite(tint) || tint < 0 || tint > 1 || sample < -1 ||
        (target != "fill" && target != "stroke" && (!validExtra || extra < 0)))
        return;
    const Paint current = currentPaintFor(target);
    if (sample == -1)
        sample = current.isGradient() ? std::clamp(m_selectedStop, 0, std::max(0, int(current.stops.size()) - 1))
               : current.isMesh() ? std::clamp(m_selectedCorner, 0, std::max(0, int(current.mesh.corners.size()) - 1))
               : 0;
    CommandScope record(this, QStringLiteral("setPaintInkChannel"), {target, ink, tint, sample});
    QString failure;
    if (partNode()) {
        if (target.startsWith("extra:"))
            return;
        Paint next = current;
        if (PdfDeviceN::setTint(next, m_doc->defsXml, sample, ink, tint, &failure) && next != current)
            setPartPaint(target != "stroke", next, tr("Ink Amount"));
        if (!failure.isEmpty())
            emit error(failure);
        return;
    }
    mutatePaint(target, [&](Paint &p) {
        PdfDeviceN::setTint(p, m_doc->defsXml, sample, ink, tint, &failure);
    }, tr("Ink Amount"));
    if (!failure.isEmpty())
        emit error(failure);
}
