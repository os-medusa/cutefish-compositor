// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include "render/dmabuf.h"

struct wl_display;
struct wl_global;
namespace cutefish::compositor { class Surface; }

namespace cutefish::wayland {

// Version 1 has no way to advertise a partial set of chroma locations. The
// RGB implementation must remain private if any importable layout is unknown
// or YCbCr. Caller also needs managed composition before creating the global.
bool colorRepresentationSupportsFormats(const render::DmaBufFormats &formats);
bool colorRepresentationProtocolAvailable();
wl_global *createColorRepresentationGlobal(wl_display *display, const render::DmaBufFormats &formats);

// Check the submitted surface state before wl_surface.commit, including
// synchronized or fence-queued commits. False has already posted a wire error.
bool validateColorRepresentationCommit(compositor::Surface *surface);

} // namespace cutefish::wayland
