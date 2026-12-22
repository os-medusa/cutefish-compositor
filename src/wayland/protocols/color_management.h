// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <memory>

#include "base/signal.h"
#include "render/color_description.h"

struct wl_display;
struct wl_global;
struct wl_resource;

namespace cutefish::wayland {

// Bound color-output objects survive release of the original wl_output object.
struct ColorOutputState {
    render::ColorDescription description;
    bool active = true;
    base::Signal<> changed;
};

std::shared_ptr<ColorOutputState> colorOutputFromResource(wl_resource* resource);
render::ColorDescription preferredOutputColor(wl_display* display);
void notifyPreferredOutputColor(wl_display* display);

bool colorManagementProtocolAvailable();
wl_global* createColorManagerGlobal(wl_display* display);

} // namespace cutefish::wayland
