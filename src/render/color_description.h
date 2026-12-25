// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>
#include <cstdint>

namespace cutefish::render {

enum class ColorPrimaries { Srgb, Bt2020, DisplayP3, DciP3 };
enum class ColorTransfer {
    Srgb, Pq, Linear, Hlg, Gamma22, Gamma24, Gamma26, Bt1886, Scrgb, Power
}; // Linear is relative; Windows-scRGB is absolute linear, 1.0 = 80 cd/m².

struct ColorDescription {
    ColorPrimaries primaries = ColorPrimaries::Srgb;
    ColorTransfer transfer = ColorTransfer::Srgb;
    // Absolute cd/m²; zero means not supplied. MaxFALL is not a pixel cap.
    uint32_t maxCll = 0;
    uint32_t maxFall = 0;
    uint32_t masteringMax = 0;
    // Target description supplied by the compositor; zero uses the TF default.
    uint32_t referenceWhite = 0;

    // Pure, signed electrical-to-optical power curve; exponent in wire units.
    uint32_t powerExponentE4 = 0;
    static constexpr bool validPowerExponent(uint32_t value)
    {
        return value >= 10000 && value <= 100000;
    }

    bool operator==(const ColorDescription &) const = default;
};

// Common recommendation for a logical desktop shown on several real sinks.
inline ColorDescription commonOutputEncoding(ColorDescription a, ColorDescription b)
{
    if (a == b)
        return a;
    if (a.transfer != b.transfer || a.primaries != b.primaries
        || a.powerExponentE4 != b.powerExponentE4)
        return {};
    const auto peak = [](ColorDescription c) -> uint32_t {
        return c.masteringMax ? c.masteringMax : c.transfer == ColorTransfer::Pq ? 10000 : 80;
    };
    auto common = peak(a) <= peak(b) ? a : b;
    if (a.referenceWhite != b.referenceWhite) {
        const auto white = [](ColorDescription c) -> uint32_t {
            return c.referenceWhite ? c.referenceWhite : c.transfer == ColorTransfer::Pq ? 203 : 80;
        };
        common.referenceWhite = std::min(white(a), white(b));
    }
    return common;
}

enum class OutputColorMode { Sdr, HdrPq };

} // namespace cutefish::render
