// Effective display transport and requested policy are intentionally separate.

#pragma once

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
};

struct HdrRequestResult {
    bool accepted = false;
    HdrOutputState state;
};

} // namespace cutefish::display
