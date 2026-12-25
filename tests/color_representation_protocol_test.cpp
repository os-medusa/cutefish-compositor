// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.
#include <atomic>
#include <chrono>
#include <cstring>
#include <sys/socket.h>
#include <thread>
#include <vector>

#include <color-representation-v1-client-protocol.h>
#include <drm_fourcc.h>
#include <gtest/gtest.h>
#include <wayland-client.h>

#include "compositor/compositor.h"
#include "compositor/surface.h"
#include "scene/surface_node.h"
#include "shm_test_util.h"
#include "wayland/protocols/color_representation.h"
#include "wayland/protocols/wl_compositor.h"
#include "wayland/protocols/wl_subcompositor.h"
#include "wayland/protocols/wl_shm.h"
#include "wayland/scoped_wl.h"

namespace cutefish::wayland {
namespace {

using M = render::AlphaMode;

TEST(ColorRepresentationGate, WithholdsGlobalForAnyNonRgbLayout)
{
    EXPECT_TRUE(colorRepresentationSupportsFormats({}));
    EXPECT_TRUE(colorRepresentationSupportsFormats({{DRM_FORMAT_ARGB8888,{0}},
                                                     {DRM_FORMAT_ABGR2101010,{0}}}));
    EXPECT_FALSE(colorRepresentationSupportsFormats({{DRM_FORMAT_ARGB8888,{0}},
                                                      {DRM_FORMAT_NV12,{0}}}));
    EXPECT_FALSE(colorRepresentationSupportsFormats({{DRM_FORMAT_P010,{0}}}));
    EXPECT_FALSE(colorRepresentationSupportsFormats({{0xffffffffu,{0}}}));
    ScopedWlDisplay display(wl_display_create());
    ASSERT_TRUE(display);
    EXPECT_EQ(createColorRepresentationGlobal(display.get(),{{DRM_FORMAT_NV12,{0}}}),nullptr);
}

class ColorRepresentationTest : public testing::Test {
protected:
    scene::Node root{"test"};
    compositor::Compositor compositor{&root};
    ScopedWlDisplay server;
    wl_display *client = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositorProxy = nullptr;
    wl_subcompositor *subcompositor = nullptr;
    wl_shm *shm = nullptr;
    wl_surface *surface = nullptr;
    wp_color_representation_manager_v1 *manager = nullptr;
    wp_color_representation_surface_v1 *representation = nullptr;
    std::vector<uint32_t> modes;
    std::vector<std::pair<uint32_t,uint32_t>> pairs;
    bool done = false;

    void SetUp() override
    {
        server.reset(wl_display_create());
        ASSERT_TRUE(server);
        ASSERT_TRUE(createColorRepresentationGlobal(server.get(), {})); // RGB-only SHM fixture.
        ASSERT_TRUE(createCompositorGlobal(server.get(), &compositor));
        ASSERT_TRUE(createSubcompositorGlobal(server.get()));
        ASSERT_TRUE(createShmGlobal(server.get(), &compositor));
        int sockets[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets),0);
        ASSERT_TRUE(wl_client_create(server.get(),sockets[0]));
        client = wl_display_connect_to_fd(sockets[1]);
        ASSERT_TRUE(client);
        registry = wl_display_get_registry(client);
        static const wl_registry_listener discover = {
            [](void *data,wl_registry *reg,uint32_t n,const char *name,uint32_t version) {
                auto &self=*static_cast<ColorRepresentationTest *>(data);
                if (!strcmp(name,"wp_color_representation_manager_v1")) {
                    EXPECT_EQ(version,1u);
                    self.manager=static_cast<wp_color_representation_manager_v1 *>(
                        wl_registry_bind(reg,n,&wp_color_representation_manager_v1_interface,1));
                    static const wp_color_representation_manager_v1_listener events{
                        [](void *d,wp_color_representation_manager_v1 *,uint32_t mode) {
                            static_cast<ColorRepresentationTest *>(d)->modes.push_back(mode);
                        },
                        [](void *d,wp_color_representation_manager_v1 *,uint32_t c,uint32_t r) {
                            static_cast<ColorRepresentationTest *>(d)->pairs.emplace_back(c,r);
                        },
                        [](void *d,wp_color_representation_manager_v1 *) {
                            static_cast<ColorRepresentationTest *>(d)->done=true;
                        },
                    };
                    wp_color_representation_manager_v1_add_listener(self.manager,&events,&self);
                } else if (!strcmp(name,"wl_compositor")) {
                    self.compositorProxy=static_cast<wl_compositor *>(wl_registry_bind(reg,n,&wl_compositor_interface,4));
                } else if (!strcmp(name,"wl_subcompositor")) {
                    self.subcompositor=static_cast<wl_subcompositor *>(wl_registry_bind(reg,n,&wl_subcompositor_interface,1));
                } else if (!strcmp(name,"wl_shm")) {
                    self.shm=static_cast<wl_shm *>(wl_registry_bind(reg,n,&wl_shm_interface,1));
                    static const wl_shm_listener listener{[](void *,wl_shm *,uint32_t){}};
                    wl_shm_add_listener(self.shm,&listener,&self);
                }
            },
            [](void *,wl_registry *,uint32_t) {},
        };
        wl_registry_add_listener(registry,&discover,this);
        ASSERT_GE(roundtrip(),0);
        ASSERT_TRUE(manager);
        ASSERT_TRUE(compositorProxy);
        ASSERT_TRUE(subcompositor);
        ASSERT_TRUE(shm);
        surface=wl_compositor_create_surface(compositorProxy);
        representation=wp_color_representation_manager_v1_get_surface(manager,surface);
        ASSERT_GE(roundtrip(),0);
        ASSERT_TRUE(done);
        ASSERT_EQ(compositor.surfaces().size(),1u);
    }

    void TearDown() override
    {
        if (!client) return;
        // Destroy proxies locally even when a deliberate protocol error disconnected.
        for (auto *proxy : {reinterpret_cast<wl_proxy *>(representation),
                           reinterpret_cast<wl_proxy *>(surface),
                           reinterpret_cast<wl_proxy *>(manager),
                           reinterpret_cast<wl_proxy *>(shm),
                           reinterpret_cast<wl_proxy *>(subcompositor),
                           reinterpret_cast<wl_proxy *>(compositorProxy),
                           reinterpret_cast<wl_proxy *>(registry)})
            if (proxy) wl_proxy_destroy(proxy);
        wl_display_disconnect(client);
        wl_display_destroy_clients(server.get());
    }

    int roundtrip()
    {
        std::atomic_bool finished = false;
        int result = -1;
        std::thread worker([&] { result = wl_display_roundtrip(client); finished = true; });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!finished && std::chrono::steady_clock::now() < deadline) {
            wl_event_loop_dispatch(wl_display_get_event_loop(server.get()),1);
            wl_display_flush_clients(server.get());
        }
        if (!finished) shutdown(wl_display_get_fd(client),SHUT_RDWR);
        worker.join();
        return result;
    }

    wl_buffer *makeBuffer()
    {
        int fd=testsupport::makeMemfd(4096);
        if (fd<0) return nullptr;
        auto *pool=wl_shm_create_pool(shm,fd,4096);
        close(fd);
        auto *buffer=wl_shm_pool_create_buffer(pool,0,8,8,32,WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        return buffer;
    }
};

TEST_F(ColorRepresentationTest, AdvertisesRgbIdentityAndThreeActualAlphaModes)
{
    EXPECT_EQ(modes,(std::vector<uint32_t>{0,1,2}));
    EXPECT_EQ(pairs,(std::vector<std::pair<uint32_t,uint32_t>>{{1,1}}));
}

TEST_F(ColorRepresentationTest, AlphaMetadataCommitsAndResetsWithDamageAndScanoutTag)
{
    auto *model=compositor.surfaces().front();
    auto *buffer=makeBuffer();
    ASSERT_TRUE(buffer);
    wl_surface_attach(surface,buffer,0,0);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(),0);
    ASSERT_EQ(model->alphaMode(),M::PremultipliedElectrical);
    ASSERT_FALSE(model->requiresManagedColor());
    wp_color_representation_surface_v1_set_alpha_mode(representation,2);
    ASSERT_GE(roundtrip(),0);
    EXPECT_EQ(model->alphaMode(),M::PremultipliedElectrical);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(),0);
    EXPECT_EQ(model->alphaMode(),M::Straight);
    EXPECT_TRUE(model->requiresManagedColor());
    EXPECT_TRUE(model->node()->hasNonDefaultColorDescription());
    EXPECT_FALSE(model->damageRegion().isEmpty());
    wp_color_representation_surface_v1_destroy(representation);
    representation=nullptr;
    ASSERT_GE(roundtrip(),0);
    EXPECT_EQ(model->alphaMode(),M::Straight);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(),0);
    EXPECT_EQ(model->alphaMode(),M::PremultipliedElectrical);
    EXPECT_FALSE(model->node()->hasNonDefaultColorDescription());
    wl_buffer_destroy(buffer);
}

TEST_F(ColorRepresentationTest, SynchronizedChildAlphaWaitsForParent)
{
    auto *child=wl_compositor_create_surface(compositorProxy);
    auto *role=wl_subcompositor_get_subsurface(subcompositor,child,surface);
    auto *childExt=wp_color_representation_manager_v1_get_surface(manager,child);
    wp_color_representation_surface_v1_set_alpha_mode(childExt,1);
    wl_surface_commit(child);
    ASSERT_GE(roundtrip(),0);
    ASSERT_EQ(compositor.surfaces().size(),2u);
    auto *model=compositor.surfaces().back();
    EXPECT_EQ(model->alphaMode(),M::PremultipliedElectrical);
    wl_surface_commit(surface);
    ASSERT_GE(roundtrip(),0);
    EXPECT_EQ(model->alphaMode(),M::PremultipliedOptical);
    wp_color_representation_surface_v1_destroy(childExt);
    wl_subsurface_destroy(role);
    wl_surface_destroy(child);
}

TEST_F(ColorRepresentationTest, ChromaLocationMayBePendingUntilAnRgbBufferIsCommitted)
{
    wp_color_representation_surface_v1_set_chroma_location(representation,2);
    wl_surface_commit(surface); // no contents is legal
    ASSERT_GE(roundtrip(),0);
    auto *buffer=makeBuffer();
    ASSERT_TRUE(buffer);
    wl_surface_attach(surface,buffer,0,0);
    ASSERT_GE(roundtrip(),0);
    wl_surface_commit(surface);
    EXPECT_LT(roundtrip(),0);
    EXPECT_EQ(wl_display_get_protocol_error(client,nullptr,nullptr),
              WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT);
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(buffer));
}

TEST_F(ColorRepresentationTest, IncompatibleChromaForPreviouslySubmittedChildBufferFails)
{
    auto *child=wl_compositor_create_surface(compositorProxy);
    auto *role=wl_subcompositor_get_subsurface(subcompositor,child,surface);
    auto *childExt=wp_color_representation_manager_v1_get_surface(manager,child);
    auto *buffer=makeBuffer();
    ASSERT_TRUE(buffer);
    wl_surface_attach(child,buffer,0,0);
    wl_surface_commit(child);
    ASSERT_GE(roundtrip(),0);
    wp_color_representation_surface_v1_set_chroma_location(childExt,2);
    wl_surface_commit(child); // previous buffer submitted, even if not visible yet
    EXPECT_LT(roundtrip(),0);
    EXPECT_EQ(wl_display_get_protocol_error(client,nullptr,nullptr),
              WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT);
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(childExt));
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(role));
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(child));
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(buffer));
}

TEST_F(ColorRepresentationTest, UnsupportedYuvCoefficientsRejected)
{
    wp_color_representation_surface_v1_set_coefficients_and_range(representation,2,2);
    EXPECT_LT(roundtrip(),0);
    EXPECT_EQ(wl_display_get_protocol_error(client,nullptr,nullptr),
              WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_COEFFICIENTS);
}

TEST_F(ColorRepresentationTest, UnknownAlphaRejected)
{
    wp_color_representation_surface_v1_set_alpha_mode(representation,99);
    EXPECT_LT(roundtrip(),0);
    EXPECT_EQ(wl_display_get_protocol_error(client,nullptr,nullptr),
              WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_ALPHA_MODE);
}

TEST_F(ColorRepresentationTest, ExtensionBecomesInertAfterSurfaceDestroy)
{
    wl_surface_destroy(surface);
    surface=nullptr;
    ASSERT_GE(roundtrip(),0);
    wp_color_representation_surface_v1_set_alpha_mode(representation,2);
    EXPECT_LT(roundtrip(),0);
    EXPECT_EQ(wl_display_get_protocol_error(client,nullptr,nullptr),
              WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_INERT);
}

TEST_F(ColorRepresentationTest, RejectsSecondRepresentation)
{
    auto *duplicate=wp_color_representation_manager_v1_get_surface(manager,surface);
    EXPECT_LT(roundtrip(),0);
    EXPECT_EQ(wl_display_get_protocol_error(client,nullptr,nullptr),
              WP_COLOR_REPRESENTATION_MANAGER_V1_ERROR_SURFACE_EXISTS);
    wl_proxy_destroy(reinterpret_cast<wl_proxy *>(duplicate));
}
} // namespace
} // namespace cutefish::wayland
