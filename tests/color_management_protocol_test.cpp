// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <sys/socket.h>
#include <thread>
#include <vector>

#include <color-management-v1-client-protocol.h>
#include <gtest/gtest.h>
#include <wayland-client.h>

#include "compositor/compositor.h"
#include "compositor/output.h"
#include "compositor/surface.h"
#include "scene/surface_node.h"
#include "wayland/protocols/color_management.h"
#include "wayland/protocols/wl_compositor.h"
#include "wayland/protocols/wl_output.h"
#include "wayland/protocols/wl_subcompositor.h"
#include "wayland/scoped_wl.h"

namespace cutefish::wayland {
namespace {

constexpr render::ColorDescription kSdr {};
constexpr render::ColorDescription kHdr {render::ColorPrimaries::Bt2020, render::ColorTransfer::Pq};

class ColorManagementProtocolTest : public testing::Test
{
protected:
    virtual bool windowsScRgb() const { return false; }

    void SetUp() override
    {
        server.reset(wl_display_create());
        ASSERT_TRUE(server);
        ASSERT_TRUE(createColorManagerGlobal(server.get(), windowsScRgb()));
        ASSERT_TRUE(createCompositorGlobal(server.get(), &compositor));
        ASSERT_TRUE(createSubcompositorGlobal(server.get()));
        outputModel.pixelSize = {1920, 1080};
        outputGlobal = createOutputGlobal(server.get(), &outputModel);
        ASSERT_TRUE(outputGlobal);

        int sockets[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets), 0);
        ASSERT_TRUE(wl_client_create(server.get(), sockets[0]));
        client = wl_display_connect_to_fd(sockets[1]);
        ASSERT_TRUE(client);

        registry = wl_display_get_registry(client);
        static const wl_registry_listener discover = {
            [](void *data, wl_registry *registry, uint32_t name, const char *interface,
               uint32_t version) {
                auto &self = *static_cast<ColorManagementProtocolTest *>(data);
                if (std::strcmp(interface, "wp_color_manager_v1") == 0) {
                    EXPECT_EQ(version, 1u);
                    self.manager = static_cast<wp_color_manager_v1 *>(
                            wl_registry_bind(registry, name, &wp_color_manager_v1_interface, 1));
                    self.observeManager();
                } else if (std::strcmp(interface, "wl_compositor") == 0) {
                    self.clientCompositor = static_cast<wl_compositor *>(
                            wl_registry_bind(registry, name, &wl_compositor_interface, 4));
                } else if (std::strcmp(interface, "wl_subcompositor") == 0) {
                    self.subcompositor = static_cast<wl_subcompositor *>(
                            wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
                } else if (std::strcmp(interface, "wp_color_representation_manager_v1") == 0) {
                    ADD_FAILURE() << "Unimplemented YUV interpretation must not be advertised";
                } else if (std::strcmp(interface, "wl_output") == 0) {
                    if (self.output) // movement feedback does not require binding every output
                        return;
                    self.output = static_cast<wl_output *>(
                            wl_registry_bind(registry, name, &wl_output_interface, 4));
                    self.observeOutput();
                }
            },
            [](void *, wl_registry *, uint32_t) {},
        };
        wl_registry_add_listener(registry, &discover, this);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_TRUE(manager);
        ASSERT_TRUE(clientCompositor);
        ASSERT_TRUE(output);
        surface = wl_compositor_create_surface(clientCompositor);
        ASSERT_GE(roundtrip(), 0);
        ASSERT_TRUE(managerDone);
        ASSERT_EQ(compositor.surfaces().size(), 1u);
        model = compositor.surfaces().front();
    }

    void TearDown() override
    {
        if (!client)
            return;
        if (feedback)
            wp_color_management_surface_feedback_v1_destroy(feedback);
        if (surfaceColor)
            wp_color_management_surface_v1_destroy(surfaceColor);
        if (colorOutput)
            wp_color_management_output_v1_destroy(colorOutput);
        if (surface)
            wl_surface_destroy(surface);
        if (output)
            wl_output_release(output);
        if (subcompositor)
            wl_subcompositor_destroy(subcompositor);
        if (clientCompositor)
            wl_compositor_destroy(clientCompositor);
        if (manager)
            wp_color_manager_v1_destroy(manager);
        if (registry)
            wl_registry_destroy(registry);
        wl_display_disconnect(client);
    }

    int roundtrip()
    {
        std::atomic<bool> done = false;
        int result = -1;
        std::thread worker([&] {
            result = wl_display_roundtrip(client);
            done = true;
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            wl_event_loop_dispatch(wl_display_get_event_loop(server.get()), 1);
            wl_display_flush_clients(server.get());
        }
        if (!done)
            shutdown(wl_display_get_fd(client), SHUT_RDWR);
        worker.join();
        return result;
    }

    void observeManager()
    {
        static const wp_color_manager_v1_listener listener = {
            [](void *data, wp_color_manager_v1 *, uint32_t value) {
                static_cast<ColorManagementProtocolTest *>(data)->intents.push_back(value);
            },
            [](void *data, wp_color_manager_v1 *, uint32_t value) {
                static_cast<ColorManagementProtocolTest *>(data)->features.push_back(value);
            },
            [](void *data, wp_color_manager_v1 *, uint32_t value) {
                static_cast<ColorManagementProtocolTest *>(data)->transfers.push_back(value);
            },
            [](void *data, wp_color_manager_v1 *, uint32_t value) {
                static_cast<ColorManagementProtocolTest *>(data)->primaries.push_back(value);
            },
            [](void *data, wp_color_manager_v1 *) {
                static_cast<ColorManagementProtocolTest *>(data)->managerDone = true;
            },
        };
        wp_color_manager_v1_add_listener(manager, &listener, this);
    }

    void observeOutput()
    {
        static const wl_output_listener listener = {
            [](void *, wl_output *, int32_t, int32_t, int32_t, int32_t, int32_t, const char *,
               const char *, int32_t) {},
            [](void *, wl_output *, uint32_t, int32_t, int32_t, int32_t) {},
            [](void *data, wl_output *) {
                static_cast<ColorManagementProtocolTest *>(data)->outputEvents.push_back("done");
            },
            [](void *, wl_output *, int32_t) {},
            [](void *, wl_output *, const char *) {},
            [](void *, wl_output *, const char *) {},
        };
        wl_output_add_listener(output, &listener, this);
    }

    void bindOutputAndFeedback()
    {
        colorOutput = wp_color_manager_v1_get_output(manager, output);
        static const wp_color_management_output_v1_listener outputListener = {
            [](void *data, wp_color_management_output_v1 *) {
                static_cast<ColorManagementProtocolTest *>(data)->outputEvents.push_back("color");
            },
        };
        wp_color_management_output_v1_add_listener(colorOutput, &outputListener, this);
        feedback = wp_color_manager_v1_get_surface_feedback(manager, surface);
        static const wp_color_management_surface_feedback_v1_listener feedbackListener = {
            [](void *data, wp_color_management_surface_feedback_v1 *, uint32_t id) {
                static_cast<ColorManagementProtocolTest *>(data)->preferredChanges.push_back(id);
            },
        };
        wp_color_management_surface_feedback_v1_add_listener(feedback, &feedbackListener, this);
    }

    struct Result {
        uint32_t id = 0;
        bool failed = false;
        uint32_t cause = 0;
    };

    void observeImage(wp_image_description_v1 *image, Result &result)
    {
        static const wp_image_description_v1_listener listener = {
            [](void *data, wp_image_description_v1 *, uint32_t cause, const char *) {
                static_cast<Result *>(data)->failed = true;
                static_cast<Result *>(data)->cause = cause;
            },
            [](void *data, wp_image_description_v1 *, uint32_t identity) {
                static_cast<Result *>(data)->id = identity;
            },
        };
        wp_image_description_v1_add_listener(image, &listener, &result);
    }

    wp_image_description_v1 *description(uint32_t primary, uint32_t transfer,
                                         uint32_t maxCll = 0, uint32_t maxFall = 0)
    {
        auto *params = wp_color_manager_v1_create_parametric_creator(manager);
        wp_image_description_creator_params_v1_set_primaries_named(
                params, primary);
        wp_image_description_creator_params_v1_set_tf_named(
                params, transfer);
        if (maxCll)
            wp_image_description_creator_params_v1_set_max_cll(params, maxCll);
        if (maxFall)
            wp_image_description_creator_params_v1_set_max_fall(params, maxFall);
        return wp_image_description_creator_params_v1_create(params);
    }

    wp_image_description_v1 *powerDescription(uint32_t e)
    {
        auto *params = wp_color_manager_v1_create_parametric_creator(manager);
        wp_image_description_creator_params_v1_set_tf_power(params, e);
        wp_image_description_creator_params_v1_set_primaries_named(params, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
        return wp_image_description_creator_params_v1_create(params);
    }

    wp_image_description_v1 *makePqDescription()
    {
        return description(WP_COLOR_MANAGER_V1_PRIMARIES_BT2020,
                           WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    }

    scene::Node surfaces {"client surfaces"};
    compositor::Compositor compositor {&surfaces};
    compositor::Output outputModel;
    compositor::Surface *model = nullptr;
    ScopedWlDisplay server;
    wl_global *outputGlobal = nullptr;
    wl_display *client = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *clientCompositor = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wl_surface *surface = nullptr;
    wl_output *output = nullptr;
    wp_color_manager_v1 *manager = nullptr;
    wp_color_management_output_v1 *colorOutput = nullptr;
    wp_color_management_surface_v1 *surfaceColor = nullptr;
    wp_color_management_surface_feedback_v1 *feedback = nullptr;
    bool managerDone = false;
    std::vector<uint32_t> intents, features, transfers, primaries, preferredChanges;
    std::vector<std::string> outputEvents;
};

TEST_F(ColorManagementProtocolTest, AdvertisesOnlyImplementedNamedEncodings)
{
    EXPECT_EQ(intents, std::vector<uint32_t> {WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL});
    EXPECT_EQ(features, (std::vector<uint32_t> {WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC,
                                                WP_COLOR_MANAGER_V1_FEATURE_SET_TF_POWER}));
    EXPECT_EQ(transfers, (std::vector<uint32_t> {WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR}));
    EXPECT_EQ(primaries, (std::vector<uint32_t> {WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
                                                WP_COLOR_MANAGER_V1_PRIMARIES_BT2020,
                                                WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3,
                                                WP_COLOR_MANAGER_V1_PRIMARIES_DCI_P3}));
    EXPECT_EQ(model->colorDescription(), kSdr);
}

TEST_F(ColorManagementProtocolTest, PowerDescriptionsPreservePrecisionIdentityAndCommitSemantics)
{
    surfaceColor = wp_color_manager_v1_get_surface(manager, surface);
    const uint32_t exponents[] = {10000, 22345, 22345, 22346, 100000};
    Result result[5];
    wp_image_description_v1 *images[5];
    for (int i = 0; i < 5; ++i) {
        images[i] = powerDescription(exponents[i]);
        observeImage(images[i], result[i]);
    }
    ASSERT_GE(roundtrip(), 0);
    for (const auto &r : result) ASSERT_NE(r.id, 0u);
    EXPECT_EQ(result[1].id, result[2].id);
    EXPECT_NE(result[1].id, result[3].id);
    EXPECT_NE(result[0].id, result[4].id);
    wp_color_management_surface_v1_set_image_description(surfaceColor, images[1],
            WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    for (auto *image : images) wp_image_description_v1_destroy(image);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->colorDescription(), kSdr);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->colorDescription().transfer, render::ColorTransfer::Power);
    EXPECT_EQ(model->colorDescription().powerExponentE4, 22345u);
}

class InvalidPowerExponentTest : public ColorManagementProtocolTest,
                                 public testing::WithParamInterface<uint32_t> {};
TEST_P(InvalidPowerExponentTest, RejectsInvalidExponent)
{
    auto *params = wp_color_manager_v1_create_parametric_creator(manager);
    wp_image_description_creator_params_v1_set_tf_power(params, GetParam());
    EXPECT_LT(roundtrip(), 0);
    EXPECT_EQ(wl_display_get_protocol_error(client, nullptr, nullptr),
              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF);
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(params));
}
INSTANTIATE_TEST_SUITE_P(Bounds, InvalidPowerExponentTest, testing::Values(0u, 9999u, 100001u));

class DuplicateTransferTest : public ColorManagementProtocolTest,
                              public testing::WithParamInterface<bool> {};
TEST_P(DuplicateTransferTest, NamedAndPowerShareOneSlot)
{
    auto *params = wp_color_manager_v1_create_parametric_creator(manager);
    if (GetParam()) wp_image_description_creator_params_v1_set_tf_power(params, 22000);
    wp_image_description_creator_params_v1_set_tf_named(params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
    if (!GetParam()) wp_image_description_creator_params_v1_set_tf_power(params, 22000);
    EXPECT_LT(roundtrip(), 0);
    EXPECT_EQ(wl_display_get_protocol_error(client, nullptr, nullptr),
              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET);
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(params));
}
INSTANTIATE_TEST_SUITE_P(BothOrders, DuplicateTransferTest, testing::Bool());

TEST_F(ColorManagementProtocolTest, UnrepresentableOutputSnapshotFailsWithoutDisconnect)
{
    bindOutputAndFeedback();
    // No wire representation for this internal curve with its clamped domain.
    outputModel.colorDescription.transfer = render::ColorTransfer::Gamma26;
    updateOutputGlobal(outputGlobal, &outputModel);
    auto *image = wp_color_management_output_v1_get_image_description(colorOutput);
    Result result;
    observeImage(image, result);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(result.failed);
    EXPECT_EQ(result.cause, WP_IMAGE_DESCRIPTION_V1_CAUSE_LOW_VERSION);
    EXPECT_EQ(result.id, 0u);
    wp_image_description_v1_destroy(image);
    outputModel.colorDescription = kSdr;
    updateOutputGlobal(outputGlobal, &outputModel);
    auto *sdr = wp_color_management_output_v1_get_image_description(colorOutput);
    Result recovered;
    observeImage(sdr, recovered);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_NE(recovered.id, 0u);
    wp_image_description_v1_destroy(sdr);
}

TEST_F(ColorManagementProtocolTest, PqDescriptionIsCopiedAndOnlyAppliedOnSurfaceCommit)
{
    surfaceColor = wp_color_manager_v1_get_surface(manager, surface);
    Result tagged;
    auto *image = makePqDescription();
    observeImage(image, tagged);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(tagged.id, 0u);
    EXPECT_FALSE(tagged.failed);
    wp_color_management_surface_v1_set_image_description(
            surfaceColor, image, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_image_description_v1_destroy(image);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->colorDescription(), kSdr);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->colorDescription(), kHdr);

    wp_color_management_surface_v1_destroy(surfaceColor);
    surfaceColor = nullptr;
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->colorDescription(), kHdr);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->colorDescription(), kSdr);
}

TEST_F(ColorManagementProtocolTest, OutputChangesBeforeDoneAndDescriptionsAreSnapshots)
{
    bindOutputAndFeedback();
    Result previous;
    auto *old = wp_color_management_output_v1_get_image_description(colorOutput);
    observeImage(old, previous);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(previous.id, 0u);
    outputEvents.clear();

    outputModel.colorDescription = kHdr;
    updateOutputGlobal(outputGlobal, &outputModel);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(outputEvents, (std::vector<std::string> {"color", "done"}));
    ASSERT_EQ(preferredChanges.size(), 1u);

    Result current;
    auto *snapshot = wp_color_management_output_v1_get_image_description(colorOutput);
    observeImage(snapshot, current);
    wl_output_release(output);
    output = nullptr;
    Result preferred;
    auto *preference = wp_color_management_surface_feedback_v1_get_preferred(feedback);
    observeImage(preference, preferred);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(current.id, preferredChanges.front());
    EXPECT_EQ(current.id, preferred.id);
    EXPECT_NE(previous.id, current.id);

    Result rebound;
    auto *newSnapshot = wp_color_management_output_v1_get_image_description(colorOutput);
    observeImage(newSnapshot, rebound);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_FALSE(rebound.failed);
    EXPECT_EQ(current.id, rebound.id);
    wp_image_description_v1_destroy(old);
    wp_image_description_v1_destroy(snapshot);
    wp_image_description_v1_destroy(preference);
    wp_image_description_v1_destroy(newSnapshot);
}

TEST_F(ColorManagementProtocolTest, PreferredEncodingTracksTheLargestVisibleOutputEvenIfUnbound)
{
    bindOutputAndFeedback();
    compositor::Output right = outputModel;
    right.name = "HDR";
    right.position = {1920, 0};
    right.colorDescription = kHdr;
    ASSERT_TRUE(createOutputGlobal(server.get(), &right));
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(model->node());
    model->node()->setVisible(true);
    auto move = [&](int x) {
        model->node()->setGeometry({x, 0, 200, 100});
        updateOutputMembership(outputGlobal, {model->lifetimeToken()});
        EXPECT_GE(roundtrip(), 0);
    };
    auto preferredId = [&] {
        Result result;
        auto *record = wp_color_management_surface_feedback_v1_get_preferred_parametric(feedback);
        observeImage(record, result);
        EXPECT_GE(roundtrip(), 0);
        wp_image_description_v1_destroy(record);
        return result.id;
    };
    move(1500);
    const auto sdr = preferredId();
    ASSERT_NE(sdr, 0u);
    move(1920);
    const auto hdr = preferredId();
    EXPECT_NE(hdr, sdr);
    ASSERT_FALSE(preferredChanges.empty());
    EXPECT_EQ(preferredChanges.back(), hdr);
    move(1840); // 80 logical pixels on SDR, 120 on HDR
    EXPECT_EQ(preferredId(), hdr);
    const size_t before = preferredChanges.size();
    move(1820); // equal overlap, deterministic SDR across the seam
    EXPECT_EQ(preferredId(), sdr);
    EXPECT_EQ(preferredChanges.size(), before + 1);
    move(1500);
    EXPECT_EQ(preferredChanges.size(), before + 1);
}

TEST_F(ColorManagementProtocolTest, MixedPeakHdrMirrorsDoNotSuggestSdr)
{
    outputModel.colorDescription = kHdr;
    outputModel.colorDescription.masteringMax = 500;
    updateOutputGlobal(outputGlobal, &outputModel);
    compositor::Output mirror = outputModel;
    mirror.colorDescription.masteringMax = 1000;
    ASSERT_TRUE(createOutputGlobal(server.get(), &mirror));
    bindOutputAndFeedback();
    ASSERT_TRUE(model->node());
    model->node()->setVisible(true);
    model->node()->setGeometry({20,30,200,100});
    updateOutputMembership(outputGlobal, {model->lifetimeToken()});
    auto *local = wp_color_management_output_v1_get_image_description(colorOutput);
    auto *hint = wp_color_management_surface_feedback_v1_get_preferred_parametric(feedback);
    Result l,h;
    observeImage(local,l); observeImage(hint,h);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(l.id, 0u);
    EXPECT_EQ(l.id, h.id);
    wp_image_description_v1_destroy(local);
    wp_image_description_v1_destroy(hint);
}

TEST_F(ColorManagementProtocolTest, ContentLightLevelsRemainAssociatedWithEachImageRecord)
{
    surfaceColor = wp_color_manager_v1_get_surface(manager, surface);
    auto make = [&](uint32_t fall) {
        return description(WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3,
                           WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG, 800, fall);
    };
    auto *a = make(200), *b = make(250), *c = make(200);
    Result first, second, same;
    observeImage(a, first); observeImage(b, second); observeImage(c, same);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(first.id, 0u);
    ASSERT_NE(second.id, 0u);
    EXPECT_NE(first.id, second.id);
    EXPECT_EQ(first.id, same.id);
    wp_color_management_surface_v1_set_image_description(surfaceColor, b,
            WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_image_description_v1_destroy(a);
    wp_image_description_v1_destroy(b);
    wp_image_description_v1_destroy(c);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->colorDescription(),
              (render::ColorDescription{render::ColorPrimaries::DisplayP3,
                                        render::ColorTransfer::Hlg, 800, 250}));
}

TEST_F(ColorManagementProtocolTest, SynchronizedChildColorWaitsForParent)
{
    auto *child = wl_compositor_create_surface(clientCompositor);
    auto *role = wl_subcompositor_get_subsurface(subcompositor, child, surface);
    auto *color = wp_color_manager_v1_get_surface(manager, child);
    auto *image = description(WP_COLOR_MANAGER_V1_PRIMARIES_DCI_P3,
                              WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886);
    Result imageResult;
    observeImage(image, imageResult);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(imageResult.id, 0u);
    ASSERT_EQ(compositor.surfaces().size(), 2u);
    auto *childModel = compositor.surfaces()[1];
    wp_color_management_surface_v1_set_image_description(color, image,
            WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_image_description_v1_destroy(image);
    wl_surface_commit(child);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(childModel->colorDescription(), kSdr);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(childModel->colorDescription(), (render::ColorDescription{
            render::ColorPrimaries::DciP3, render::ColorTransfer::Bt1886}));
    wp_color_management_surface_v1_destroy(color);
    wl_subsurface_destroy(role);
    wl_surface_destroy(child);
}

TEST_F(ColorManagementProtocolTest, OutputInfoSeparatesPqCodingRangeFromTargetPeak)
{
    outputModel.colorDescription = kHdr;
    outputModel.colorDescription.masteringMax = 650;
    updateOutputGlobal(outputGlobal, &outputModel);
    bindOutputAndFeedback();
    auto *image = wp_color_management_output_v1_get_image_description(colorOutput);
    Result ready;
    observeImage(image, ready);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(ready.id, 0u);
    struct Info { bool done = false; uint32_t coding = 0, ref = 0, target = 0, exponent = 0; } received;
    auto *info = wp_image_description_v1_get_information(image);
    static const wp_image_description_info_v1_listener infoListener {
        .done = [](void *x, wp_image_description_info_v1 *i) {
            static_cast<Info *>(x)->done = true;
            wp_image_description_info_v1_destroy(i);
        },
        .icc_file = nullptr,
        .primaries = [](void *, wp_image_description_info_v1 *, int32_t,int32_t,int32_t,int32_t,
                        int32_t,int32_t,int32_t,int32_t) {},
        .primaries_named = [](void *, wp_image_description_info_v1 *, uint32_t) {},
        .tf_power = [](void *x, wp_image_description_info_v1 *, uint32_t exponent) {
            static_cast<Info *>(x)->exponent = exponent;
        },
        .tf_named = [](void *, wp_image_description_info_v1 *, uint32_t) {},
        .luminances = [](void *x, wp_image_description_info_v1 *, uint32_t, uint32_t max, uint32_t ref) {
            static_cast<Info *>(x)->coding = max;
            static_cast<Info *>(x)->ref = ref;
        },
        .target_primaries = [](void *, wp_image_description_info_v1 *, int32_t,int32_t,int32_t,int32_t,
                               int32_t,int32_t,int32_t,int32_t) {},
        .target_luminance = [](void *x, wp_image_description_info_v1 *, uint32_t, uint32_t max) {
            static_cast<Info *>(x)->target = max;
        },
        .target_max_cll = nullptr,
        .target_max_fall = nullptr,
    };
    wp_image_description_info_v1_add_listener(info, &infoListener, &received);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(received.done);
    EXPECT_EQ(received.coding, 10000u);
    EXPECT_EQ(received.ref, 203u);
    EXPECT_EQ(received.target, 650u);

    // Changing only paper white must update the recommendation and its identity.
    outputEvents.clear();
    preferredChanges.clear();
    outputModel.colorDescription.referenceWhite = 300;
    updateOutputGlobal(outputGlobal, &outputModel);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(outputEvents, (std::vector<std::string>{"color", "done"}));
    ASSERT_EQ(preferredChanges.size(), 1u);
    auto *preferred = wp_color_management_surface_feedback_v1_get_preferred(feedback);
    Result changed;
    observeImage(preferred, changed);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(changed.id, 0u);
    EXPECT_NE(changed.id, ready.id);
    EXPECT_EQ(preferredChanges.back(), changed.id);
    Info updated;
    auto *newInfo = wp_image_description_v1_get_information(preferred);
    wp_image_description_info_v1_add_listener(newInfo, &infoListener, &updated);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(updated.done);
    EXPECT_EQ(updated.coding, 10000u);
    EXPECT_EQ(updated.ref, 300u);
    EXPECT_EQ(updated.target, 650u);

    // Image info and preferred-parametric are usable for an exact power curve.
    auto original = outputModel.colorDescription;
    outputModel.colorDescription = {render::ColorPrimaries::DisplayP3, render::ColorTransfer::Power};
    outputModel.colorDescription.powerExponentE4 = 21999;
    updateOutputGlobal(outputGlobal, &outputModel);
    auto *power = wp_color_management_surface_feedback_v1_get_preferred_parametric(feedback);
    Result powerReady;
    observeImage(power, powerReady);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(powerReady.id, 0u);
    Info powerInfo;
    auto *exactInfo = wp_image_description_v1_get_information(power);
    wp_image_description_info_v1_add_listener(exactInfo, &infoListener, &powerInfo);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(powerInfo.done);
    EXPECT_EQ(powerInfo.exponent, 21999u);
    EXPECT_EQ(powerInfo.ref, 80u);
    EXPECT_EQ(powerInfo.coding, 80u);
    const auto powerA = outputModel.colorDescription;
    auto powerB = powerA;
    powerB.powerExponentE4 = 22000;
    EXPECT_EQ(render::commonOutputEncoding(powerA, powerB), kSdr);
    wp_image_description_v1_destroy(power);

    const auto high = original;
    auto low = high;
    low.referenceWhite = 140;
    low.masteringMax = 1000;
    const auto mirror = render::commonOutputEncoding(high, low);
    EXPECT_EQ(mirror.masteringMax, 650u);
    EXPECT_EQ(mirror.referenceWhite, 140u);
    EXPECT_EQ(mirror, render::commonOutputEncoding(low, high));
    wp_image_description_v1_destroy(preferred);
    wp_image_description_v1_destroy(image);
}

TEST_F(ColorManagementProtocolTest, UnsupportedSdrHintsFailWithoutDisconnect)
{
    Result result;
    auto *image = description(WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
                              WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22, 70, 20);
    observeImage(image, result);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(result.failed);
    EXPECT_EQ(result.id, 0u);
    wp_image_description_v1_destroy(image);
}

TEST_F(ColorManagementProtocolTest, RefusesImpossibleContentLightLevels)
{
    auto *image = description(WP_COLOR_MANAGER_V1_PRIMARIES_BT2020,
                              WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ, 200, 250);
    EXPECT_LT(roundtrip(), 0);
    EXPECT_EQ(wl_display_get_protocol_error(client, nullptr, nullptr),
              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE);
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(image));
}

class FloatInputColorProtocolTest : public ColorManagementProtocolTest {
    bool windowsScRgb() const override { return true; }
};

TEST_F(FloatInputColorProtocolTest, ScRgbOnlyWithExplicitFloatingInputSupport)
{
    ASSERT_NE(std::ranges::find(features, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB), features.end());
    surfaceColor = wp_color_manager_v1_get_surface(manager, surface);
    auto *image = wp_color_manager_v1_create_windows_scrgb(manager);
    Result result;
    observeImage(image, result);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_NE(result.id, 0u);
    wp_color_management_surface_v1_set_image_description(surfaceColor, image,
            WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_image_description_v1_destroy(image);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(model->colorDescription(), (render::ColorDescription{
            render::ColorPrimaries::Srgb, render::ColorTransfer::Scrgb}));
}

} // namespace
} // namespace cutefish::wayland
