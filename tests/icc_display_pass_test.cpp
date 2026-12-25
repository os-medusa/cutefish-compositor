// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "render/icc_display_pass.h"
#include "icc_test_util.h"

#include <array>
#include <gtest/gtest.h>

namespace cutefish::render {
namespace {
class IccDisplayPassTest : public ::testing::TestWithParam<int> {};

TEST_P(IccDisplayPassTest, SamplesDisplayPrimariesAndTrcBeforeEncodedNightLight)
{
    const int alphaBits = GetParam();
    const auto context = EglContext::createSurfaceless(alphaBits);
    ASSERT_TRUE(context);
    const EGLint attr[] = {EGL_WIDTH, 2, EGL_HEIGHT, 2, EGL_NONE};
    struct Pbuffer {
        std::shared_ptr<EglContext> ctx;
        EGLSurface surface;
        ~Pbuffer() { ctx->makeCurrent(); eglDestroySurface(ctx->display(), surface); }
    } target{context, eglCreatePbufferSurface(context->display(), context->config(), attr)};
    ASSERT_NE(target.surface, EGL_NO_SURFACE);
    ASSERT_TRUE(context->makeCurrent(target.surface));
    std::string why;
    const auto lut = compileIccProfile(icctest::profile(true, false, true), why);
    ASSERT_TRUE(lut) << why;
    const auto pass = IccDisplayPass::create(context, *lut, {2, 2});
    ASSERT_TRUE(pass);

    const float a = alphaBits ? 0.5f : 1.f;
    glClearColor(.75f*a, .5f*a, .25f*a, a);
    glClear(GL_COLOR_BUFFER_BIT);
    ASSERT_TRUE(pass->draw({2, 2}, {1.f, .5f, .25f}));
    std::array<uint8_t, 4> rgba{};
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    // R and B exchanged by the output matrix; all channels linearized,
    // then night-light gains applied in display code before premultiplication.
    EXPECT_NEAR(rgba[0], 13*a, 2);
    EXPECT_NEAR(rgba[1], 27*a, 2);
    EXPECT_NEAR(rgba[2], 33*a, 2);
    EXPECT_NEAR(rgba[3], 255*a, 1);
}
TEST_P(IccDisplayPassTest, CrossChannelLutUsesProfiledCodesBeforeEncodedNightLight)
{
    const int alphaBits=GetParam();
    const auto context=EglContext::createSurfaceless(alphaBits);
    ASSERT_TRUE(context);
    const EGLint attrs[]={EGL_WIDTH,2,EGL_HEIGHT,2,EGL_NONE};
    struct Pbuffer {
        std::shared_ptr<EglContext> ctx;
        EGLSurface surface;
        ~Pbuffer() { ctx->makeCurrent(); eglDestroySurface(ctx->display(),surface); }
    } target{context,eglCreatePbufferSurface(context->display(),context->config(),attrs)};
    ASSERT_NE(target.surface,EGL_NO_SURFACE);
    ASSERT_TRUE(context->makeCurrent(target.surface));
    using Encoding=icctest::LutEncoding;
    for (const auto kind:{Encoding::V2Lut16,Encoding::V4LutBtoAMatrix8}) {
        const auto bytes=icctest::lutProfile(kind,true);
        std::string why;
        const auto lut=compileIccProfile(bytes,why);
        ASSERT_TRUE(lut) << why;
        const auto pass=IccDisplayPass::create(context,*lut,{2,2});
        ASSERT_TRUE(pass);
        const float a=alphaBits?.5f:1.f;
        glClearColor(.75f*a,.5f*a,.25f*a,a);
        glClear(GL_COLOR_BUFFER_BIT);
        ASSERT_TRUE(pass->draw({2,2},{1.f,.5f,.25f}));
        std::array<uint8_t,4> rgba{};
        glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,rgba.data());
        ASSERT_EQ(glGetError(),GL_NO_ERROR);
        auto src=cmsCreate_sRGBProfile();
        auto dst=cmsOpenProfileFromMem(bytes.data(),bytes.size());
        ASSERT_TRUE(src && dst);
        auto t=cmsCreateTransform(src,TYPE_RGB_16,dst,TYPE_RGB_8,INTENT_RELATIVE_COLORIMETRIC,cmsFLAGS_NOOPTIMIZE);
        ASSERT_TRUE(t);
        const std::array<uint16_t,3> rgb{49151,32768,16384};
        std::array<uint8_t,3> expected{};
        cmsDoTransform(t,rgb.data(),expected.data(),1);
        EXPECT_NEAR(rgba[0],expected[0]*a,2);
        EXPECT_NEAR(rgba[1],expected[1]*a*.5f,2);
        EXPECT_NEAR(rgba[2],expected[2]*a*.25f,2);
        EXPECT_NEAR(rgba[3],255*a,1);
        cmsDeleteTransform(t); cmsCloseProfile(dst); cmsCloseProfile(src);
    }
}

INSTANTIATE_TEST_SUITE_P(OpaqueOrAlpha, IccDisplayPassTest, ::testing::Values(0, 8));
} // namespace
} // namespace cutefish::render
