// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <optional>
#include <string>

#include "render/luminance_gain.h"

namespace cutefish::display {

struct SoftwareLuminanceSnapshot {
    bool selectable = false;
    render::LuminanceGain requested;
    std::optional<render::LuminanceGain> effective;
    render::LuminanceGain confirmed;
    std::string reason;
    bool operator==(const SoftwareLuminanceSnapshot &) const = default;
};

} // namespace cutefish::display
