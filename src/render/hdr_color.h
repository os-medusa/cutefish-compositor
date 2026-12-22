// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>

#include "render/color_description.h"

namespace cutefish::render::hdr {

// Working light units: 1.0 is 100 cd/m² (not SDR signal white).
// This retains near-black precision in FP16 and still permits the full PQ range.
using Rgb = std::array<double, 3>;
using Rgba = std::array<double, 4>;
using Matrix = std::array<Rgb, 3>;
inline constexpr double kNitsPerUnit = 100.0;
inline constexpr double kSdrPeak = 100.0;

inline constexpr Rgb kBt2020Luma {0.2627002120, 0.6779980715, 0.0593017165};
inline constexpr Rgb kSrgbLuma {0.2126390059, 0.7151686788, 0.0721923154};

// D65 matrices derived from the BT.709 and BT.2020 chromaticities.
// Row-major; GLSL constructors in hdr_color.glsl use columns.
inline constexpr Matrix kSrgbToBt2020 {{
    {0.6274038959, 0.3292830384, 0.0433130657},
    {0.0690972894, 0.9195403951, 0.0113623156},
    {0.0163914389, 0.0880133079, 0.8955952532},
}};
inline constexpr Matrix kBt2020ToSrgb {{
    { 1.6604910021, -0.5876411388, -0.0728498633},
    {-0.1245504745,  1.1328998971, -0.0083494226},
    {-0.0181507634, -0.1005788980,  1.1187296614},
}};

inline double dot(const Rgb &a, const Rgb &b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline Rgb transform(const Matrix &matrix, const Rgb &rgb)
{
    return {dot(matrix[0], rgb), dot(matrix[1], rgb), dot(matrix[2], rgb)};
}

inline double srgbToLinear(double x)
{
    x = std::clamp(x, 0.0, 1.0);
    return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
}

inline double linearToSrgb(double x)
{
    x = std::clamp(x, 0.0, 1.0);
    return x <= 0.0031308 ? x * 12.92 : 1.055 * std::pow(x, 1.0 / 2.4) - 0.055;
}

// SMPTE ST 2084, with the constants in ITU-R BT.2100, Table 4.
inline constexpr double kM1 = 2610.0 / 16384.0;
inline constexpr double kM2 = 2523.0 / 32.0;
inline constexpr double kC1 = 3424.0 / 4096.0;
inline constexpr double kC2 = 2413.0 / 128.0;
inline constexpr double kC3 = 2392.0 / 128.0;

inline double pqToNits(double pq)
{
    const double p = std::pow(std::clamp(pq, 0.0, 1.0), 1.0 / kM2);
    return 10000.0 * std::pow(std::max(p - kC1, 0.0) / (kC2 - kC3 * p), 1.0 / kM1);
}

inline double nitsToPq(double nits)
{
    const double x = std::clamp(nits / 10000.0, 0.0, 1.0);
    // Both the formal PQ code for zero and code zero decode to black.
    if (x == 0.0)
        return 0.0;
    const double p = std::pow(x, kM1);
    return std::pow((kC1 + kC2 * p) / (1.0 + kC3 * p), kM2);
}

// Continuous, unit-slope shoulder at the knee. For the SDR destination only
// PQ sources enter this shoulder; ordinary SDR white is left unchanged.
inline Rgb rollHighlights(Rgb rgb, double peakNits, double kneeNits)
{
    const double luminance = dot(rgb, kBt2020Luma);
    const double peak = peakNits / kNitsPerUnit;
    const double knee = kneeNits / kNitsPerUnit;
    if (luminance > knee) {
        const double excess = luminance - knee;
        const double headroom = peak - knee;
        const double factor = (knee + headroom * excess / (excess + headroom)) / luminance;
        for (double &x : rgb)
            x *= factor;
    }
    return rgb;
}

// Get into the target gamut by reducing only chroma toward the equal-energy
// neutral of the same luminance. This retains luminance and avoids channel
// clipping hue shifts for wide-gamut saturated input.
inline Rgb fitGamut(Rgb rgb, const Rgb &weights, double maximum)
{
    const double neutral = std::clamp(dot(rgb, weights), 0.0, maximum);
    double saturation = 1.0;
    for (const double x : rgb) {
        if (x < 0.0)
            saturation = std::min(saturation, neutral / (neutral - x));
        else if (x > maximum)
            saturation = std::min(saturation, (maximum - neutral) / (x - neutral));
    }
    for (double &x : rgb)
        x = std::clamp(neutral + saturation * (x - neutral), 0.0, maximum);
    return rgb;
}

// Alpha is coverage, not a transfer-encoded colour. Unassociate before the
// nonlinear transfer, and associate only after conversion. Absolute PQ
// sources are mapped at ingress for SDR, so the SDR shell retains its white.
inline Rgba toWorking(const Rgba &encoded, ColorDescription description, OutputColorMode mode,
                      double referenceWhiteNits)
{
    const double alpha = std::clamp(encoded[3], 0.0, 1.0);
    if (alpha == 0.0)
        return {};
    Rgb rgb {};
    const double white = (mode == OutputColorMode::HdrPq ? referenceWhiteNits : kSdrPeak) / kNitsPerUnit;
    for (size_t i = 0; i < rgb.size(); ++i) {
        const double x = std::clamp(encoded[i] / alpha, 0.0, 1.0);
        switch (description.transfer) {
        case ColorTransfer::Srgb:
            rgb[i] = srgbToLinear(x) * white;
            break;
        case ColorTransfer::Pq:
            rgb[i] = pqToNits(x) / kNitsPerUnit;
            break;
        case ColorTransfer::Linear:
            rgb[i] = x * white;
            break;
        }
    }
    if (description.primaries == ColorPrimaries::Srgb)
        rgb = transform(kSrgbToBt2020, rgb);
    if (mode == OutputColorMode::Sdr && description.transfer == ColorTransfer::Pq)
        rgb = rollHighlights(rgb, kSdrPeak, 75.0);
    return {rgb[0] * alpha, rgb[1] * alpha, rgb[2] * alpha, alpha};
}

inline Rgba sourceOver(const Rgba &source, const Rgba &destination)
{
    Rgba output;
    for (size_t i = 0; i < output.size(); ++i)
        output[i] = source[i] + destination[i] * (1.0 - source[3]);
    return output;
}

inline Rgba resolve(const Rgba &working, OutputColorMode mode, double peakNits, double referenceWhiteNits)
{
    const double alpha = std::clamp(working[3], 0.0, 1.0);
    if (alpha == 0.0)
        return {};
    Rgb rgb {working[0] / alpha, working[1] / alpha, working[2] / alpha};
    if (mode == OutputColorMode::HdrPq) {
        const double kneeNits = std::min(peakNits, std::max(referenceWhiteNits, 0.75 * peakNits));
        rgb = fitGamut(rollHighlights(rgb, peakNits, kneeNits), kBt2020Luma, peakNits / kNitsPerUnit);
        for (double &x : rgb)
            x = nitsToPq(x * kNitsPerUnit);
    } else {
        rgb = fitGamut(transform(kBt2020ToSrgb, rgb), kSrgbLuma, 1.0);
        for (double &x : rgb)
            x = linearToSrgb(x);
    }
    return {rgb[0] * alpha, rgb[1] * alpha, rgb[2] * alpha, alpha};
}

} // namespace cutefish::render::hdr
