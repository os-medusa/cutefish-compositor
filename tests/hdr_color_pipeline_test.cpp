// Use of this source code is governed by the BSD-style LICENSE file.
#include <GLES3/gl3.h>
#include <gtest/gtest.h>
#include <cmath>
#include "egl_test_util.h"
#include "render/gl_hdr_color.h"
#include "render/gl_texture.h"

using namespace cutefish;
using namespace cutefish::render;

namespace {
using P = ColorPrimaries;
using T = ColorTransfer;

TEST(HdrWorkingColor, HlgReferenceDisplayUsesSceneLumaAndBlackLift)
{
    // BT.2100 reference display: 1000 cd/m² peak, .005 cd/m² black.
    const ColorDescription hlg{P::Bt2020,T::Hlg};
    for (auto [e, nits] : {std::pair{0.,.005}, {.25,10.362719}, {.5,52.022738},
                            {.75,206.504948}, {1.,1000.}}) {
        auto rgb = hdr::toWorking({e,e,e,1},hlg,OutputColorMode::HdrPq,203);
        for (int i=0;i<3;++i) EXPECT_NEAR(rgb[i]*100.,nits,.001);
    }
    // Red is dimmer than equal-code gray because the OOTF uses scene Y.
    auto red=hdr::toWorking({1,0,0,1},hlg,OutputColorMode::HdrPq,203);
    EXPECT_NEAR(red[0],7.654, .005);
}

TEST(HdrWorkingColor, ParametricPowerUsesSignedUnpremultipliedValues)
{
    const ColorDescription power{P::Bt2020, T::Power, 0, 0, 0, 0, 20000};
    const auto working = hdr::toWorking({-.25, .75, 0., .5}, power, OutputColorMode::HdrPq, 100);
    EXPECT_DOUBLE_EQ(working[0], -.125);
    EXPECT_DOUBLE_EQ(working[1], 1.125);
    EXPECT_DOUBLE_EQ(working[2], 0.);
    EXPECT_DOUBLE_EQ(working[3], .5);
    EXPECT_EQ(hdr::toWorking({32., 16., 8., 0.}, power, OutputColorMode::Sdr, 100), hdr::Rgba{});
    const ColorDescription steep{P::Bt2020, T::Power, 0, 0, 0, 0, 100000};
    auto thin = hdr::toWorking({-.03125, .03125, 0., 1./128}, steep, OutputColorMode::Sdr, 100);
    EXPECT_DOUBLE_EQ(thin[0], -8192.);
    EXPECT_DOUBLE_EQ(thin[1], 8192.); // Clamp the premultiplied result, not 4^10.
}

TEST(HdrWorkingColor, NamedPrimariesWhitePointsAndTransferAnchors)
{
    auto light = [](P prim,T transfer, hdr::Rgba v) {
        return hdr::toWorking(v,{prim,transfer},OutputColorMode::HdrPq,100,1000);
    };
    const auto p3=light(P::DisplayP3,T::Linear,{1,0,0,1});
    const auto dci=light(P::DciP3,T::Linear,{1,0,0,1});
    EXPECT_NEAR(p3[0],.753833,1e-6);
    EXPECT_NEAR(dci[0],.711783,1e-6);
    EXPECT_LT(p3[2],0.); // Do not clip before the gamut transform.
    auto dciWhite=light(P::DciP3,T::Gamma26,{1,1,1,1});
    for (int i=0;i<3;++i) EXPECT_NEAR(dciWhite[i],1.,1e-7);
    for (auto [tf,expected] : {std::pair{T::Bt1886,.199409273}, {T::Gamma22,.217637641},
                               {T::Gamma24,.189464571}, {T::Gamma26,.164938489}}) {
        EXPECT_NEAR(light(P::Bt2020,tf,{.5,.5,.5,1})[0],expected,1e-7);
    }
    const auto ext=light(P::Srgb,T::Scrgb,{-.15,1.5,.25,1});
    EXPECT_NEAR(ext[0],.3285178,.00001);
    EXPECT_GT(ext[1],1.);
}

TEST(HdrWorkingColor, HdrMasterWithinPeakIsNotCompressedTwice)
{
    constexpr double p1000=.751827096247;
    auto encoded=hdr::Rgba{p1000,p1000,p1000,1};
    ColorDescription tagged{P::Bt2020,T::Pq,1000,300,4000};
    auto same=hdr::toWorking(encoded,tagged,OutputColorMode::HdrPq,203,1000);
    EXPECT_NEAR(same[0],10.,1e-7);
    auto resolve=hdr::resolve(same,OutputColorMode::HdrPq,1000,203);
    EXPECT_NEAR(resolve[0],p1000,1e-7);
    auto dim=hdr::toWorking(encoded,tagged,OutputColorMode::HdrPq,203,400);
    EXPECT_NEAR(dim[0],4.,1e-6); // Source maximum maps exactly to target maximum.
    auto sdr=hdr::toWorking(encoded,tagged,OutputColorMode::Sdr,203,400);
    EXPECT_NEAR(sdr[0],1.,1e-6);
    EXPECT_EQ(hdr::sourceShoulder({P::Bt2020,T::Pq,1000,1100},400,203).knee,
              hdr::sourceShoulder({P::Bt2020,T::Pq,1000,0},400,203).knee);
    EXPECT_GT(hdr::sourceShoulder({P::Bt2020,T::Pq,1000,360},400,203).knee,
              hdr::sourceShoulder({P::Bt2020,T::Pq,1000,100},400,203).knee);
}

TEST(HdrWorkingColor, OutOfSignalContentHintsDoNotDistortTheShoulder)
{
    for (auto tf : {ColorTransfer::Pq, ColorTransfer::Hlg}) {
        const uint32_t peak = tf == ColorTransfer::Pq ? 10000 : 1000;
        const auto absent = hdr::sourceShoulder({ColorPrimaries::Bt2020, tf}, 400, 203);
        const auto outside = hdr::sourceShoulder(
                {ColorPrimaries::Bt2020, tf, peak + 1, peak + 1, peak + 1}, 400, 203);
        EXPECT_EQ(outside.knee, absent.knee);
        EXPECT_EQ(outside.inverseSpan, absent.inverseSpan);
    }
}

TEST(HdrWorkingColor, NightLightWarmsTheD65DisplayVolumeInLinearLight)
{
    const hdr::Rgba white{2.03, 2.03, 2.03, 1.};
    const auto neutral = hdr::resolve(white, OutputColorMode::HdrPq, 1000, 203);
    EXPECT_EQ(neutral, hdr::resolve(white, OutputColorMode::HdrPq, 1000, 203, {}, 0.));
    auto full = hdr::resolve(white, OutputColorMode::HdrPq, 1000, 203, {}, 1.);
    hdr::Rgb linear;
    for (size_t i = 0; i < 3; ++i)
        linear[i] = hdr::pqToNits(full[i]);
    EXPECT_NEAR(linear[0], 203., .0001);
    EXPECT_NEAR(linear[1], 130.5855553, .0001);
    EXPECT_NEAR(linear[2], 50.27444635, .0001);
    // Reconstruct physical chromaticity from independently specified BT.2020
    // primary XYZ columns, not from the tint calculation itself.
    const double X = .6369580483*linear[0] + .1446169036*linear[1] + .1688809752*linear[2];
    const double Y = .2627002120*linear[0] + .6779980715*linear[1] + .0593017165*linear[2];
    const double Z = .0280726930*linear[1] + 1.0609850577*linear[2];
    EXPECT_NEAR(X/(X+Y+Z), .437, 1e-8);
    EXPECT_NEAR(Y/(X+Y+Z), .404, 1e-8);
    EXPECT_NEAR(Y, 144.8462587, .0001);
    EXPECT_NEAR(hdr::pqToNits(full[1]), hdr::pqToNits(neutral[1]) * .643278597551873, .0001);
    EXPECT_EQ(hdr::resolve(white, OutputColorMode::Sdr, 100, 203, {}, 1.),
              hdr::resolve(white, OutputColorMode::Sdr, 100, 203));
}

TEST(HdrWorkingColor, NightLightDoesNotBoostComponentsOrBreakAlphaBlackOrPeak)
{
    for (const hdr::Rgba &color : {hdr::Rgba{0., 0., 0., 1.},
                                   hdr::Rgba{10., 10., 10., 1.},
                                   hdr::Rgba{13., -1., 2., 1.},
                                   hdr::Rgba{-.25, .25, 2., .5},
                                   hdr::Rgba{3., 4., 5., 0.}}) {
        auto prior = hdr::resolve(color, OutputColorMode::HdrPq, 600, 203);
        EXPECT_EQ(prior, hdr::resolve(color, OutputColorMode::HdrPq, 600, 203, {}, -1.));
        EXPECT_EQ(prior, hdr::resolve(color, OutputColorMode::HdrPq, 600, 203, {}, NAN));
        for (double strength : {.1, .3, .5, .8, 1.}) {
            const auto next = hdr::resolve(color, OutputColorMode::HdrPq, 600, 203, {}, strength);
            EXPECT_EQ(next[3], color[3]);
            for (size_t i = 0; i < 3; ++i) {
                EXPECT_TRUE(std::isfinite(next[i]));
                EXPECT_GE(next[i], 0.);
                EXPECT_LE(next[i], prior[i]);
                EXPECT_LE(next[i], hdr::nitsToPq(600) * color[3]);
            }
            prior = next;
        }
    }
}

TEST(HdrWorkingColorGl, NightLightResolveUsesLinearLightAndCannotLeakToSdrCapture)
{
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if (!renderer->supportsManagedColor())
        GTEST_SKIP() << "No managed FP16 path";
    auto target = EglRenderTarget::createPbuffer(renderer->eglDisplay(), renderer->eglConfig(), {16,16});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(),target.get()};
    OutputRenderContext context;
    context.logicalViewport = base::Rect(0,0,16,16);
    context.nativeTargetSize = {16,16};
    context.hasHdrContent = true;
    renderer->setOutputContext(context);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    renderer->clear({1,1,1,1}); // 100 cd/m² in the FP16 working buffer.
    const auto texture = EglRendererTestAccess::workingTexture(*renderer);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    auto read = [&](OutputRenderContext ctx) {
        EXPECT_TRUE(resolveWorkingColor(EglRendererTestAccess::colorResolveProgram(*renderer),
                                       texture,{16,16},ctx));
        std::array<uint8_t,4> rgba{};
        glReadPixels(3,3,1,1,GL_RGBA,GL_UNSIGNED_BYTE,rgba.data());
        EXPECT_EQ(glGetError(),GL_NO_ERROR);
        return rgba;
    };
    // Probe the shader in an ordinary pbuffer; not a transport test.
    context.colorMode = OutputColorMode::HdrPq;
    const auto d65 = read(context);
    context.hdrNightLightStrength = 1.f;
    const auto warm = read(context);
    EXPECT_NEAR(warm[0], d65[0], 1.);
    EXPECT_LT(warm[1], d65[1]);
    EXPECT_LT(warm[2], warm[1]);
    const auto expected = hdr::resolve({1.,1.,1.,1.},OutputColorMode::HdrPq,1000,203, {}, 1.);
    for (size_t i = 0; i < 3; ++i)
        EXPECT_NEAR(warm[i], expected[i]*255., 1.5);
    context.colorMode = OutputColorMode::Sdr;
    const auto capture = read(context);
    for (size_t i = 0; i < 3; ++i)
        EXPECT_GE(capture[i],254);
    context.colorMode = OutputColorMode::HdrPq;
    context.hdrNightLightStrength = 0.f;
    EXPECT_EQ(read(context), d65); // another output cannot inherit the previous gain
    renderer->cancelFrame();
}

// Sample an actual GL_RGBA16F client-style 2D texture, including values
// that cannot exist in an 8/10-bit UNORM fixture. Exercise production shader
// binding, FP16 blending and both destination policies without a DRM output.
TEST(HdrWorkingColorGl, ProductionLayerShadersAgreeWithAbsoluteLight)
{
    auto renderer=EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if(!renderer->supportsManagedColor()) GTEST_SKIP()<<"No managed FP16/highp path";
    const EGLint attrs[]={EGL_WIDTH,16,EGL_HEIGHT,16,EGL_NONE};
    EGLSurface surface=eglCreatePbufferSurface(renderer->eglDisplay(),renderer->eglConfig(),attrs);
    ASSERT_NE(surface,EGL_NO_SURFACE);
    EglRenderTarget target(renderer->eglDisplay(),surface,nullptr,{16,16});
    TargetRetirement retire{renderer.get(),&target};
    OutputRenderContext ctx;
    ctx.logicalViewport=base::Rect(0,0,16,16); ctx.nativeTargetSize={16,16};
    ctx.hasHdrContent=true; ctx.referenceWhite=203;ctx.peakLuminance=1000;
    renderer->setOutputContext(ctx);
    ASSERT_TRUE(renderer->beginFrame(&target));
    // Only the working buffer is read below. No PQ signal is ever sent to
    // this 8-bit pbuffer: the normal tenure/10-bit scanout guard is unchanged.
    ctx.colorMode=OutputColorMode::HdrPq;
    renderer->Renderer::setOutputContext(ctx);
    GLuint name=0;glGenTextures(1,&name); glBindTexture(GL_TEXTURE_2D,name);
    glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA16F,1,1);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    GlTexture src(name,{1,1},PixelFormat::Rgba8888);
    struct Vector { ColorDescription metadata; hdr::Rgba rgba; };
    const Vector vectors[]={
        {{P::Bt2020,T::Hlg},{.75,.5,.25,1}},
        {{P::Bt2020,T::Pq,1000,250},{.5,.5,.5,1}},
        {{P::DisplayP3,T::Srgb},{.5,.125,0.,.5}},
        {{P::DciP3,T::Gamma26},{.5,.25,.125,.5}},
        {{P::Srgb,T::Scrgb},{-.125,.75,.125,.5}},
        {{P::Bt2020,T::Bt1886},{.5,.5,.5,1}},
        {{P::Bt2020,T::Gamma22},{.25,.5,.75,1}},
        {{P::Bt2020,T::Gamma24},{.75,.5,.25,1}},
        {{P::Bt2020,T::Linear},{1.5,-.125,.125,1}},
        {{P::Srgb,T::Srgb},{1,1,1,1}},
        {{P::Bt2020,T::Power,0,0,0,0,10000},{-.125,.75,.125,.5}},
        {{P::DisplayP3,T::Power,0,0,0,0,22345},{-.125,.75,.125,.5}},
        {{P::Bt2020,T::Power,0,0,0,0,100000},{-4.,4.,.5,1.}},
        {{P::Bt2020,T::Power,0,0,0,0,100000},{1.,1.,1.,0.}},
        {{P::Bt2020,T::Power,0,0,0,0,100000},{-.03125,.03125,0.,1./128}},
    };
    for (auto mode : {OutputColorMode::HdrPq,OutputColorMode::Sdr}) {
        ctx.colorMode=mode; renderer->Renderer::setOutputContext(ctx);
        for (const auto &v:vectors) {
            float sample[4]; for(int i=0;i<4;++i)sample[i]=float(v.rgba[i]);
            glBindTexture(GL_TEXTURE_2D,name);
            glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_FLOAT,sample);
            renderer->clear({0,0,0,0});
            renderer->setSourceColorDescription(v.metadata);
            renderer->drawTexture(&src,ctx.logicalViewport,1);
            float result[4]{};
            glReadPixels(8,8,1,1,GL_RGBA,GL_FLOAT,result);
            ASSERT_EQ(glGetError(),GL_NO_ERROR);
            auto cpu=hdr::toWorking(v.rgba,v.metadata,mode,203,1000);
            for(int i=0;i<4;++i)
                EXPECT_NEAR(result[i],cpu[i],.003+std::abs(cpu[i])*.002)
                    <<int(v.metadata.transfer)<<" component "<<i<<" mode "<<int(mode);
        }
    }
}

TEST(HdrWorkingColorGl, RepairResolvesOnlySelectedPhysicalPixels)
{
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if (!renderer->supportsManagedColor()) GTEST_SKIP() << "No managed FP16 path";
    auto target = EglRenderTarget::createPbuffer(renderer->eglDisplay(),renderer->eglConfig(),{16,16});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(),target.get()};
    OutputRenderContext ctx;
    ctx.logicalViewport = base::Rect(0,0,16,16); ctx.nativeTargetSize = {16,16};
    ctx.hasHdrContent = true;
    renderer->setOutputContext(ctx);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    renderer->clear({1,1,1,1});
    const auto working = EglRendererTestAccess::workingTexture(*renderer);
    glBindFramebuffer(GL_FRAMEBUFFER,0);
    glClearColor(0,1,0,1);
    glClear(GL_COLOR_BUFFER_BIT);
    const base::Rect topLeft(1,1,4,4);
    ASSERT_TRUE(resolveWorkingColor(EglRendererTestAccess::colorResolveProgram(*renderer),
                                    working,{16,16},ctx,{},&topLeft));
    unsigned char top[4]{},bottom[4]{};
    glReadPixels(2,13,1,1,GL_RGBA,GL_UNSIGNED_BYTE,top);
    glReadPixels(2,2,1,1,GL_RGBA,GL_UNSIGNED_BYTE,bottom);
    ASSERT_EQ(glGetError(),GL_NO_ERROR);
    EXPECT_GE(top[0],254); EXPECT_GE(top[1],254); EXPECT_GE(top[2],254);
    EXPECT_EQ(bottom[0],0); EXPECT_EQ(bottom[1],255); EXPECT_EQ(bottom[2],0);
    renderer->cancelFrame();
}

TEST(HdrWorkingColorGl, AlternatingThreeOutputSizesDoesNotReallocateScratch)
{
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if (!renderer->supportsManagedColor()) GTEST_SKIP() << "No managed FP16 path";
    std::array<std::unique_ptr<EglRenderTarget>,3> targets;
    for (int i=0; i<3; ++i) {
        targets[i] = EglRenderTarget::createPbuffer(renderer->eglDisplay(),
                renderer->eglConfig(),{8+4*i,8+2*i});
        ASSERT_TRUE(targets[i]);
    }
    std::array<GLuint,3> handles{};
    for (int round=0; round<4; ++round) {
        for (int i=0; i<3; ++i) {
            OutputRenderContext ctx;
            ctx.logicalViewport = base::Rect(targets[i]->size());
            ctx.nativeTargetSize = targets[i]->size();
            ctx.hasHdrContent = true;
            renderer->setOutputContext(ctx);
            ASSERT_TRUE(renderer->beginFrame(targets[i].get()));
            const GLuint handle = EglRendererTestAccess::workingTexture(*renderer);
            ASSERT_NE(handle,0u);
            if (round == 0) handles[i] = handle;
            else EXPECT_EQ(handles[i],handle);
            renderer->cancelFrame();
        }
    }
    EXPECT_NE(handles[0],handles[1]);
    EXPECT_NE(handles[1],handles[2]);
    EXPECT_NE(handles[2],handles[0]);
    for (auto &target : targets) renderer->releaseTarget(target.get());
}

TEST(HdrWorkingColorGl, OutputProbeRestoresSplitFramebufferAndTextureBindings)
{
    auto renderer = EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if (!renderer->supportsManagedColor()) GTEST_SKIP() << "No managed GLES3 path";
    auto target = EglRenderTarget::createPbuffer(renderer->eglDisplay(),renderer->eglConfig(),{16,16});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(),target.get()};
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    GLuint fbo[2]{}, texture = 0;
    glGenFramebuffers(2,fbo);
    glGenTextures(1,&texture);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo[0]);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,fbo[1]);
    glBindTexture(GL_TEXTURE_2D,texture);
    (void)renderer->supportsHdrOutput(target.get());
    GLint read=0, draw=0, bound=0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);
    glGetIntegerv(GL_TEXTURE_BINDING_2D,&bound);
    EXPECT_EQ(GLuint(read),fbo[0]); EXPECT_EQ(GLuint(draw),fbo[1]); EXPECT_EQ(GLuint(bound),texture);
    EXPECT_EQ(glGetError(),GL_NO_ERROR);
    glBindFramebuffer(GL_FRAMEBUFFER,0);
    glBindTexture(GL_TEXTURE_2D,0);
    glDeleteFramebuffers(2,fbo);
    glDeleteTextures(1,&texture);
    renderer->cancelFrame();
}
} // namespace
