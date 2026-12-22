// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/color_management.h"

#if defined(CUTEFISH_HAVE_COLOR_MANAGEMENT)
#include <color-management-v1-server-protocol.h>

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "compositor/surface.h"
#include "wayland/server_util.h"

namespace cutefish::wayland {
namespace {

using render::ColorDescription;
using render::ColorPrimaries;
using render::ColorTransfer;
using SurfaceToken = std::shared_ptr<compositor::Surface *>;

constexpr ColorDescription kSdr {};
constexpr ColorDescription kHdr {ColorPrimaries::Bt2020, ColorTransfer::Pq};
constexpr ColorDescription kWideSdr {ColorPrimaries::Bt2020, ColorTransfer::Srgb};

// Only three distinct records are supported. Equal identities always
// describe the same immutable record, regardless of its protocol object ID.
uint32_t identity(ColorDescription description)
{
    if (description == kSdr)
        return 1;
    if (description == kHdr)
        return 2;
    if (description == kWideSdr)
        return 3;
    return 0;
}

void destroy(wl_client *, wl_resource *resource)
{
    wl_resource_destroy(resource);
}

struct Description {
    ColorDescription color;
    bool ready;
    bool information;
};

struct Chromaticities {
    int32_t redX, redY, greenX, greenY, blueX, blueY;
};

constexpr Chromaticities kRec709 {640000, 330000, 300000, 600000, 150000, 60000};
constexpr Chromaticities kRec2020 {708000, 292000, 170000, 797000, 131000, 46000};
constexpr int32_t kD65X = 312700;
constexpr int32_t kD65Y = 329000;

void getInformation(wl_client *client, wl_resource *resource, uint32_t id)
{
    const auto &description = *getUserDataAs<Description>(resource);
    if (!description.ready) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY,
                               "image description was not created");
        return;
    }
    if (!description.information) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION,
                               "client-created image descriptions do not support get_information");
        return;
    }

    auto *info = wl_resource_create(client, &wp_image_description_info_v1_interface, 1, id);
    if (!info) {
        wl_client_post_no_memory(client);
        return;
    }
    const bool wide = description.color.primaries == ColorPrimaries::Bt2020;
    const bool pq = description.color.transfer == ColorTransfer::Pq;
    const auto &xy = wide ? kRec2020 : kRec709;
    wp_image_description_info_v1_send_primaries(
            info, xy.redX, xy.redY, xy.greenX, xy.greenY, xy.blueX, xy.blueY, kD65X, kD65Y);
    wp_image_description_info_v1_send_primaries_named(
            info, wide ? WP_COLOR_MANAGER_V1_PRIMARIES_BT2020 : WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
    wp_image_description_info_v1_send_tf_named(
            info, pq ? WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ
                     : WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    // Canonical coding ranges, not a claim about measured panel luminance.
    const uint32_t minLuminance = pq ? 50 : 2000; // cd/m² times 10000
    const uint32_t maxLuminance = pq ? 10000 : 80;
    const uint32_t reference = pq ? 203 : 80;
    wp_image_description_info_v1_send_luminances(info, minLuminance, maxLuminance, reference);
    wp_image_description_info_v1_send_target_primaries(
            info, xy.redX, xy.redY, xy.greenX, xy.greenY, xy.blueX, xy.blueY, kD65X, kD65Y);
    wp_image_description_info_v1_send_target_luminance(info, minLuminance, maxLuminance);
    wp_image_description_info_v1_send_done(info);
    wl_resource_destroy(info);
}

const struct wp_image_description_v1_interface descriptionImplementation = {destroy,
                                                                            getInformation};

void sendDescription(wl_client *client, uint32_t id, std::optional<ColorDescription> color,
                     bool information, uint32_t cause = WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED)
{
    auto *resource = wl_resource_create(client, &wp_image_description_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    const uint32_t record = color ? identity(*color) : 0;
    setImplementation(resource, &descriptionImplementation,
                      std::make_unique<Description>(Description {color.value_or(kSdr),
                                                                record != 0, information}));
    if (record) {
        wp_image_description_v1_send_ready(resource, record);
    } else {
        wp_image_description_v1_send_failed(
                resource, cause, cause == WP_IMAGE_DESCRIPTION_V1_CAUSE_NO_OUTPUT
                        ? "output is no longer available" : "image description is not supported");
    }
}

struct ColorSurface {
    SurfaceToken surface;

    ~ColorSurface()
    {
        if (*surface) {
            (*surface)->setColorDescription(kSdr);
            (*surface)->setHasColorManagement(false);
        }
    }

    compositor::Surface *live(wl_resource *resource) const
    {
        if (!*surface)
            wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
                                   "associated wl_surface has been destroyed");
        return *surface;
    }
};

void setImageDescription(wl_client *, wl_resource *resource, wl_resource *image, uint32_t intent)
{
    auto *surface = getUserDataAs<ColorSurface>(resource)->live(resource);
    if (!surface)
        return;
    if (intent != WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_RENDER_INTENT,
                               "rendering intent is not supported");
        return;
    }
    if (!wl_resource_instance_of(image, &wp_image_description_v1_interface,
                                 &descriptionImplementation)
        || !getUserDataAs<Description>(image)->ready) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_IMAGE_DESCRIPTION,
                               "image description is not ready");
        return;
    }
    surface->setColorDescription(getUserDataAs<Description>(image)->color);
}

void unsetImageDescription(wl_client *, wl_resource *resource)
{
    if (auto *surface = getUserDataAs<ColorSurface>(resource)->live(resource))
        surface->setColorDescription(kSdr);
}

const struct wp_color_management_surface_v1_interface colorSurfaceImplementation = {
    destroy, setImageDescription, unsetImageDescription,
};

void getSurface(wl_client *client, wl_resource *manager, uint32_t id, wl_resource *wireSurface)
{
    auto *surface = surfaceFromResource(wireSurface);
    if (!surface) {
        wl_client_post_implementation_error(client, "no live wl_surface");
        return;
    }
    if (surface->hasColorManagement()) {
        wl_resource_post_error(manager, WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "surface already has a color management object");
        return;
    }
    auto *resource = wl_resource_create(client, &wp_color_management_surface_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    auto extension = std::make_unique<ColorSurface>();
    extension->surface = surface->lifetimeToken();
    surface->setHasColorManagement(true);
    setImplementation(resource, &colorSurfaceImplementation, std::move(extension));
}

struct ColorOutput {
    std::shared_ptr<ColorOutputState> output;
    base::Subscription changed;
};

void getOutputDescription(wl_client *client, wl_resource *resource, uint32_t id)
{
    const auto &output = getUserDataAs<ColorOutput>(resource)->output;
    if (!output || !output->active)
        sendDescription(client, id, std::nullopt, false, WP_IMAGE_DESCRIPTION_V1_CAUSE_NO_OUTPUT);
    else
        sendDescription(client, id, output->description, true);
}

const struct wp_color_management_output_v1_interface colorOutputImplementation = {
    destroy, getOutputDescription,
};

void getOutput(wl_client *client, wl_resource *, uint32_t id, wl_resource *wireOutput)
{
    auto *resource = wl_resource_create(client, &wp_color_management_output_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    auto extension = std::make_unique<ColorOutput>();
    extension->output = colorOutputFromResource(wireOutput);
    if (extension->output && extension->output->active) {
        extension->changed = extension->output->changed.connect([resource] {
            wp_color_management_output_v1_send_image_description_changed(resource);
        });
    }
    setImplementation(resource, &colorOutputImplementation, std::move(extension));
}

struct Feedback;
std::vector<Feedback *> &feedbacks()
{
    static std::vector<Feedback *> callbacks;
    return callbacks;
}

struct Feedback {
    Feedback(SurfaceToken surface, wl_display *display, wl_resource *resource)
        : surface(std::move(surface))
        , display(display)
        , resource(resource)
        , preferred(preferredOutputColor(display))
    {
    }

    SurfaceToken surface;
    wl_display *display;
    wl_resource *resource;
    ColorDescription preferred;

    ~Feedback() { std::erase(feedbacks(), this); }
};

void getPreferred(wl_client *client, wl_resource *resource, uint32_t id)
{
    const auto &feedback = *getUserDataAs<Feedback>(resource);
    if (!*feedback.surface) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_ERROR_INERT,
                               "associated wl_surface has been destroyed");
        return;
    }
    sendDescription(client, id, feedback.preferred, true);
}

const struct wp_color_management_surface_feedback_v1_interface feedbackImplementation = {
    destroy, getPreferred, getPreferred,
};

void getFeedback(wl_client *client, wl_resource *, uint32_t id, wl_resource *wireSurface)
{
    auto *surface = surfaceFromResource(wireSurface);
    if (!surface) {
        wl_client_post_implementation_error(client, "no live wl_surface");
        return;
    }
    auto *resource = wl_resource_create(
            client, &wp_color_management_surface_feedback_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *display = wl_client_get_display(client);
    auto extension = std::make_unique<Feedback>(surface->lifetimeToken(), display, resource);
    feedbacks().push_back(extension.get());
    setImplementation(resource, &feedbackImplementation, std::move(extension));
}

struct Params {
    std::optional<ColorPrimaries> primaries;
    std::optional<ColorTransfer> transfer;
    std::optional<uint32_t> maxCll;
    std::optional<uint32_t> maxFall;
};

void alreadySet(wl_resource *resource)
{
    wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                           "property was already set");
}

void setNamedTransfer(wl_client *, wl_resource *resource, uint32_t value)
{
    auto &params = *getUserDataAs<Params>(resource);
    if (params.transfer) {
        alreadySet(resource);
        return;
    }
    switch (value) {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB:
        params.transfer = ColorTransfer::Srgb;
        break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ:
        params.transfer = ColorTransfer::Pq;
        break;
    default:
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                               "transfer function is not supported");
    }
}

void setNamedPrimaries(wl_client *, wl_resource *resource, uint32_t value)
{
    auto &params = *getUserDataAs<Params>(resource);
    if (params.primaries) {
        alreadySet(resource);
        return;
    }
    switch (value) {
    case WP_COLOR_MANAGER_V1_PRIMARIES_SRGB:
        params.primaries = ColorPrimaries::Srgb;
        break;
    case WP_COLOR_MANAGER_V1_PRIMARIES_BT2020:
        params.primaries = ColorPrimaries::Bt2020;
        break;
    default:
        wl_resource_post_error(resource,
                               WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED,
                               "named primaries are not supported");
    }
}

void unsupportedParams(wl_resource *resource)
{
    wl_resource_post_error(resource,
                           WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
                           "only named primaries and transfer functions are supported");
}

void setMaxCll(wl_client *, wl_resource *resource, uint32_t value)
{
    auto &params = *getUserDataAs<Params>(resource);
    if (params.maxCll)
        alreadySet(resource);
    else
        params.maxCll = value;
}

void setMaxFall(wl_client *, wl_resource *resource, uint32_t value)
{
    auto &params = *getUserDataAs<Params>(resource);
    if (params.maxFall)
        alreadySet(resource);
    else
        params.maxFall = value;
}

void makeDescription(wl_client *client, wl_resource *resource, uint32_t id)
{
    const auto &params = *getUserDataAs<Params>(resource);
    if (!params.primaries || !params.transfer) {
        wl_resource_post_error(resource,
                               WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET,
                               "named primaries and transfer function are both required");
        return;
    }

    const uint32_t maximum = *params.transfer == ColorTransfer::Pq ? 10000 : 80;
    const auto valid = [maximum](std::optional<uint32_t> n) {
        return !n || (*n > 0 && *n <= maximum);
    };
    if (!valid(params.maxCll) || !valid(params.maxFall)
        || (params.maxCll && params.maxFall && *params.maxFall > *params.maxCll)) {
        wl_resource_post_error(resource,
                               WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                               "invalid content light levels for the coding range");
        return;
    }

    // A valid but unsupported metadata combination fails gracefully. Do not
    // silently claim mastering or content light-level handling.
    if (params.maxCll || params.maxFall)
        sendDescription(client, id, std::nullopt, false);
    else
        sendDescription(client, id, ColorDescription {*params.primaries, *params.transfer}, false);
    wl_resource_destroy(resource);
}

const struct wp_image_description_creator_params_v1_interface paramsImplementation = {
    makeDescription,
    setNamedTransfer,
    [](wl_client *, wl_resource *r, uint32_t) { unsupportedParams(r); },
    setNamedPrimaries,
    [](wl_client *, wl_resource *r, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
       int32_t) { unsupportedParams(r); },
    [](wl_client *, wl_resource *r, uint32_t, uint32_t, uint32_t) { unsupportedParams(r); },
    [](wl_client *, wl_resource *r, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
       int32_t) { unsupportedParams(r); },
    [](wl_client *, wl_resource *r, uint32_t, uint32_t) { unsupportedParams(r); },
    setMaxCll,
    setMaxFall,
};

void getParams(wl_client *client, wl_resource *, uint32_t id)
{
    auto *resource = wl_resource_create(
            client, &wp_image_description_creator_params_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    setImplementation(resource, &paramsImplementation, std::make_unique<Params>());
}

void unsupportedCreator(wl_client *, wl_resource *resource, uint32_t)
{
    wl_resource_post_error(resource, WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
                           "only parametric color descriptions are supported");
}

const struct wp_color_manager_v1_interface managerImplementation = {
    destroy, getOutput, getSurface, getFeedback, unsupportedCreator, getParams, unsupportedCreator,
};

void bind(wl_client *client, void *, uint32_t, uint32_t id)
{
    // Version 1 works with the 1.41+ XML and remains interoperable with
    // releases carrying newer interface revisions.
    auto *resource = wl_resource_create(client, &wp_color_manager_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &managerImplementation, nullptr, nullptr);
    wp_color_manager_v1_send_supported_intent(resource, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_color_manager_v1_send_supported_feature(resource, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
    wp_color_manager_v1_send_supported_tf_named(resource, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    wp_color_manager_v1_send_supported_tf_named(resource, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    wp_color_manager_v1_send_supported_primaries_named(resource, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
    wp_color_manager_v1_send_supported_primaries_named(resource, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    wp_color_manager_v1_send_done(resource);
}

} // namespace

void notifyPreferredOutputColor(wl_display *display)
{
    const ColorDescription color = preferredOutputColor(display);
    const uint32_t record = identity(color);
    if (!record)
        return;
    for (auto *feedback : feedbacks()) {
        if (feedback->display == display && *feedback->surface && feedback->preferred != color) {
            feedback->preferred = color;
            wp_color_management_surface_feedback_v1_send_preferred_changed(feedback->resource,
                                                                           record);
        }
    }
}

bool colorManagementProtocolAvailable() { return true; }

wl_global *createColorManagerGlobal(wl_display *display)
{
    return wl_global_create(display, &wp_color_manager_v1_interface, 1, nullptr, bind);
}

} // namespace cutefish::wayland
#else
namespace cutefish::wayland {
void notifyPreferredOutputColor(wl_display *) {}
bool colorManagementProtocolAvailable() { return false; }
wl_global *createColorManagerGlobal(wl_display *) { return nullptr; }
} // namespace cutefish::wayland
#endif
