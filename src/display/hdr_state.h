// Experimental, session-only display HDR state.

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
};

struct HdrRequestResult {
    bool accepted = false;
    HdrOutputState state;
};

} // namespace cutefish::display
