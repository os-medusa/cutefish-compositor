// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <string>

namespace cutefish::display {

// Diagnostic snapshot for an SDR display-device profile. Active means that
// scanout using the profile was accepted, not merely that preferences exist.
// Never publish user paths or profile metadata on the session bus.
struct SdrIccOutputSnapshot {
    bool configured = false;
    bool active = false;
    std::string status;
    bool selectable = false;
    bool previewing = false;
    bool previewPresented = false;
};

} // namespace cutefish::display
