// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <cstdint>
#include <memory>

#include "base/geometry.h"
#include "base/signal.h"
#include "render/color_description.h"

struct wl_client;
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

// For a protocol request that returns a frozen wp_image_description_reference_v1.
// The producer determines whether the consumer is allowed to inspect the
// snapshot. Returns nullptr when the build does not support references.
wl_resource* createColorDescriptionReference(wl_client* client, uint32_t id,
                                            const render::ColorDescription& color, bool information);
bool colorManagementProtocolAvailable();
wl_global* createColorManagerGlobal(wl_display* display, bool windowsScRgb = false);

} // namespace cutefish::wayland
