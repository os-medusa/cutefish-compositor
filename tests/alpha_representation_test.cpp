// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.
#include <GLES3/gl3.h>
#include <gtest/gtest.h>
#include <cmath>
#include "egl_test_util.h"
#include "render/gl_hdr_color.h"
#include "render/gl_texture.h"

using namespace cutefish;
using namespace cutefish::render;

namespace {
using A = AlphaMode;
using P = ColorPrimaries;
using T = ColorTransfer;

TEST(AlphaRepresentation, EquivalentOpticalColorsAcrossAllThreeEncodings)
{
    // Use pure gamma and analytically known electrical forms for a half-alpha
    // optical light of .25. All descriptions imply exactly .125 stored light.
    ColorDescription gamma{P::Bt2020,T::Gamma22};
    const double encoded=std::pow(.25,1./2.2);
    const double optical=std::pow(.125,1./2.2);
    const auto decode=[&](double x,A mode) {
        return hdr::toWorking({x,x,x,.5},gamma,OutputColorMode::Sdr,100.,1000.,mode);
    };
    for (auto [x,mode]: {std::pair{encoded*.5,A::PremultipliedElectrical},
                       {optical,A::PremultipliedOptical},{encoded,A::Straight}}) {
        const auto result=decode(x,mode);
        for (int i=0;i<3;++i) EXPECT_NEAR(result[i],.125,1e-10);
        EXPECT_DOUBLE_EQ(result[3],.5);
    }
    EXPECT_EQ(hdr::toWorking({1.,1.,1.,0.},gamma,OutputColorMode::Sdr,100.,1000.,A::Straight),
              hdr::Rgba{});
}

TEST(AlphaRepresentation, SignedValuesAndAbsoluteLightAreNotElectricalPremultiplied)
{
    ColorDescription linear{P::Bt2020,T::Linear};
    auto straight=hdr::toWorking({-.125,2.,.25,.5},linear,OutputColorMode::HdrPq,100.,1000.,A::Straight);
    EXPECT_EQ(straight,(hdr::Rgba{-.0625,1.,.125,.5}));
    auto optical=hdr::toWorking({-.0625,1.,.125,.5},linear,OutputColorMode::HdrPq,100.,1000.,
                                A::PremultipliedOptical);
    EXPECT_EQ(optical,straight);
}

TEST(AlphaRepresentationGl, ProductionRendererBlendsAllModesInLinearLight)
{
    auto renderer=EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if (!renderer->supportsManagedColor()) GTEST_SKIP()<<"No managed FP16/highp path";
    auto target=EglRenderTarget::createPbuffer(renderer->eglDisplay(),renderer->eglConfig(),{8,8});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(),target.get()};
    OutputRenderContext ctx;
    ctx.logicalViewport=base::Rect(0,0,8,8);
    ctx.nativeTargetSize={8,8};
    ctx.hasHdrContent=true;
    ctx.referenceWhite=203;
    ctx.peakLuminance=1000;
    renderer->setOutputContext(ctx);
    ASSERT_TRUE(renderer->beginFrame(target.get()));

    GLuint name=0;glGenTextures(1,&name);glBindTexture(GL_TEXTURE_2D,name);
    glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA16F,1,1);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    GlTexture src(name,{1,1},PixelFormat::Rgba8888);
    hdr::Rgba destination{.25,.25,.25,1};
    for(auto output:{OutputColorMode::Sdr,OutputColorMode::HdrPq}) {
        ctx.colorMode=output;
        renderer->Renderer::setOutputContext(ctx);
        for(auto desc:{ColorDescription{P::Bt2020,T::Gamma22},
                       [] { ColorDescription c{P::DisplayP3,T::Power}; c.powerExponentE4=18000; return c; }(),
                       ColorDescription{P::DisplayP3,T::Srgb},
                       ColorDescription{P::DciP3,T::Linear},
                       ColorDescription{P::Bt2020,T::Hlg},
                       ColorDescription{P::Bt2020,T::Pq,1000,250}}) {
            for(auto mode:{A::PremultipliedElectrical,A::PremultipliedOptical,A::Straight}) {
                for(hdr::Rgba rgba:{hdr::Rgba{.2,.5,.25,.5},hdr::Rgba{.5,.25,.1,0.},
                                   hdr::Rgba{.1,.25,.5,1.}}) {
                    float pixels[4];for(int i=0;i<4;++i)pixels[i]=float(rgba[i]);
                    glBindTexture(GL_TEXTURE_2D,name);
                    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_FLOAT,pixels);
                    glClearColor(float(destination[0]),float(destination[1]),float(destination[2]),
                                 float(destination[3]));
                    glClear(GL_COLOR_BUFFER_BIT);
                    renderer->setSourceColorDescription(desc);
                    renderer->setSourceAlphaMode(mode);
                    renderer->drawTexture(&src,ctx.logicalViewport,1.f);
                    float actual[4]{};
                    glReadPixels(4,4,1,1,GL_RGBA,GL_FLOAT,actual);
                    ASSERT_EQ(glGetError(),GL_NO_ERROR);
                    const auto source=hdr::toWorking(rgba,desc,output,203,1000,mode);
                    const auto expected=hdr::sourceOver(source,destination);
                    for(int i=0;i<4;++i)
                        EXPECT_NEAR(actual[i],expected[i],.004+.006*std::abs(expected[i]))
                            <<int(mode)<<" alpha="<<rgba[3]<<" transfer="<<int(desc.transfer)
                            <<" component="<<i;
                }
            }
        }
    }
    // No-alpha formats must never use undefined X as an alpha value.
    GLuint xrgb=0;
    glGenTextures(1,&xrgb);
    glBindTexture(GL_TEXTURE_2D,xrgb);
    glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA16F,1,1);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    const float xrgbPixels[]={.25f,.5f,.75f,0.f};
    glTexSubImage2D(GL_TEXTURE_2D,0,0,0,1,1,GL_RGBA,GL_FLOAT,xrgbPixels);
    GlTexture opaque(xrgb,{1,1},PixelFormat::Rgbx8888);
    const ColorDescription linear{P::Bt2020,T::Linear};
    renderer->setSourceColorDescription(linear);
    for (auto mode:{A::PremultipliedElectrical,A::PremultipliedOptical,A::Straight}) {
        glClearColor(0,0,0,0);
        glClear(GL_COLOR_BUFFER_BIT);
        renderer->setSourceAlphaMode(mode);
        renderer->drawTexture(&opaque,ctx.logicalViewport,1.f);
        float actual[4]{};
        glReadPixels(4,4,1,1,GL_RGBA,GL_FLOAT,actual);
        ASSERT_EQ(glGetError(),GL_NO_ERROR);
        auto expected=hdr::toWorking({.25,.5,.75,1.},linear,ctx.colorMode,203,1000,mode);
        for(int i=0;i<4;++i) EXPECT_NEAR(actual[i],expected[i],.003);
    }
    renderer->setSourceAlphaMode(A::PremultipliedElectrical);
    renderer->setSourceColorDescription({});
    renderer->cancelFrame();
}
} // namespace
