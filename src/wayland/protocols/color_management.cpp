// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/color_management.h"

#if defined(CUTEFISH_HAVE_COLOR_MANAGEMENT)
#include <color-management-v1-server-protocol.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <tuple>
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
// Inspect the scanner output rather than the package version: distributions
// may backport the XML. Newer XML is supported only up to the version we serve.
#ifdef WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION
constexpr uint32_t kManagerVersion = 2;
#else
constexpr uint32_t kManagerVersion = 1;
#endif
// Tables shared by request validation, capability advertisement and info.
// Gamma 2.6 is not ST 428, nor is generic relative linear Windows-scRGB.
struct Primaries {
    uint32_t wire;
    ColorPrimaries value;
    int32_t xy[8]; // R, G, B and white; x/y in millionths
};
constexpr Primaries primaries[] = {
    {WP_COLOR_MANAGER_V1_PRIMARIES_SRGB, ColorPrimaries::Srgb,
     {640000,330000,300000,600000,150000,60000,312700,329000}},
    {WP_COLOR_MANAGER_V1_PRIMARIES_BT2020, ColorPrimaries::Bt2020,
     {708000,292000,170000,797000,131000,46000,312700,329000}},
    {WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3, ColorPrimaries::DisplayP3,
     {680000,320000,265000,690000,150000,60000,312700,329000}},
    {WP_COLOR_MANAGER_V1_PRIMARIES_DCI_P3, ColorPrimaries::DciP3,
     {680000,320000,265000,690000,150000,60000,314000,351000}},
};
struct Transfer {
    uint32_t wire;
    ColorTransfer value;
    uint32_t minimum; // scaled by 10000, per wp_image_description_info_v1
    uint32_t maximum, reference;
};
constexpr Transfer transfers[] = {
    {WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB, ColorTransfer::Srgb, 2000,80,80},
    {WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ, ColorTransfer::Pq, 50,10000,203},
    {WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG, ColorTransfer::Hlg, 50,1000,203},
    {WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886, ColorTransfer::Bt1886, 100,100,100},
    {WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22, ColorTransfer::Gamma22, 2000,80,80},
    {WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR, ColorTransfer::Linear, 2000,80,80},
};

// All parameters, including independent content light levels, affect identity.
// Records with client-supplied parameters occupy storage only while referenced.
// The 32-bit v1 identity may be recycled once no resource uses that record.
using Key = std::tuple<ColorPrimaries, ColorTransfer, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>;
struct Record;
std::map<Key,std::weak_ptr<Record>> &records()
{
    static std::map<Key,std::weak_ptr<Record>> entries;
    return entries;
}
std::set<uint32_t> &liveIds()
{
    static std::set<uint32_t> ids;
    return ids;
}
// V1 allows recycling after all live copies go away. V2 does not. Do not
// derive the v2 identity from color parameters, v1 ids, or Wayland object ids.
uint64_t nextIdentity()
{
    static uint64_t next = (uint64_t{1} << 32) | 1;
    if (!next) // exhausted; never wrap back into the allocated range
        return 0;
    return next++;
}
struct Record {
    Key key;
    uint32_t id;
    uint64_t identity;
    Record(Key k, uint32_t i, uint64_t serial) : key(k), id(i), identity(serial) {}
    ~Record() { records().erase(key); liveIds().erase(id); }
};
std::shared_ptr<Record> recordFor(const ColorDescription &c)
{
    Key key{c.primaries, c.transfer, c.maxCll, c.maxFall, c.masteringMax, c.referenceWhite, c.powerExponentE4};
    if (auto found = records().find(key); found != records().end())
        if (auto record = found->second.lock())
            return record;
    // Plain named encodings keep stable small IDs even between requests.
    uint32_t id = 1 + 32 * uint32_t(c.primaries) + uint32_t(c.transfer);
    if (c.maxCll || c.maxFall || c.masteringMax || c.referenceWhite || c.powerExponentE4) {
        static uint32_t serial = 256;
        do {
            id = serial++;
            if (serial < 256) serial = 256;
        } while (liveIds().contains(id));
    }
    const auto identity = nextIdentity();
    if (!identity)
        return nullptr;
    auto record = std::make_shared<Record>(key, id, identity);
    liveIds().insert(id);
    records().emplace(key, record);
    return record;
}

void destroy(wl_client *, wl_resource *resource)
{
    wl_resource_destroy(resource);
}

struct Description {
    ColorDescription color;
    std::shared_ptr<Record> record;
    bool information;
};

// A parameterized power curve has the default primary luminances (0.2/80/80).
// No named transfer implies this curve: tf_power is the exact wire description.
constexpr Transfer powerDefaults {0, ColorTransfer::Power, 2000, 80, 80};
const Transfer *wireTransfer(const ColorDescription &c)
{
    if (c.transfer == ColorTransfer::Power && ColorDescription::validPowerExponent(c.powerExponentE4))
        return &powerDefaults;
    auto *t = std::ranges::find(transfers, c.transfer, &Transfer::value);
    return t == std::end(transfers) ? nullptr : t;
}

uint32_t transferName(const Transfer &transfer, [[maybe_unused]] int version)
{
#ifdef WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION
    // Our Srgb implementation inverts the IEC piecewise encoding function.
    // Never substitute a display gamma or advertise an ambiguous deprecated name.
    if (version >= 2 && transfer.value == ColorTransfer::Srgb)
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4;
#endif
    return transfer.wire;
}

void getInformation(wl_client *client, wl_resource *resource, uint32_t id)
{
    const auto &description = *getUserDataAs<Description>(resource);
    if (!description.record) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY,
                               "image description was not created");
        return;
    }
    if (!description.information) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION,
                               "client-created image descriptions do not support get_information");
        return;
    }

    auto *info = wl_resource_create(client, &wp_image_description_info_v1_interface,
                                    wl_resource_get_version(resource), id);
    if (!info) {
        wl_client_post_no_memory(client);
        return;
    }
    // Only images with information permission get here. Their transfer and
    // primaries were checked before ready; never invent unknown TFs.
    const auto *p = std::ranges::find(primaries, description.color.primaries, &Primaries::value);
    const auto *t = wireTransfer(description.color); // checked before ready
    const auto &xy = p->xy;
    wp_image_description_info_v1_send_primaries(
            info, xy[0],xy[1],xy[2],xy[3],xy[4],xy[5],xy[6],xy[7]);
    wp_image_description_info_v1_send_primaries_named(info, p->wire);
    if (t->value == ColorTransfer::Power)
        wp_image_description_info_v1_send_tf_power(info, description.color.powerExponentE4);
    else
        wp_image_description_info_v1_send_tf_named(info, transferName(*t, wl_resource_get_version(info)));
    const auto white = description.color.referenceWhite;
    wp_image_description_info_v1_send_luminances(info, t->minimum, t->maximum,
                                                white ? white : t->reference);
    wp_image_description_info_v1_send_target_primaries(
            info, xy[0],xy[1],xy[2],xy[3],xy[4],xy[5],xy[6],xy[7]);
    // Coding range (e.g. PQ 10000) and committed output target peak differ.
    const auto peak = description.color.masteringMax;
    wp_image_description_info_v1_send_target_luminance(info, t->minimum, peak ? peak : t->maximum);
    if (description.color.maxCll)
        wp_image_description_info_v1_send_target_max_cll(info, description.color.maxCll);
    if (description.color.maxFall)
        wp_image_description_info_v1_send_target_max_fall(info, description.color.maxFall);
    wp_image_description_info_v1_send_done(info);
    wl_resource_destroy(info);
}

const struct wp_image_description_v1_interface descriptionImplementation = {destroy,
                                                                            getInformation};

void sendDescription(wl_client *client, wl_resource *factory, uint32_t id,
                     std::optional<ColorDescription> color, bool information,
                     uint32_t cause = WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED,
                     std::shared_ptr<Record> record = {})
{
    auto *resource = wl_resource_create(client, &wp_image_description_v1_interface,
                                        wl_resource_get_version(factory), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    // get_information must succeed for every ready output/preferred object.
    // Do not disconnect a v1 client merely because the output moved to a
    // description this implementation cannot communicate at its bound version.
    if (color && information && (!wireTransfer(*color)
        || std::ranges::find(primaries, color->primaries, &Primaries::value) == std::end(primaries))) {
        color.reset();
        cause = WP_IMAGE_DESCRIPTION_V1_CAUSE_LOW_VERSION;
    }
    if (!color)
        record.reset();
    else if (!record)
        record = recordFor(*color);
    if (color && !record) {
        wl_client_post_no_memory(client);
        return;
    }
    setImplementation(resource, &descriptionImplementation,
                      std::make_unique<Description>(Description {color.value_or(kSdr),
                                                                record, information}));
    if (record) {
#ifdef WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION
        if (wl_resource_get_version(resource) >= 2)
            wp_image_description_v1_send_ready2(resource, uint32_t(record->identity >> 32),
                                                uint32_t(record->identity));
        else
#endif
            wp_image_description_v1_send_ready(resource, record->id);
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
        || !getUserDataAs<Description>(image)->record) {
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
    auto *resource = wl_resource_create(client, &wp_color_management_surface_v1_interface,
                                        wl_resource_get_version(manager), id);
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
        sendDescription(client, resource, id, std::nullopt, false, WP_IMAGE_DESCRIPTION_V1_CAUSE_NO_OUTPUT);
    else
        sendDescription(client, resource, id, output->description, true);
}

const struct wp_color_management_output_v1_interface colorOutputImplementation = {
    destroy, getOutputDescription,
};

void getOutput(wl_client *client, wl_resource *manager, uint32_t id, wl_resource *wireOutput)
{
    auto *resource = wl_resource_create(client, &wp_color_management_output_v1_interface,
                                        wl_resource_get_version(manager), id);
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
        , bounds(visibleSurfaceBounds(*this->surface))
        , preferred(preferredOutputColor(display, bounds))
        , record(recordFor(preferred))
    {
    }

    SurfaceToken surface;
    wl_display *display;
    wl_resource *resource;
    base::Rect bounds;
    ColorDescription preferred;
    std::shared_ptr<Record> record;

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
    sendDescription(client, resource, id, feedback.preferred, true);
}

const struct wp_color_management_surface_feedback_v1_interface feedbackImplementation = {
    destroy, getPreferred, getPreferred,
};

void getFeedback(wl_client *client, wl_resource *manager, uint32_t id, wl_resource *wireSurface)
{
    auto *surface = surfaceFromResource(wireSurface);
    if (!surface) {
        wl_client_post_implementation_error(client, "no live wl_surface");
        return;
    }
    auto *resource = wl_resource_create(
            client, &wp_color_management_surface_feedback_v1_interface, wl_resource_get_version(manager), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *display = wl_client_get_display(client);
    auto extension = std::make_unique<Feedback>(surface->lifetimeToken(), display, resource);
    if (!extension->record) {
        wl_client_post_no_memory(client);
        return;
    }
    feedbacks().push_back(extension.get());
    setImplementation(resource, &feedbackImplementation, std::move(extension));
}

struct Params {
    std::optional<ColorPrimaries> primaries;
    std::optional<ColorTransfer> transfer;
    uint32_t powerExponentE4 = 0;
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
    const auto *t = std::ranges::find_if(transfers, [&](const Transfer &entry) {
        return transferName(entry, wl_resource_get_version(resource)) == value;
    });
    if (t != std::end(transfers))
        params.transfer = t->value;
    else
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                               "transfer function is not supported");
}

void setTransferPower(wl_client *, wl_resource *resource, uint32_t exponent)
{
    auto &params = *getUserDataAs<Params>(resource);
    if (params.transfer)
        alreadySet(resource);
    else if (!ColorDescription::validPowerExponent(exponent))
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                               "power exponent is outside [1.0, 10.0]");
    else {
        params.transfer = ColorTransfer::Power;
        params.powerExponentE4 = exponent;
    }
}

void setNamedPrimaries(wl_client *, wl_resource *resource, uint32_t value)
{
    auto &params = *getUserDataAs<Params>(resource);
    if (params.primaries) {
        alreadySet(resource);
        return;
    }
    const auto *p = std::ranges::find(primaries, value, &Primaries::wire);
    if (p != std::end(primaries))
        params.primaries = p->value;
    else
        wl_resource_post_error(resource,
                               WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED,
                               "named primaries are not supported");
}

void unsupportedParams(wl_resource *resource)
{
    wl_resource_post_error(resource,
                           WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
                           "image description parameter is not supported");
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

    ColorDescription color{*params.primaries, *params.transfer, params.maxCll.value_or(0),
                           params.maxFall.value_or(0)};
    color.powerExponentE4 = params.powerExponentE4;
    // We do not advertise set_mastering_display_primaries or set_luminances;
    // hence the mastering range defaults to that of the transfer function.
    const auto &tf = *wireTransfer(color);
    const auto withinMastering = [&tf](std::optional<uint32_t> n) {
        return !n || (*n > tf.minimum / 10000 && *n <= tf.maximum);
    };
    if ((wl_resource_get_version(resource) == 1
         && (!withinMastering(params.maxCll) || !withinMastering(params.maxFall)))
        || (params.maxCll && params.maxFall && *params.maxFall > *params.maxCll)) {
        wl_resource_post_error(resource,
                               WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                               "invalid content light levels for the coding range");
        return;
    }

    // In v2 an explicit zero means no usable hint. A valid wire value can
    // still describe an encoding we cannot render; fail the image, not the
    // client connection. Never silently clamp one encoding into another.
    const bool hdr = color.transfer == ColorTransfer::Pq || color.transfer == ColorTransfer::Hlg;
    if ((!hdr && (color.maxCll || color.maxFall))
        || color.maxCll > tf.maximum || color.maxFall > tf.maximum) {
        sendDescription(client, resource, id, std::nullopt, false);
        wl_resource_destroy(resource);
        return;
    }
    sendDescription(client, resource, id, color, false);
    wl_resource_destroy(resource);
}

const struct wp_image_description_creator_params_v1_interface paramsImplementation = {
    makeDescription,
    setNamedTransfer,
    setTransferPower,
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

void getParams(wl_client *client, wl_resource *manager, uint32_t id)
{
    auto *resource = wl_resource_create(
            client, &wp_image_description_creator_params_v1_interface, wl_resource_get_version(manager), id);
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

void createWindowsScRgb(wl_client *client, wl_resource *resource, uint32_t id)
{
    if (!wl_resource_get_user_data(resource)) {
        unsupportedCreator(client, resource, id);
        return;
    }
    sendDescription(client, resource, id, ColorDescription{ColorPrimaries::Srgb, ColorTransfer::Scrgb}, false);
}

#ifdef WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION
const struct wp_image_description_reference_v1_interface referenceImplementation = {destroy};

void imageFromReference(wl_client *client, wl_resource *manager, uint32_t id, wl_resource *reference)
{
    // External protocol implementations must use the shared typed factory.
    // Identities are observation-only and must never act as lookup handles.
    if (!wl_resource_instance_of(reference, &wp_image_description_reference_v1_interface,
                                 &referenceImplementation)) {
        wl_client_post_implementation_error(client, "unrecognized image description reference");
        return;
    }
    const auto &desc = *getUserDataAs<Description>(reference);
    sendDescription(client, manager, id, desc.color, desc.information,
                    WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED, desc.record);
}
#endif

const struct wp_color_manager_v1_interface managerImplementation = {
    destroy, getOutput, getSurface, getFeedback, unsupportedCreator, getParams, createWindowsScRgb,
#ifdef WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION
    imageFromReference,
#endif
};

void bind(wl_client *client, void *capabilities, uint32_t version, uint32_t id)
{
    auto *resource = wl_resource_create(client, &wp_color_manager_v1_interface,
                                        std::min(version, kManagerVersion), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &managerImplementation, capabilities, nullptr);
    wp_color_manager_v1_send_supported_intent(resource, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_color_manager_v1_send_supported_feature(resource, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
    wp_color_manager_v1_send_supported_feature(resource, WP_COLOR_MANAGER_V1_FEATURE_SET_TF_POWER);
    if (capabilities)
        wp_color_manager_v1_send_supported_feature(resource, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB);
    for (auto &tf : transfers)
        wp_color_manager_v1_send_supported_tf_named(resource, transferName(tf, wl_resource_get_version(resource)));
    for (auto &p : primaries)
        wp_color_manager_v1_send_supported_primaries_named(resource, p.wire);
    wp_color_manager_v1_send_done(resource);
}

} // namespace

void notifyPreferredOutputColor(wl_display *display, bool geometryOnly)
{
    for (auto *feedback : feedbacks()) {
        if (feedback->display != display || !*feedback->surface)
            continue;
        // Membership updates run for each output. Unchanged geometry cannot
        // change overlap except on a topology/metrics update (geometryOnly=false).
        const auto bounds = visibleSurfaceBounds(*feedback->surface);
        if (geometryOnly && feedback->bounds == bounds)
            continue;
        feedback->bounds = bounds;
        const auto preferred = preferredOutputColor(display, bounds);
        if (feedback->preferred != preferred) {
            feedback->preferred = preferred;
            feedback->record = recordFor(preferred);
            if (!feedback->record) {
                wl_client_post_no_memory(wl_resource_get_client(feedback->resource));
                continue;
            }
#ifdef WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION
            if (wl_resource_get_version(feedback->resource) >= 2) {
                const auto identity = feedback->record->identity;
                wp_color_management_surface_feedback_v1_send_preferred_changed2(
                        feedback->resource, uint32_t(identity >> 32), uint32_t(identity));
                continue;
            }
#endif
            wp_color_management_surface_feedback_v1_send_preferred_changed(feedback->resource,
                                                                           feedback->record->id);
        }
    }
}

#ifdef WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION
wl_resource *createColorDescriptionReference(wl_client *client, uint32_t id,
                                             const ColorDescription &color, bool information)
{
    const auto *transfer = wireTransfer(color);
    const auto *primary = std::ranges::find(primaries, color.primaries, &Primaries::value);
    const bool hdr = color.transfer == ColorTransfer::Pq || color.transfer == ColorTransfer::Hlg;
    // The producer may grant information access, not new rendering abilities.
    // In particular this route must not bypass the feature gate for scRGB.
    if (!transfer || primary == std::end(primaries)
        || (color.transfer != ColorTransfer::Power && color.powerExponentE4)
        || (!hdr && (color.maxCll || color.maxFall))
        || color.maxCll > transfer->maximum || color.maxFall > transfer->maximum
        || (color.maxCll && color.maxFall > color.maxCll)) {
        wl_client_post_implementation_error(client, "producer supplied an unsupported color description");
        return nullptr;
    }
    auto record = recordFor(color);
    if (!record) {
        wl_client_post_no_memory(client);
        return nullptr;
    }
    // This interface is permanently frozen at v1, independently of the
    // consumer's negotiated wp_color_manager_v1 version.
    auto *resource = wl_resource_create(client, &wp_image_description_reference_v1_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return nullptr;
    }
    setImplementation(resource, &referenceImplementation,
                      std::make_unique<Description>(Description{color, std::move(record), information}));
    return resource;
}
#endif

bool colorManagementProtocolAvailable() { return true; }

wl_global *createColorManagerGlobal(wl_display *display, bool windowsScRgb)
{
    static char enabled; // immutable capability marker, lifetime of every global
    return wl_global_create(display, &wp_color_manager_v1_interface, kManagerVersion,
                            windowsScRgb ? &enabled : nullptr, bind);
}

} // namespace cutefish::wayland
#else
namespace cutefish::wayland {
void notifyPreferredOutputColor(wl_display *, bool) {}
bool colorManagementProtocolAvailable() { return false; }
wl_global *createColorManagerGlobal(wl_display *, bool) { return nullptr; }
} // namespace cutefish::wayland
#endif

#if !defined(CUTEFISH_HAVE_COLOR_MANAGEMENT) || !defined(WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION)
namespace cutefish::wayland {
wl_resource *createColorDescriptionReference(wl_client *, uint32_t, const render::ColorDescription &, bool)
{
    return nullptr;
}
} // namespace cutefish::wayland
#endif
