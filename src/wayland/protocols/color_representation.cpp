// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/color_representation.h"

#include "render/dmabuf_color_formats.h"

#include <algorithm>

namespace cutefish::wayland {

bool colorRepresentationSupportsFormats(const render::DmaBufFormats &formats)
{
    return std::ranges::all_of(formats, [](const auto &item) {
        return render::hasNamedRgbSamples(item.first);
    });
}

} // namespace cutefish::wayland

#if defined(CUTEFISH_HAVE_COLOR_REPRESENTATION)
#include <color-representation-v1-server-protocol.h>

#include <map>
#include <memory>

#include "compositor/surface.h"
#include "wayland/server_util.h"

namespace cutefish::wayland {
namespace {

using SurfaceToken = std::shared_ptr<compositor::Surface *>;
std::map<compositor::Surface **, wl_resource *> &resources()
{
    static std::map<compositor::Surface **, wl_resource *> map;
    return map;
}

constexpr struct Alpha {
    uint32_t wire;
    render::AlphaMode value;
} kModes[] = {
    {WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_ELECTRICAL,
     render::AlphaMode::PremultipliedElectrical},
    {WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_OPTICAL,
     render::AlphaMode::PremultipliedOptical},
    {WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_STRAIGHT,
     render::AlphaMode::Straight},
};

void destroy(wl_client *, wl_resource *resource) { wl_resource_destroy(resource); }

struct Extension {
    SurfaceToken token;
    ~Extension()
    {
        resources().erase(token.get());
        if (*token) {
            (*token)->setAlphaMode(render::AlphaMode::PremultipliedElectrical);
            (*token)->setChromaLocation(false);
        }
    }

    compositor::Surface *live(wl_resource *resource) const
    {
        if (!*token)
            wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_INERT,
                                   "associated wl_surface has been destroyed");
        return *token;
    }
};

void setAlpha(wl_client *, wl_resource *resource, uint32_t mode)
{
    auto *surface = getUserDataAs<Extension>(resource)->live(resource);
    if (!surface) return;
    const auto *found = std::ranges::find(kModes, mode, &Alpha::wire);
    if (found == std::end(kModes)) {
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_ALPHA_MODE,
                               "unsupported alpha mode");
        return;
    }
    surface->setAlphaMode(found->value);
}

void setCoefficients(wl_client *, wl_resource *resource, uint32_t coefficients, uint32_t range)
{
    if (!getUserDataAs<Extension>(resource)->live(resource)) return;
    // The global exists only for full-range RGB. The one supported explicit
    // matrix/range is equivalent to the default; no buffer transform needed.
    if (coefficients != WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY
        || range != WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL)
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_COEFFICIENTS,
                               "only identity/full-range RGB is supported");
}

void setChroma(wl_client *, wl_resource *resource, uint32_t location)
{
    if (auto *surface = getUserDataAs<Extension>(resource)->live(resource)) {
        if (location < WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_0
            || location > WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_5) {
            wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT,
                                   "invalid chroma sample location");
            return;
        }
        // Chroma metadata can be stored even before a wl_buffer is attached.
        // On this RGB-only global *all* chroma locations become incompatible
        // upon committing a nonempty buffer; validation is on commit, not the setter.
        surface->setChromaLocation(true);
    }
}

const struct wp_color_representation_surface_v1_interface surfaceImplementation {
    destroy, setAlpha, setCoefficients, setChroma
};

void getSurface(wl_client *client, wl_resource *manager, uint32_t id, wl_resource *wireSurface)
{
    auto *surface = surfaceFromResource(wireSurface);
    if (!surface) {
        wl_client_post_implementation_error(client, "no live wl_surface");
        return;
    }
    const auto token = surface->lifetimeToken();
    if (resources().contains(token.get())) {
        wl_resource_post_error(manager, WP_COLOR_REPRESENTATION_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "surface already has a representation object");
        return;
    }
    auto *resource = wl_resource_create(client, &wp_color_representation_surface_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    auto extension = std::make_unique<Extension>();
    extension->token = token;
    resources().emplace(token.get(), resource);
    setImplementation(resource, &surfaceImplementation, std::move(extension));
}

const struct wp_color_representation_manager_v1_interface managerImplementation {
    destroy, getSurface
};

void bind(wl_client *client, void *, uint32_t, uint32_t id)
{
    auto *resource = wl_resource_create(client, &wp_color_representation_manager_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &managerImplementation, nullptr, nullptr);
    for (auto mode : kModes)
        wp_color_representation_manager_v1_send_supported_alpha_mode(resource, mode.wire);
    wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(resource,
            WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY,
            WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL);
    wp_color_representation_manager_v1_send_done(resource);
}

} // namespace

bool colorRepresentationProtocolAvailable() { return true; }

wl_global *createColorRepresentationGlobal(wl_display *display, const render::DmaBufFormats &formats)
{
    if (!colorRepresentationSupportsFormats(formats))
        return nullptr;
    return wl_global_create(display, &wp_color_representation_manager_v1_interface, 1, nullptr, bind);
}

bool validateColorRepresentationCommit(compositor::Surface *surface)
{
    if (!surface->pendingChromaLocation() || !surface->pendingCommitHasContents())
        return true;
    const auto it = resources().find(surface->lifetimeToken().get());
    if (it == resources().end())
        return true; // Extension destruction has already reset the pending state.
    wl_resource_post_error(it->second, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT,
                           "chroma sample location is incompatible with an RGB buffer");
    return false;
}
} // namespace cutefish::wayland

#else
namespace cutefish::wayland {
bool colorRepresentationProtocolAvailable() { return false; }
wl_global *createColorRepresentationGlobal(wl_display *, const render::DmaBufFormats &) { return nullptr; }
bool validateColorRepresentationCommit(compositor::Surface *) { return true; }
} // namespace cutefish::wayland
#endif
