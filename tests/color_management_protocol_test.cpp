// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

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
#include "wayland/protocols/color_management.h"
#include "wayland/protocols/wl_compositor.h"
#include "wayland/protocols/wl_output.h"
#include "wayland/scoped_wl.h"

namespace cutefish::wayland {
namespace {

constexpr render::ColorDescription kSdr {};
constexpr render::ColorDescription kHdr {render::ColorPrimaries::Bt2020, render::ColorTransfer::Pq};

class ColorManagementProtocolTest : public testing::Test
{
protected:
    void SetUp() override
    {
        server.reset(wl_display_create());
        ASSERT_TRUE(server);
        ASSERT_TRUE(createColorManagerGlobal(server.get()));
        ASSERT_TRUE(createCompositorGlobal(server.get(), &compositor));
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
                } else if (std::strcmp(interface, "wl_output") == 0) {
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
    };

    void observeImage(wp_image_description_v1 *image, Result &result)
    {
        static const wp_image_description_v1_listener listener = {
            [](void *data, wp_image_description_v1 *, uint32_t, const char *) {
                static_cast<Result *>(data)->failed = true;
            },
            [](void *data, wp_image_description_v1 *, uint32_t identity) {
                static_cast<Result *>(data)->id = identity;
            },
        };
        wp_image_description_v1_add_listener(image, &listener, &result);
    }

    wp_image_description_v1 *makePqDescription()
    {
        auto *params = wp_color_manager_v1_create_parametric_creator(manager);
        wp_image_description_creator_params_v1_set_primaries_named(
                params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
        wp_image_description_creator_params_v1_set_tf_named(
                params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
        return wp_image_description_creator_params_v1_create(params);
    }

    compositor::Compositor compositor {nullptr};
    compositor::Output outputModel;
    compositor::Surface *model = nullptr;
    ScopedWlDisplay server;
    wl_global *outputGlobal = nullptr;
    wl_display *client = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *clientCompositor = nullptr;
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

TEST_F(ColorManagementProtocolTest, AdvertisesOnlyTheExperimentalNamedColorPath)
{
    EXPECT_EQ(intents, std::vector<uint32_t> {WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL});
    EXPECT_EQ(features, std::vector<uint32_t> {WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC});
    EXPECT_EQ(transfers, (std::vector<uint32_t> {WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB,
                                                WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ}));
    EXPECT_EQ(primaries, (std::vector<uint32_t> {WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
                                                WP_COLOR_MANAGER_V1_PRIMARIES_BT2020}));
    EXPECT_EQ(model->colorDescription(), kSdr);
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

} // namespace
} // namespace cutefish::wayland
