// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <GLES3/gl3.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <gtest/gtest.h>
#include <cstdlib>
#include <vector>
#include <unistd.h>

#include "render/egl_renderer.h"
#include "core/scoped_fd.h"
#include "scene/scene.h"
#include "base/geometry.h"
#include "ui/bitmap.h"

using namespace cutefish;

TEST(DamageGbm, RealBufferAgeMatchesCompleteFrames)
{
    const char *devicePath = std::getenv("CUTEFISH_TEST_DRM_DEVICE");
    if (!devicePath || !*devicePath)
        GTEST_SKIP() << "Set CUTEFISH_TEST_DRM_DEVICE to an accessible DRM device";
    const int fd = open(devicePath, O_RDWR | O_CLOEXEC);
    ASSERT_GE(fd, 0);

    struct Close {
        int fd;

        ~Close() { close(fd); }
    } closeFd {fd};

    std::unique_ptr<gbm_device, decltype(&gbm_device_destroy)> device(gbm_create_device(fd),
                                                                      gbm_device_destroy);
    ASSERT_TRUE(device);
    auto renderer = render::EglRenderer::create(device.get(), DRM_FORMAT_XRGB8888);
    ASSERT_TRUE(renderer);
    std::unique_ptr<gbm_surface, decltype(&gbm_surface_destroy)> surface(
            gbm_surface_create(device.get(), 256, 256, DRM_FORMAT_XRGB8888,
                               GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT),
            gbm_surface_destroy);
    ASSERT_TRUE(surface);
    auto target = renderer->createTarget(surface.get(), {256, 256});
    ASSERT_TRUE(target);
    // Use an independent window surface of the same format for the full
    // reference: writing outside the first surface's declared repair region
    // is undefined under EGL_KHR_partial_update. A texture FBO can also
    // resolve fractional edge ties differently from the GBM window.
    std::unique_ptr<gbm_surface, decltype(&gbm_surface_destroy)> referenceSurface(
            gbm_surface_create(device.get(), 256, 256, DRM_FORMAT_XRGB8888,
                               GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT),
            gbm_surface_destroy);
    ASSERT_TRUE(referenceSurface);
    auto referenceTarget = renderer->createTarget(referenceSurface.get(), {256, 256});
    ASSERT_TRUE(referenceTarget);
    scene::Scene scene;
    scene.setSize({256, 256});
    auto *node =
            scene.root()->addChild(std::make_unique<scene::ColorNode>(render::Color {1, 0, 0, 1}));
    auto *overlay = scene.root()->addChild(
            std::make_unique<scene::ColorNode>(render::Color {0, 1, 0, 0.5}));
    overlay->setGeometry({-25, 25, 80, 80});

    struct FrontBuffer {
        gbm_surface *surface;
        gbm_bo *buffer = nullptr;

        ~FrontBuffer()
        {
            if (buffer)
                gbm_surface_release_buffer(surface, buffer);
        }
    } held {surface.get()}, referenceHeld {referenceSurface.get()};

    int partialFrames = 0;
    for (double scale : {1.0, 1.25, 1.5, 1.75}) {
        for (uint32_t rotation = 0; rotation < 4; ++rotation) {
            for (int frame = 0; frame < 8; ++frame) {
                node->setGeometry({-30 + frame * 3, 20 + frame, 20 + frame, 25});
                renderer->setOutputContext(
                        {"gbm", base::Rect(-40, 10, 256, 256), {256, 256}, scale, rotation});
                ASSERT_TRUE(renderer->beginFrame(target.get()));
                scene.render(*renderer);
                GLint scissor[4];
                glGetIntegerv(GL_SCISSOR_BOX, scissor);
                partialFrames += scissor[2] * scissor[3] < 256 * 256;
                ui::Bitmap partial(256, 256, ui::Bitmap::Format::Rgba8888Premultiplied);
                glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, partial.bits());
                partial = partial.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
                const auto complete = renderer->captureFrame([&] {
                    scene.render(*renderer);
                });
                ASSERT_TRUE(renderer->endFrame());
                auto *front = gbm_surface_lock_front_buffer(surface.get());
                ASSERT_NE(front, nullptr);
                if (held.buffer)
                    gbm_surface_release_buffer(surface.get(), held.buffer);
                held.buffer = front;

                ASSERT_TRUE(renderer->beginFrame(referenceTarget.get()));
                renderer->clear(scene.background());
                scene.root()->render(*renderer);
                ui::Bitmap full(256, 256, ui::Bitmap::Format::Rgba8888Premultiplied);
                glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, full.bits());
                full = full.mirrored(false, true).converted(ui::Bitmap::Format::Argb32Premultiplied);
                EXPECT_EQ(partial, full)
                        << "scale=" << scale << " rotation=" << rotation << " frame=" << frame;
                EXPECT_EQ(complete, renderer->captureFrame([&] {
                    scene.render(*renderer);
                }));
                ASSERT_TRUE(renderer->endFrame());
                auto *referenceFront = gbm_surface_lock_front_buffer(referenceSurface.get());
                ASSERT_NE(referenceFront, nullptr);
                if (referenceHeld.buffer)
                    gbm_surface_release_buffer(referenceSurface.get(), referenceHeld.buffer);
                referenceHeld.buffer = referenceFront;
            }
        }
    }
    const char *list = eglQueryString(renderer->eglDisplay(), EGL_EXTENSIONS);
    const std::string extensions = list ? list : "";
    if (render::hasExtension(extensions, "EGL_EXT_buffer_age"))
        EXPECT_GT(partialFrames, 0);
    std::printf("GBM renderer=%s partial=%d/128 extensions=%s\n",
                renderer->glesRenderer().c_str(), partialFrames, extensions.c_str());
    glFinish();
    if (held.buffer) {
        gbm_surface_release_buffer(surface.get(), held.buffer);
        held.buffer = nullptr;
    }
    if (referenceHeld.buffer) {
        gbm_surface_release_buffer(referenceSurface.get(), referenceHeld.buffer);
        referenceHeld.buffer = nullptr;
    }
    renderer->releaseTarget(referenceTarget.get());
    renderer->releaseTarget(target.get());
    referenceTarget.reset();
    target.reset();
    renderer.reset();
    eglReleaseThread();
}


TEST(DamageGbm, CancelledPartialDeclarationOnAWindowRepairsTheNextBuffer)
{
    const char *devicePath = std::getenv("CUTEFISH_TEST_DRM_DEVICE");
    if (!devicePath || !*devicePath)
        GTEST_SKIP() << "Set CUTEFISH_TEST_DRM_DEVICE to an accessible DRM device";

    ScopedFd fd(open(devicePath, O_RDWR | O_CLOEXEC));
    ASSERT_TRUE(fd.isValid());
    std::unique_ptr<gbm_device, decltype(&gbm_device_destroy)> device(gbm_create_device(fd.get()),
                                                                      gbm_device_destroy);
    ASSERT_TRUE(device);
    auto renderer = render::EglRenderer::create(device.get(), DRM_FORMAT_XRGB8888);
    ASSERT_TRUE(renderer);
    const char *extensions = eglQueryString(renderer->eglDisplay(), EGL_EXTENSIONS);
    if (!extensions || !render::hasExtension(extensions, "EGL_KHR_partial_update"))
        GTEST_SKIP() << "The real GBM EGL display does not advertise EGL_KHR_partial_update";

    const base::Size size(64, 64);
    const base::Rect full(size);
    const base::Rect small(4, 4, 8, 8);
    std::unique_ptr<gbm_surface, decltype(&gbm_surface_destroy)> surface(
            gbm_surface_create(device.get(), size.width(), size.height(), DRM_FORMAT_XRGB8888,
                               GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT), gbm_surface_destroy);
    ASSERT_TRUE(surface);
    auto target = renderer->createTarget(surface.get(), size);
    ASSERT_TRUE(target);
    struct FrontBuffer {
        gbm_surface *surface;
        gbm_bo *buffer = nullptr;
        ~FrontBuffer()
        {
            if (buffer)
                gbm_surface_release_buffer(surface, buffer);
        }
    } held {surface.get()};

    renderer->setOutputContext({"gbm-cancel", full, size, 1});
    auto repaintIsFull = [&] {
        GLint scissor[4] = {};
        glGetIntegerv(GL_SCISSOR_BOX, scissor);
        return !glIsEnabled(GL_SCISSOR_TEST)
                || (scissor[0] == 0 && scissor[1] == 0
                    && scissor[2] == size.width() && scissor[3] == size.height());
    };

    // Warm the real buffer-age history while holding the previous front
    // buffer, just as native scanout would. Only the small region is changed
    // after the initial paint, so eventually a reusable buffer needs a
    // genuinely partial repair and an accepted EGL declaration.
    bool cancelledPartial = false, observedReusableBuffer = false;
    for (int frame = 0; frame < 16; ++frame) {
        ASSERT_TRUE(renderer->beginFrame(target.get()));
        EGLint age = 0;
        if (eglQuerySurface(renderer->eglDisplay(), target->eglSurface(), EGL_BUFFER_AGE_EXT, &age)
            && age > 0)
            observedReusableBuffer = true;
        renderer->prepareDamage(base::Region(frame == 0 ? full : small), {});
        if (!repaintIsFull()) {
            ASSERT_NE(held.buffer, nullptr);
            renderer->clear({1, 0, 0, 1});
            (void)eglGetError(); // Isolate errors from this cancellation.
            // Cancel a real declared partial update. The EGL drain must
            // retire that declaration without replacing our held front.
            renderer->cancelFrame();
            EXPECT_EQ(eglGetError(), EGL_SUCCESS);
            cancelledPartial = true;
            break;
        }

        renderer->clear({0, 0, 1, 1});
        ASSERT_TRUE(renderer->endFrame());
        auto *front = gbm_surface_lock_front_buffer(surface.get());
        ASSERT_NE(front, nullptr);
        if (held.buffer)
            gbm_surface_release_buffer(surface.get(), held.buffer);
        held.buffer = front;
    }
    if (!cancelledPartial) {
        // A display extension does not guarantee usable buffer age or an
        // accepted partial declaration for this window surface. This test
        // cannot prove canceled partial-update recovery without one.
        if (held.buffer) {
            gbm_surface_release_buffer(surface.get(), held.buffer);
            held.buffer = nullptr;
        }
        renderer->releaseTarget(target.get());
        target.reset();
        renderer.reset();
        eglReleaseThread();
        GTEST_SKIP() << (observedReusableBuffer
                                ? "No accepted partial repair after 16 GBM warmups"
                                : "No reusable buffer age after 16 GBM warmups");
    }

    // The discarded image may have bad pixels, and the old GL declaration
    // must not survive. Request only a small damage region; invalidation must
    // force a complete repair before a new front buffer can be acquired.
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    renderer->prepareDamage(base::Region(small), {});
    ASSERT_TRUE(repaintIsFull());
    renderer->clear({0, 1, 0, 1});
    std::vector<uint8_t> pixels(size.area() * 4);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    ASSERT_EQ(glGetError(), GLenum(GL_NO_ERROR));
    for (size_t i = 0; i < pixels.size(); i += 4) {
        ASSERT_EQ(pixels[i], 0);
        ASSERT_EQ(pixels[i + 1], 255);
        ASSERT_EQ(pixels[i + 2], 0);
        ASSERT_EQ(pixels[i + 3], 255);
    }
    ASSERT_TRUE(renderer->endFrame());
    auto *front = gbm_surface_lock_front_buffer(surface.get());
    ASSERT_NE(front, nullptr);
    ASSERT_NE(front, held.buffer); // The previous native front was never released early.
    gbm_surface_release_buffer(surface.get(), held.buffer);
    held.buffer = front;

    glFinish();
    gbm_surface_release_buffer(surface.get(), held.buffer);
    held.buffer = nullptr;
    renderer->releaseTarget(target.get());
    target.reset();
    renderer.reset();
    eglReleaseThread();
}
