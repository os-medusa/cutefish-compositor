// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_mode_fallback_planner.h"
#include "backend/drm/drm_output.h"
#include "base/strings.h"
#include "egl_test_util.h"
#include "fake_drm_device.h"
#include "loop_test_util.h"
#include "presentation_wire_fixture.h"
#include "render/hdr_color.h"
#include "wayland/protocols/image_capture.h"
#include "wayland/server_util.h"
#include <GLES2/gl2.h>
#include "core/preferences.h"
#include "display/edid.h"
#include "render/icc_profile.h"
#include <filesystem>
#include <fstream>
#include "base/file.h"
#ifdef CUTEFISH_TEST_ICC
#include "icc_test_util.h"
#include "render/icc_display_pass.h"
#endif
#include <algorithm>
#include <array>
#include <cstdlib>
#include <drm_fourcc.h>
#include <ext-image-capture-source-v1-client-protocol.h>
#include <ext-image-copy-capture-v1-client-protocol.h>
#include <fcntl.h>
#include <gbm.h>
#include <optional>
#include <set>
#include <string>
#include <sys/eventfd.h>
#include <sys/mman.h>

#ifdef CUTEFISH_TEST_ICC
namespace cutefish::backend {
class DrmOutputTestAccess {
public:
    static bool invalidateIccCopy(DrmOutput &output)
    {
        auto *pass = output.m_iccPass.get();
        if (!pass || !pass->m_copy || pass->m_size.isEmpty())
            return false;
        // The managed output resolve must succeed first. Break only the
        // cached ICC copy destination, so its actual GLES copy fails.
        glDeleteTextures(1, &pass->m_copy);
        glGenTextures(1, &pass->m_copy);
        glBindTexture(GL_TEXTURE_2D, pass->m_copy);
        glBindTexture(GL_TEXTURE_2D, 0);
        return pass->m_copy && glGetError() == GL_NO_ERROR;
    }
};
}
#endif

namespace {
using Output = backend::DrmOutput;

std::vector<uint8_t> solidRgba(const base::Size &size, const std::array<uint8_t, 4> &color)
{
    std::vector<uint8_t> pixels;
    for (int64_t i = 0; i < size.area(); ++i)
        pixels.insert(pixels.end(), color.begin(), color.end());
    return pixels;
}

class ScanoutStorage : public render::ScanoutBuffer
{
public:
    explicit ScanoutStorage(base::Size size = {16, 16})
    {
        attributes.size = size;
        attributes.format = DRM_FORMAT_XRGB8888;
        attributes.modifier = DRM_FORMAT_MOD_LINEAR;
        attributes.planes.push_back({ScopedFd(testsupport::makeMemfd(1024)), 0, 64});
    }

    const render::DmaBufAttributes &scanoutAttributes() const override { return attributes; }

    void onScanoutAcquired() override { ++references; }

    void onScanoutReleased(render::SyncFence fence) override
    {
        --references;
        ++releases;
        retiredFence = std::move(fence);
    }

    render::DmaBufAttributes attributes;
    render::SyncFence retiredFence;
    int references = 0, releases = 0;
};

uint64_t propertyValue(const backend::AtomicRequest &request, uint32_t objectId,
                       uint32_t propertyId, bool *found = nullptr)
{
    if (found)
        *found = false;
    for (const backend::AtomicProperty &property : request.properties) {
        if (property.objectId == objectId && property.propertyId == propertyId) {
            if (found)
                *found = true;
            return property.value;
        }
    }
    return 0;
}

class DrmOutputTest : public PresentationProtocolTest
{
protected:
    cutefish::testing::FakeDrmDevice device;
    ScopedFd gbmFd;
    std::unique_ptr<gbm_device, decltype(&gbm_device_destroy)> gbmDevice {nullptr,
                                                                          gbm_device_destroy};

    struct NativeTarget {
        EGLSurface eglSurface;
        std::shared_ptr<gbm_surface> surface;
    };

    // Keep native windows alive until all EGL targets and locked buffers retire.
    std::vector<NativeTarget> nativeTargets;
    base::Size acquiredSize;
    std::unique_ptr<render::EglRenderer> egl;
    std::unique_ptr<Output> drm;
    std::vector<base::Subscription> outputSubscriptions;
    Output::Config initialConfig;
    std::vector<Output::FlipEvent> events;
    std::function<bool(const cutefish::testing::FakeDrmDevice::Commit &)> accept;
    bool active = true;
    ScopedFd outFence;
    std::chrono::steady_clock::duration clockOffset {};
    bool acquireFails = false;
    bool hasFreeBuffer = true;
    // The first pixel every acquired buffer must have; a grey, so the byte order does not matter.
    std::optional<uint8_t> checkPixel;
    // The first pixel of the last acquired buffer, red, green and blue, while asked for.
    bool recordPixel = false;
    std::array<uint8_t, 3> lastPixel {};
    int acquired = 0, released = 0, pacing = 0, prepared = 0;
    double scale = 1;
    std::shared_ptr<ScanoutStorage> storage;
    base::Subscription repaintNeeded;

    void SetUp() override
    {
        PresentationProtocolTest::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        const char *devicePath = getenv("CUTEFISH_TEST_DRM_DEVICE");
        if (!devicePath || !*devicePath) {
            egl = render::EglRendererTestAccess::create();
        } else {
            gbmFd.reset(open(devicePath, O_RDWR | O_CLOEXEC));
            ASSERT_TRUE(gbmFd.isValid());
            gbmDevice.reset(gbm_create_device(gbmFd.get()));
            ASSERT_TRUE(gbmDevice);
            egl = render::EglRenderer::create(gbmDevice.get(), DRM_FORMAT_XRGB8888);
        }
        ASSERT_TRUE(egl);
        Output::Config config;
        config.name = "injected-kms";
        config.connectorId = 3;
        config.crtcId = 7;
        config.crtcIndex = 0;
        config.planeId = 10;
        config.mode.hdisplay = config.mode.vdisplay = 16;
        config.mode.htotal = config.mode.vtotal = 20;
        config.mode.clock = 30;
        config.crtcProperties.insert("MODE_ID", 20, 0);
        config.crtcProperties.insert("ACTIVE", 21, 0);
        config.crtcProperties.insert("OUT_FENCE_PTR", 23, 0);
        config.crtcProperties.insert("CTM", 24, 0);
        config.connectorProperties.insert("CRTC_ID", 22, 0);
        backend::DrmPlane primary;
        primary.id = 10;
        primary.type = DRM_PLANE_TYPE_PRIMARY;
        primary.possibleCrtcs = 1;
        uint32_t property = 1;
        for (const auto &name : Output::requiredPlaneProperties())
            primary.properties.insert(name, property++, 0);
        primary.formats[DRM_FORMAT_XRGB8888] = {DRM_FORMAT_MOD_LINEAR};
        primary.properties.insert("zpos", 100, 0);
        config.planes.push_back(primary);
        primary.id = 11;
        primary.type = DRM_PLANE_TYPE_OVERLAY;
        primary.properties.insert("zpos", 100, 1);
        config.planes.push_back(primary);
        initialConfig = config;
        device.maxCursor = {};
        device.commitFilter = [&](const auto &commit) {
            if (accept && !accept(commit))
                return false;
            if (outFence.isValid()) {
                for (const auto &property : commit.request.properties)
                    if (property.objectId == 7 && property.propertyId == 23)
                        *reinterpret_cast<int *>(property.value) = dup(outFence.get());
            }
            if (commit.userData) {
                EXPECT_FALSE(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
                events.push_back(*static_cast<Output::FlipEvent *>(commit.userData));
            }
            return true;
        };
        drm = std::make_unique<Output>(
                &device, config,
                [&] {
                    return active;
                },
                true,
                [&] {
                    return std::chrono::steady_clock::now() + clockOffset;
                });
        auto target = createTarget({16, 16});
        ASSERT_TRUE(target);
        ASSERT_TRUE(drm->init(
                egl.get(), std::move(target),
                [&] {
                    return acquireBuffer();
                },
                [&](base::Size size) {
                    return createTarget(size);
                }, [this] { return hasFreeBuffer; }));
        output.pixelSize = {16, 16};
        scene.setSize({16, 16});
        drm->presentationOutput = output.presentation;
        drm->presentationSubmitted = [&](const auto &submission) {
            compositor.abandonUnsubmittedPresentation(base::Rect(drm->size()), submission);
        };
        repaintNeeded = compositor.repaintNeeded.connect([output = drm->weakPtr()](bool decoration) {
            if (output)
                output->scheduleFrame(decoration ? Output::Reason::Decoration
                                                 : Output::Reason::Surface);
        });
        outputSubscriptions.push_back(drm->frameDiscarded.connect([&](uint64_t frame) {
            compositor.frameDiscarded(frame);
        }));
        drm->setPrepareCallback([&](render::Renderer &renderer, uint64_t frame) {
            ++prepared;
            renderer.setOutputContext(
                    {output.name, base::Rect(drm->size()), drm->size(), 1, 0, frame});
            compositor.updateTextures(renderer);
            compositor.frameSubmitted(frame);
        });
        drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
            scene.render(renderer);
        });
        drm->setScanoutPlanner([&](const base::Size &size, size_t count) {
            return scene::proposeOverlays(*scene.root(), size, count, scale);
        });
        outputSubscriptions.push_back(drm->frameDrawn.connect([&](uint64_t frame, uint64_t) {
            compositor.frameDrawn(wayland::nowInMilliseconds(), frame);
        }));
        outputSubscriptions.push_back(drm->framePresented.connect([&](uint32_t, uint64_t) {
            ++pacing;
        }));
    }

    void TearDown() override
    {
        accept = {};
        repaintNeeded.reset();
        drm.reset();
        storage.reset();
        PresentationProtocolTest::TearDown();
        egl.reset();
        nativeTargets.clear();
    }

    std::unique_ptr<render::EglRenderTarget> createTarget(base::Size size)
    {
        if (gbmDevice) {
            auto surface = std::shared_ptr<gbm_surface>(
                    gbm_surface_create(gbmDevice.get(), size.width(), size.height(),
                                       DRM_FORMAT_XRGB8888,
                                       GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT),
                    gbm_surface_destroy);
            if (!surface)
                return nullptr;
            auto target = egl->createTarget(surface.get(), size);
            if (target)
                nativeTargets.push_back({target->eglSurface(), std::move(surface)});
            return target;
        }
        const EGLint attributes[] = {EGL_WIDTH, size.width(), EGL_HEIGHT, size.height(), EGL_NONE};
        auto surface = eglCreatePbufferSurface(egl->eglDisplay(), egl->eglConfig(), attributes);
        if (surface == EGL_NO_SURFACE)
            return nullptr;
        return std::make_unique<render::EglRenderTarget>(egl->eglDisplay(), surface, nullptr, size);
    }

    std::unique_ptr<Output::CompositedBuffer> acquireBuffer()
    {
        if (acquireFails)
            return nullptr;
        const auto current = eglGetCurrentSurface(EGL_DRAW);
        EGLint width = 0, height = 0;
        if (!eglQuerySurface(egl->eglDisplay(), current, EGL_WIDTH, &width)
            || !eglQuerySurface(egl->eglDisplay(), current, EGL_HEIGHT, &height))
            return nullptr;
        auto buffer = std::make_unique<Output::CompositedBuffer>();
        std::shared_ptr<gbm_surface> surface;
        gbm_bo *front = nullptr;
        if (gbmDevice) {
            for (auto it = nativeTargets.rbegin(); it != nativeTargets.rend(); ++it) {
                if (it->eglSurface == current) {
                    surface = it->surface;
                    break;
                }
            }
            EXPECT_TRUE(surface);
            if (!surface)
                return nullptr;
            front = gbm_surface_lock_front_buffer(surface.get());
            EXPECT_NE(front, nullptr);
            if (!front)
                return nullptr;
            EXPECT_EQ(gbm_bo_get_width(front), uint32_t(width));
            EXPECT_EQ(gbm_bo_get_height(front), uint32_t(height));
        }
        buffer->release = [this, surface, front] {
            if (front)
                gbm_surface_release_buffer(surface.get(), front);
            ++released;
        };
        buffer->primary.framebufferId = 1000 + ++acquired;
        buffer->primary.format = DRM_FORMAT_XRGB8888;
        buffer->primary.modifier = DRM_FORMAT_MOD_LINEAR;
        buffer->primary.sourceRect = {0, 0, width, height};
        acquiredSize = {width, height};
        if (checkPixel || recordPixel) {
            unsigned char pixel[4] = {255, 255, 255, 0};
            if (front) {
                // After swap, the EGL back buffer no longer represents the submitted frame.
                uint32_t stride = 0;
                void *mapping = nullptr;
                auto *data = static_cast<unsigned char *>(
                        gbm_bo_map(front, 0, 0, 1, 1, GBM_BO_TRANSFER_READ, &stride, &mapping));
                EXPECT_NE(data, nullptr);
                if (data) {
                    std::copy_n(data, 4, pixel);
                    gbm_bo_unmap(front, mapping);
                }
            } else {
                glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
            }
            // XRGB8888 lies blue first in memory; glReadPixels gives red first.
            lastPixel = front ? std::array<uint8_t, 3> {pixel[2], pixel[1], pixel[0]}
                              : std::array<uint8_t, 3> {pixel[0], pixel[1], pixel[2]};
            if (checkPixel) {
                EXPECT_EQ(pixel[0], *checkPixel);
                EXPECT_EQ(pixel[1], *checkPixel);
                EXPECT_EQ(pixel[2], *checkPixel);
            }
        }
        return buffer;
    }

    std::unique_ptr<Output> secondOutput(bool failTarget = false,
                                         backend::DrmDeviceApi *otherDevice = nullptr)
    {
        auto config = initialConfig;
        config.name = "injected-mst-sibling";
        if (!otherDevice) {
            config.connectorId = 4;
            config.crtcId = 8;
            config.crtcIndex = 1;
            config.planeId = 12;
            for (auto &plane : config.planes) {
                plane.id += 2;
                plane.possibleCrtcs = 2;
            }
        }
        auto result = std::make_unique<Output>(
                otherDevice ? otherDevice : &device, config,
                [&] {
                    return active;
                },
                true);
        auto target = createTarget({16, 16});
        if (!target
            || !result->init(
                    egl.get(), std::move(target),
                    [&] {
                        return acquireBuffer();
                    },
                    [this, failTarget](base::Size size) {
                        return failTarget ? std::unique_ptr<render::EglRenderTarget>()
                                          : createTarget(size);
                    }))
            return nullptr;
        return result;
    }

    bool waitEvents(size_t count)
    {
        return test::runUntil([&] { return events.size() >= count; }, std::chrono::milliseconds(3000));
    }

    Feedback &update()
    {
        auto &feedback = request();
        wl_surface_commit(surface);
        EXPECT_GE(roundtrip(), 0);
        return feedback;
    }

    void flip(size_t index, uint32_t sequence = 42)
    {
        ASSERT_LT(index, events.size());
        Output::dispatchPageFlip(events[index], 123, 456789, sequence);
        ASSERT_GE(roundtrip(), 0);
    }

    void promote()
    {
        storage = std::make_shared<ScanoutStorage>();
        compositor.surfaces().front()->node()->setScanoutBuffer(storage);
    }
};

TEST_F(DrmOutputTest, SoftwareLuminancePreviewRequiresNewKernelFrameAndPersistsOnlyOnConfirm)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct Reset { ~Reset(){ cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, '\0');
    std::fill(edid.begin()+1,edid.begin()+7,char(0xff)); edid.back()=6;
    initialConfig.edid = edid;
    const auto path = render::iccSelectionPath(cutefish::preferencesDirectory(), "injected-drm-device",
            "injected-mst-sibling", display::parseEdid(edid).key) + ".luminance";
    device.maxCursor = {16,16};
    auto head = secondOutput();
    ASSERT_TRUE(head);
    head->setRenderCallback([](render::Renderer &r, uint64_t) { r.clear({1,1,1,1}); });
    head->setBeginFrameCallback([](double, bool) { return false; });
    head->setSoftwareLuminanceAllowed(true);
    unsigned planned = 0;
    head->setScanoutPlanner([&](const base::Size &,size_t){++planned;return scene::OverlayPlan{};});
    recordPixel = true;
    ASSERT_TRUE(head->enable());
    flip(0);
    ASSERT_TRUE(head->softwareLuminanceState().selectable);
    EXPECT_TRUE(head->scanoutFeedbackEligible());
    int hintChanges = 0;
    auto hintSubscription = head->scanoutFeedbackEligibilityChanged.connect([&] { ++hintChanges; });
    const auto beforePreview = planned;
    uint8_t cursorPixel[] = {255,255,255,255};
    const render::CursorImage image{cursorPixel,{1,1},4,{0,0}};
    ASSERT_TRUE(head->setCursorImage(image));
    ASSERT_NE(device.cursorHandle,0u);
    std::string why;
    // A failed legacy cursor hide must prevent activation, not show an
    // independently bright cursor on an attenuated primary framebuffer.
    auto rejected = head->prepareLuminancePreview(*render::LuminanceGain::fromPermille(250),why);
    ASSERT_TRUE(rejected) << why;
    device.setCursorFails = true;
    std::optional<bool> denied;
    rejected->switchTo(false,[&](bool ok){denied=ok;});
    ASSERT_EQ(denied,std::optional(false));
    EXPECT_FALSE(rejected->persist(why));
    EXPECT_EQ(head->softwareLuminanceState().requested.permille(),1000);
    EXPECT_FALSE(std::filesystem::exists(path));
    device.setCursorFails = false;
    rejected.reset();
    auto tx = head->prepareLuminancePreview(*render::LuminanceGain::fromPermille(250), why);
    ASSERT_TRUE(tx) << why;
    std::optional<bool> ack;
    tx->switchTo(false,[&](bool ok){ ack=ok; });
    EXPECT_EQ(device.cursorHandle,0u);
    EXPECT_FALSE(head->scanoutFeedbackEligible());
    EXPECT_GT(hintChanges, 0);
    EXPECT_FALSE(head->sdrIccSelectable()); // one native color-preview lease
    EXPECT_FALSE(head->prepareIccPreview(-1, true, why));
    EXPECT_FALSE(head->setCursorImage(image));
    EXPECT_FALSE(tx->persist(why)); // neither bootstrap nor request is proof
    EXPECT_FALSE(std::filesystem::exists(path));
    ASSERT_TRUE(waitEvents(2));
    EXPECT_FALSE(ack);
    EXPECT_NEAR(lastPixel[0], 137, 2);
    EXPECT_EQ(planned, beforePreview); // independent planes never bypass dimming
    EXPECT_EQ(head->softwareLuminanceState().confirmed.permille(), 1000);
    flip(1);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();}));
    ASSERT_TRUE(*ack);
    ASSERT_TRUE(head->softwareLuminanceState().effective);
    EXPECT_EQ(head->softwareLuminanceState().effective->permille(), 250);
    EXPECT_FALSE(std::filesystem::exists(path));
    ASSERT_TRUE(tx->persist(why)) << why;
    EXPECT_EQ(base::file::read(path).value_or(""), "250\n");
    EXPECT_EQ(head->softwareLuminanceState().confirmed.permille(), 250);

    tx = head->prepareLuminancePreview(render::LuminanceGain{}, why);
    ASSERT_TRUE(tx);
    ack.reset();
    bool revoked = false;
    tx->invalidated = [&]{revoked=true;};
    tx->switchTo(false,[&](bool ok){ack=ok;});
    ASSERT_TRUE(waitEvents(3));
    Output::dispatchPageFlip(events[2],123,456789,43);
    // Never accept a posted completion after the secure route changed.
    head->setSecureScanout(true);
    head->setSecureScanout(false);
    ASSERT_TRUE(test::runUntil([&]{return revoked && ack.has_value();}));
    EXPECT_FALSE(*ack);
    EXPECT_FALSE(tx->persist(why));
    EXPECT_EQ(base::file::read(path).value_or(""), "250\n");
    bool restored = false;
    tx->switchTo(true,[&](bool ok){ restored=ok; });
    size_t next=3;
    ASSERT_TRUE(test::runUntil([&]{
        while (next < events.size())
            Output::dispatchPageFlip(events[next++],124,456789,44);
        return restored;
    }));
    EXPECT_EQ(head->softwareLuminanceState().requested.permille(), 250);
    EXPECT_EQ(base::file::read(path).value_or(""), "250\n");

    // The explicit identity choice also needs a rendered frame, but after
    // confirmation it must restore the independent-plane fast path.
    tx = head->prepareLuminancePreview(render::LuminanceGain{}, why);
    ASSERT_TRUE(tx) << why;
    ack.reset();
    tx->switchTo(false,[&](bool ok){ack=ok;});
    const auto drain = [&] {
        while (next < events.size()) {
            const auto event = events[next++];
            Output::dispatchPageFlip(event,125,456789,uint32_t(50+next));
        }
    };
    ASSERT_TRUE(test::runUntil([&]{drain();return ack.has_value();},std::chrono::seconds(8)));
    ASSERT_TRUE(*ack);
    ASSERT_TRUE(tx->persist(why)) << why;
    EXPECT_TRUE(head->setCursorImage(image));
    EXPECT_TRUE(head->scanoutFeedbackEligible());
    EXPECT_NE(device.cursorHandle,0u);
    EXPECT_EQ(base::file::read(path).value_or(""), "1000\n");
    ASSERT_TRUE(test::runUntil([&]{drain();return planned > beforePreview;},std::chrono::seconds(8)));

    // A real commit rejection cannot establish or persist a new gain.
    tx = head->prepareLuminancePreview(*render::LuminanceGain::fromPermille(500),why);
    ASSERT_TRUE(tx) << why;
    ack.reset();
    accept = [](const auto &commit){return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);};
    tx->switchTo(false,[&](bool ok){ack=ok;});
    ASSERT_TRUE(test::runUntil([&]{drain();return ack.has_value();},std::chrono::seconds(8)));
    EXPECT_FALSE(*ack);
    EXPECT_FALSE(tx->persist(why));
    EXPECT_EQ(base::file::read(path).value_or(""), "1000\n");
    accept = {};
    ack.reset();
    tx->switchTo(true,[&](bool ok){ack=ok;});
    ASSERT_TRUE(test::runUntil([&]{drain();return ack.has_value();},std::chrono::seconds(8)));
    EXPECT_TRUE(*ack);
}

TEST_F(DrmOutputTest, ReentrantPreviewDoesNotRelabelAnAlreadyDrawnFrame)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct Reset { ~Reset(){cutefish::setConfigHomeForTesting({});} } reset;
    std::string edid(128,'\0');
    std::fill(edid.begin()+1,edid.begin()+7,char(0xff)); edid.back()=6;
    initialConfig.edid=edid;
    auto head=secondOutput();
    ASSERT_TRUE(head);
    bool arm=false;
    std::string why;
    std::optional<bool> ack;
    std::shared_ptr<display::OutputColorPreview> tx;
    head->setRenderCallback([&](render::Renderer &r,uint64_t){
        r.clear({1,1,1,1});
        if(std::exchange(arm,false)) {
            tx=head->prepareLuminancePreview(*render::LuminanceGain::fromPermille(250),why);
            EXPECT_TRUE(tx) << why;
            if(tx) tx->switchTo(false,[&](bool ok){ack=ok;});
        }
    });
    head->setBeginFrameCallback([](double, bool){return false;});
    head->setSoftwareLuminanceAllowed(true);
    recordPixel=true;
    ASSERT_TRUE(head->enable());flip(0);
    arm=true;head->warmUp();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_TRUE(tx) << why;
    EXPECT_NEAR(lastPixel[0],255,1);
    flip(1);
    EXPECT_FALSE(ack.has_value());
    EXPECT_FALSE(tx->persist(why));
    ASSERT_TRUE(waitEvents(3));
    EXPECT_NEAR(lastPixel[0],137,2);
    flip(2);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();}));
    ASSERT_TRUE(*ack);
    ASSERT_TRUE(tx->persist(why)) << why;
}

TEST_F(DrmOutputTest, ModesetAndReprobeNeverRetainPreviousDimmedFrameDuringClear)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct Reset { ~Reset(){ cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, '\0');
    std::fill(edid.begin()+1,edid.begin()+7,char(0xff)); edid.back()=6;
    initialConfig.edid = edid;
    auto head = secondOutput();
    ASSERT_TRUE(head);
    head->setRenderCallback([](render::Renderer &r,uint64_t){r.clear({1,1,1,1});});
    head->setBeginFrameCallback([](double, bool){return false;});
    head->setSoftwareLuminanceAllowed(true);
    ASSERT_TRUE(head->enable()); flip(0);
    std::string why;
    auto gain = head->prepareLuminancePreview(*render::LuminanceGain::fromPermille(250),why);
    ASSERT_TRUE(gain) << why;
    std::optional<bool> ack;
    gain->switchTo(false,[&](bool ok){ack=ok;});
    ASSERT_TRUE(waitEvents(2)); flip(1);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();}));
    ASSERT_TRUE(*ack);
    ASSERT_TRUE(gain->persist(why));
    auto clear = head->prepareLuminancePreview(render::LuminanceGain{},why);
    ASSERT_TRUE(clear) << why;
    clear->switchTo(false,[](bool){});
    ASSERT_TRUE(waitEvents(3)); // old dimmed FB is still potentially visible
    device.exportedCrtcs.clear();
    // Native reconfiguration (e.g. a topology change) is allowed to
    // supersede the pending preview, never to certify/copy the old pixels.
    ASSERT_TRUE(Output::configure({{head.get(),head->mode(),true}},false));
    EXPECT_TRUE(device.exportedCrtcs.empty());
    EXPECT_FALSE(clear->persist(why));
    ASSERT_TRUE(head->retireForReprobe(true,true));
    EXPECT_FALSE(clear->persist(why));
    EXPECT_FALSE(head->isEnabled());
}

TEST_F(DrmOutputTest, SavedSoftwareLuminanceSurvivesAnInterveningIccLease)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct Reset { ~Reset(){ cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, '\0');
    std::fill(edid.begin()+1,edid.begin()+7,char(0xff)); edid.back()=6;
    initialConfig.edid = edid;
    const auto path = render::iccSelectionPath(cutefish::preferencesDirectory(), "injected-drm-device",
            "injected-mst-sibling", display::parseEdid(edid).key) + ".luminance";
    std::string why;
    const std::string saved = "250\n";
    ASSERT_TRUE(render::persistIccProfile(path,std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(saved.data()),saved.size()),why));
    auto head = secondOutput();
    ASSERT_TRUE(head);
    head->setRenderCallback([](render::Renderer &r,uint64_t){r.clear({1,1,1,1});});
    head->setBeginFrameCallback([](double, bool){return false;});
    head->setSoftwareLuminanceAllowed(true);
    ASSERT_TRUE(head->enable()); flip(0);
    EXPECT_EQ(head->softwareLuminanceState().requested.permille(),1000);
    head->warmUp();
    ASSERT_TRUE(waitEvents(2));
    // This healthy scene posts automatic restoration. Immediately stage
    // ICC before the posted callback runs; that must defer, not lose, gain.
    Output::dispatchPageFlip(events[1],123,456789,42);
    auto icc = head->prepareIccPreview(-1,true,why);
    ASSERT_TRUE(icc) << why;
    std::optional<bool> seen;
    icc->switchTo(false,[&](bool ok){seen=ok;});
    size_t next=2;
    const auto drain = [&] {
        while(next<events.size()) {
            const auto event=events[next++];
            Output::dispatchPageFlip(event,124,456789,uint32_t(50+next));
        }
    };
    ASSERT_TRUE(test::runUntil([&]{drain();return seen.has_value();},std::chrono::seconds(8)));
    ASSERT_TRUE(*seen);
    EXPECT_EQ(head->softwareLuminanceState().requested.permille(),1000);
    ASSERT_TRUE(icc->persist(why)) << why;
    ASSERT_TRUE(test::runUntil([&]{
        drain();
        const auto state=head->softwareLuminanceState();
        return state.effective && state.effective->permille()==250;
    },std::chrono::seconds(8)));
    EXPECT_EQ(head->softwareLuminanceState().confirmed.permille(),250);
    EXPECT_EQ(base::file::read(path).value_or(""),saved);
}

#ifdef CUTEFISH_TEST_ICC
TEST_F(DrmOutputTest, ConfiguredSdrDisplayUsesProfileAfterCaptureAndBeforeSoftwareGain)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct ResetConfig { ~ResetConfig() { cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, '\0');
    std::fill(edid.begin() + 1, edid.begin() + 7, char(0xff));
    edid.back() = 6;
    initialConfig.edid = edid;
    const auto id = display::parseEdid(edid).key;
    ASSERT_FALSE(id.empty());
    const auto path = render::iccProfilePath(cutefish::preferencesDirectory(), "injected-mst-sibling", id);
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    const auto data = icctest::profile(true);
    { std::ofstream f(path, std::ios::binary); f.write(reinterpret_cast<const char*>(data.data()), data.size()); }
    // Give the second output no hardware gain; the test observes the software order.
    backend::DrmPropertyMap noCtm;
    noCtm.insert("MODE_ID", 20, 0);
    noCtm.insert("ACTIVE", 21, 0);
    initialConfig.crtcProperties = std::move(noCtm);
    auto managed = secondOutput();
    ASSERT_TRUE(managed);
    ASSERT_TRUE(managed->sdrIccConfigured());
    EXPECT_FALSE(drm->sdrIccConfigured()); // Sharing an EGL context does not leak the profile.
    EXPECT_FALSE(managed->sdrIccActive());
    int stateChanges = 0, planned = 0;
    auto connection = managed->sdrIccChanged.connect([&] { ++stateChanges; });
    managed->setScanoutPlanner([&](auto, auto) { ++planned; return scene::OverlayPlan(); });
    managed->setRenderCallback([](render::Renderer &, uint64_t) {
        glDisable(GL_SCISSOR_TEST);
        glClearColor(.5f, .5f, .5f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        std::array<uint8_t,4> raw{};
        glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,raw.data());
        EXPECT_NEAR(raw[0], 128, 1); // Scene and pre-display capture remain sRGB.
    });
    recordPixel = true;
    managed->setOutputColorRequest({.gains = {1.f, .5f, .25f}});
    ASSERT_TRUE(managed->enable());
    ASSERT_TRUE(managed->sdrIccActive()) << managed->sdrIccStatus();
    EXPECT_NEAR(lastPixel[0], 55, 2);
    EXPECT_NEAR(lastPixel[1], 28, 2);
    EXPECT_NEAR(lastPixel[2], 14, 2);
    EXPECT_EQ(stateChanges, 1);
    flip(0);
    managed->setFlipTimeout(std::chrono::milliseconds(50));
    managed->setBeginFrameCallback([](double, bool) { return false; });
    managed->warmUp();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(planned, 0);
    EXPECT_EQ(stateChanges, 1);
    // No event or valid out-fence: don't certify the previous profile.
    // The watchdog schedules one replacement even on an idle desktop.
    ASSERT_TRUE(waitEvents(3));
    EXPECT_FALSE(managed->sdrIccActive());
    EXPECT_EQ(managed->sdrIccStatus(), "SDR presentation unconfirmed");
    flip(2);
    EXPECT_TRUE(managed->sdrIccActive());
    EXPECT_EQ(stateChanges, 3);
    managed->disable();
    EXPECT_FALSE(managed->sdrIccActive());
}
TEST_F(DrmOutputTest, LiveIccSetClearRequireConfirmedFlipAndPersistExactFdSnapshot)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    cutefish::setConfigHomeForTesting(dir.path());
    struct Restore { ~Restore() { cutefish::setConfigHomeForTesting({}); } } restore;
    std::string edid(128, 0);
    std::fill(edid.begin()+1, edid.begin()+7, char(0xff)); edid.back()=6;
    initialConfig.edid = edid;
    const auto path = render::iccSelectionPath(cutefish::preferencesDirectory(), "injected-drm-device", "injected-mst-sibling",
                                             display::parseEdid(edid).key);
    auto head = secondOutput();
    ASSERT_TRUE(head);
    head->setBeginFrameCallback([](double, bool){ return false; });
    head->setRenderCallback([](render::Renderer &, uint64_t){
        glDisable(GL_SCISSOR_TEST); glClearColor(.5,.5,.5,1); glClear(GL_COLOR_BUFFER_BIT);
    });
    recordPixel = true;
    ASSERT_TRUE(head->enable());
    ASSERT_TRUE(head->sdrIccSelectable());
    flip(0);
    base::file::TemporaryFile file(dir.path());
    const auto bytes = icctest::profile(true);
    ASSERT_TRUE(file.write(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size())));
    std::string why;
    auto tx = head->prepareIccPreview(file.fd(), false, why);
    ASSERT_TRUE(tx) << why;
    std::optional<bool> ack;
    tx->switchTo(false,[&](bool ok){ ack=ok; });
    EXPECT_FALSE(tx->persist(why));
    EXPECT_FALSE(std::filesystem::exists(path));
    ASSERT_TRUE(test::runUntil([&]{return events.size() >= 2;},std::chrono::seconds(15)));
    EXPECT_FALSE(ack);
    EXPECT_TRUE(head->sdrIccPreviewing()); EXPECT_FALSE(head->sdrIccPreviewPresented());
    EXPECT_FALSE(head->sdrIccActive());
    EXPECT_NEAR(lastPixel[0], 55, 2);
    flip(1);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();}));
    ASSERT_TRUE(*ack);
    EXPECT_TRUE(head->sdrIccActive());
    EXPECT_TRUE(head->sdrIccPreviewPresented());
    ASSERT_EQ(ftruncate(file.fd(), 0), 0); // Confirm persists the exact prepared snapshot.
    EXPECT_FALSE(head->sdrIccConfigured()); // Not on disk until confirmed.
    ASSERT_TRUE(tx->persist(why)) << why;
    ASSERT_TRUE(head->sdrIccConfigured());
    EXPECT_FALSE(drm->sdrIccConfigured());
    const auto saved = base::file::read(path);
    ASSERT_TRUE(saved);
    EXPECT_EQ(*saved, std::string(bytes.begin(), bytes.end()));
    auto invalid = head->prepareIccPreview(file.fd(), false, why);
    ASSERT_TRUE(invalid);
    std::optional<bool> invalidResult;
    invalid->switchTo(false,[&](bool ok){ invalidResult=ok; });
    ASSERT_TRUE(test::runUntil([&]{return invalidResult.has_value();}));
    EXPECT_FALSE(*invalidResult); EXPECT_TRUE(head->sdrIccActive());
    tx = head->prepareIccPreview(-1, true, why);
    ASSERT_TRUE(tx) << why;
    ack.reset();
    tx->switchTo(false,[&](bool ok){ ack=ok; });
    ASSERT_TRUE(waitEvents(3)); EXPECT_FALSE(ack); EXPECT_TRUE(std::filesystem::exists(path));
    flip(2);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();})); ASSERT_TRUE(*ack);
    EXPECT_NEAR(lastPixel[0],128,2);
    ASSERT_TRUE(tx->persist(why)) << why;
    EXPECT_EQ(base::file::read(path).value_or(""), "off\n");
    EXPECT_FALSE(head->sdrIccActive());
    // Revoke before the worker's result has been delivered. A fast unlock
    // cannot resurrect a stale chooser or persist its rejected candidate.
    ASSERT_EQ(lseek(file.fd(),0,SEEK_SET),0);
    ASSERT_TRUE(file.write(std::string_view(reinterpret_cast<const char *>(bytes.data()),bytes.size())));
    tx = head->prepareIccPreview(file.fd(),false,why);
    ASSERT_TRUE(tx);
    bool revoked=false;
    tx->invalidated=[&]{revoked=true;};
    tx->switchTo(false,[](bool ok){EXPECT_FALSE(ok);});
    head->setSecureScanout(true);
    head->setSecureScanout(false);
    ASSERT_TRUE(test::runUntil([&]{return revoked;}));
    bool cancelled=false;
    tx->switchTo(true,[&](bool ok){cancelled=ok;});
    EXPECT_TRUE(cancelled);
    EXPECT_FALSE(tx->persist(why));
    EXPECT_EQ(base::file::read(path).value_or(""),"off\n");
}

TEST_F(DrmOutputTest, FailedIccIsRevokedBeforeConfirmedDimFallbackNotifiesObservers)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct ResetConfig { ~ResetConfig() { cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, 0);
    std::fill(edid.begin() + 1, edid.begin() + 7, char(0xff));
    edid.back() = 6;
    initialConfig.edid = edid;
    const auto path = render::iccSelectionPath(cutefish::preferencesDirectory(), "injected-drm-device",
            "injected-mst-sibling", display::parseEdid(edid).key);
    auto head = secondOutput();
    ASSERT_TRUE(head);
    head->setBeginFrameCallback([](double, bool) { return false; });
    head->setRenderCallback([](render::Renderer &renderer, uint64_t){ renderer.clear({1,1,1,1}); });
    head->setSoftwareLuminanceAllowed(true);
    ASSERT_TRUE(head->enable());
    flip(0);
    std::string why;
    auto dim = head->prepareLuminancePreview(*render::LuminanceGain::fromPermille(500), why);
    ASSERT_TRUE(dim) << why;
    std::optional<bool> ack;
    dim->switchTo(false, [&](bool ok){ack=ok;});
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();}));
    ASSERT_TRUE(*ack);
    ASSERT_TRUE(dim->persist(why)) << why;
    EXPECT_EQ(head->softwareLuminanceState().confirmed.permille(),500);
    base::file::TemporaryFile file(dir.path());
    const auto bytes = icctest::profile(true);
    ASSERT_TRUE(file.write(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size())));
    auto icc = head->prepareIccPreview(file.fd(), false, why);
    ASSERT_TRUE(icc) << why;
    const auto stage = [&] {
        ack.reset();
        icc->failure.clear();
        icc->switchTo(false,[&](bool ok){ack=ok;});
    };
    stage();
    ASSERT_TRUE(test::runUntil([&]{
        if (events.size() >= 3) return true;
        if (ack) {
            if (*ack || icc->failure != "A previous profile read is still in progress")
                return true;
            stage();
        }
        return false;
    },std::chrono::seconds(15)));
    ASSERT_GE(events.size(),3u) << icc->failure;
    flip(2);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();}));
    ASSERT_TRUE(*ack);
    ASSERT_TRUE(head->sdrIccPreviewPresented());
    bool invalidated=false, faulted=false;
    icc->invalidated=[&]{invalidated=true;};
    std::optional<bool> attempted;
    auto observer = head->softwareLuminanceChanged.connect([&]{
        if (!attempted && faulted && head->requestedSoftwareLuminance().isIdentity()) {
            EXPECT_FALSE(invalidated); // synchronous gain callback precedes posted ICC owner revoke
            EXPECT_FALSE(head->sdrIccPreviewPresented());
            attempted = icc->persist(why);
        }
    });
    head->setRenderCallback([&](render::Renderer &renderer, uint64_t){
        renderer.clear({1,1,1,1});
        if (!faulted) {
            faulted = backend::DrmOutputTestAccess::invalidateIccCopy(*head);
            EXPECT_TRUE(faulted);
        }
    });
    head->warmUp();
    ASSERT_TRUE(test::runUntil([&]{return attempted.has_value();}));
    EXPECT_FALSE(*attempted);
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_EQ(head->softwareLuminanceState().confirmed.permille(),500);
    ASSERT_TRUE(test::runUntil([&]{return invalidated;}));
    head->setRenderCallback({});
}

TEST_F(DrmOutputTest, InactiveSeatResumeCannotReassertARevokedIccPreview)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct ResetConfig { ~ResetConfig() { cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, 0);
    std::fill(edid.begin() + 1, edid.begin() + 7, char(0xff));
    edid.back() = 6;
    initialConfig.edid = edid;
    const auto path = render::iccSelectionPath(cutefish::preferencesDirectory(), "injected-drm-device",
            "injected-mst-sibling", display::parseEdid(edid).key);
    auto head = secondOutput();
    ASSERT_TRUE(head);
    head->setBeginFrameCallback([](double, bool) { return false; });
    head->setRenderCallback([](render::Renderer &renderer, uint64_t) {
        renderer.clear({.5f,.5f,.5f,1.f});
    });
    recordPixel = true;
    ASSERT_TRUE(head->enable());
    flip(0);
    base::file::TemporaryFile file(dir.path());
    const auto bytes = icctest::profile(true);
    ASSERT_TRUE(file.write(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size())));
    std::string why;
    auto tx = head->prepareIccPreview(file.fd(), false, why);
    ASSERT_TRUE(tx) << why;
    std::optional<bool> ack;
    const auto stage = [&] {
        ack.reset();
        tx->failure.clear();
        tx->switchTo(false, [&](bool ok) { ack = ok; });
    };
    stage();
    ASSERT_TRUE(test::runUntil([&] {
        if (events.size() >= 2)
            return true;
        if (ack) {
            if (*ack || tx->failure != "A previous profile read is still in progress")
                return true;
            stage();
        }
        return false;
    }, std::chrono::seconds(15)));
    ASSERT_GE(events.size(),2u) << tx->failure;
    flip(1);
    ASSERT_TRUE(test::runUntil([&] {return ack.has_value();}));
    ASSERT_TRUE(*ack);
    ASSERT_TRUE(head->sdrIccPreviewPresented());
    EXPECT_NEAR(lastPixel[0], 55, 2);
    bool invalidated=false;
    tx->invalidated = [&] { invalidated=true; };
    active = false;
    head->disable(); // old active FB retained while DRM master is unavailable
    EXPECT_FALSE(head->sdrIccPreviewPresented());
    active = true;
    const auto before = device.realCommitCount();
    ASSERT_TRUE(head->enable()); // before the controller receives invalidated
    EXPECT_FALSE(invalidated);
    EXPECT_GE(device.realCommitCount(), before+2); // blocking detach and a new FB
    EXPECT_NEAR(lastPixel[0], 128, 2);
    EXPECT_FALSE(head->sdrIccActive());
    EXPECT_FALSE(tx->persist(why));
    EXPECT_FALSE(std::filesystem::exists(path));
    ASSERT_TRUE(test::runUntil([&] {return invalidated;}));
}

TEST_F(DrmOutputTest, FailedGpuProfileRevokesAConfirmBeforePostedInvalidation)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct ResetConfig { ~ResetConfig() { cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, 0);
    std::fill(edid.begin() + 1, edid.begin() + 7, char(0xff));
    edid.back() = 6;
    initialConfig.edid = edid;
    const auto path = render::iccSelectionPath(cutefish::preferencesDirectory(), "injected-drm-device",
            "injected-mst-sibling", display::parseEdid(edid).key);
    auto head = secondOutput();
    ASSERT_TRUE(head);
    head->setBeginFrameCallback([](double, bool) { return false; });
    ASSERT_TRUE(head->enable());
    flip(0);
    base::file::TemporaryFile file(dir.path());
    const auto bytes = icctest::profile(true);
    ASSERT_TRUE(file.write(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size())));
    std::string why;
    auto tx = head->prepareIccPreview(file.fd(), false, why);
    ASSERT_TRUE(tx) << why;
    std::optional<bool> ack;
    const auto stage = [&] {
        ack.reset();
        tx->failure.clear();
        tx->switchTo(false, [&](bool ok) { ack = ok; });
    };
    stage();
    ASSERT_TRUE(test::runUntil([&] {
        if (events.size() >= 2)
            return true;
        if (ack) {
            // Another test may have cancelled a still-running file worker.
            // The user-facing busy rejection is intentional. Retry only
            // that specific temporary condition, never another failure.
            if (*ack || tx->failure != "A previous profile read is still in progress")
                return true;
            stage();
        }
        return false;
    }, std::chrono::seconds(15)));
    ASSERT_GE(events.size(), 2u) << tx->failure;
    flip(1);
    ASSERT_TRUE(test::runUntil([&] { return ack.has_value(); }));
    ASSERT_TRUE(*ack);
    ASSERT_TRUE(head->sdrIccPreviewPresented());
    bool invalidated = false, injected = false;
    std::optional<bool> attempted;
    tx->invalidated = [&] { invalidated = true; };
    head->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        renderer.clear({.5f,.5f,.5f,1.f});
        if (!injected) {
            injected = true;
            // A real GLES error is observed by the ICC pass's draw/copy
            // check. It is not reported by the application callbacks.
            glEnable(0xffffffffu);
        } else if (!attempted) {
            // The unprofiled fallback runs in the SAME call stack. The
            // invalidation posted to the loop cannot have been dispatched.
            EXPECT_FALSE(invalidated);
            EXPECT_FALSE(head->sdrIccPreviewPresented());
            attempted = tx->persist(why);
        }
    });
    head->warmUp();
    ASSERT_TRUE(test::runUntil([&] { return attempted.has_value(); }));
    EXPECT_FALSE(*attempted);
    EXPECT_FALSE(std::filesystem::exists(path));
    ASSERT_TRUE(test::runUntil([&] { return invalidated; }));
    head->setRenderCallback({});
}

TEST_F(DrmOutputTest, AProfiledFrontCannotBeCopiedDuringAnUnconfirmedLiveClear)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct ResetConfig { ~ResetConfig() { cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, 0);
    std::fill(edid.begin() + 1, edid.begin() + 7, char(0xff));
    edid.back() = 6;
    initialConfig.edid = edid;
    const auto path = render::iccProfilePath(cutefish::preferencesDirectory(), "injected-mst-sibling",
                                             display::parseEdid(edid).key);
    std::string why;
    ASSERT_TRUE(render::persistIccProfile(path, icctest::profile(true), why));
    auto head = secondOutput();
    ASSERT_TRUE(head);
    ASSERT_TRUE(head->enable());
    flip(0);
    ASSERT_TRUE(head->sdrIccActive());
    auto clear = head->prepareIccPreview(-1, true, why);
    ASSERT_TRUE(clear) << why;
    clear->switchTo(false, [](bool){});
    ASSERT_TRUE(waitEvents(2));
    EXPECT_TRUE(head->sdrIccActive()); // The previous FB is still the only proven one.
    EXPECT_FALSE(head->sdrIccPreviewPresented());
    device.exportedCrtcs.clear();
    ASSERT_TRUE(Output::configure({{head.get(), head->mode(), true}}, false));
    EXPECT_TRUE(device.exportedCrtcs.empty());
    EXPECT_FALSE(head->sdrIccActive()); // The blocking modeset contains no profiled pixels.
    EXPECT_FALSE(clear->persist(why));
    EXPECT_TRUE(std::filesystem::exists(path));
}

TEST_F(DrmOutputTest, ReprobeDoesNotRetainAProfiledFrontDuringAnUnconfirmedLiveClear)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    cutefish::setConfigHomeForTesting(dir.path());
    struct ResetConfig { ~ResetConfig() { cutefish::setConfigHomeForTesting({}); } } reset;
    std::string edid(128, 0);
    std::fill(edid.begin() + 1, edid.begin() + 7, char(0xff));
    edid.back() = 6;
    initialConfig.edid = edid;
    const auto path = render::iccProfilePath(cutefish::preferencesDirectory(), "injected-mst-sibling",
                                             display::parseEdid(edid).key);
    std::string why;
    ASSERT_TRUE(render::persistIccProfile(path, icctest::profile(true), why));
    auto head = secondOutput();
    ASSERT_TRUE(head);
    ASSERT_TRUE(head->enable());
    flip(0);
    ASSERT_TRUE(head->sdrIccActive());
    auto clear = head->prepareIccPreview(-1, true, why);
    ASSERT_TRUE(clear) << why;
    clear->switchTo(false, [](bool){});
    ASSERT_TRUE(waitEvents(2));
    EXPECT_TRUE(head->sdrIccActive());
    EXPECT_FALSE(head->sdrIccPreviewPresented());
    const auto before = device.realCommitCount();
    ASSERT_TRUE(head->retireForReprobe(true, true));
    ASSERT_EQ(device.realCommitCount(), before + 1);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 8, 21, &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_FALSE(head->sdrIccActive());
    EXPECT_FALSE(clear->persist(why));
    EXPECT_TRUE(std::filesystem::exists(path));
}

TEST_F(DrmOutputTest, RevokedIccCannotAcknowledgeAnAlreadyPostedFlip)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    cutefish::setConfigHomeForTesting(dir.path());
    struct Restore { ~Restore(){ cutefish::setConfigHomeForTesting({}); } } restore;
    std::string edid(128,0);
    std::fill(edid.begin()+1,edid.begin()+7,char(0xff)); edid.back()=6;
    initialConfig.edid=edid;
    auto head=secondOutput();
    ASSERT_TRUE(head);
    head->setBeginFrameCallback([](double, bool){return false;});
    ASSERT_TRUE(head->enable());
    flip(0);
    std::string why;
    auto tx=head->prepareIccPreview(-1,true,why);
    ASSERT_TRUE(tx) << why;
    std::optional<bool> ack;
    tx->switchTo(false,[&](bool ok){ack=ok;});
    ASSERT_TRUE(waitEvents(2));
    Output::dispatchPageFlip(events[1],123,456789,42); // Do not dispatch the queued callback yet.
    EXPECT_FALSE(ack.has_value());
    head->setSecureScanout(true);
    head->setSecureScanout(false);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();}));
    EXPECT_FALSE(*ack);
    EXPECT_FALSE(tx->persist(why));
}

TEST_F(DrmOutputTest, RejectedKmsAndLockDoNotCommitLiveIccChoice)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    cutefish::setConfigHomeForTesting(dir.path());
    struct Restore { ~Restore(){ cutefish::setConfigHomeForTesting({}); } } restore;
    std::string edid(128,0);
    std::fill(edid.begin()+1,edid.begin()+7,char(0xff)); edid.back()=6;
    initialConfig.edid=edid;
    const auto path = render::iccProfilePath(cutefish::preferencesDirectory(), "injected-mst-sibling",
                                             display::parseEdid(edid).key);
    std::string why;
    const auto data = icctest::profile(true);
    ASSERT_TRUE(render::persistIccProfile(path,data,why));
    auto head=secondOutput();
    ASSERT_TRUE(head);
    head->setBeginFrameCallback([](double, bool){return false;});
    ASSERT_TRUE(head->enable()); flip(0);
    auto tx = head->prepareIccPreview(-1,true,why);
    ASSERT_TRUE(tx) << why;
    std::optional<bool> ack;
    accept = [](const auto &commit){ return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    tx->switchTo(false,[&](bool ok){ack=ok;});
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();})); EXPECT_FALSE(*ack);
    EXPECT_FALSE(tx->persist(why)); EXPECT_TRUE(std::filesystem::exists(path));
    accept = {};
    ack.reset();
    tx->switchTo(true,[&](bool ok){ack=ok;});
    ASSERT_TRUE(waitEvents(2)); flip(1);
    ASSERT_TRUE(test::runUntil([&]{return ack.has_value();})); EXPECT_TRUE(*ack);
    EXPECT_TRUE(head->sdrIccActive());
    // Revert with a different preview frame already handed to KMS. Its
    // eventual event may update physical ownership, but cannot confirm undo.
    tx = head->prepareIccPreview(-1,true,why);
    ASSERT_TRUE(tx);
    std::optional<bool> first, undone;
    tx->switchTo(false,[&](bool ok){ first=ok; });
    ASSERT_TRUE(waitEvents(3));
    tx->switchTo(true,[&](bool ok){ undone=ok; });
    flip(2);
    EXPECT_FALSE(undone);
    ASSERT_TRUE(waitEvents(4)); flip(3);
    ASSERT_TRUE(test::runUntil([&]{return undone.has_value() && first.has_value();}));
    EXPECT_FALSE(*first); EXPECT_TRUE(*undone);
    tx = head->prepareIccPreview(-1,true,why);
    ASSERT_TRUE(tx);
    bool revoked=false;
    tx->invalidated=[&]{revoked=true;};
    tx->switchTo(false,[](bool){});
    head->setSecureScanout(true);
    ASSERT_TRUE(test::runUntil([&]{return revoked;}));
    EXPECT_FALSE(head->sdrIccSelectable());
    EXPECT_FALSE(tx->persist(why));
    bool ended=false;
    tx->switchTo(true,[&](bool ok){ ended=true; EXPECT_FALSE(ok); });
    ASSERT_TRUE(test::runUntil([&]{return ended;}));
    EXPECT_TRUE(std::filesystem::exists(path));
    EXPECT_FALSE(head->prepareIccPreview(-1,true,why));
    head->setSecureScanout(false);
    head->warmUp();
    size_t next = 4;
    ASSERT_TRUE(test::runUntil([&] {
        while (next < events.size()) {
            const auto event = events[next++];
            Output::dispatchPageFlip(event, 124, 456789, uint32_t(50 + next));
        }
        return head->sdrIccSelectable();
    }));
    tx = head->prepareIccPreview(-1,true,why);
    ASSERT_TRUE(tx) << why;
    revoked=false;
    tx->invalidated=[&]{revoked=true;};
    tx->switchTo(false,[](bool){});
    ASSERT_TRUE(head->retireForReprobe(false));
    ASSERT_TRUE(test::runUntil([&]{return revoked;}));
    EXPECT_FALSE(head->sdrIccSelectable());
    EXPECT_FALSE(tx->persist(why));
    EXPECT_TRUE(std::filesystem::exists(path));
}

#endif

TEST_F(DrmOutputTest, HdrRequestWithoutActivationSupportDoesNotChangeSdr)
{
    ASSERT_TRUE(drm->enable());
    const auto commits = device.realCommitCount();
    backend::DrmCommitStatus status;
    std::string error;
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), true, false, true}},
                                   false, &status, &error));
    EXPECT_EQ(status, backend::DrmCommitStatus::InvalidRequest);
    EXPECT_NE(error.find("10-bit"), std::string::npos);
    EXPECT_EQ(device.realCommitCount(), commits);
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(drm->hdrActive());
}

TEST_F(DrmOutputTest, NativeHdrModesetClearsSdrColorAndCursorPlaneInTheSameCommit)
{
    backend::ScanoutController::Config config;
    config.connectorId = initialConfig.connectorId;
    config.crtcId = initialConfig.crtcId;
    config.crtcIndex = initialConfig.crtcIndex;
    config.crtcProperties = initialConfig.crtcProperties;
    config.connectorProperties = initialConfig.connectorProperties;
    config.planes = initialConfig.planes;
    config.modeSize = {16, 16};
    auto cursor = config.planes.front();
    cursor.id = 12;
    cursor.type = DRM_PLANE_TYPE_CURSOR;
    config.planes.push_back(cursor);
    config.connectorProperties.insert("HDR_OUTPUT_METADATA", {30, 0, DRM_MODE_PROP_BLOB, {}, {}});
    config.connectorProperties.insert(
            "Colorspace", {31, 0, DRM_MODE_PROP_ENUM, {}, {{"Default", 0}, {"BT2020_RGB", 19}}});
    config.connectorProperties.insert("max bpc", {32, 8, DRM_MODE_PROP_RANGE, std::pair{6u, 12u}, {}});
    backend::ScanoutController scanout(&device, std::move(config));
    scanout.setHardwareCursor(true);
    ASSERT_EQ(scanout.prepareColor({.gains = {1.0f, 0.5f, 0.25f}}, true).path,
              render::OutputColorPath::Ctm);

    uint32_t blob = 0;
    const auto metadata = backend::makeHdr10Metadata(1000);
    ASSERT_TRUE(device.createPropertyBlob(&metadata, sizeof(metadata), &blob));
    const backend::PlaneContent primary {10, 100, DRM_FORMAT_XRGB2101010, DRM_FORMAT_MOD_LINEAR,
                                         base::Rect(base::Size(16, 16)),
                                         base::Rect(base::Size(16, 16))};
    ASSERT_TRUE(scanout.commit({primary}, true, nullptr, 5, nullptr, false, blob));
    ASSERT_GE(device.commits.size(), 2u);
    EXPECT_TRUE(device.commits[device.commits.size()-2].flags & DRM_MODE_ATOMIC_TEST_ONLY);
    EXPECT_FALSE(device.commits.back().flags & DRM_MODE_ATOMIC_TEST_ONLY);
    const auto &hdr = device.commits.back().request;
    EXPECT_EQ(propertyValue(hdr, 3, 30), blob);
    EXPECT_EQ(propertyValue(hdr, 3, 31), 19u);
    EXPECT_EQ(propertyValue(hdr, 3, 32), 10u);
    bool found = false;
    EXPECT_EQ(propertyValue(hdr, 7, 24, &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_EQ(propertyValue(hdr, 12, cursor.properties.id("FB_ID"), &found), 0u);
    EXPECT_TRUE(found);

    // Changing the saved SDR request during HDR must not apply it to PQ
    // nor re-test a settled link on every ordinary page flip.
    const auto count = device.commits.size();
    ASSERT_EQ(scanout.prepareColor({.gains = {1.0f, 0.75f, 0.5f}}, true).path,
              render::OutputColorPath::Ctm);
    ASSERT_TRUE(scanout.commit({primary}, false, nullptr, 5, nullptr, false, blob));
    ASSERT_EQ(device.commits.size(), count + 1);
    propertyValue(device.commits.back().request, 7, 24, &found);
    EXPECT_FALSE(found);
    EXPECT_FALSE(device.commits.back().flags & DRM_MODE_ATOMIC_TEST_ONLY);

    ASSERT_TRUE(scanout.commit({primary}, true, nullptr, 5, nullptr, false, 0u));
    const auto &sdr = device.commits.back().request;
    EXPECT_EQ(propertyValue(sdr, 3, 30, &found), 0u);
    EXPECT_TRUE(found);
    EXPECT_EQ(propertyValue(sdr, 3, 31), 0u);
    EXPECT_EQ(propertyValue(sdr, 3, 32), 8u);
    EXPECT_NE(propertyValue(sdr, 7, 24), 0u);

    const auto attempts = device.commits.size();
    accept = [](const auto &commit) {
        return propertyValue(commit.request, 3, 30) == 0;
    };
    EXPECT_FALSE(scanout.commit({primary}, true, nullptr, 5, nullptr, false, blob));
    // A rejected HDR stream is not silently reissued or mislabeled as SDR.
    EXPECT_EQ(device.commits.size(), attempts + 1);
}

TEST_F(DrmOutputTest, ProbedCursorIsThePreviousMastersCursorPlane)
{
    auto config = initialConfig;
    backend::DrmPlane cursor;
    cursor.id = 12;
    cursor.type = DRM_PLANE_TYPE_CURSOR;
    cursor.possibleCrtcs = 1;
    uint32_t property = 40;
    for (const auto &name : Output::requiredPlaneProperties())
        cursor.properties.insert(name, property++, 0);
    cursor.properties.insert("CRTC_ID", 60, 7);
    cursor.properties.insert("FB_ID", 61, 99);
    cursor.properties.insert("CRTC_X", 62, uint64_t(int64_t(-3)));
    cursor.properties.insert("CRTC_Y", 63, 40);
    const auto probe = [&](const backend::DrmPlane &plane) {
        auto probed = config;
        probed.planes.push_back(plane);
        return Output(&device, probed, [] { return true; }, true).probedCursor();
    };
    EXPECT_EQ(probe(cursor), cutefish::base::Point(-3, 40));
    auto off = cursor;
    off.properties.insert("FB_ID", 61, 0);
    EXPECT_EQ(probe(off), std::nullopt);
    auto elsewhere = cursor;
    elsewhere.properties.insert("CRTC_ID", 60, 8);
    EXPECT_EQ(probe(elsewhere), std::nullopt);
}

TEST_F(DrmOutputTest, ConfigurationTestDoesNotChangeModeOrRetireScanout)
{
    ASSERT_TRUE(drm->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    const int previousReleased = released;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, true));
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(released, previousReleased + 1);
}

TEST_F(DrmOutputTest, ConfigurationFailurePreservesModeAndOldScanout)
{
    ASSERT_TRUE(drm->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    accept = [](const auto &commit) {
        return commit.flags & DRM_MODE_ATOMIC_TEST_ONLY;
    };
    const int previousReleased = released;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(released, previousReleased + 1);
}

TEST_F(DrmOutputTest, ConfigurationCommitChangesModeAndRetiresOldScanout)
{
    ASSERT_TRUE(drm->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    const int previousReleased = released;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}}, false));
    EXPECT_EQ(drm->size(), base::Size(12, 16));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_EQ(released, previousReleased + 1);
    ASSERT_TRUE(Output::configure({{drm.get(), mode, false}}, false));
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_EQ(released, previousReleased + 2);
}

TEST_F(DrmOutputTest, ReconfigurationAcquiresFromTheRenderedTargetAfterCommitAndRollback)
{
    ASSERT_TRUE(drm->enable());
    flip(0);
    for (bool commit : {true, false}) {
        const base::Size previousSize = drm->size();
        auto mode = drm->mode();
        mode.hdisplay -= 4;
        accept = [commit](const auto &request) {
            return commit || (request.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        };
        EXPECT_EQ(Output::configure({{drm.get(), mode, true}}, false), commit);
        EXPECT_EQ(acquiredSize, base::Size(mode.hdisplay, mode.vdisplay));
        const base::Size appliedSize = commit ? acquiredSize : previousSize;
        EXPECT_EQ(drm->size(), appliedSize);
        accept = {};
        const auto next = events.size();
        const auto previousAcquired = acquired;
        drm->scheduleFrame(Output::Reason::Scene);
        ASSERT_TRUE(waitEvents(next + 1));
        EXPECT_EQ(acquired, previousAcquired + 1);
        EXPECT_EQ(acquiredSize, appliedSize);
        flip(next);
    }
    drm.reset();
    EXPECT_EQ(acquired, released);
}

TEST_F(DrmOutputTest, BlankedScanoutKeepsBlackFrameUntilUnblanked)
{
    ASSERT_TRUE(drm->enable());
    checkPixel = 0;
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, true}}, false));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_TRUE(drm->isBlanked());
    const auto commits = device.commits.size();
    const auto buffers = acquired;
    drm->scheduleFrame(Output::Reason::Scene);
    test::processPendingEvents();
    EXPECT_EQ(device.commits.size(), commits);
    EXPECT_EQ(acquired, buffers);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_FALSE(drm->isBlanked());
    EXPECT_TRUE(drm->isEnabled());
}

TEST_F(DrmOutputTest, JointConfigurationTestsAndCommitsBothRoutesBeforeNotifying)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    const std::vector<Output::Configuration> changes = {{drm.get(), mode, true},
                                                        {second.get(), mode, true}};
    int notifications = 0;
    const auto discarded = drm->frameDiscarded.connect([&](uint64_t) {
        ++notifications;
        EXPECT_EQ(drm->size(), base::Size(12, 16));
        EXPECT_EQ(second->size(), base::Size(12, 16));
        backend::DrmCommitStatus status;
        EXPECT_FALSE(Output::configure(changes, false, &status));
        EXPECT_EQ(status, backend::DrmCommitStatus::InvalidRequest);
    });
    device.commits.clear();
    ASSERT_TRUE(Output::configure(changes, false));
    EXPECT_EQ(notifications, 1);
    ASSERT_EQ(device.commits.size(), 2u);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 1u);
    const auto &tested = device.commits.front().request.properties;
    const auto &committed = device.commits.back().request.properties;
    ASSERT_EQ(tested.size(), committed.size());
    std::set<uint32_t> objects;
    for (size_t i = 0; i < tested.size(); ++i) {
        objects.insert(tested[i].objectId);
        EXPECT_EQ(tested[i].objectId, committed[i].objectId);
        EXPECT_EQ(tested[i].propertyId, committed[i].propertyId);
        EXPECT_EQ(tested[i].value, committed[i].value);
    }
    for (uint32_t object : {3u, 4u, 7u, 8u, 10u, 12u})
        EXPECT_TRUE(objects.contains(object));
}

TEST_F(DrmOutputTest, AWaitingDriversCursorFollowsThePointerAfterEachFlip)
{
    device.maxCursor = {64, 64};
    device.cursorWaits = true;
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(second->enable());
    ASSERT_TRUE(waitEvents(1));
    const std::vector<uint8_t> pixels(24 * 24 * 4, 0xFF);
    ASSERT_TRUE(second->setCursorImage({pixels.data(), {24, 24}, 24 * 4, {0, 0}}));
    const int moves = device.moveCursorCalls;

    second->moveCursor({30, 30});
    second->moveCursor({40, 40});
    EXPECT_EQ(device.moveCursorCalls, moves);

    flip(events.size() - 1);
    EXPECT_EQ(device.moveCursorCalls, moves + 1);
    EXPECT_EQ(device.cursorPosition, base::Point(40, 40));
}

TEST_F(DrmOutputTest, CursorTintFollowsTheDisplayedFrameNotAnUnlatchedSoftwareFrame)
{
    device.maxCursor = {16, 16};
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(second->enable());
    flip(0);
    uint8_t pixel[] = {200, 100, 40, 255};
    ASSERT_TRUE(second->setCursorImage({pixel, {1, 1}, 4, {0, 0}}));
    const auto cursorBlue = [&] {
        return static_cast<const uint8_t *>(device.dumbMappings.at(device.cursorHandle))[0];
    };
    EXPECT_EQ(cursorBlue(), 200);

    device.blobFails = true; // Software fallback for this exact request.
    second->setOutputColorRequest({.gains = {1, 0.5f, 0.25f}});
    ASSERT_EQ(second->colorPlan().path, render::OutputColorPath::Compositor);
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(cursorBlue(), 200); // Primary not latched yet.
    flip(1);
    EXPECT_EQ(cursorBlue(), 50);

    device.blobFails = false;
    second->setOutputColorRequest({.gains = {1, 0.75f, 0.5f}});
    ASSERT_EQ(second->colorPlan().path, render::OutputColorPath::Ctm);
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(cursorBlue(), 50);
    flip(2);
    EXPECT_EQ(cursorBlue(), 200); // Hardware now applies the new CRTC gain.
}

TEST_F(DrmOutputTest, JointTestFailureDoesNotCommitOrRetireEitherRoute)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    device.commits.clear();
    const int previousReleased = released;
    accept = [](const auto &commit) {
        return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::TestFailed);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(second->size(), base::Size(16, 16));
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_TRUE(second->isEnabled());
    EXPECT_EQ(released, previousReleased + 2);
}

TEST_F(DrmOutputTest, JointRealCommitFailurePreservesBothRoutesAndCanRetry)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    auto mode = drm->mode();
    mode.hdisplay = 12;
    accept = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    backend::DrmCommitStatus status;
    const auto changes = std::vector<Output::Configuration> {{drm.get(), mode, true},
                                                             {second.get(), mode, true}};
    EXPECT_FALSE(Output::configure(changes, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(second->size(), base::Size(16, 16));
    accept = {};
    ASSERT_TRUE(Output::configure(changes, false, &status));
    EXPECT_EQ(drm->size(), base::Size(12, 16));
    EXPECT_EQ(second->size(), base::Size(12, 16));
}

TEST_F(DrmOutputTest, LaterTargetAllocationFailureReleasesPreparedResourcesWithoutIoctl)
{
    auto second = secondOutput(true);
    ASSERT_TRUE(second);
    const int previousReleased = released;
    device.commits.clear();
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false,
            &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::PreparationFailed);
    EXPECT_TRUE(device.commits.empty());
    EXPECT_EQ(released, previousReleased + 1);
}

TEST_F(DrmOutputTest, SessionLossDuringJointTestPreventsRealCommit)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    device.commits.clear();
    accept = [&](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            active = false;
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false,
            &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(second->isEnabled());
    active = true;
}

TEST_F(DrmOutputTest, MultiDeviceSuccessTestsEveryDeviceBeforeAnyWriteOrNotification)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    std::vector<std::string> journal;
    const int before = released;
    auto record = [&](const auto &commit, const std::string &name) {
        journal.push_back((commit.flags & DRM_MODE_ATOMIC_TEST_ONLY ? "test-" : "commit-") + name);
        EXPECT_EQ(released, before);
        EXPECT_EQ(drm->size(), base::Size(16, 16));
        EXPECT_EQ(second->size(), base::Size(16, 16));
        return true;
    };
    accept = [&](const auto &commit) {
        return record(commit, "first");
    };
    other.commitFilter = [&](const auto &commit) {
        return record(commit, "second");
    };
    const auto discarded = drm->frameDiscarded.connect([&](uint64_t) {
        EXPECT_EQ(drm->size(), base::Size(12, 16));
        EXPECT_EQ(second->size(), base::Size(12, 16));
    });
    auto mode = drm->mode();
    mode.hdisplay = 12;
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false));
    EXPECT_EQ(journal, std::vector<std::string>(
                               {"test-first", "test-second", "commit-first", "commit-second"}));
    EXPECT_EQ(released, before + 2);
    accept = {};
    other.commitFilter = {};
}

TEST_F(DrmOutputTest, LaterDeviceTestFailurePreventsEveryNativeCommit)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    other.commitFilter = [](const auto &) {
        return false;
    };
    backend::DrmCommitStatus status;
    backend::DrmDeviceApi *failed = nullptr;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false, &status,
            nullptr, &failed));
    EXPECT_EQ(status, backend::DrmCommitStatus::TestFailed);
    EXPECT_EQ(failed, &other);
    EXPECT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(other.testCommitCount(), 1u);
    EXPECT_EQ(device.realCommitCount(), 0u);
    EXPECT_EQ(other.realCommitCount(), 0u);
    EXPECT_FALSE(drm->isEnabled());
}

TEST_F(DrmOutputTest, LaterDeviceCommitFailureRestoresEarlierNativeDevice)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    device.commits.clear();
    other.commits.clear();
    auto mode = drm->mode();
    mode.hdisplay = 12;
    other.commitFilter = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    backend::DrmCommitStatus status;
    std::string diagnostic;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status, &diagnostic));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    EXPECT_EQ(device.realCommitCount(), 2u);
    EXPECT_EQ(other.realCommitCount(), 1u);
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(second->size(), base::Size(16, 16));
    EXPECT_NE(diagnostic.find("restored"), std::string::npos);
}

TEST_F(DrmOutputTest, FailedCompensationRetainsActuallyCommittedCandidate)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    device.commits.clear();
    other.commits.clear();
    int writes = 0;
    accept = [&](const auto &commit) {
        return (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) || ++writes == 1;
    };
    other.commitFilter = [](const auto &commit) {
        return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    auto mode = drm->mode();
    mode.hdisplay = 12;
    backend::DrmCommitStatus status;
    const int before = released;
    EXPECT_FALSE(Output::configure({{drm.get(), mode, true}, {second.get(), mode, true}}, false,
                                   &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_EQ(drm->presentationState().crtc, display::CrtcState::Unknown);
    EXPECT_EQ(drm->presentationState().route, display::PresentationRoute::Unknown);
    EXPECT_EQ(second->presentationState().route, display::PresentationRoute::Sdr);
    EXPECT_EQ(drm->size(), base::Size(12, 16));
    EXPECT_EQ(second->size(), base::Size(16, 16));
    EXPECT_EQ(released, before + 2);
    accept = {};
    EXPECT_TRUE(drm->retireForReprobe(true));
    EXPECT_EQ(released, before + 3);
}

TEST_F(DrmOutputTest, InvalidationInsideFinalDeviceCommitCannotPublishSuccess)
{
    cutefish::testing::FakeDrmDevice other;
    auto second = secondOutput(false, &other);
    ASSERT_TRUE(second);
    other.commitFilter = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY))
            active = false;
        return true;
    };
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(
            {{drm.get(), drm->mode(), true}, {second.get(), second->mode(), true}}, false,
            &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_EQ(device.realCommitCount(), 2u);
    EXPECT_EQ(other.realCommitCount(), 2u);
    EXPECT_FALSE(drm->isEnabled());
    EXPECT_FALSE(second->isEnabled());
    active = true;
}

TEST_F(DrmOutputTest, FallbackTestsCombinedBandwidthAndCommitsTheSelectedNativeModes)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    auto high = drm->mode();
    auto low = high;
    low.hdisplay = 12;
    low.clock = 20;
    accept = [](const auto &commit) {
        uint64_t width = 0;
        for (const auto &property : commit.request.properties)
            if ((property.objectId == 10 || property.objectId == 12) && property.propertyId == 9)
                width += property.value;
        return width <= 28;
    };
    ASSERT_TRUE(Output::configure({{drm.get(), high, true}}, true));
    ASSERT_TRUE(Output::configure({{second.get(), high, true}}, true));
    device.commits.clear();
    const std::vector<backend::DrmFallbackHead> heads = {
            {3, "eDP-1", "internal", true, {{"high", 16, 16, 60000, 30, true}}},
            {4,
             "DP-1-1",
             "DP-1",
             false,
             {{"high", 16, 16, 60000, 30, true}, {"low", 12, 16, 60000, 20, false}}}};
    std::vector<Output::Configuration> selected;
    const auto plan = backend::DrmModeFallbackPlanner::choose(
            heads,
            [&](const auto &modes) {
                selected = {{drm.get(), high, true},
                            {second.get(), modes[1].key == "high" ? high : low, true}};
                backend::DrmCommitStatus status;
                const bool accepted = Output::configure(selected, true, &status);
                EXPECT_EQ(drm->size(), base::Size(16, 16));
                EXPECT_EQ(second->size(), base::Size(16, 16));
                EXPECT_EQ(device.realCommitCount(), 0u);
                return backend::DrmFallbackTestResult {
                        accepted,
                        {"DP-1"},
                        backend::drmCommitMessage(status),
                        status == backend::DrmCommitStatus::TestFailed};
            },
            8);
    ASSERT_TRUE(plan);
    EXPECT_EQ(plan->attempts, 2);
    EXPECT_EQ(plan->downgradedConnectors, std::vector<std::string>({"DP-1-1"}));
    ASSERT_TRUE(Output::configure(selected, false));
    EXPECT_EQ(drm->size(), base::Size(16, 16));
    EXPECT_EQ(second->size(), base::Size(12, 16));
    EXPECT_EQ(device.testCommitCount(), 3u);
    EXPECT_EQ(device.realCommitCount(), 1u);
}

TEST_F(DrmOutputTest, DuplicateRoutesAreRejectedBeforeAllocation)
{
    const int previousAcquired = acquired;
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure({{drm.get(), drm->mode(), true}, {drm.get(), drm->mode(), true}},
                                   false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::InvalidRequest);
    EXPECT_EQ(acquired, previousAcquired);
    EXPECT_TRUE(device.commits.empty());
}

TEST_F(DrmOutputTest, InitialModesetHasMeasuredWireCompletionAndSchedulesAgain)
{
    auto *binding = bindOutput();
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(clockId, uint32_t(CLOCK_MONOTONIC));
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 1u);
    EXPECT_TRUE(device.commits.back().flags & DRM_MODE_PAGE_FLIP_EVENT);
    EXPECT_TRUE(device.commits.back().flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(a.events.empty());
    EXPECT_EQ(released, 0);
    flip(0);
    EXPECT_EQ(a.events, std::vector<char>({'o', 'p'}));
    EXPECT_EQ(a.outputs, std::vector<wl_output *> {binding});
    EXPECT_EQ(a.secondsHi, 0u);
    EXPECT_EQ(a.secondsLo, 123u);
    EXPECT_EQ(a.ns, 456789000u);
    EXPECT_EQ(a.seqLo, 42u);
    EXPECT_EQ(a.refresh, 13333333u);
    EXPECT_EQ(a.flags, 7u);
    EXPECT_EQ(pacing, 1);
    EXPECT_EQ(released, 0);
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_TRUE(b.events.empty());
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char>({'o', 'p'}));
    EXPECT_EQ(released, 1);
    flip(0);
    flip(1);
    EXPECT_EQ(pacing, 2);
    EXPECT_EQ(b.events.size(), 2u);
}

double slowestDrawMs(const Output &output)
{
    const std::vector<std::string> fields = base::strings::split(output.statsLine(), ' ');
    const auto field = std::find(fields.begin(), fields.end(), "slowest-draw-ms");
    if (field == fields.end() || field + 1 == fields.end())
        return -1;
    return base::strings::toDouble(*(field + 1)).value_or(0);
}

TEST_F(DrmOutputTest, EachLandedFrameTellsTheSchedulerWhenItWasDrawn)
{
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(slowestDrawMs(*drm), 0);
    for (unsigned frame = 1; frame <= 3; ++frame) {
        update();
        drm->scheduleFrame();
        ASSERT_TRUE(waitEvents(frame + 1));
        // Flips land at once here, so this waits for the GPU as a real flip would.
        glFinish();
        flip(frame, 42 + frame);
    }
    if (!egl->marksDrawn() && !gbmDevice)
        GTEST_SKIP() << "Neither timestamp queries nor native fences";
    EXPECT_GT(slowestDrawMs(*drm), 0);
}

TEST_F(DrmOutputTest, WithoutColourPropertiesTheTintIsBlendedOverEachFrame)
{
    auto config = initialConfig;
    config.crtcProperties = {};
    config.crtcProperties.insert("MODE_ID", 20, 0);
    config.crtcProperties.insert("ACTIVE", 21, 0);
    config.crtcProperties.insert("OUT_FENCE_PTR", 23, 0);
    drm.reset();
    drm = std::make_unique<Output>(
            &device, config,
            [&] {
                return active;
            },
            true);
    ASSERT_TRUE(drm->init(
            egl.get(), createTarget({16, 16}),
            [&] {
                return acquireBuffer();
            },
            [&](base::Size size) {
                return createTarget(size);
            }));
    drm->setRenderCallback([](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.8f, 0.8f, 0.8f, 1});
    });
    recordPixel = true;
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_TRUE(drm->canApplyOutputColor());
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 204, 204}));

    drm->setOutputColorRequest({.gains = {1.0f, 0.5f, 0.25f}});
    EXPECT_EQ(drm->colorPlan().path, render::OutputColorPath::Compositor);
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 102, 51}));
    EXPECT_FALSE(propertyValue(device.commits.back().request, 7, 24));
    flip(1);

    drm->setOutputColorRequest({});
    EXPECT_EQ(drm->colorPlan().path, render::OutputColorPath::Identity);
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 204, 204}));
    flip(2);
}

// virtio-gpu has no vblank: every flip carries sequence 0.
TEST_F(DrmOutputTest, AnOutputWithoutVblankIsPacedAtSixtyHertz)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    flip(0, 0);
    EXPECT_EQ(a.refresh, 13333333u);
    EXPECT_NEAR(drm->pacingRate(), drm->refreshRate(), 0.01);
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 0);
    EXPECT_EQ(b.refresh, 16666667u);
    EXPECT_EQ(drm->pacingRate(), 60.0);
    EXPECT_NEAR(drm->refreshRate(), 75.0, 0.01);
}

// nvidia-drm counts no vblanks but stamps each flip with the time the display took it.
TEST_F(DrmOutputTest, AnOutputWithoutVblankKeepsItsModeRateWhenFlipTimesMarkTheRefresh)
{
    device.flipTimesMark = true;
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    flip(0, 0);
    EXPECT_EQ(a.refresh, 13333333u);
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 0);
    EXPECT_EQ(b.refresh, 13333333u);
    EXPECT_NEAR(drm->pacingRate(), 75.0, 0.01);
    EXPECT_NEAR(drm->refreshRate(), 75.0, 0.01);
}

TEST_F(DrmOutputTest, NoFrameIsDrawnBehindALateFlip)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    auto &c = update();
    drm->scheduleFrame();
    test::runFor(std::chrono::milliseconds(60));
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(prepared, 2);
    EXPECT_TRUE(c.events.empty());
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
    EXPECT_EQ(b.seqLo, 43u);
    EXPECT_EQ(released, 1);
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(prepared, 3);
    EXPECT_TRUE(c.events.empty());
    flip(2, 44);
    EXPECT_EQ(c.events, std::vector<char> {'p'});
    EXPECT_EQ(c.seqLo, 44u);
    EXPECT_EQ(released, 2);
    EXPECT_EQ(pacing, 3);
}

TEST_F(DrmOutputTest, FrameCallbacksCompleteWhenTheFrameIsDrawnNotWhenItLands)
{
    const auto requestFrame = [&](int &done) {
        compositor.surfaces().front()->requestFrameCallback(
                [&done](std::optional<uint32_t> time) {
                    if (time)
                        ++done;
                });
    };
    ASSERT_TRUE(drm->enable());
    flip(0);
    int first = 0;
    requestFrame(first);
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(first, 1);
    int second = 0;
    requestFrame(second);
    update();
    drm->scheduleFrame();
    flip(1, 43);
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(prepared, 3);
    EXPECT_EQ(second, 1);
    flip(2, 44);
    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 1);
}

TEST_F(DrmOutputTest, ALostFlipEventStopsHoldingLaterFrames)
{
    drm->setFlipTimeout(std::chrono::milliseconds(50));
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    const int oldBuffersReleased = released;
    drm->setSecureScanout(true);
    auto &b = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    auto &c = update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    EXPECT_TRUE(c.events.empty());
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(released, oldBuffersReleased); // Previous GBM primary may still be visible.
    EXPECT_EQ(pacing, 1);
    flip(2, 44);
    EXPECT_EQ(c.events, std::vector<char> {'p'});
    EXPECT_EQ(c.seqLo, 44u);
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_GT(released, oldBuffersReleased);
    EXPECT_EQ(pacing, 2);
}

TEST_F(DrmOutputTest, UncertainFullBufferPoolParksBeforeShowingOnlyFreshSecurePixels)
{
    using display::CrtcState;
    using display::PresentationRoute;
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Unknown);
    drm->setBeginFrameCallback([](double, bool) { return false; });
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Enabled);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Sdr);
    drm->setFlipTimeout(std::chrono::milliseconds(50));
    drm->warmUp();
    ASSERT_TRUE(waitEvents(2));
    const int held = released;
    bool permitPark = false, lockReady = false, permitReenable = false;
    int parkAttempts = 0, reenableAttempts = 0;
    const auto lost = drm->frameDiscarded.connect([&](uint64_t frame) {
        if (frame == events[1].frame) {
            hasFreeBuffer = false;
            drm->setSecureContentCheck([&](double) { return lockReady; });
            drm->setSecureScanout(true);
        }
    });
    accept = [&](const auto &commit) {
        bool present = false;
        const auto active = propertyValue(commit.request, 7, 21, &present);
        if (present && !active) {
            ++parkAttempts;
            return permitPark;
        }
        if (present && active) {
            ++reenableAttempts;
            return permitReenable;
        }
        return true;
    };
    ASSERT_TRUE(test::runUntil([&] { return parkAttempts > 0; }, std::chrono::seconds(2)));
    EXPECT_EQ(released, held); // Failed disable cannot release either possible front.
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Enabled);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Unknown);
    permitPark = true;
    drm->warmUp();
    ASSERT_TRUE(test::runUntil([&] { return released > held; }, std::chrono::seconds(2)));
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(events.size(), 2u); // Park accepted; unready lock cannot re-enable.
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Disabled);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::None);
    lockReady = true;
    drm->warmUp();
    ASSERT_TRUE(test::runUntil([&] { return reenableAttempts > 0; }, std::chrono::seconds(2)));
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Disabled);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::None);
    permitReenable = true;
    drm->warmUp();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_TRUE(device.commits.back().flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21), 1u);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Sdr);
}

TEST_F(DrmOutputTest, PresentationDiagnosticsDistinguishSoftwareBlankAndConfirmedCrtcDisable)
{
    using display::CrtcState;
    using display::PresentationRoute;
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Unknown);
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Sdr);
    const auto mode = drm->mode();
    ASSERT_TRUE(Output::configure({{drm.get(), mode, true, true, false}}, false));
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Enabled);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Blanked);
    ASSERT_TRUE(Output::configure({{drm.get(), mode, false, false, false}}, false));
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Disabled);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::None);
    EXPECT_FALSE(drm->presentationState().configuredHdrTransport.value_or(true));

    // Even a previously confirmed disabled route is no longer authoritative
    // once we have lost the seat to another master.
    active = false;
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Unknown);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Unknown);
}

TEST_F(DrmOutputTest, FailedDetachAndReprobeNeverClaimPhysicalDarkOrSdr)
{
    using display::CrtcState;
    using display::PresentationRoute;
    ASSERT_TRUE(drm->enable());
    flip(0);
    accept = [](const auto &) { return false; };
    drm->disable(); // Real atomic disable was refused.
    EXPECT_EQ(drm->presentationState().crtc, CrtcState::Unknown);
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Unknown);
    accept = {};
    ASSERT_TRUE(drm->enable());
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Sdr);
    accept = [](const auto &) { return false; };
    EXPECT_FALSE(drm->retireForReprobe(true, false));
    EXPECT_EQ(drm->presentationState().route, PresentationRoute::Unknown);
    EXPECT_FALSE(drm->presentationState().configuredHdrTransport.has_value());
    accept = {};
}

TEST_F(DrmOutputTest, ReprobeCannotCarryAnUnconfirmedPreviouslyDirectPrimary)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    ASSERT_EQ(storage->references, 1);
    drm->setFlipTimeout(std::chrono::milliseconds(50));
    drm->setDirectScanoutEnabled(false);
    ASSERT_TRUE(waitEvents(3)); // The previous direct primary may still be live.
    bool permit = false, attempted = false;
    int parks = 0;
    accept = [&](const auto &commit) {
        bool present = false;
        if (propertyValue(commit.request, 7, 21, &present) == 0 && present) {
            ++parks;
            return permit;
        }
        return true;
    };
    const auto lost = drm->frameDiscarded.connect([&](uint64_t frame) {
        if (frame == events[2].frame && !attempted) {
            attempted = true;
            EXPECT_FALSE(drm->retireForReprobe(true, true));
        }
    });
    ASSERT_TRUE(test::runUntil([&] { return attempted; }, std::chrono::seconds(2)));
    EXPECT_EQ(parks, 1);
    EXPECT_EQ(storage->references, 1);
    permit = true;
    EXPECT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_EQ(parks, 2);
    EXPECT_EQ(storage->references, 0);
}

TEST_F(DrmOutputTest, MissingFlipNeverReleasesAStillPossiblyVisibleClientBuffer)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    ASSERT_EQ(storage->references, 1);
    drm->setFlipTimeout(std::chrono::milliseconds(50));
    drm->setDirectScanoutEnabled(false);
    ASSERT_TRUE(waitEvents(3)); // Replacement queued, no flip or out-fence.
    ASSERT_TRUE(waitEvents(4)); // Watchdog's single blocking recovery submission.
    EXPECT_FALSE(device.commits.back().flags & DRM_MODE_ATOMIC_NONBLOCK);
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(storage->releases, 0);
    flip(3);
    EXPECT_EQ(storage->references, 0);
    EXPECT_EQ(storage->releases, 1);
}

TEST_F(DrmOutputTest, AFrameWithNothingToDrawBeginsButIsNeitherDrawnNorFlipped)
{
    std::vector<double> begun;
    std::vector<bool> forced;
    bool needed = false;
    drm->setBeginFrameCallback([&](double frameTime, bool forceRender) {
        begun.push_back(frameTime);
        forced.push_back(forceRender);
        return needed;
    });
    const auto settle = [] {
        test::runFor(std::chrono::milliseconds(60));
    };
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    const int drawn = prepared;
    const size_t began = begun.size();
    drm->scheduleFrame();
    settle();
    EXPECT_EQ(begun.size(), began + 1);
    EXPECT_FALSE(forced.back());
    EXPECT_EQ(prepared, drawn);
    EXPECT_EQ(events.size(), 2u);
    needed = true;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_GT(begun.back(), begun.front());
    flip(2);
    needed = false;
    drm->setSecureScanout(true);
    ASSERT_TRUE(waitEvents(4));
    EXPECT_TRUE(forced.back());
}

TEST_F(DrmOutputTest, OnlyDrawnFramesAfterACompositorChangeAreCounted)
{
    int counted = 0;
    drm->compositorFrameDrawn = [&] {
        ++counted;
    };
    bool needed = true;
    drm->setBeginFrameCallback([&](double, bool) {
        return needed;
    });
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    EXPECT_EQ(counted, 0);
    drm->noteCompositorChange();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    flip(2);
    EXPECT_EQ(counted, 1);
    needed = false;
    drm->noteCompositorChange();
    drm->scheduleFrame();
    test::runFor(std::chrono::milliseconds(60));
    EXPECT_EQ(events.size(), 3u);
    needed = true;
    drm->scheduleFrame(Output::Reason::Surface);
    ASSERT_TRUE(waitEvents(4));
    EXPECT_EQ(counted, 1);
}

TEST_F(DrmOutputTest, ATintFlipsWithNothingNewToDrawAndSurvivesAWake)
{
    drm->setBeginFrameCallback([](double, bool) {
        return false;
    });
    const auto settle = [] {
        test::runFor(std::chrono::milliseconds(60));
    };
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    ASSERT_TRUE(drm->canApplyOutputColor());

    drm->setOutputColorRequest({.gains = {1.0f, 0.75f, 0.5f}});
    ASSERT_TRUE(waitEvents(2));
    const auto &tinted = device.commits.back();
    EXPECT_FALSE(tinted.flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
    const uint64_t blob = propertyValue(tinted.request, 7, 24);
    EXPECT_NE(blob, 0u);
    flip(1);

    const size_t commits = device.commits.size();
    drm->setOutputColorRequest({.gains = {1.0f, 0.75f, 0.5f}});
    settle();
    EXPECT_EQ(device.commits.size(), commits);

    drm->disable();
    ASSERT_TRUE(drm->enable());
    const auto modeset = std::find_if(device.commits.rbegin(), device.commits.rend(),
                                      [](const auto &commit) {
                                          return (commit.flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
                                                  && !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
                                                  && propertyValue(commit.request, 7, 21) == 1;
                                      });
    ASSERT_NE(modeset, device.commits.rend());
    EXPECT_EQ(propertyValue(modeset->request, 7, 24), blob);
}

TEST_F(DrmOutputTest, RejectedQueuedCommitRetriesWithoutNewDamage)
{
    drm->setBeginFrameCallback([&](double, bool) {
        return scene.hasDamage({output.name, base::Rect(drm->size()), drm->size(), 1, 0, 0});
    });
    ASSERT_TRUE(drm->enable());
    flip(0, 0);

    scene.setBackground({0.25f, 0.25f, 0.25f, 1.0f});
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 0);

    scene.setBackground({0.5f, 0.5f, 0.5f, 1.0f});
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    scene.setBackground({0.75f, 0.75f, 0.75f, 1.0f});
    drm->scheduleFrame();
    ASSERT_TRUE(test::runUntil([&] { return acquired == 4; }, std::chrono::milliseconds(250)));
    ASSERT_EQ(events.size(), 3u);
    ASSERT_FALSE(scene.hasDamage({output.name, base::Rect(drm->size()), drm->size(), 1, 0, 0}));

    bool rejected = false;
    accept = [&](const auto &commit) {
        if (commit.userData && !rejected) {
            rejected = true;
            return false;
        }
        return true;
    };
    flip(2, 0);
    ASSERT_TRUE(rejected);
    // No additional changes or requests. Demand for the final update survives
    // the rejection, and the replacement frame is actually submitted to KMS.
    ASSERT_TRUE(waitEvents(4));
    EXPECT_EQ(acquired, 5);
    EXPECT_EQ(events.back().frame, events[2].frame + 2);
    flip(3, 0);
}

TEST_F(DrmOutputTest, ARejectedCtmRepaintsAnIdleSceneOnceWithTheCompositor)
{
    drm->setBeginFrameCallback([](double, bool) { return false; });
    drm->setRenderCallback([](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.8f, 0.8f, 0.8f, 1});
    });
    recordPixel = true;
    ASSERT_TRUE(drm->enable());
    flip(0);
    accept = [](const auto &commit) { return !propertyValue(commit.request, 7, 24); };
    drm->setOutputColorRequest({.gains = {1, 0.5f, 0.25f}});
    ASSERT_TRUE(waitEvents(2)); // rejected CTM; frame retained with neutral KMS
    EXPECT_EQ(drm->colorPlan().path, render::OutputColorPath::Compositor);
    flip(1);
    ASSERT_TRUE(waitEvents(3)); // no scene damage; one corrective frame
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 102, 51}));
    flip(2);
    const auto count = device.commits.size();
    drm->setOutputColorRequest({render::ColorDomain::DisplayLinear, {1, 0.5f, 0.25f}});
    test::runFor(std::chrono::milliseconds(60));
    EXPECT_EQ(device.commits.size(), count);
    EXPECT_EQ(drm->colorPlan().path, render::OutputColorPath::Compositor);
}

TEST_F(DrmOutputTest, RetainedSoftwarePixelsResumeBeforeTheNewHardwareTint)
{
    drm->setRenderCallback([](render::Renderer &renderer, uint64_t) {
        renderer.clear({0.8f, 0.8f, 0.8f, 1});
    });
    recordPixel = true;
    ASSERT_TRUE(drm->enable());
    flip(0);
    device.blobFails = true;
    drm->setOutputColorRequest({.gains = {1, 0.5f, 0.25f}});
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 102, 51}));
    active = false;
    drm->disable(); // KMS is inactive; keep the in-flight, already tinted FB.
    device.blobFails = false;
    drm->setOutputColorRequest({.gains = {1, 0.75f, 0.5f}});
    ASSERT_EQ(drm->colorPlan().path, render::OutputColorPath::Ctm);
    active = true;
    ASSERT_TRUE(drm->enable());
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 24), 0u);
    flip(2);
    ASSERT_TRUE(waitEvents(4));
    EXPECT_NE(propertyValue(device.commits.back().request, 7, 24), 0u);
    EXPECT_EQ(lastPixel, (std::array<uint8_t, 3> {204, 204, 204}));
}

TEST_F(DrmOutputTest, DisablingDiscardsTheQueuedFrameAndReleasesItsBuffer)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0, 0);
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 0);
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    auto &c = update();
    drm->scheduleFrame();
    test::runFor(std::chrono::milliseconds(60));
    ASSERT_EQ(acquired, 4);
    std::vector<uint64_t> discarded;
    auto connection = drm->frameDiscarded.connect([&](uint64_t frame) {
        discarded.push_back(frame);
    });
    active = false;
    drm->disable();
    EXPECT_EQ(discarded, (std::vector<uint64_t> {events[2].frame, events[2].frame + 1}));
    drm->disable();
    EXPECT_EQ(discarded.size(), 2u);
    connection.reset();
    EXPECT_EQ(events.size(), 3u);
    EXPECT_EQ(released, 2);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(c.events.empty());
}

TEST_F(DrmOutputTest, SubmittedContentSurvivesNewerAppliedContent)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    auto &b = update();
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    EXPECT_TRUE(b.events.empty());
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    EXPECT_EQ(b.seqLo, 43u);
}

TEST_F(DrmOutputTest, RetainedResumeAndOldTokensAreIndependent)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    active = false;
    drm->disable();
    auto &b = update();
    drm->scheduleFrame();
    EXPECT_EQ(released, 0);
    active = true;
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 2u);
    EXPECT_NE(events[0].frame, events[1].frame);
    EXPECT_TRUE(a.events.empty());
    flip(1);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    flip(0);
    EXPECT_EQ(a.events.size(), 1u);
    ASSERT_TRUE(waitEvents(3));
    flip(2, 43);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, FailedCommitsKeepRetryableFeedbackAndReleaseAcquiredTargets)
{
    auto &a = update();
    accept = [](const auto &) {
        return false;
    };
    EXPECT_FALSE(drm->enable());
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(acquired, released);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(a.events.empty());
    accept = {};
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, OutputDestructionInvalidatesQueuedCompletion)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    drm.reset();
    EXPECT_EQ(acquired, released);
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'d'});
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(a.events, std::vector<char> {'d'});
}

TEST_F(DrmOutputTest, PromotionFailureFallsBackToComposedFeedback)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    promote();
    accept = [](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            return true;
        for (const auto &p : commit.request.properties)
            if (p.objectId == 10 && p.propertyId == 1 && p.value < 1000)
                return false;
        return true;
    };
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_GT(device.testCommitCount(), 0u);
    EXPECT_EQ(prepared, 2);
    EXPECT_EQ(drm->directScanoutFrames(), 0u);
    EXPECT_TRUE(b.events.empty());
    EXPECT_EQ(storage->references, 0);
    flip(1, 43);
    EXPECT_EQ(b.flags, 7u);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, ScaleFallbackAndScanoutRetirementRemainSeparate)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    promote();
    scale = 1.25;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    EXPECT_EQ(b.flags, 7u);
    EXPECT_EQ(storage->references, 0);
    auto &c = update();
    promote();
    scale = 1;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(storage->references, 1);
    flip(2, 44);
    EXPECT_EQ(c.flags, 15u);
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(storage->releases, 0);
    scale = 1.25;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(4));
    EXPECT_EQ(storage->references, 1);
    flip(3, 45);
    EXPECT_EQ(storage->references, 0);
    EXPECT_EQ(storage->releases, 1);
}

TEST_F(DrmOutputTest, MixedCompositionAndOverlayHaveDifferentWireFlags)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &background = update();
    auto *backgroundSurface = surface;
    surface = wl_compositor_create_surface(factory);
    int fd = testsupport::makeMemfd(256);
    ASSERT_GE(fd, 0);
    auto *pool = wl_shm_create_pool(shm, fd, 256);
    close(fd);
    auto *overlayBuffer = wl_shm_pool_create_buffer(pool, 0, 8, 8, 32, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    wl_surface_attach(surface, overlayBuffer, 0, 0);
    auto &overlay = update();
    compositor.updateTextures(*egl);
    compositor.surfaces().back()->reparentNode(compositor.surfaceContainer());
    compositor.surfaces().back()->setPosition({0, 0});
    auto *top = compositor.surfaces().back()->node();
    storage = std::make_shared<ScanoutStorage>(base::Size(8, 8));
    top->setScanoutBuffer(storage);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(drm->overlayFrames(), 1u);
    EXPECT_TRUE(background.events.empty());
    EXPECT_TRUE(overlay.events.empty());
    flip(1, 43);
    EXPECT_EQ(background.flags, 7u);
    EXPECT_EQ(overlay.flags, 15u);
    EXPECT_EQ(storage->references, 1);

    const std::array<uint8_t, 4> blue {30, 90, 180, 255};
    const std::vector<uint8_t> color = solidRgba(base::Size(8, 8), blue);
    top->setTexture(egl->createTexture(base::Size(8, 8), color.data()));
    std::vector<std::array<uint8_t, 4>> samples;
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        scene.render(renderer);
        uint8_t pixel[4] = {};
        glReadPixels(2, 13, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        samples.push_back({pixel[0], pixel[1], pixel[2], pixel[3]});
    });
    accept = [](const auto &commit) {
        if (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY)
            return true;
        for (const auto &property : commit.request.properties)
            if (property.objectId == 11 && property.propertyId == 1 && property.value)
                return false;
        return true;
    };
    auto &fallback = update();
    const int previousPrepares = prepared;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(prepared, previousPrepares + 1);
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_NE(samples.front(), blue);
    EXPECT_EQ(samples.back(), blue);
    EXPECT_EQ(storage->references, 1);
    flip(2);
    EXPECT_EQ(fallback.flags, 7u);
    EXPECT_EQ(storage->references, 0);
    EXPECT_EQ(drm->overlayFrames(), 1u);
    drm->setRenderCallback({});
    wl_surface_destroy(surface);
    wl_buffer_destroy(overlayBuffer);
    surface = backgroundSurface;
    ASSERT_GE(roundtrip(), 0);
}

TEST_F(DrmOutputTest, StableOverlayBuffersUseSceneDamageUntilPromotionChanges)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);

    const base::Size overlaySize(8, 8);
    auto node = std::make_unique<scene::SurfaceNode>();
    auto *overlay = node.get();
    overlay->setGeometry({0, 0, 8, 8});
    overlay->setOpaque(true);
    const auto pixels = solidRgba(overlaySize, {30, 90, 180, 255});
    overlay->setTexture(egl->createTexture(overlaySize, pixels.data()));
    ASSERT_TRUE(overlay->texture());
    auto first = std::make_shared<ScanoutStorage>(overlaySize);
    overlay->setScanoutBuffer(first);
    scene.root()->addChild(std::move(node));

    // Inspect whether DRM supplied forced damage before the scene computes
    // its damage. Pbuffers need not support EGL buffer age.
    std::vector<bool> forcedDamage;
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        forcedDamage.push_back(renderer.paintClip.has_value());
        scene.render(renderer);
    });
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_EQ(drm->overlayFrames(), 1u);
    ASSERT_EQ(first->references, 1);

    auto second = std::make_shared<ScanoutStorage>(overlaySize);
    overlay->setScanoutBuffer(second);
    overlay->notifyDamage(base::Rect(0, 0, 8, 8));
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    flip(2, 44);
    EXPECT_EQ(drm->overlayFrames(), 2u);
    EXPECT_EQ(first->references, 0);
    EXPECT_EQ(second->references, 1);

    overlay->setPosition({8, 0});
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(4));
    flip(3, 45);
    EXPECT_EQ(drm->overlayFrames(), 3u);

    overlay->setScanoutBuffer(nullptr);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(5));
    flip(4, 46);
    EXPECT_EQ(drm->overlayFrames(), 3u);
    EXPECT_EQ(second->references, 0);
    EXPECT_EQ(forcedDamage, (std::vector<bool>{true, false, true, true}));
    drm->setRenderCallback({});
}

TEST_F(DrmOutputTest, RetirementPassesTheReplacementFenceAndKeepsItOwned)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    EXPECT_EQ(storage->references, 1);
    outFence.reset(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    ASSERT_TRUE(outFence.isValid());
    scale = 1.25;
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(storage->references, 1);
    EXPECT_FALSE(storage->retiredFence.isValid());
    flip(2);
    EXPECT_EQ(storage->references, 0);
    EXPECT_TRUE(storage->retiredFence.isValid());
    EXPECT_FALSE(storage->retiredFence.isSignaled());
    const uint64_t value = 1;
    ASSERT_EQ(write(outFence.get(), &value, sizeof(value)), sizeof(value));
    EXPECT_TRUE(storage->retiredFence.isSignaled());
}

TEST_F(DrmOutputTest, DisconnectedClientDoesNotInvalidateAcceptedToken)
{
    update();
    ASSERT_TRUE(drm->enable());
    for (auto &f : feedbacks) {
        if (f->proxy)
            wp_presentation_feedback_destroy(f->proxy);
        f->proxy = nullptr;
    }
    wl_surface_destroy(surface);
    surface = nullptr;
    wl_buffer_destroy(buffer);
    buffer = nullptr;
    wp_presentation_destroy(manager);
    manager = nullptr;
    wl_shm_destroy(shm);
    shm = nullptr;
    wl_compositor_destroy(factory);
    factory = nullptr;
    wl_registry_destroy(registry);
    registry = nullptr;
    wl_display_disconnect(client);
    client = nullptr;
    wl_display_destroy_clients(server);
    Output::dispatchPageFlip(events.front(), 123, 456789, 42);
    EXPECT_EQ(pacing, 1);
    EXPECT_EQ(released, 0);
}

TEST_F(DrmOutputTest, MissingModeBlobAndUninitializedOutputAreSafe)
{
    auto &a = update();
    device.blobFails = true;
    EXPECT_FALSE(drm->enable());
    EXPECT_TRUE(events.empty());
    EXPECT_TRUE(a.events.empty());
    Output uninitialized(
            &device, {},
            [] {
                return false;
            },
            true);
    EXPECT_FALSE(uninitialized.enable());
}

TEST_F(DrmOutputTest, ElapsedTimeAndStaleEventsCannotPresentOrRetirePendingContent)
{
    auto &a = update();
    ASSERT_TRUE(drm->enable());
    clockOffset += std::chrono::minutes(5);
    drm->scheduleFrame();
    test::processPendingEvents();
    Output::dispatchPageFlip({drm->weakPtr(), events.front().frame + 100}, 123, 456789, 42);
    ASSERT_GE(roundtrip(), 0);
    EXPECT_TRUE(a.events.empty());
    EXPECT_EQ(events.size(), 2u);
    EXPECT_EQ(released, 0);
    EXPECT_EQ(pacing, 0);
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    flip(1);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, OnDemandRetryAfterBothAttemptsFailUsesTheSameContent)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    int failures = 0;
    accept = [&](const auto &commit) {
        if (!(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY) && failures < 2) {
            ++failures;
            return false;
        }
        return true;
    };
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    EXPECT_EQ(failures, 2);
    EXPECT_TRUE(b.events.empty());
    EXPECT_EQ(acquired - released, 2);
    flip(1, 43);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
    EXPECT_EQ(b.flags, 7u);
}

TEST_F(DrmOutputTest, FailedTargetAcquisitionCanBeRetriedOrAbandoned)
{
    auto &a = update();
    acquireFails = true;
    EXPECT_FALSE(drm->enable());
    EXPECT_EQ(acquired, 0);
    EXPECT_TRUE(events.empty());
    EXPECT_TRUE(a.events.empty());
    acquireFails = false;
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_EQ(a.events, std::vector<char> {'p'});
    auto &b = update();
    wl_surface_destroy(surface);
    surface = nullptr;
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(b.events, std::vector<char> {'d'});
}

TEST_F(DrmOutputTest, ResumeRetainsPendingBufferUntilMeasuredCompletion)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &b = update();
    ASSERT_TRUE(waitEvents(2));
    active = false;
    drm->disable();
    auto &c = update();
    EXPECT_EQ(acquired - released, 2);
    active = true;
    ASSERT_TRUE(drm->enable());
    ASSERT_EQ(events.size(), 3u);
    EXPECT_NE(events[1].frame, events[2].frame);
    EXPECT_EQ(acquired - released, 1);
    EXPECT_TRUE(b.events.empty());
    flip(2, 44);
    EXPECT_EQ(b.events, std::vector<char> {'p'});
    EXPECT_TRUE(c.events.empty());
    flip(1, 43);
    EXPECT_EQ(b.events.size(), 1u);
    ASSERT_TRUE(waitEvents(4));
    flip(3, 45);
    EXPECT_EQ(c.events, std::vector<char> {'p'});
}

TEST_F(DrmOutputTest, NonparticipatingContentIsDiscardedAtSuccessfulSubmission)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    compositor.surfaces().front()->setPosition({100, 100});
    auto &hidden = update();
    ASSERT_TRUE(waitEvents(2));
    ASSERT_GE(roundtrip(), 0);
    EXPECT_EQ(hidden.events, std::vector<char> {'d'});
    flip(1);
    EXPECT_EQ(hidden.events.size(), 1u);
}

} // namespace

TEST_F(DrmOutputTest, HotplugRetirementKeepsRawFlipCookieAliveAfterOutputDestruction)
{
    // Up to two frames are in flight, and on a slow run the flip timeout
    // may retire the older one before the output goes.
    std::vector<std::unique_ptr<Output::FlipEvent>> retired;
    drm->setEventRetirementHandler([&](auto event) {
        retired.push_back(std::move(event));
    });
    ASSERT_TRUE(drm->enable());
    update();
    ASSERT_TRUE(waitEvents(1));
    ASSERT_TRUE(drm->retireForReprobe(false));
    EXPECT_FALSE(drm->isEnabled());
    const int before = released;
    drm.reset();
    std::vector<Output::FlipEvent *> raw;
    for (const auto &commit : device.commits)
        if (commit.userData)
            raw.push_back(static_cast<Output::FlipEvent *>(commit.userData));
    ASSERT_FALSE(raw.empty());
    ASSERT_EQ(retired.size(), raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        EXPECT_EQ(retired[i].get(), raw[i]);
        EXPECT_FALSE(raw[i]->output);
    }
    for (auto *event : raw)
        Output::dispatchPageFlip(*event, 123, 456, 1);
    EXPECT_EQ(released, before);
}

TEST_F(DrmOutputTest, FailedRetirementRetainsScanoutAndRetryOmitsVanishedConnector)
{
    ASSERT_TRUE(drm->enable());
    const int before = released;
    accept = [](const auto &) {
        return false;
    };
    EXPECT_FALSE(drm->retireForReprobe(false));
    EXPECT_EQ(released, before);
    accept = [](const auto &commit) {
        for (const auto &property : commit.request.properties)
            EXPECT_NE(property.objectId, 3u);
        return true;
    };
    EXPECT_TRUE(drm->retireForReprobe(false));
    EXPECT_GT(released, before);
    accept = {};
}

TEST_F(DrmOutputTest, RetirementThatKeepsItsRouteLeavesTheFrameOnScreen)
{
    ASSERT_TRUE(drm->enable());
    const auto commits = device.commits.size();
    const int before = released;
    EXPECT_TRUE(drm->retireForReprobe(true, true));
    EXPECT_EQ(device.commits.size(), commits);
    EXPECT_GT(released, before);
    EXPECT_FALSE(drm->isEnabled());
}

TEST_F(DrmOutputTest, RetirementThatKeepsItsRouteStillTurnsOffAClientBuffer)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_EQ(drm->directScanoutFrames(), 1u);
    const auto commits = device.realCommitCount();
    EXPECT_TRUE(drm->retireForReprobe(true, true));
    ASSERT_EQ(device.realCommitCount(), commits + 1);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21, &found), 0u);
    EXPECT_TRUE(found) << "the CRTC was not turned off";
}

TEST_F(DrmOutputTest, ReprobeBlanksARouteWithPotentiallyBakedPixels)
{
    ASSERT_TRUE(drm->enable());
    flip(0);
    EXPECT_TRUE(drm->scanoutFeedbackEligible());
    device.blobFails = true;
    drm->setOutputColorRequest({.gains = {1, 0.5f, 0.25f}});
    ASSERT_TRUE(waitEvents(2));
    ASSERT_EQ(drm->colorPlan().path, render::OutputColorPath::Compositor);
    EXPECT_FALSE(drm->scanoutFeedbackEligible());
    const auto before = device.realCommitCount();
    ASSERT_TRUE(drm->retireForReprobe(true, true));
    ASSERT_EQ(device.realCommitCount(), before + 1);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 7, 21, &found), 0u);
    EXPECT_TRUE(found);
}

TEST_F(DrmOutputTest, ModesetDoesNotCopyBakedPixelsWhileANeutralFlipIsPending)
{
    ASSERT_TRUE(drm->enable());
    flip(0);
    device.blobFails = true;
    drm->setOutputColorRequest({.gains = {1, 0.5f, 0.25f}});
    ASSERT_TRUE(waitEvents(2));
    ASSERT_EQ(drm->colorPlan().path, render::OutputColorPath::Compositor);
    flip(1);
    device.blobFails = false;
    drm->setOutputColorRequest({.gains = {1, 0.75f, 0.5f}});
    ASSERT_TRUE(waitEvents(3));
    ASSERT_EQ(drm->colorPlan().path, render::OutputColorPath::Ctm);
    // The neutral-buffer flip has not completed. GETCRTC could return the
    // previous, software-adjusted primary; do not even attempt an export.
    device.exportedCrtcs.clear();
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_TRUE(device.exportedCrtcs.empty());
}

TEST_F(DrmOutputTest, ModesetBufferCarriesOverTheFrameTheCrtcShows)
{
    const ScopedFd node(open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC));
    if (!node.isValid())
        GTEST_SKIP() << "No render node for the previous DRM master's buffer";
    std::unique_ptr<gbm_device, decltype(&gbm_device_destroy)> gbm(gbm_create_device(node.get()),
                                                                   gbm_device_destroy);
    std::unique_ptr<gbm_bo, decltype(&gbm_bo_destroy)> bo(
            gbm ? gbm_bo_create(gbm.get(), 16, 16, GBM_FORMAT_XRGB8888,
                                GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING)
                : nullptr,
            gbm_bo_destroy);
    if (!bo)
        GTEST_SKIP() << "No linear buffer on the render node";
    uint32_t stride = 0;
    void *mapping = nullptr;
    auto *pixels = static_cast<uint8_t *>(
            gbm_bo_map(bo.get(), 0, 0, 16, 16, GBM_BO_TRANSFER_WRITE, &stride, &mapping));
    ASSERT_NE(pixels, nullptr);
    for (int row = 0; row < 16; ++row)
        std::fill_n(pixels + row * stride, 16 * 4, uint8_t(0x80));
    gbm_bo_unmap(bo.get(), mapping);
    const auto shown = [&](base::Size size, render::DmaBufAttributes *attributes) {
        attributes->size = size;
        attributes->format = DRM_FORMAT_XRGB8888;
        attributes->modifier = DRM_FORMAT_MOD_LINEAR;
        attributes->planes.push_back({ScopedFd(gbm_bo_get_fd(bo.get())), 0, stride});
        return true;
    };
    ASSERT_TRUE(drm->enable());
    render::DmaBufAttributes probe;
    shown({16, 16}, &probe);
    if (!egl->importDmaBuf(probe))
        GTEST_SKIP() << "This renderer cannot sample the render node's buffers";

    device.crtcFramebuffer = [&](uint32_t, render::DmaBufAttributes *attributes) {
        return shown({16, 16}, attributes);
    };
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, true));
    EXPECT_TRUE(device.exportedCrtcs.empty());
    checkPixel = 0x80;
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_EQ(device.exportedCrtcs, std::vector<uint32_t> {7});
    EXPECT_TRUE(drm->isEnabled());
    EXPECT_FALSE(drm->takeCarriedFrame());

    drm->setKeepCarriedFrame(true);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    const auto carried = drm->takeCarriedFrame();
    ASSERT_TRUE(carried);
    EXPECT_EQ(carried->size(), base::Size(16, 16));
    EXPECT_FALSE(drm->takeCarriedFrame());
    drm->setKeepCarriedFrame(false);

    drm->setSecureScanout(true);
    drm->setCarryOverWhileSecure(true);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_EQ(device.exportedCrtcs.size(), 3u);
    drm->setSecureScanout(false);
    drm->setCarryOverWhileSecure(false);
    device.exportedCrtcs.clear();

    device.crtcFramebuffer = [&](uint32_t, render::DmaBufAttributes *attributes) {
        return shown({8, 8}, attributes);
    };
    checkPixel = 0;
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, true}}, false));
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_EQ(device.exportedCrtcs.size(), 1u);
}

TEST_F(DrmOutputTest, ModesetOfABlockedOrBlankedOutputStaysBlack)
{
    device.crtcFramebuffer = [](uint32_t, render::DmaBufAttributes *) {
        ADD_FAILURE() << "the CRTC's frame was read";
        return false;
    };
    checkPixel = 0;
    drm->setSecureScanout(true);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    drm->setSecureScanout(false);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true, true}}, false));
    EXPECT_TRUE(drm->isBlanked());
    EXPECT_TRUE(device.exportedCrtcs.empty());
}

TEST_F(DrmOutputTest, PopupDemotionAndReturnRetireOnlyOnReplacementFlip)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    ASSERT_EQ(storage->references, 1);
    auto *popup =
            scene.root()->addChild(std::make_unique<scene::ColorNode>(render::Color {0, 1, 0, 1}));
    popup->setGeometry({0, 0, 8, 8});
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(storage->references, 1);
    flip(2);
    EXPECT_EQ(storage->references, 0);
    popup->setVisible(false);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(4));
    flip(3);
    EXPECT_EQ(storage->references, 1);
    EXPECT_EQ(drm->directScanoutFrames(), 2u);
}

TEST_F(DrmOutputTest, TestOnlyRejectionComposesTheSameFrameAndCanPromoteAgain)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    auto &feedback = update();
    promote();
    accept = [](const auto &commit) {
        return !(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
    };
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    EXPECT_EQ(feedback.flags, 7u);
    EXPECT_EQ(storage->references, 0);
    accept = {};
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    flip(2);
    EXPECT_EQ(storage->references, 1);
}

TEST_F(DrmOutputTest, ScreenshotForcesCompositionUntilPresentedThenResumesStaticScanout)
{
    wayland::ImageCaptureManager capture(
            server,
            [](const wl_client *) {
                return true;
            },
            [&] {
                drm->scheduleFrame();
            });
    auto *captureGlobal = wayland::createOutputGlobal(server, &output);

    struct Client {
        ext_output_image_capture_source_manager_v1 *sources = nullptr;
        ext_image_copy_capture_manager_v1 *copies = nullptr;
        wl_output *output = nullptr;
        bool ready = false;
        bool failed = false;
    } clientState;

    auto *captureRegistry = wl_display_get_registry(client);
    const wl_registry_listener globals = {
            [](void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t) {
                auto &state = *static_cast<Client *>(data);
                if (!strcmp(interface, "ext_output_image_capture_source_manager_v1"))
                    state.sources = static_cast<ext_output_image_capture_source_manager_v1 *>(
                            wl_registry_bind(registry, name,
                                             &ext_output_image_capture_source_manager_v1_interface,
                                             1));
                else if (!strcmp(interface, "ext_image_copy_capture_manager_v1"))
                    state.copies = static_cast<ext_image_copy_capture_manager_v1 *>(
                            wl_registry_bind(registry, name,
                                             &ext_image_copy_capture_manager_v1_interface, 1));
                else if (!strcmp(interface, "wl_output")) {
                    if (state.output)
                        wl_output_destroy(state.output);
                    state.output = static_cast<wl_output *>(
                            wl_registry_bind(registry, name, &wl_output_interface, 2));
                }
            },
            [](void *, wl_registry *, uint32_t) {}};
    wl_registry_add_listener(captureRegistry, &globals, &clientState);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(clientState.sources);
    ASSERT_TRUE(clientState.copies);
    drm->setPrepareCallback([&](render::Renderer &renderer, uint64_t frame) {
        renderer.setOutputContext(
                {output.name, {0, 0, 16, 16}, {16, 16}, 1, 0, frame});
        compositor.updateTextures(renderer);
        compositor.frameSubmitted(frame);
    });
    drm->setScanoutPlanner([&](const base::Size &size, size_t count) {
        return capture.hasPending(output.name) ? scene::OverlayPlan()
                                               : scene::proposeOverlays(*scene.root(), size, count);
    });
    drm->setRenderCallback([&](render::Renderer &renderer, uint64_t) {
        scene.render(renderer);
        capture.renderPending(renderer, [&](bool) {
            scene.render(renderer);
        });
    });
    auto presented = drm->imagePresented.connect([&](uint64_t frame, uint64_t time) {
        capture.presented(frame, time);
    });
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1);
    ASSERT_EQ(storage->references, 1);
    const auto directFrames = drm->directScanoutFrames();
    std::printf("Capture transition renderer: %s\n", glGetString(GL_RENDERER));
    std::vector<uint8_t> pattern = solidRgba(base::Size(16, 16), {25, 80, 190, 255});
    const std::array<uint8_t, 4> red {200, 40, 70, 255};
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 8; ++x)
            std::copy(red.begin(), red.end(), pattern.begin() + (y * 16 + x) * 4);
    compositor.surfaces().front()->node()->setTexture(
            egl->createTexture(base::Size(16, 16), pattern.data()));

    auto *source = ext_output_image_capture_source_manager_v1_create_source(clientState.sources,
                                                                            clientState.output);
    auto *session = ext_image_copy_capture_manager_v1_create_session(clientState.copies, source, 0);
    static const ext_image_copy_capture_session_v1_listener sessionListener = {
            [](void *, auto *, uint32_t, uint32_t) { },
            [](void *, auto *, uint32_t) { },
            [](void *, auto *, wl_array *) { },
            [](void *, auto *, uint32_t, wl_array *) { },
            [](void *, auto *) { },
            [](void *, auto *) { }};
    ext_image_copy_capture_session_v1_add_listener(session, &sessionListener, nullptr);
    auto *frame = ext_image_copy_capture_session_v1_create_frame(session);
    static const ext_image_copy_capture_frame_v1_listener frameListener = {
            [](void *, auto *, uint32_t) {},
            [](void *, auto *, int32_t, int32_t, int32_t, int32_t) {},
            [](void *, auto *, uint32_t, uint32_t, uint32_t) {},
            [](void *data, auto *) {
                static_cast<Client *>(data)->ready = true;
            },
            [](void *data, auto *, uint32_t) {
                static_cast<Client *>(data)->failed = true;
            }};
    ext_image_copy_capture_frame_v1_add_listener(frame, &frameListener, &clientState);
    ScopedFd fd(testsupport::makeMemfd(1024));
    auto *pixels = static_cast<uint32_t *>(
            mmap(nullptr, 1024, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0));
    ASSERT_NE(pixels, MAP_FAILED);
    std::fill_n(pixels, 256, 0xdeadbeef);
    auto *pool = wl_shm_create_pool(shm, fd.get(), 1024);
    auto *destination = wl_shm_pool_create_buffer(pool, 0, 16, 16, 64, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, destination);
    ext_image_copy_capture_frame_v1_capture(frame);
    ASSERT_GE(roundtrip(), 0);
    ASSERT_TRUE(capture.hasPending(output.name));
    ASSERT_TRUE(waitEvents(3));
    EXPECT_EQ(drm->directScanoutFrames(), directFrames);
    EXPECT_EQ(storage->references, 1);
    EXPECT_FALSE(clientState.ready);
    flip(2);
    EXPECT_TRUE(clientState.ready);
    EXPECT_FALSE(clientState.failed);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x)
            {
                const uint8_t *rgba = pattern.data() + (y * 16 + x) * 4;
                EXPECT_EQ(pixels[y * 16 + x], uint32_t(rgba[3]) << 24 | uint32_t(rgba[0]) << 16
                                                      | uint32_t(rgba[1]) << 8 | rgba[2]);
            }
    EXPECT_FALSE(capture.hasPending(output.name));
    EXPECT_EQ(storage->references, 0);
    ASSERT_TRUE(waitEvents(4));
    flip(3);
    EXPECT_EQ(drm->directScanoutFrames(), directFrames + 1);
    EXPECT_EQ(storage->references, 1);

    presented.reset();
    drm->setScanoutPlanner({});
    drm->setRenderCallback({});
    ext_image_copy_capture_frame_v1_destroy(frame);
    ext_image_copy_capture_session_v1_destroy(session);
    ext_image_capture_source_v1_destroy(source);
    wl_buffer_destroy(destination);
    ext_image_copy_capture_manager_v1_destroy(clientState.copies);
    ext_output_image_capture_source_manager_v1_destroy(clientState.sources);
    wl_output_destroy(clientState.output);
    wl_registry_destroy(captureRegistry);
    ASSERT_GE(roundtrip(), 0);
    wayland::removeOutputGlobal(captureGlobal);
    munmap(pixels, 1024);
}

TEST_F(DrmOutputTest, SecureScanoutStopsPromotionAndDisablesTheApplicationPlane)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_EQ(drm->directScanoutFrames(), 1u);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure() == false);

    drm->setSecureScanout(true);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));

    EXPECT_EQ(drm->directScanoutFrames(), 1u);
    const auto &request = device.commits.back().request;
    bool found = false;
    EXPECT_EQ(propertyValue(request, 11, 1, &found), 0u);
    EXPECT_TRUE(found) << "the overlay plane was not programmed off";

    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    flip(2, 44);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, AFrameDrawnMidLockTransitionIsNotSecure)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    bool settled = false;
    std::vector<double> checked;
    drm->setSecureContentCheck([&](double frameTime) {
        checked.push_back(frameTime);
        return settled;
    });

    drm->setSecureScanout(true);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    ASSERT_FALSE(checked.empty());
    EXPECT_GE(checked.back(), 0) << "the check needs the frame's own draw time";

    settled = true;
    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    flip(2, 44);
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, AFrameInFlightWhenATransitionStartsDoesNotCompleteIt)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->setSecureScanout(true);
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_TRUE(drm->lastPresentedFrameWasSecure());

    update();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(3));
    drm->withdrawSecurePresentation();
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
    flip(2, 44);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, SecurePresentationIsWithdrawnUntilTheNextFrameLands)
{
    update();
    drm->setSecureScanout(true);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(drm->lastPresentedFrameWasSecure());

    drm->setSecureScanout(false);
    EXPECT_FALSE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, ADarkOutputNeverHoldsTheSecureBarrierOpen)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    drm->setSecureScanout(true);

    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    ASSERT_FALSE(drm->isEnabled());
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

TEST_F(DrmOutputTest, DpmsOfOneRouteLeavesPeerWithPendingFlipUntouched)
{
    auto second = secondOutput();
    ASSERT_TRUE(second);
    ASSERT_TRUE(drm->enable());
    ASSERT_TRUE(second->enable());
    ASSERT_EQ(events.size(), 2u);
    unsigned peerDiscarded = 0;
    auto observe = second->frameDiscarded.connect([&](uint64_t) { ++peerDiscarded; });

    drm->setSecureScanout(true);
    device.commits.clear();
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
    EXPECT_TRUE(second->isEnabled());
    EXPECT_EQ(peerDiscarded, 0u);
    // The disabled and recovered route is the only one tested and committed.
    ASSERT_EQ(device.commits.size(), 4u);
    for (const auto &commit : device.commits)
        for (const auto &property : commit.request.properties) {
            EXPECT_NE(property.objectId, 4u); // Peer connector.
            EXPECT_NE(property.objectId, 8u); // Peer CRTC.
            EXPECT_NE(property.objectId, 12u); // Peer primary plane.
        }
}

TEST_F(DrmOutputTest, DpmsWakeWhileLockedComesBackSecureFromItsFirstFrame)
{
    update();
    ASSERT_TRUE(drm->enable());
    flip(0);
    update();
    promote();
    drm->scheduleFrame();
    ASSERT_TRUE(waitEvents(2));
    flip(1, 43);
    ASSERT_EQ(drm->directScanoutFrames(), 1u);

    drm->setSecureScanout(true);
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), false}}, false));
    ASSERT_FALSE(drm->isEnabled());

    const size_t before = device.commits.size();
    ASSERT_TRUE(Output::configure({{drm.get(), drm->mode(), true}}, false));
    ASSERT_TRUE(drm->isEnabled());
    ASSERT_GT(device.commits.size(), before);

    EXPECT_EQ(drm->directScanoutFrames(), 1u);
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 11, 1, &found), 0u);
    EXPECT_TRUE(found) << "the overlay plane survived the wake";
    EXPECT_TRUE(drm->lastPresentedFrameWasSecure());
}

// Use real ten-bit EGL pbuffers and the production configure/scanout/renderer
// path, substituting only the framebuffer provider and KMS ioctl device. This
// checks atomic software state, not physical link depth, EDID accuracy or HDMI.
namespace {
std::string rgbPqSinkEdid(uint8_t peakCode)
{
    std::string edid(256, '\0');
    const std::array<unsigned char, 8> header {0, 255, 255, 255, 255, 255, 255, 0};
    std::copy(header.begin(), header.end(), edid.begin());
    edid[126] = 1;
    const std::array<unsigned char, 13> cta {2, 3, 13, 0, 0xe3, 5, 0x80, 0,
                                              0xe4, 6, 4, 1, peakCode};
    std::copy(cta.begin(), cta.end(), edid.begin() + 128);
    for (size_t start : {0u, 128u}) {
        unsigned sum = 0;
        for (size_t i = 0; i < 127; ++i)
            sum += static_cast<unsigned char>(edid[start + i]);
        edid[start + 127] = char(0u - sum);
    }
    return edid;
}

struct HdrHead {
    uint32_t format = DRM_FORMAT_XBGR2101010;
    uint64_t modifier = DRM_FORMAT_MOD_LINEAR;
    int acquired = 0;
    int released = 0;
    bool readPixel = false;
    bool hasFreeBuffer = true;
    std::vector<uint8_t> red;
    std::vector<std::array<uint8_t,3>> samples;
    std::unique_ptr<Output> output;

    bool init(cutefish::testing::FakeDrmDevice &device, render::EglRenderer &renderer,
              uint32_t connector, bool eligible, uint8_t peakCode = 128, bool inherited = false,
              bool withCtm = false)
    {
        Output::Config config;
        config.connectorId = connector;
        config.crtcId = connector + 20;
        config.crtcIndex = 0;
        config.planeId = connector + 40;
        config.name = "kms-" + std::to_string(connector);
        config.mode.hdisplay = config.mode.vdisplay = 16;
        config.mode.htotal = config.mode.vtotal = 20;
        config.mode.clock = 30;
        config.allowHdr = true;
        config.edid = eligible ? rgbPqSinkEdid(peakCode) : "";
        config.crtcProperties.insert("ACTIVE", 10, 0);
        config.crtcProperties.insert("MODE_ID", 11, 0);
        if (withCtm)
            config.crtcProperties.insert("CTM", 16, 0);
        config.connectorProperties.insert("CRTC_ID", 12, 0);
        config.connectorProperties.insert("HDR_OUTPUT_METADATA",
                                          {13, inherited ? 77u : 0u, DRM_MODE_PROP_BLOB, {}, {}});
        config.connectorProperties.insert("Colorspace", {14, 3, DRM_MODE_PROP_ENUM, {},
                                                          {{"Default", 3}, {"BT2020_RGB", 19}}});
        config.connectorProperties.insert("max bpc", {15, 8, DRM_MODE_PROP_RANGE, std::pair{8u,12u}, {}});
        backend::DrmPlane plane;
        plane.id = config.planeId;
        plane.type = DRM_PLANE_TYPE_PRIMARY;
        plane.possibleCrtcs = 1;
        uint32_t pid = 100;
        for (const auto &name : Output::requiredPlaneProperties())
            plane.properties.insert(name, pid++, 0);
        plane.formats[DRM_FORMAT_XRGB8888] = {DRM_FORMAT_MOD_LINEAR};
        if (eligible)
            plane.formats[format] = {DRM_FORMAT_MOD_LINEAR};
        config.planes.push_back(plane);
        if (!eligible)
            format = DRM_FORMAT_XRGB8888;
        device.maxCursor = {};
        output = std::make_unique<Output>(&device, std::move(config), [] { return true; }, true);
        auto make = [&renderer](base::Size size) {
            return render::EglRenderTarget::createPbuffer(renderer.eglDisplay(),
                                                           renderer.eglConfig(), size);
        };
        return output->init(&renderer, make({16,16}), [this]() {
            if (readPixel) {
                uint8_t pixel[4] {};
                glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
                red.push_back(pixel[0]);
                samples.push_back({pixel[0], pixel[1], pixel[2]});
            }
            auto fb = std::make_unique<Output::CompositedBuffer>();
            fb->primary.framebufferId = 1000 + ++acquired;
            fb->primary.format = format;
            fb->primary.modifier = modifier;
            fb->primary.sourceRect = base::Rect(base::Size(16,16));
            fb->release = [this] { ++released; };
            return fb;
        }, make, [this] { return hasFreeBuffer; });
    }
};
}

TEST(DrmHdrTransaction, PerConnectorRealRgb10TargetsRejectedRoutesAndBlobLifetime)
{
    auto renderer = render::EglRendererTestAccess::create(2); // RGB10_A2 EGL config
    if (!renderer || !render::EglRenderTarget::configHasTenBitColor(renderer->eglDisplay(),
                                                                    renderer->eglConfig()))
        GTEST_SKIP() << "No EGL ten-bit pbuffer";
    cutefish::testing::FakeDrmDevice device;
    HdrHead pq, sdr;
    ASSERT_TRUE(pq.init(device, *renderer, 1, true));
    ASSERT_TRUE(sdr.init(device, *renderer, 2, false));
    if (!renderer->supportsManagedColor())
        GTEST_SKIP() << "No managed FP16 renderer";
    EXPECT_TRUE(pq.output->supportsHdr());
    EXPECT_FALSE(sdr.output->supportsHdr());
    const auto mode = pq.output->mode();
    const std::vector<Output::Configuration> request {
        {pq.output.get(), mode, true, false, true, 240},
        {sdr.output.get(), mode, true, false, false, 203},
    };
    backend::DrmCommitStatus status;
    ASSERT_TRUE(Output::configure(request, true, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Success);
    EXPECT_FALSE(pq.output->hdrActive());
    EXPECT_EQ(pq.output->requestedReferenceWhite(), 203);
    EXPECT_EQ(device.realCommitCount(), 0u);
    ASSERT_EQ(device.testCommitCount(), 1u);
    EXPECT_EQ(pq.acquired, pq.released);
    EXPECT_EQ(sdr.acquired, sdr.released);
    auto metadata = [&](const auto &commit, uint32_t connector) {
        bool found;
        const auto value = propertyValue(commit.request, connector, 13, &found);
        return std::pair(found, uint32_t(value));
    };
    const auto trial = metadata(device.commits.back(), 1);
    EXPECT_TRUE(trial.first);
    EXPECT_NE(trial.second, 0u);
    EXPECT_EQ(std::count(device.destroyedBlobs.begin(), device.destroyedBlobs.end(), trial.second), 1);
    EXPECT_FALSE(metadata(device.commits.back(), 2).first);

    ASSERT_TRUE(Output::configure(request, false, &status));
    EXPECT_TRUE(pq.output->hdrActive());
    EXPECT_EQ(pq.output->hdrReferenceWhite(), 240);
    EXPECT_EQ(pq.output->hdrPeakLuminance(), 800);
    EXPECT_FALSE(sdr.output->hdrActive());
    EXPECT_TRUE(sdr.output->isEnabled());
    ASSERT_EQ(device.realCommitCount(), 1u);
    const auto live = metadata(device.commits.back(), 1);
    EXPECT_TRUE(live.first);
    EXPECT_NE(live.second, 0u);
    EXPECT_NE(live.second, trial.second);
    EXPECT_EQ(metadata(device.commits[1], 1), live);
    EXPECT_EQ(std::count(device.destroyedBlobs.begin(), device.destroyedBlobs.end(), live.second), 0);
    EXPECT_EQ(propertyValue(device.commits.back().request, 1, 14), 19u);
    EXPECT_EQ(propertyValue(device.commits.back().request, 1, 15), 10u);
    EXPECT_FALSE(metadata(device.commits.back(), 2).first);

    auto changed = request;
    changed.resize(1);
    changed.front().referenceWhite = 320;
    const int peerAcquired = sdr.acquired;
    for (bool failTest : {true, false}) {
        device.commitFilter = [failTest](const auto &commit) {
            return !failTest && (commit.flags & DRM_MODE_ATOMIC_TEST_ONLY);
        };
        ASSERT_FALSE(Output::configure(changed, false, &status));
        EXPECT_EQ(status, failTest ? backend::DrmCommitStatus::TestFailed : backend::DrmCommitStatus::CommitFailed);
        EXPECT_TRUE(pq.output->hdrActive());
        EXPECT_EQ(pq.output->requestedReferenceWhite(), 240);
        const auto failed = metadata(device.commits.back(), 1);
        EXPECT_NE(failed.second, live.second);
        EXPECT_EQ(std::count(device.destroyedBlobs.begin(), device.destroyedBlobs.end(), failed.second), 1);
        EXPECT_EQ(std::count(device.destroyedBlobs.begin(), device.destroyedBlobs.end(), live.second), 0);
    }
    device.commitFilter = {};
    auto previous = device.commits.size();
    pq.modifier = 0xbad;
    EXPECT_FALSE(Output::configure(changed, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::PreparationFailed);
    EXPECT_EQ(device.commits.size(), previous);
    pq.modifier = DRM_FORMAT_MOD_LINEAR;
    changed.front().referenceWhite = 0;
    EXPECT_FALSE(Output::configure(changed, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::InvalidRequest);
    EXPECT_EQ(device.commits.size(), previous);
    EXPECT_EQ(sdr.acquired, peerAcquired);

    pq.format = DRM_FORMAT_XRGB8888;
    ASSERT_TRUE(Output::configure({{pq.output.get(), mode, true, false, false, 270}}, false));
    EXPECT_FALSE(pq.output->hdrActive());
    EXPECT_EQ(pq.output->requestedReferenceWhite(), 270);
    EXPECT_EQ(metadata(device.commits.back(), 1), std::make_pair(true, 0u));
    EXPECT_EQ(propertyValue(device.commits.back().request, 1, 14), 3u);
    EXPECT_EQ(propertyValue(device.commits.back().request, 1, 15), 8u);
    EXPECT_EQ(std::count(device.destroyedBlobs.begin(), device.destroyedBlobs.end(), live.second), 1);
    EXPECT_EQ(sdr.acquired, peerAcquired);
}

TEST(DrmHdrTransaction, TwoIndependentHdrRoutesAndRollbackKeepPreviousPqFrameAndMetadata)
{
    auto renderer = render::EglRendererTestAccess::create(2);
    if (!renderer || !render::EglRenderTarget::configHasTenBitColor(renderer->eglDisplay(),
                                                                    renderer->eglConfig())
        || !renderer->supportsManagedColor())
        GTEST_SKIP() << "No managed ten-bit EGL renderer";
    cutefish::testing::FakeDrmDevice card, other;
    HdrHead first, peer, third;
    ASSERT_TRUE(first.init(card, *renderer, 1, true));
    ASSERT_TRUE(peer.init(card, *renderer, 2, true, 64)); // 50 * 2^(64/32) = 200
    ASSERT_TRUE(third.init(other, *renderer, 1, false));
    const auto mode = first.output->mode();
    ASSERT_TRUE(Output::configure({{first.output.get(), mode, true, false, true, 250},
                                   {peer.output.get(), mode, true, false, true, 300}}, false));
    const auto firstBlob = propertyValue(card.commits.back().request, 1, 13);
    const auto peerBlob = propertyValue(card.commits.back().request, 2, 13);
    ASSERT_NE(firstBlob, 0u);
    ASSERT_NE(peerBlob, 0u);
    ASSERT_NE(firstBlob, peerBlob);
    EXPECT_EQ(first.output->hdrReferenceWhite(), 250);
    EXPECT_EQ(peer.output->hdrReferenceWhite(), 200); // requested value survives the panel cap
    EXPECT_EQ(peer.output->requestedReferenceWhite(), 300);

    // Turning off one PQ route and programming another GPU: a later GPU failure
    // must reinstall the still-live original HDR metadata and framebuffer id.
    const auto originalFb = propertyValue(card.commits.back().request, 41, 100); // FB_ID
    const auto previous = card.commits.size();
    const int peerAcquired = peer.acquired;
    first.format = DRM_FORMAT_XRGB8888;
    other.commitFilter = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    backend::DrmCommitStatus status;
    ASSERT_FALSE(Output::configure({{first.output.get(), mode, true, false, false, 120},
                                    {third.output.get(), mode, true}}, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::CommitFailed);
    ASSERT_EQ(card.commits.size(), previous + 3); // test, commit, rollback
    const auto &restored = card.commits.back().request;
    EXPECT_EQ(propertyValue(restored, 1, 13), firstBlob);
    EXPECT_EQ(propertyValue(restored, 1, 14), 19u);
    // Verify the original primary framebuffer, not a replacement SDR buffer.
    EXPECT_NE(originalFb, 0u);
    EXPECT_EQ(propertyValue(restored, 41, 100), originalFb);
    EXPECT_EQ(first.output->requestedReferenceWhite(), 250);
    EXPECT_TRUE(first.output->hdrActive());
    EXPECT_TRUE(peer.output->hdrActive());
    EXPECT_EQ(peer.acquired, peerAcquired);
    EXPECT_EQ(std::count(card.destroyedBlobs.begin(), card.destroyedBlobs.end(), firstBlob), 0);
    EXPECT_EQ(std::count(card.destroyedBlobs.begin(), card.destroyedBlobs.end(), peerBlob), 0);

    ASSERT_TRUE(Output::configure({{first.output.get(), mode, false, false, false, 120}}, false));
    EXPECT_FALSE(first.output->hdrActive());
    EXPECT_TRUE(peer.output->hdrActive());
    EXPECT_EQ(peer.acquired, peerAcquired);
    EXPECT_EQ(std::count(card.destroyedBlobs.begin(), card.destroyedBlobs.end(), firstBlob), 1);
    EXPECT_EQ(std::count(card.destroyedBlobs.begin(), card.destroyedBlobs.end(), peerBlob), 0);
}

TEST(DrmHdrTransaction, SharedRendererProducesDistinctPixelsOnThreeKmsRoutes)
{
    auto renderer = render::EglRendererTestAccess::create(2);
    if (!renderer || !render::EglRenderTarget::configHasTenBitColor(renderer->eglDisplay(),
                                                                    renderer->eglConfig())
        || !renderer->supportsManagedColor())
        GTEST_SKIP() << "No managed ten-bit EGL renderer";
    cutefish::testing::FakeDrmDevice device;
    HdrHead dim, plain, bright;
    ASSERT_TRUE(dim.init(device, *renderer, 1, true));
    ASSERT_TRUE(plain.init(device, *renderer, 2, false));
    ASSERT_TRUE(bright.init(device, *renderer, 3, true));
    const auto mode = dim.output->mode();
    ASSERT_TRUE(Output::configure({{dim.output.get(), mode, true, false, true, 80},
                                   {plain.output.get(), mode, true, false, false, 203},
                                   {bright.output.get(), mode, true, false, true, 400}}, false));
    for (auto *head : {&dim, &plain, &bright}) {
        head->readPixel = true;
        head->output->setRenderCallback([](render::Renderer &r, uint64_t) {
            r.fillRect({0, 0, 16, 16}, {1, 1, 1, 1}); // opaque white SDR graphics
        });
        head->output->scheduleFrame(Output::Reason::Scene);
    }
    ASSERT_TRUE(test::runUntil([&] {
        return !dim.red.empty() && !plain.red.empty() && !bright.red.empty();
    }, std::chrono::milliseconds(8000)));
    // Independently calculated ST 2084 inverse EOTF codes at 80 and 400 cd/m²,
    // quantized to bytes by readPixels. Untagged white on SDR is full scale.
    EXPECT_NEAR(dim.red.front(), 124, 2);
    EXPECT_EQ(plain.red.front(), 255);
    EXPECT_NEAR(bright.red.front(), 166, 2);
}

TEST(DrmHdrTransaction, InheritedHdrIsNeverClaimedAsARestorableCrossDeviceRoute)
{
    auto renderer = render::EglRendererTestAccess::create(2);
    ASSERT_TRUE(renderer);
    cutefish::testing::FakeDrmDevice a, b;
    HdrHead first, peer;
    ASSERT_TRUE(first.init(a, *renderer, 1, true, 128, true));
    ASSERT_TRUE(peer.init(b, *renderer, 1, false));
    const auto mode = first.output->mode();
    std::vector<Output::Configuration> changes {
        {first.output.get(), mode, true, false, true},
        {peer.output.get(), mode, true},
    };
    backend::DrmCommitStatus status;
    std::string diagnostic;
    EXPECT_FALSE(Output::configure(changes, false, &status, &diagnostic));
    EXPECT_EQ(status, backend::DrmCommitStatus::InvalidRequest);
    EXPECT_NE(diagnostic.find("owned SDR"), std::string::npos);
    EXPECT_TRUE(a.commits.empty());
    EXPECT_TRUE(b.commits.empty());
    // A regular SDR takeover may still be needed to bring the desktop up.
    // If another card fails, the first route is safely parked and a reprobe
    // is requested; never publish a candidate nor claim the old HDR frame.
    changes[0].hdr = false;
    first.format = DRM_FORMAT_XRGB8888;
    b.commitFilter = [](const auto &commit) { return bool(commit.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    EXPECT_FALSE(Output::configure(changes, false, &status, &diagnostic));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_FALSE(first.output->isEnabled());
    EXPECT_FALSE(first.output->hdrActive());
    EXPECT_EQ(first.acquired, first.released);
    EXPECT_EQ(a.realCommitCount(), 2u); // applied candidate, then safe detach
    EXPECT_EQ(propertyValue(a.commits.back().request, 21, 10), 0u);
    EXPECT_EQ(std::count(a.destroyedBlobs.begin(), a.destroyedBlobs.end(), 77u), 0);
}

TEST(DrmHdrTransaction, RetainedHdrConfigurationDoesNotClaimPresentationWhileCrtcParked)
{
    auto renderer = render::EglRendererTestAccess::create(2);
    if (!renderer || !render::EglRenderTarget::configHasTenBitColor(renderer->eglDisplay(),
                                                                    renderer->eglConfig())
        || !renderer->supportsManagedColor())
        GTEST_SKIP() << "No managed ten-bit EGL renderer";
    using display::CrtcState;
    using display::PresentationRoute;
    cutefish::testing::FakeDrmDevice device;
    HdrHead head;
    ASSERT_TRUE(head.init(device, *renderer, 1, true));
    ASSERT_TRUE(Output::configure({{head.output.get(), head.output->mode(), true, false, true}}, false));
    ASSERT_EQ(head.output->presentationState().route, PresentationRoute::HdrPq);
    bool lockReady = false, revoked = false, sawUnconfirmed = false;
    head.output->setBeginFrameCallback([](double, bool) { return false; });
    head.output->setFlipTimeout(std::chrono::milliseconds(50));
    const auto lost = head.output->frameDiscarded.connect([&](uint64_t) {
        if (revoked)
            return;
        revoked = true;
        sawUnconfirmed = head.output->presentationState().route == PresentationRoute::Unknown;
        // Mock an HDR→SDR lock transition that could not be completed.
        head.hasFreeBuffer = false;
        head.output->setSecureContentCheck([&](double) { return lockReady; });
        head.output->setSecureScanout(true);
    });
    head.output->warmUp();
    ASSERT_TRUE(test::runUntil([&] {
        return head.output->presentationState().crtc == CrtcState::Disabled;
    }, std::chrono::seconds(3)));
    EXPECT_TRUE(sawUnconfirmed);
    EXPECT_EQ(head.output->presentationState().route, PresentationRoute::None);
    EXPECT_TRUE(head.output->presentationState().configuredHdrTransport.value_or(false));
    EXPECT_TRUE(head.output->hdrActive()); // Internal retained renderer mode, not external presentation.
    EXPECT_FALSE(head.output->lastPresentedFrameWasSecure());
    lockReady = true;
    head.output->warmUp();
    ASSERT_TRUE(test::runUntil([&] {
        return head.output->presentationState().route == PresentationRoute::HdrPq;
    }, std::chrono::seconds(3)));
    EXPECT_EQ(head.output->presentationState().crtc, CrtcState::Enabled);
    EXPECT_TRUE(head.output->lastPresentedFrameWasSecure());
}

TEST(DrmHdrTransaction, NightLightUsesPqColorResolveAndRestoresLatestSdrPlanWithoutHdrModeset)
{
    auto renderer = render::EglRendererTestAccess::create(2);
    if (!renderer || !render::EglRenderTarget::configHasTenBitColor(renderer->eglDisplay(),
                                                                    renderer->eglConfig())
        || !renderer->supportsManagedColor())
        GTEST_SKIP() << "No managed ten-bit EGL renderer";
    cutefish::testing::FakeDrmDevice device;
    HdrHead head;
    ASSERT_TRUE(head.init(device, *renderer, 1, true, 128, false, true));
    head.output->setOutputColorRequest(render::nightLightRequest(.2));
    ASSERT_TRUE(Output::configure({{head.output.get(), head.output->mode(), true, false, true}}, false));
    ASSERT_TRUE(head.output->hdrActive());
    EXPECT_EQ(head.output->presentationState().crtc, display::CrtcState::Enabled);
    EXPECT_EQ(head.output->presentationState().route, display::PresentationRoute::HdrPq);
    EXPECT_TRUE(head.output->presentationState().configuredHdrTransport.value_or(false));
    bool found = false;
    EXPECT_EQ(propertyValue(device.commits.back().request, 21, 16, &found), 0u);
    EXPECT_TRUE(found);
    head.readPixel = true;
    head.output->setRenderCallback([](render::Renderer &r, uint64_t) { r.clear({1,1,1,1}); });
    const auto blobs = device.lastBlob;
    const auto commits = device.commits.size();
    head.output->setOutputColorRequest(render::nightLightRequest(1.));
    ASSERT_TRUE(test::runUntil([&] { return !head.samples.empty(); }, std::chrono::seconds(3)));
    ASSERT_TRUE(head.output->hdrActive());
    EXPECT_EQ(device.lastBlob, blobs); // No per-step SDR CTM allocation on PQ.
    ASSERT_GT(device.commits.size(), commits);
    for (size_t i = commits; i < device.commits.size(); ++i) {
        EXPECT_FALSE(device.commits[i].flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
        EXPECT_FALSE(propertyValue(device.commits[i].request, 21, 16, &found));
        EXPECT_FALSE(found); // No SDR gain attached to a PQ frame.
        EXPECT_FALSE(propertyValue(device.commits[i].request, 1, 13, &found));
        EXPECT_FALSE(found); // No connector metadata renegotiation for animation.
    }
    const auto value = head.samples.back();
    EXPECT_GT(value[0], value[1]); EXPECT_GT(value[1], value[2]);
    const double light = head.output->hdrReferenceWhite()/100.;
    const auto expected = render::hdr::resolve({light,light,light,1.},render::OutputColorMode::HdrPq,
                                               head.output->hdrPeakLuminance(),
                                               head.output->hdrReferenceWhite(),{},1.);
    for (size_t i=0;i<3;++i)
        EXPECT_NEAR(value[i], expected[i]*255., 2.);

    head.format = DRM_FORMAT_XRGB8888;
    ASSERT_TRUE(Output::configure({{head.output.get(), head.output->mode(), true, false, false}}, false));
    ASSERT_FALSE(head.output->hdrActive());
    EXPECT_EQ(head.output->presentationState().route, display::PresentationRoute::Sdr);
    EXPECT_FALSE(head.output->presentationState().configuredHdrTransport.value_or(true));
    const auto ctm = propertyValue(device.commits.back().request,21,16);
    ASSERT_NE(ctm,0u); // Restore the latest SDR request, not the pre-HDR .2.
    const auto matrix = device.blobAs<drm_color_ctm>(uint32_t(ctm));
    ASSERT_EQ(matrix.size(),1u);
    EXPECT_EQ(matrix.front().matrix[0], uint64_t{1}<<32);
    EXPECT_EQ(matrix.front().matrix[4], uint64_t{1}<<31);
    EXPECT_EQ(matrix.front().matrix[8], 0u);
}

TEST(DrmHdrTransaction, HdrTransitionSnapshotIsSdrAndDoesNotTouchCurrentOutputOrScanout)
{
    auto renderer = render::EglRendererTestAccess::create(2);
    if (!renderer || !render::EglRenderTarget::configHasTenBitColor(renderer->eglDisplay(),
                                                                    renderer->eglConfig())
        || !renderer->supportsManagedColor())
        GTEST_SKIP() << "No managed ten-bit EGL renderer";
    cutefish::testing::FakeDrmDevice device;
    HdrHead head;
    ASSERT_TRUE(head.init(device, *renderer, 1, true));
    head.output->setOutputColorRequest(render::nightLightRequest(1.));
    ASSERT_TRUE(Output::configure({{head.output.get(), head.output->mode(), true, false, true}}, false));
    const auto kms = device.commits.size();
    const auto acquired = head.acquired;
    const base::Size size(16, 16);
    render::OutputRenderContext peer {"peer", base::Rect(size), size, 1, 0, 17};
    auto target = render::EglRenderTarget::createPbuffer(renderer->eglDisplay(), renderer->eglConfig(), size);
    ASSERT_TRUE(target);
    render::TargetRetirement retire {renderer.get(), target.get()};
    renderer->setOutputContext(peer);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    renderer->clear({1, 0, 0, 1});
    ASSERT_TRUE(renderer->endFrame());
    const auto surface = eglGetCurrentSurface(EGL_DRAW);
    ASSERT_EQ(surface, target->eglSurface());
    auto context = peer;
    context.outputId = "kms-1";
    context.colorMode = render::OutputColorMode::HdrPq;
    context.hdrNightLightStrength = 1.f;
    const uint8_t low[] = {76, 76, 76, 255}; // ~9.802 nits ST 2084
    auto tag = renderer->createTexture({1, 1}, low);
    ASSERT_TRUE(tag);
    const auto paint = [&](render::Renderer &r) {
        EXPECT_TRUE(r.capturing);
        EXPECT_EQ(r.outputContext().colorMode, render::OutputColorMode::Sdr);
        r.setSourceColorDescription({render::ColorPrimaries::Bt2020, render::ColorTransfer::Pq});
        r.drawTexture(tag.get(), base::Rect(size), 1.0f);
        r.setSourceColorDescription({});
    };
    auto snap = head.output->renderOffscreen(context, paint);
    ASSERT_TRUE(snap);
    EXPECT_EQ(eglGetCurrentSurface(EGL_DRAW), surface);
    EXPECT_EQ(renderer->outputContext().outputId, "peer");
    EXPECT_EQ(renderer->outputContext().frame, 17u);
    EXPECT_FALSE(renderer->capturing);
    uint8_t pixel[4] {};
    glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    EXPECT_EQ(pixel[0], 255); // untouched peer
    EXPECT_EQ(pixel[1], 0);
    EXPECT_EQ(pixel[2], 0);
    EXPECT_EQ(device.commits.size(), kms);
    EXPECT_EQ(head.acquired, acquired);

    ASSERT_TRUE(renderer->beginFrame(target.get()));
    EXPECT_FALSE(head.output->renderOffscreen(context, [&](render::Renderer &) {
        ADD_FAILURE() << "Must not interrupt a live display frame";
    }));
    renderer->drawTexture(snap.get(), base::Rect(size), 1.0f);
    glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    for (unsigned i = 0; i < 3; ++i)
        EXPECT_NEAR(pixel[i], 88, 4); // 100-nit sRGB, neither raw PQ nor linear bytes
    EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
    renderer->cancelFrame();
    head.output->setSecureScanout(true);
    EXPECT_FALSE(head.output->renderOffscreen(context, [&](render::Renderer &) {
        ADD_FAILURE() << "Must not paint a transition from a secure route";
    }));
}

TEST(DrmHdrTransaction, SameTaggedTextureProducesPqAndSrgbOnIndependentMirrorTargets)
{
    auto renderer = render::EglRendererTestAccess::create(2);
    if (!renderer || !render::EglRenderTarget::configHasTenBitColor(renderer->eglDisplay(),
                                                                    renderer->eglConfig())
        || !renderer->supportsManagedColor())
        GTEST_SKIP() << "No managed ten-bit EGL renderer";
    cutefish::testing::FakeDrmDevice device;
    HdrHead hdr, sdr;
    ASSERT_TRUE(hdr.init(device, *renderer, 1, true));
    ASSERT_TRUE(sdr.init(device, *renderer, 2, false));
    const auto mode = hdr.output->mode();
    ASSERT_TRUE(Output::configure({{hdr.output.get(), mode, true, false, true},
                                   {sdr.output.get(), mode, true}}, false));
    const uint8_t low[] = {76, 76, 76, 255};
    auto shared = renderer->createTexture({1, 1}, low);
    ASSERT_TRUE(shared);
    for (auto *head : {&hdr, &sdr}) {
        head->readPixel = true;
        head->output->setPrepareCallback([](render::Renderer &r, uint64_t) {
            auto context = r.outputContext();
            context.hasHdrContent = true; // both destinations sample the same logical viewport
            r.setOutputContext(std::move(context));
        });
        head->output->setRenderCallback([&](render::Renderer &r, uint64_t) {
            r.setSourceColorDescription({render::ColorPrimaries::Bt2020, render::ColorTransfer::Pq});
            r.drawTexture(shared.get(), {0, 0, 16, 16}, 1.0f);
            r.setSourceColorDescription({});
        });
        head->output->scheduleFrame(Output::Reason::Scene);
    }
    ASSERT_TRUE(test::runUntil([&] { return !sdr.red.empty() && !hdr.red.empty(); },
                               std::chrono::milliseconds(8000)));
    EXPECT_NEAR(hdr.red.front(), 76, 2);
    EXPECT_NEAR(sdr.red.front(), 88, 4);
}

TEST(DrmHdrTransaction, MultiDeviceLayoutWaitsForSecureFramesButPowerOffCanParkRoutes)
{
    auto renderer = render::EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    cutefish::testing::FakeDrmDevice a, b;
    HdrHead first, other;
    ASSERT_TRUE(first.init(a, *renderer, 1, false));
    ASSERT_TRUE(other.init(b, *renderer, 1, false));
    const auto mode = first.output->mode();
    const std::vector<Output::Configuration> lit {
        {first.output.get(), mode, true}, {other.output.get(), mode, true}
    };
    ASSERT_TRUE(Output::configure(lit, false));
    first.output->setSecureScanout(true);
    other.output->setSecureScanout(true);
    ASSERT_FALSE(first.output->lastPresentedFrameWasSecure());
    ASSERT_FALSE(other.output->lastPresentedFrameWasSecure());
    a.commits.clear();
    b.commits.clear();
    backend::DrmCommitStatus status;
    EXPECT_FALSE(Output::configure(lit, false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::Invalidated);
    EXPECT_TRUE(a.commits.empty());
    EXPECT_TRUE(b.commits.empty());

    b.commitFilter = [](const auto &c) { return bool(c.flags & DRM_MODE_ATOMIC_TEST_ONLY); };
    EXPECT_FALSE(Output::configure({{first.output.get(), mode, false}, {other.output.get(), mode, false}},
                                   false, &status));
    EXPECT_EQ(status, backend::DrmCommitStatus::RollbackFailed);
    EXPECT_FALSE(first.output->isEnabled());
    EXPECT_TRUE(first.output->lastPresentedFrameWasSecure()); // safely parked
    EXPECT_TRUE(other.output->isEnabled()); // rejected atomically
    ASSERT_EQ(a.realCommitCount(), 2u);
    const auto &parked = a.commits.back().request;
    bool found = false;
    EXPECT_EQ(propertyValue(parked, 21, 10, &found), 0u); // CRTC ACTIVE
    EXPECT_TRUE(found);
    EXPECT_EQ(propertyValue(parked, 41, 100, &found), 0u); // primary FB_ID
    EXPECT_TRUE(found);
    EXPECT_EQ(first.acquired, first.released);

    // A single-GPU secure black modeset does not require multi-GPU compensation.
    b.commitFilter = {};
    ASSERT_TRUE(Output::configure({{other.output.get(), mode, true}}, false));
    ASSERT_TRUE(other.output->lastPresentedFrameWasSecure());
    ASSERT_TRUE(Output::configure(lit, false));
    EXPECT_TRUE(first.output->lastPresentedFrameWasSecure());
    EXPECT_TRUE(other.output->lastPresentedFrameWasSecure());
}
