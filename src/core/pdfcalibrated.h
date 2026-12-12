#pragma once
#include "pdfblend.h"

namespace PdfBlend {
// Native source-space description for PDF CalGray and CalRGB. The XYZ values
// used for mask luminosity are deliberately separate from display adaptation.
struct Calibrated {
    int channels = 0;
    Components white{.9642, 1, .8249, 0}, black{}, gamma{1, 1, 1, 0};
    std::array<double, 9> matrix{1, 0, 0, 0, 1, 0, 0, 0, 1};
    explicit Calibrated(const QString &space = {});
    Components xyz(const Components &) const;
    Components pcs(const Components &, bool bpc) const;
    Components fromPcs(const Components &, bool bpc) const;
};
} // namespace PdfBlend
