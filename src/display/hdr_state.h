// Effective display transport and requested policy are intentionally separate.

#pragma once

#include <optional>
#include <string>

namespace cutefish::display {

enum class HdrStatus {
    Unsupported,
    Off,
    Requested,
    Active,
    Reverted,
    Failed,
};

struct HdrOutputState {
    bool supported = false;
    bool requested = false;
    bool active = false;
    HdrStatus status = HdrStatus::Unsupported;
    std::string detail;
    int referenceWhite = 203;
    int peakLuminance = 0;
    // Depth of the committed render framebuffer, NOT measured wire/link depth.
    int scanoutBitsPerChannel = 0;

    // Headroom of the active PQ *render target*. The renderer may use an EDID
    // content-luminance hint or a fallback. Neither is a panel measurement.
    [[nodiscard]] std::optional<double> targetHeadroom() const
    {
        if (!active || referenceWhite <= 0 || peakLuminance < referenceWhite || peakLuminance > 10000)
            return std::nullopt;
        return double(peakLuminance) / referenceWhite;
    }
};

struct HdrRequestResult {
    bool accepted = false;
    HdrOutputState state;
};

} // namespace cutefish::display
