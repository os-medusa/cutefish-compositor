// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <GLES3/gl3.h>
#include <gtest/gtest.h>
#include <utility>

#include "egl_test_util.h"
#include "render/gl_hdr_color.h"

namespace cutefish::render {
namespace {

TEST(SoftwareLuminance, GainIsFiniteByConstructionAndDefaultsToNoAdjustment)
{
    EXPECT_TRUE(LuminanceGain().isIdentity());
    EXPECT_DOUBLE_EQ(LuminanceGain().factor(), 1.0);
    EXPECT_FALSE(LuminanceGain::fromPermille(-1));
    EXPECT_FALSE(LuminanceGain::fromPermille(0));
    EXPECT_FALSE(LuminanceGain::fromPermille(99));
    EXPECT_FALSE(LuminanceGain::fromPermille(1001));
    EXPECT_NEAR(LuminanceGain::fromPermille(100)->factor(), .1, 1e-12);

    OutputRenderContext context;
    EXPECT_FALSE(context.requiresColorManagement());
    context.presentationLuminance = *LuminanceGain::fromPermille(250);
    EXPECT_TRUE(context.requiresColorManagement());
    context.presentationLuminance = {};
    EXPECT_FALSE(context.requiresColorManagement());
    context.colorMode = OutputColorMode::HdrPq;
    EXPECT_TRUE(context.requiresColorManagement());
}

TEST(SoftwareLuminance, SdrScalesLightNotCodeOrAlpha)
{
    const auto quarter = *LuminanceGain::fromPermille(250);
    const hdr::Rgba premultipliedWhite{.5, .5, .5, .5};
    const auto dimmed = hdr::resolve(premultipliedWhite, OutputColorMode::Sdr, 100, 100, quarter);
    for (int channel = 0; channel < 3; ++channel) {
        EXPECT_NEAR(dimmed[channel] / dimmed[3], .53709873, 1e-7);
        EXPECT_NEAR(hdr::srgbToLinear(dimmed[channel] / dimmed[3]), .25, 1e-7);
    }
    EXPECT_DOUBLE_EQ(dimmed[3], .5);
    EXPECT_EQ(hdr::resolve({42., 1., -1., 0.}, OutputColorMode::Sdr, 100, 100, quarter),
              hdr::Rgba{});
    EXPECT_EQ(hdr::resolve({0., 0., 0., 1.}, OutputColorMode::Sdr, 100, 100, quarter),
              (hdr::Rgba{0., 0., 0., 1.}));
    // Fit the original destination volume BEFORE reducing it: hidden
    // out-of-gamut light cannot become visible merely by lowering the gain.
    const auto clipped = hdr::resolve({4., 4., 4., 1.}, OutputColorMode::Sdr, 100, 100, quarter);
    EXPECT_NEAR(hdr::srgbToLinear(clipped[0]), .25, 1e-8);
}

TEST(SoftwareLuminance, HdrReducesGraphicsWhiteAndHighlightsTogetherWithoutRetonemapping)
{
    const double white = 200, peak = 1000;
    const auto half = *LuminanceGain::fromPermille(500);
    const auto mode = OutputColorMode::HdrPq;
    const auto desktop = hdr::toWorking({1., 1., 1., 1.}, {}, mode, white, peak);
    const double highlightCode = hdr::nitsToPq(peak);
    const auto highlight = hdr::toWorking({highlightCode, highlightCode, highlightCode, 1.},
            {ColorPrimaries::Bt2020, ColorTransfer::Pq, 1000}, mode, white, peak);
    EXPECT_NEAR(hdr::pqToNits(hdr::resolve(desktop, mode, peak, white)[0]), white, .001);
    EXPECT_NEAR(hdr::pqToNits(hdr::resolve(desktop, mode, peak, white, half)[0]), white/2, .001);
    EXPECT_NEAR(hdr::pqToNits(hdr::resolve(highlight, mode, peak, white, half)[0]), peak/2, .001);
    const auto mixed = hdr::sourceOver(hdr::toWorking({.25, .25, .25, .5}, {}, mode, white, peak),
                                       highlight);
    const auto normal = hdr::resolve(mixed, mode, peak, white);
    const auto dimmed = hdr::resolve(mixed, mode, peak, white, half);
    EXPECT_NEAR(hdr::pqToNits(dimmed[0]), .5 * hdr::pqToNits(normal[0]), .001);
    EXPECT_DOUBLE_EQ(dimmed[3], normal[3]);
    // This is attenuation of the output target; it neither changes metadata
    // nor deliberately spends HDR headroom by retargeting the SDR white.
    EXPECT_DOUBLE_EQ((peak * half.factor()) / (white * half.factor()), peak/white);
}

TEST(SoftwareLuminanceGl, ProductionResolveDimsUntaggedSdrButLeavesCaptureUntouched)
{
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if (!renderer->supportsManagedColor())
        GTEST_SKIP() << "FP16/highp output resolve unavailable";
    auto target = EglRenderTarget::createPbuffer(renderer->eglDisplay(), renderer->eglConfig(), {8, 8});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(), target.get()};

    OutputRenderContext context;
    context.logicalViewport = base::Rect(0, 0, 8, 8);
    context.nativeTargetSize = {8, 8};
    context.presentationLuminance = *LuminanceGain::fromPermille(250);
    renderer->setOutputContext(context);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    EXPECT_TRUE(renderer->colorManaged()); // No tagged content required.

    const auto paint = [&] { renderer->clear({1, 1, 1, 1}); };
    paint();
    // An actual compositor capture, performed mid-frame like a screenshot.
    const auto captured = renderer->captureFrame(paint);
    ASSERT_FALSE(captured.isNull());
    EXPECT_EQ(captured.pixel(4, 4), 0xffffffffu);
    EXPECT_EQ(renderer->outputContext().presentationLuminance, context.presentationLuminance);

    // EndFrame invokes the actual final output shader. No manual mock of
    // the uniform/binding arithmetic is used by this part of the test.
    ASSERT_TRUE(renderer->endFrame());
    unsigned char rgba[4]{};
    glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    for (int channel = 0; channel < 3; ++channel)
        EXPECT_NEAR(rgba[channel], 137, 1);
    EXPECT_EQ(rgba[3], 255);
}

TEST(SoftwareLuminanceGl, SdrAndPqResolvesPreserveAlphaAndDoNotLeakBetweenOutputs)
{
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if (!renderer->supportsManagedColor())
        GTEST_SKIP() << "FP16/highp output resolve unavailable";
    auto target = EglRenderTarget::createPbuffer(renderer->eglDisplay(), renderer->eglConfig(), {4, 4});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(), target.get()};
    OutputRenderContext context;
    context.logicalViewport = base::Rect(0, 0, 4, 4);
    context.nativeTargetSize = {4, 4};
    context.hasHdrContent = true;
    renderer->setOutputContext(context);
    ASSERT_TRUE(renderer->beginFrame(target.get()));

    // The production resolve writes to a private FP16 target. This tests PQ
    // math/readback (with dither) without pretending an HDR10 sink is present.
    GLuint source = 0, dst = 0, fbo = 0;
    glGenTextures(1, &source);
    glBindTexture(GL_TEXTURE_2D, source);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16F, 1, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    float sample[] = {5.f, 2.f, .1f, .5f};
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, sample);
    glGenTextures(1, &dst);
    glBindTexture(GL_TEXTURE_2D, dst);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16F, 4, 4);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst, 0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);

    context.referenceWhite = 200;
    context.peakLuminance = 1000;
    for (float strength : {0.f, .35f, 1.f})
    for (const auto &[mode, value] : {std::pair{OutputColorMode::HdrPq, 250},
                                     {OutputColorMode::Sdr, 1000},
                                     {OutputColorMode::HdrPq, 500},
                                     {OutputColorMode::HdrPq, 1000},
                                     {OutputColorMode::Sdr, 500}}) {
        context.colorMode = mode;
        context.presentationLuminance = *LuminanceGain::fromPermille(value);
        context.hdrNightLightStrength = strength;
        ASSERT_TRUE(resolveWorkingColor(EglRendererTestAccess::colorResolveProgram(*renderer),
                                        source, {4, 4}, context));
        float actual[4]{};
        glReadPixels(1, 1, 1, 1, GL_RGBA, GL_FLOAT, actual);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        const auto expected = hdr::resolve({5., 2., .1, .5}, context.colorMode,
                                          context.peakLuminance, context.referenceWhite,
                                          context.presentationLuminance, strength);
        for (int channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(actual[channel], expected[channel], .0015) << value << " HDR night strength " << strength;
        EXPECT_NEAR(actual[3], .5, .0001);
    }
    sample[3] = 0;
    glBindTexture(GL_TEXTURE_2D, source);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, sample);
    ASSERT_TRUE(resolveWorkingColor(EglRendererTestAccess::colorResolveProgram(*renderer), source,
                                    {4, 4}, context));
    float zero[4]{};
    glReadPixels(1, 1, 1, 1, GL_RGBA, GL_FLOAT, zero);
    for(float channel : zero)
        EXPECT_EQ(channel, 0.f);

    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &dst);
    glDeleteTextures(1, &source);
    renderer->cancelFrame();
}

} // namespace
} // namespace cutefish::render
