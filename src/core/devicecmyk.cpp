#include "devicecmyk.h"
#include <algorithm>
#include <cmath>

namespace {
double unit(double v) { return std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 0.0; }
}

std::array<double, 3> DeviceCmyk::toRgb(double c, double m, double y, double k) {
    c = unit(c); m = unit(m); y = unit(y); k = unit(k);
    const double c1 = 1 - c, m1 = 1 - m, y1 = 1 - y, k1 = 1 - k;
    double r, g, b, x;
    x = c1 * m1 * y1 * k1; r = g = b = x;                       // paper
    x = c1 * m1 * y1 * k;  r += .1373 * x; g += .1216 * x; b += .1255 * x;
    x = c1 * m1 * y * k1;  r += x;         g += .9490 * x;
    x = c1 * m1 * y * k;   r += .1098 * x; g += .1020 * x;
    x = c1 * m * y1 * k1;  r += .9255 * x;                 b += .5490 * x;
    x = c1 * m * y1 * k;   r += .1412 * x;
    x = c1 * m * y * k1;   r += .9294 * x; g += .1098 * x; b += .1412 * x;
    x = c1 * m * y * k;    r += .1333 * x;
    x = c * m1 * y1 * k1;                  g += .6784 * x; b += .9373 * x;
    x = c * m1 * y1 * k;                   g += .0588 * x; b += .1412 * x;
    x = c * m1 * y * k1;                   g += .6510 * x; b += .3137 * x;
    x = c * m1 * y * k;                    g += .0745 * x;
    x = c * m * y1 * k1;   r += .1804 * x; g += .1922 * x; b += .5725 * x;
    x = c * m * y1 * k;                                    b += .0078 * x;
    x = c * m * y * k1;    r += .2118 * x; g += .2119 * x; b += .2235 * x;
    // c * m * y * k (registration black) adds nothing.
    return {unit(r), unit(g), unit(b)};
}

namespace {
// Fit C, M and Y for a fixed K by damped Newton steps; returns the residual.
double fit(const double *target, double k, double *ink) {
    auto det3 = [](const double m[3][3]) {
        return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    };
    for (int step = 0; step < 12; ++step) {
        const auto f = DeviceCmyk::toRgb(ink[0], ink[1], ink[2], k);
        double e[3], worst = 0;
        for (int i = 0; i < 3; ++i) { e[i] = f[i] - target[i]; worst = std::max(worst, std::fabs(e[i])); }
        if (worst < 1e-6) break;
        double j[3][3];
        for (int col = 0; col < 3; ++col) {
            const double h = ink[col] + 1e-4 <= 1 ? 1e-4 : -1e-4;
            double probe[3] = {ink[0], ink[1], ink[2]}; probe[col] += h;
            const auto p = DeviceCmyk::toRgb(probe[0], probe[1], probe[2], k);
            for (int row = 0; row < 3; ++row) j[row][col] = (p[row] - f[row]) / h;
        }
        const double det = det3(j);
        if (std::fabs(det) < 1e-12) break;
        double d[3];
        for (int col = 0; col < 3; ++col) {
            double m[3][3];
            for (int row = 0; row < 3; ++row) for (int c = 0; c < 3; ++c) m[row][c] = c == col ? e[row] : j[row][c];
            d[col] = det3(m) / det;
        }
        bool moved = false;
        for (int i = 0; i < 3; ++i) {
            const double next = unit(ink[i] - std::clamp(d[i], -.5, .5));
            moved = moved || std::fabs(next - ink[i]) > 1e-9;
            ink[i] = next;
        }
        if (!moved) break;
    }
    const auto f = DeviceCmyk::toRgb(ink[0], ink[1], ink[2], k);
    double worst = 0;
    for (int i = 0; i < 3; ++i) worst = std::max(worst, std::fabs(f[i] - target[i]));
    return worst;
}
}

std::array<double, 4> DeviceCmyk::fromRgb(double r, double g, double b) {
    const double target[3] = {unit(r), unit(g), unit(b)};
    // Colours the inks can reach (within an 8-bit step, so stored previews
    // round-trip exactly) take the most black ink that still reproduces them.
    constexpr double tolerance = 1.0 / 255;
    auto attempt = [&](double k, double *ink) {
        const double dark = 1 - k;
        for (int i = 0; i < 3; ++i) ink[i] = dark <= 0 ? 1 : unit((dark - target[i]) / dark);
        return fit(target, k, ink);
    };
    double reachable = -1, found[3]{}, bestK = 0, bestResidual = 2;
    for (int i = 0; i <= 10; ++i) {
        const double k = i / 10.0; double ink[3];
        const double residual = attempt(k, ink);
        if (residual < bestResidual) { bestResidual = residual; bestK = k; }
        if (residual <= tolerance) { reachable = k; std::copy(ink, ink + 3, found); }
        else if (reachable >= 0) break;   // more black than the colour allows
    }
    if (reachable < 0) {
        // Some mixes reach a colour only in a narrow band of K between the
        // coarse steps; search around the closest step before giving up.
        for (double step = .05; step > 5e-4; step /= 2)
            for (double k : {bestK - step, bestK + step}) {
                if (k < 0 || k > 1) continue;
                double ink[3]; const double residual = attempt(k, ink);
                if (residual < bestResidual) { bestResidual = residual; bestK = k; if (residual <= tolerance) { reachable = k; std::copy(ink, ink + 3, found); } }
            }
    }
    if (reachable >= 0) {
        // Move K upward only while the colour stays exactly reproduced, so
        // an exactly reachable colour never drifts by the tolerance.
        double low = reachable, high = std::min(1.0, reachable + .1);
        for (int i = 0; i < 6 && high - low > 1e-3; ++i) {
            const double mid = (low + high) / 2; double ink[3];
            if (attempt(mid, ink) <= 1e-6) { low = mid; std::copy(ink, ink + 3, found); } else high = mid;
        }
        return {unit(found[0]), unit(found[1]), unit(found[2]), low};
    }
    // Otherwise the PDF device conversion (32000-1 §10.4.2.1): C=1-R, M=1-G,
    // Y=1-B, K their minimum removed from each. Primaries become single inks
    // and the preview shows the printable colour instead.
    const double c = 1 - target[0], m = 1 - target[1], y = 1 - target[2];
    const double k = std::min({c, m, y});
    return {c - k, m - k, y - k, k};
}
