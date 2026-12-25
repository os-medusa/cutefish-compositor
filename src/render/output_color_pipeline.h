// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <optional>

#include "render/color_transform.h"

namespace cutefish::render {

// Where a diagonal RGB gain is meant to operate. Multiplying encoded values
// is deliberately *not* equivalent to changing display-linear luminance.
enum class ColorDomain { OutputEncoded, DisplayLinear };

struct OutputColorRequest {
    ColorDomain domain = ColorDomain::OutputEncoded;
    ColorTransform gains;
    // An explicit paired Night Light intent, never inferred from arbitrary
    // encoded gains. HDR consumes only this linear-light white-shift intent.
    std::optional<double> hdrNightLightStrength;

    friend bool operator==(const OutputColorRequest &, const OutputColorRequest &) = default;
};

// Preserve the established SDR appearance exactly.
[[nodiscard]] inline OutputColorRequest nightLightRequest(double strength)
{
    if (strength == 0)
        return {};
    return {ColorDomain::OutputEncoded,
            {1.0f, float(1.0 - 0.5 * strength), float(1.0 - strength)}, strength};
}

// Capabilities of one output for this operation, not a global GPU feature
// list. Advertise CTM/LUT only when the KMS stages operate on the same
// encoded values as the compositor fallback.
struct OutputColorCapabilities {
    bool ctm = false;
    bool gammaLut = false;
    bool compositor = false;
};

enum class OutputColorPath { Identity, Ctm, GammaLut, Compositor, Unsupported };

// A plan chooses *one* executor for all planes. It is not evidence that a
// modeset or flip applied it; KMS failure can change an output's capabilities.
struct OutputColorPlan {
    OutputColorPath path = OutputColorPath::Identity;
    ColorTransform gains;

    friend bool operator==(const OutputColorPlan &, const OutputColorPlan &) = default;
};

// Whether today's executors can represent the operation at all, independent
// of which routes a particular output provides.
[[nodiscard]] inline bool isSupportedOutputColorRequest(const OutputColorRequest &request)
{
    const auto &gains = request.gains;
    if (request.hdrNightLightStrength) {
        const double strength = *request.hdrNightLightStrength;
        if (!(strength > 0 && strength <= 1)
            || request != nightLightRequest(strength))
            return false;
    }
    if (request.domain == ColorDomain::DisplayLinear)
        return gains.isIdentity(); // No decoding is needed for a true no-op.

    // Never clamp an unrepresentable gain or pass NaN through to a KMS blob.
    const auto attenuation = [](float gain) { return gain >= 0 && gain <= 1; };
    return request.domain == ColorDomain::OutputEncoded && attenuation(gains.red)
            && attenuation(gains.green) && attenuation(gains.blue);
}

[[nodiscard]] inline bool supportsHdrOutputColor(const OutputColorRequest &request)
{
    return isSupportedOutputColorRequest(request)
            && (request.gains.isIdentity() || request.hdrNightLightStrength.has_value());
}

[[nodiscard]] inline OutputColorPlan compileOutputColor(const OutputColorRequest &request,
                                                        OutputColorCapabilities available)
{
    if (!isSupportedOutputColorRequest(request))
        return {OutputColorPath::Unsupported, {}};
    const auto &gains = request.gains;
    if (gains.isIdentity())
        return {}; // No buffer allocation or color pass.
    if (available.ctm)
        return {OutputColorPath::Ctm, gains};
    if (available.gammaLut)
        return {OutputColorPath::GammaLut, gains};
    if (available.compositor)
        return {OutputColorPath::Compositor, gains};
    return {OutputColorPath::Unsupported, {}};
}

} // namespace cutefish::render
