// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>

#include "render/color_description.h"
#include "render/luminance_gain.h"
#include "render/alpha_mode.h"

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

// SMPTE EG 432-1 P3-D65; DCI-P3 uses the cinema white (.314,.351).
// Matrices are inverse(M2020)*CAT*Msource. CAT is Bradford for DCI and
// identity for Display P3. Matrix operations act on unassociated linear RGB.
inline constexpr Matrix kDisplayP3ToBt2020 {{
    { .7538330344, .1985973691, .0475695965},
    { .0457438489, .9417772198, .0124789313},
    {-.0012103404, .0176017173, .9836086231},
}};
inline constexpr Matrix kDciP3ToBt2020 {{
    { .7117832306, .2436603170, .0445564524},
    { .0416151636, .9498416297, .0085432067},
    {-.0008447284, .0191095072, .9817352212},
}};

// User comfort effect, not a calibration profile. Choose a warm white
// chromaticity (CIE 1931 x=.437, y=.404). From the BT.2020/D65 RGB-to-XYZ
// matrix, inverse(M) * (x/y, 1, (1-x-y)/y), normalized by its maximum
// component, gives these nonamplifying linear primary weights. Interpolate
// emission from exact D65 (all ones) to that white, never boosting a primary.
// This is an output-primary attenuation, not Bradford adaptation of content.
inline constexpr Rgb kWarmWhiteBt2020 {1., .643278597551873, .247657371186715};

inline Rgb nightLightGains(double strength)
{
    // A malformed strength cannot change the output.
    if (!(strength >= 0. && strength <= 1.))
        return {1., 1., 1.};
    return {1., 1. + strength * (kWarmWhiteBt2020[1] - 1.),
                1. + strength * (kWarmWhiteBt2020[2] - 1.)};
}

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

// Inverse of BT.2100 HLG OETF, relative scene light; black-level lift is
// applied before inversion, not as a per-channel offset after the OOTF.
inline double hlgInverse(double v)
{
    constexpr double a = .17883277, b = .28466892, c = .55991073;
    constexpr double beta = 0.010710213523; // sqrt(3 * (0.005/1000)^(1/1.2))
    const double e = (1.0 - beta) * std::clamp(v, 0.0, 1.0) + beta;
    return e <= .5 ? e*e/3.0 : (std::exp((e-c)/a)+b)/12.0;
}

struct Shoulder {
    double knee = -1, inverseSpan = 0;
};

// Map each tagged source into the destination's linear-light volume before
// source-over. A normalized rational shoulder has unit slope at the knee,
// and maps known source peak exactly to display peak. For unknown peak its
// asymptote is the display maximum. Consequence: no double tone mapping at
// screen resolve, and no dimming of a 1000 nit master on a 1000 nit output.
// This is a desktop rendering intent, not a claim of BT.2390 conformance.
inline Shoulder sourceShoulder(ColorDescription c, double destNits, double whiteNits)
{
    const bool absolute = c.transfer == ColorTransfer::Pq || c.transfer == ColorTransfer::Hlg
                       || c.transfer == ColorTransfer::Scrgb;
    if (!absolute) return {};
    const uint32_t signalPeak = c.transfer == ColorTransfer::Hlg ? 1000 : 10000;
    const auto valid = [signalPeak](uint32_t n) { return n > 0 && n <= signalPeak; };
    double source = valid(c.maxCll) ? c.maxCll : valid(c.masteringMax) ? c.masteringMax
                    : c.transfer == ColorTransfer::Hlg ? 1000. : 0.;
    if (source > 0 && source <= destNits) return {};
    double ratio=.75;
    if (valid(c.maxFall) && (source == 0 || c.maxFall <= source)) {
        // Protect brighter average pictures a little further into the roll-off.
        // A frame-average indication is never used as the highlight ceiling.
        ratio=std::clamp(double(c.maxFall)/destNits,.65,.85);
    }
    const double peak = destNits / kNitsPerUnit;
    const double knee = std::min(peak, std::max(ratio*peak,whiteNits/kNitsPerUnit));
    if (knee >= peak) return {peak,0};
    const double coeff = 1./(peak-knee) - (source>0 ? 1./(source/kNitsPerUnit-knee) : 0.);
    return {knee,std::max(0.,coeff)};
}

inline Rgb mapSource(Rgb rgb, Shoulder curve, double peak)
{
    const double y=dot(rgb,kBt2020Luma);
    if (curve.knee >= 0 && y > curve.knee) {
        const double x=y-curve.knee;
        const double mapped=std::min(peak,curve.knee + x/(1.+x*curve.inverseSpan));
        for (auto &v:rgb) v*=mapped/y;
    }
    return rgb;
}

inline Rgba toWorking(const Rgba &encoded, ColorDescription description, OutputColorMode mode,
                      double referenceWhiteNits, double peakNits = 1000.,
                      AlphaMode alphaMode = AlphaMode::PremultipliedElectrical)
{
    const double alpha = std::clamp(encoded[3], 0.0, 1.0);
    if (alpha == 0.0) return {};
    const bool hdrOutput = mode == OutputColorMode::HdrPq;
    const double white = (hdrOutput ? referenceWhiteNits : kSdrPeak) / kNitsPerUnit;
    Rgb rgb {};
    for (size_t i=0; i<3; ++i) {
        const double component=alphaMode == AlphaMode::PremultipliedElectrical
                ? encoded[i]/alpha : encoded[i];
        const double x=std::clamp(component,0.,1.);
        switch (description.transfer) {
        case ColorTransfer::Srgb: rgb[i]=srgbToLinear(x)*white; break;
        case ColorTransfer::Pq: rgb[i]=pqToNits(x)/kNitsPerUnit; break;
        case ColorTransfer::Linear: rgb[i]=component*white; break;
        case ColorTransfer::Scrgb: rgb[i]=component*.8; break;
        case ColorTransfer::Hlg: rgb[i]=hlgInverse(x); break;
        case ColorTransfer::Gamma22: rgb[i]=std::pow(x,2.2)*white; break;
        case ColorTransfer::Gamma24: rgb[i]=std::pow(x,2.4)*white; break;
        case ColorTransfer::Gamma26: rgb[i]=std::pow(x,2.6)*white; break;
        case ColorTransfer::Power: {
            // Preserve signed, unassociated light until after the matrix and
            // premultiplication. Bound numerical overflow before matrix products;
            // 1e30 exceeds FP16 even after its smallest nonzero alpha.
            const auto optical = std::pow(std::abs(component), description.powerExponentE4/10000.)*white;
            rgb[i] = std::copysign(std::min(optical, 1e30), component);
            break;
        }
        case ColorTransfer::Bt1886: {
            // Reference monitor LW=100 and LB=.01 cd/m², normalized to signal white.
            const double b=std::pow(.0001,1./2.4);
            rgb[i]=std::pow(b+(1-b)*x,2.4)*white; break;
        }
        }
    }
    // Decode optical-premultiplied sources before normalizing alpha. In
    // particular HLG's OOTF and HDR mapping operate on unassociated light.
    if (alphaMode == AlphaMode::PremultipliedOptical)
        for (auto &v : rgb) v /= alpha;
    switch(description.primaries) {
    case ColorPrimaries::Srgb: rgb=transform(kSrgbToBt2020,rgb);break;
    case ColorPrimaries::DisplayP3: rgb=transform(kDisplayP3ToBt2020,rgb);break;
    case ColorPrimaries::DciP3: rgb=transform(kDciP3ToBt2020,rgb);break;
    case ColorPrimaries::Bt2020: break;
    }
    if (description.transfer==ColorTransfer::Hlg) {
        // BT.2100 reference display 1000 cd/m², gamma 1.2: OOTF depends on
        // scene luminance (not independent per-channel powers).
        const double systemGain=10.*std::pow(std::max(0.,dot(rgb,kBt2020Luma)),.2);
        for (auto &v:rgb) v*=systemGain;
    }
    const double peak=hdrOutput ? peakNits : kSdrPeak;
    rgb=mapSource(rgb,sourceShoulder(description,peak,hdrOutput?referenceWhiteNits:0.),peak/kNitsPerUnit);
    if (description.transfer == ColorTransfer::Power)
        return {std::clamp(rgb[0]*alpha,-65504.,65504.), std::clamp(rgb[1]*alpha,-65504.,65504.),
                std::clamp(rgb[2]*alpha,-65504.,65504.), alpha};
    return {rgb[0]*alpha,rgb[1]*alpha,rgb[2]*alpha,alpha};
}

inline Rgba sourceOver(const Rgba &source, const Rgba &destination)
{
    Rgba output;
    for (size_t i = 0; i < output.size(); ++i)
        output[i] = source[i] + destination[i] * (1.0 - source[3]);
    return output;
}

inline Rgba resolve(const Rgba &working, OutputColorMode mode, double peakNits,
                    double /*referenceWhiteNits*/, LuminanceGain presentation = {}, double nightLightStrength = 0.)
{
    const double alpha = std::clamp(working[3], 0.0, 1.0);
    if (alpha == 0.0)
        return {};
    Rgb rgb {working[0] / alpha, working[1] / alpha, working[2] / alpha};
    if (mode == OutputColorMode::HdrPq) {
        rgb = fitGamut(rgb, kBt2020Luma, peakNits / kNitsPerUnit);
        const auto gains = nightLightGains(nightLightStrength);
        // Map the blended scene into the signal gamut/peak first. Diagonal
        // attenuation cannot raise peak, negative components or saturation
        // beyond the destination primary volume; never multiply PQ codes.
        for (size_t i = 0; i < rgb.size(); ++i)
            rgb[i] = nitsToPq(rgb[i] * gains[i] * presentation.factor() * kNitsPerUnit);
    } else {
        rgb = fitGamut(transform(kBt2020ToSrgb, rgb), kSrgbLuma, 1.0);
        for (double &x : rgb)
            x = linearToSrgb(x * presentation.factor());
    }
    return {rgb[0] * alpha, rgb[1] * alpha, rgb[2] * alpha, alpha};
}

} // namespace cutefish::render::hdr
