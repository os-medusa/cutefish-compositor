// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <memory>

#include "base/geometry.h"
#include "base/signal.h"
#include "render/color_description.h"

struct wl_display;
struct wl_global;
struct wl_resource;

namespace cutefish::compositor { class Surface; }

namespace cutefish::wayland {

// Bound color-output objects survive release of the original wl_output object.
struct ColorOutputState {
    render::ColorDescription description;
    bool active = true;
    base::Signal<> changed;
};

std::shared_ptr<ColorOutputState> colorOutputFromResource(wl_resource* resource);
base::Rect visibleSurfaceBounds(const compositor::Surface* surface);
render::ColorDescription preferredOutputColor(wl_display* display, const base::Rect& bounds = {});
void notifyPreferredOutputColor(wl_display* display, bool geometryOnly = false);

bool colorManagementProtocolAvailable();
wl_global* createColorManagerGlobal(wl_display* display, bool windowsScRgb = false);

} // namespace cutefish::wayland
