// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <optional>

namespace cutefish::render {

// Presentation-only, unitless linear-light reduction, not panel brightness,
// HDR white, an ICC calibration, or an assertion about PWM/DC drive.
class LuminanceGain
{
public:
    constexpr LuminanceGain() = default;

    // Deliberately do not permit the software feature to black out a screen.
    // These are policy limits, not a promise about visible panel luminance.
    static constexpr std::optional<LuminanceGain> fromPermille(int value)
    {
        if (value < 100 || value > 1000)
            return std::nullopt;
        return LuminanceGain(value);
    }

    constexpr int permille() const { return m_permille; }
    constexpr double factor() const { return double(m_permille) / 1000.0; }
    constexpr bool isIdentity() const { return m_permille == 1000; }

    constexpr bool operator==(const LuminanceGain &) const = default;

private:
    constexpr explicit LuminanceGain(int value) : m_permille(value) {}
    int m_permille = 1000;
};

} // namespace cutefish::render
