// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <gtest/gtest.h>
#include <cstring>
#include <fcntl.h>

#include "compositor/compositor.h"
#include "compositor/dmabuf_buffer.h"
#include "compositor/surface.h"
#include "compositor/sub_surface.h"
#include "egl_test_util.h"
#include "fake_renderer.h"
#include "render/gl_hdr_color.h"
#include "render/gl_texture.h"
#include "render/yuv420_plane_import.h"
#include "scene/surface_node.h"
#include "shm_test_util.h"

using namespace cutefish;
using namespace cutefish::render;
namespace {
using Y = yuv420::Layout;
using P = ColorPrimaries;
using T = ColorTransfer;

DmaBufAttributes fakePlanes(Y layout)
{
    DmaBufAttributes a;
    a.size={5,3};
    a.format=layout==Y::P010?DRM_FORMAT_P010:DRM_FORMAT_NV12;
    a.modifier=DRM_FORMAT_MOD_LINEAR;
    a.planes.push_back({ScopedFd(testsupport::makeMemfd(4096)),0,16});
    a.planes.push_back({ScopedFd(testsupport::makeMemfd(4096)),0,16});
    return a;
}
TEST(Yuv420Import, ExplicitLinearStorageAndExactPlaneViews)
{
    for(auto layout:{Y::Nv12,Y::P010}) {
        auto a=fakePlanes(layout);
        const auto plan=planRawYuv420(a,{4096,4096});
        ASSERT_TRUE(plan);
        EXPECT_EQ(plan->layout,layout);
        EXPECT_EQ(plan->planes[0].size,base::Size(5,3));
        EXPECT_EQ(plan->planes[1].size,base::Size(3,2));
        EXPECT_EQ(plan->planes[0].fourcc,layout==Y::P010?DRM_FORMAT_R16:DRM_FORMAT_R8);
        EXPECT_EQ(plan->planes[1].fourcc,layout==Y::P010?DRM_FORMAT_GR1616:DRM_FORMAT_GR88);
        EXPECT_EQ(plan->planes[0].bits,layout==Y::P010?16u:8u);
        EXPECT_EQ(plan->planes[1].components,2u);
        EXPECT_EQ(plan->planes[0].end,48u);
        EXPECT_EQ(plan->planes[1].end,32u);
        EXPECT_FALSE(planRawYuv420(a,{47,4096}));
        EXPECT_FALSE(planRawYuv420(a,{4096,31}));
        a.planes[1].stride=4;
        EXPECT_FALSE(planRawYuv420(a,{4096,4096}));
        a.planes[1].stride=16;
        a.planes[1].offset=1;
        EXPECT_FALSE(planRawYuv420(a,{4096,4096}));
        a.planes[1].offset=UINT32_MAX;
        EXPECT_FALSE(planRawYuv420(a,{UINT64_MAX,UINT64_MAX}));
        a.planes[1].offset=0;
        a.modifier=DRM_FORMAT_MOD_INVALID;
        EXPECT_FALSE(planRawYuv420(a,{4096,4096}));
        a.modifier=DRM_FORMAT_MOD_LINEAR;
        a.yInvert=true;
        EXPECT_FALSE(planRawYuv420(a,{4096,4096}));
    }
    EXPECT_FALSE(rawPlaneImportAdvertised({{DRM_FORMAT_R8,{DRM_FORMAT_MOD_INVALID}}},DRM_FORMAT_R8));
    EXPECT_TRUE(rawPlaneImportAdvertised({{DRM_FORMAT_R8,{DRM_FORMAT_MOD_LINEAR}}},DRM_FORMAT_R8));
    EXPECT_FALSE(rawPlaneImportAdvertised({},DRM_FORMAT_R8));
}

TEST(Yuv420ImportGl, FakeNonDmaBufAndUnqualifiedLayoutsNeverBecomeRawTextures)
{
    auto renderer=EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    ASSERT_TRUE(renderer->supportsManagedColor());
    auto target=EglRenderTarget::createPbuffer(renderer->eglDisplay(),renderer->eglConfig(),{8,8});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(),target.get()};
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    auto nv12=fakePlanes(Y::Nv12);
    auto p010=fakePlanes(Y::P010);
    // Real EGL queries and creation attempt, if the formats are listed.
    // These memfd files are *not* physical DMA-BUFs; rejection is expected.
    EXPECT_FALSE(renderer->importRawYuv420(nv12));
    EXPECT_FALSE(renderer->importRawYuv420(p010));
    const auto &map=EglRendererTestAccess::rawPlaneFormats(*renderer);
    auto linear=[&](uint32_t fmt){return rawPlaneImportAdvertised(map,fmt);};
    RecordProperty("r8_gr88_linear_2d",linear(DRM_FORMAT_R8)&&linear(DRM_FORMAT_GR88));
    RecordProperty("r16_gr1616_linear_2d",linear(DRM_FORMAT_R16)&&linear(DRM_FORMAT_GR1616));
    nv12.yInvert=true;
    EXPECT_FALSE(renderer->importRawYuv420(nv12));
    renderer->cancelFrame();
}

TEST(Yuv420ImportGl, EGLImageBindingVerifiesExactNormalizedComponents)
{
    auto renderer=EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    auto target=EglRenderTarget::createPbuffer(renderer->eglDisplay(),renderer->eglConfig(),{4,4});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(),target.get()};
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    auto createImage=reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    auto destroyImage=reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    if (!createImage || !destroyImage) {renderer->cancelFrame();GTEST_SKIP()<<"No EGLImage API";}
    // The source of this image is synthetic GL storage, not a DMA-BUF. The
    // actual EGLImage → GL_TEXTURE_2D adoption/check is the production helper.
    auto makeImage=[&](GLenum internal,GLenum external) {
        GLuint name=0;glGenTextures(1,&name);glBindTexture(GL_TEXTURE_2D,name);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D,0,internal,2,2,0,external,GL_UNSIGNED_BYTE,nullptr);
        EGLint attrs[]={EGL_GL_TEXTURE_LEVEL_KHR,0,EGL_IMAGE_PRESERVED_KHR,EGL_TRUE,EGL_NONE};
        auto image=createImage(renderer->eglDisplay(),eglGetCurrentContext(),EGL_GL_TEXTURE_2D_KHR,
                          reinterpret_cast<EGLClientBuffer>(uintptr_t(name)),attrs);
        glDeleteTextures(1,&name);
        return image;
    };
    const RawYuvPlane y{DRM_FORMAT_R8,{2,2},-1,0,2,1,8,4};
    const RawYuvPlane uv{DRM_FORMAT_GR88,{2,2},-1,0,4,2,8,8};
    auto yImage=makeImage(GL_R8,GL_RED);
    if(yImage==EGL_NO_IMAGE_KHR){renderer->cancelFrame();GTEST_SKIP()<<"R8 EGLImage unavailable";}
    auto yTexture=EglRendererTestAccess::adoptRawPlane(*renderer,yImage,y);
    if(!yTexture){renderer->cancelFrame();GTEST_SKIP()<<"EGLImage cannot expose exact normalized R8";}
    auto uvImage=makeImage(GL_RG8,GL_RG);
    if(uvImage==EGL_NO_IMAGE_KHR){renderer->cancelFrame();GTEST_SKIP()<<"RG8 EGLImage unavailable";}
    auto uvTexture=EglRendererTestAccess::adoptRawPlane(*renderer,uvImage,uv);
    ASSERT_TRUE(uvTexture);
    EXPECT_FALSE(yTexture->namedColorRgb);
    EXPECT_FALSE(uvTexture->namedColorRgb);
    auto wrong=makeImage(GL_RGBA8,GL_RGBA);
    ASSERT_NE(wrong,EGL_NO_IMAGE_KHR);
    EXPECT_FALSE(EglRendererTestAccess::adoptRawPlane(*renderer,wrong,y));
    renderer->cancelFrame();
}

// Uploaded raw normalized storage is the exact GL sampling contract the
// importer verifies. This is the production draw path, not an integer-sampler
// shader detached from the compositor or a driver-converted YUV image.
class Yuv420RendererTest : public testing::TestWithParam<Y> {};
TEST_P(Yuv420RendererTest, ProductionRendererReconstructsBeforeOpticalFiltering)
{
    auto renderer=EglRendererTestAccess::create();
    ASSERT_TRUE(renderer);
    if (!renderer->supportsManagedColor()) GTEST_SKIP()<<"No managed FP16 path";
    auto target=EglRenderTarget::createPbuffer(renderer->eglDisplay(),renderer->eglConfig(),{10,6});
    ASSERT_TRUE(target);
    TargetRetirement retire{renderer.get(),target.get()};
    OutputRenderContext ctx;
    ctx.logicalViewport=base::Rect(0,0,10,6);
    ctx.nativeTargetSize={10,6};
    ctx.hasHdrContent=true;
    ctx.referenceWhite=203;
    ctx.peakLuminance=1000;
    renderer->setOutputContext(ctx);
    ASSERT_TRUE(renderer->beginFrame(target.get()));
    const auto layout=GetParam();
    const bool ten=layout==Y::P010;
    const char *extensions=reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (ten && (!extensions || !std::strstr(extensions,"GL_EXT_texture_norm16"))) {
        renderer->cancelFrame();
        GTEST_SKIP()<<"No normalized 16-bit plane textures";
    }
    const unsigned scale=ten?4:1,shift=ten?6:0;
    std::array<uint16_t,15> y{};
    std::array<std::array<uint16_t,2>,6> uv{};
    for(unsigned i=0;i<y.size();++i) y[i]=uint16_t(((16+13*i)*scale+(ten?i%4:0))<<shift);
    for(unsigned i=0;i<uv.size();++i)
        uv[i]={uint16_t((50+29*i)*scale<<shift),uint16_t((227-28*i)*scale<<shift)};
    if(ten){y[0]=65u<<6;uv[0]={512u<<6,512u<<6};}
    std::array<uint8_t,15> y8{};
    std::array<std::array<uint8_t,2>,6> uv8{};
    for(size_t i=0;i<y.size();++i)y8[i]=uint8_t(y[i]);
    for(size_t i=0;i<uv.size();++i)uv8[i]={uint8_t(uv[i][0]),uint8_t(uv[i][1])};
    GLuint src[2]{};glGenTextures(2,src);glPixelStorei(GL_UNPACK_ALIGNMENT,1);
    glBindTexture(GL_TEXTURE_2D,src[0]);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D,0,ten?GL_R16_EXT:GL_R8,5,3,0,GL_RED,
                 ten?GL_UNSIGNED_SHORT:GL_UNSIGNED_BYTE,ten?static_cast<const void *>(y.data()):y8.data());
    glBindTexture(GL_TEXTURE_2D,src[1]);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D,0,ten?GL_RG16_EXT:GL_RG8,3,2,0,GL_RG,
                 ten?GL_UNSIGNED_SHORT:GL_UNSIGNED_BYTE,ten?static_cast<const void *>(uv.data()):uv8.data());
    ASSERT_EQ(glGetError(),GL_NO_ERROR);
    GlTexture texture(src[0],{5,3},PixelFormat::Rgbx8888);
    texture.namedColorRgb=false;
    texture.rawYuvLayout=layout;
    texture.rawYuvChroma=std::make_shared<GlTexture>(src[1],base::Size(3,2),PixelFormat::Rgbx8888);
    const yuv420::Planes planes{y,uv,5,3};
    for (auto output:{OutputColorMode::Sdr,OutputColorMode::HdrPq}) {
        ctx.colorMode=output;
        renderer->Renderer::setOutputContext(ctx);
        ColorDescription desc{output==OutputColorMode::HdrPq?P::Bt2020:P::Srgb,
                              output==OutputColorMode::HdrPq?T::Pq:T::Srgb};
        renderer->setSourceColorDescription(desc);
        for (auto matrix:{yuv420::Matrix::Bt601,yuv420::Matrix::Bt709,yuv420::Matrix::Bt2020Ncl}) {
            for (auto range:{yuv420::Range::Full,yuv420::Range::Limited}) {
                for (auto siting:{yuv420::Siting::Type0,yuv420::Siting::Type1,yuv420::Siting::Type2,
                                  yuv420::Siting::Type3,yuv420::Siting::Type4,yuv420::Siting::Type5}) {
                    renderer->setSourceYuvRepresentation(yuv420::Metadata{matrix,range,siting});
                    renderer->clear({0,0,0,0});
                    renderer->drawTexture(&texture,ctx.logicalViewport,1.);
                    ASSERT_FALSE(EglRendererTestAccess::frameFailed(*renderer));
                    float actual[10*6*4]{};
                    glReadPixels(0,0,10,6,GL_RGBA,GL_FLOAT,actual);
                    ASSERT_EQ(glGetError(),GL_NO_ERROR);
                    auto light=[&](int x,int y) {
                        const auto electrical=planes.rgbAt(x,y,{matrix,range,layout,siting});
                        return hdr::toWorking({electrical[0],electrical[1],electrical[2],1.},
                                              desc,output,203,1000);
                    };
                    for(int j=0;j<6;++j) for(int i=0;i<10;++i) {
                        const double xp=(i+.5)/2.-.5,yp=((5-j)+.5)/2.-.5;
                        const int x=std::floor(xp),yy=std::floor(yp);
                        const auto a=light(x,yy),b=light(x+1,yy),c=light(x,yy+1),d=light(x+1,yy+1);
                        for (int channel=0;channel<4;++channel) {
                            const auto expected=std::lerp(std::lerp(a[channel],b[channel],xp-x),
                                                         std::lerp(c[channel],d[channel],xp-x),yp-yy);
                            EXPECT_NEAR(actual[(j*10+i)*4+channel],expected,.004+.003*std::abs(expected))
                                <<int(layout)<<"/"<<int(matrix)<<"/"<<int(range)<<"/"<<int(siting)
                                <<" pixel "<<i<<","<<j<<" channel "<<channel;
                        }
                    }
                }
            }
        }
    }
    // The real capture path resolves to sRGB without leaking the capture's
    // per-surface representation into the ongoing HDR working frame.
    const auto previousMetadata=renderer->sourceYuvRepresentation();
    const auto previousColor=renderer->sourceColorDescription();
    const yuv420::Metadata captureMetadata{yuv420::Matrix::Bt709,yuv420::Range::Limited,
                                             yuv420::Siting::Type2};
    const ColorDescription captureColor{P::Bt2020,T::Linear};
    auto captureContext=ctx;
    captureContext.hasHdrContent=true;
    const auto captured=renderer->captureImage(captureContext,{10,6},[&] {
        renderer->setSourceColorDescription(captureColor);
        renderer->setSourceYuvRepresentation(captureMetadata);
        renderer->drawTexture(&texture,ctx.logicalViewport,1.);
    }).converted(ui::Bitmap::Format::Rgba8888Premultiplied);
    ASSERT_EQ(captured.size(),base::Size(10,6));
    const auto electrical=planes.rgbAt(0,0,{captureMetadata.matrix,captureMetadata.range,
                                            layout,captureMetadata.siting});
    const auto encoded=hdr::resolve(hdr::toWorking({electrical[0],electrical[1],electrical[2],1.},
                                       captureColor,OutputColorMode::Sdr,100.,1000.),
                                     OutputColorMode::Sdr,100.,100.);
    const uint8_t *first=captured.constScanLine(0);
    ASSERT_NE(first,nullptr);
    for(int channel=0;channel<4;++channel)
        EXPECT_NEAR(double(first[channel]),encoded[channel]*255.,2.);
    EXPECT_EQ(renderer->sourceYuvRepresentation(),previousMetadata);
    EXPECT_EQ(renderer->sourceColorDescription(),previousColor);
    EXPECT_EQ(renderer->outputContext().colorMode,ctx.colorMode);

    if (ten) {
        // Actual normalized GL_R16_EXT path, not just integer-plane helper:
        // luma at code 65 and neutral chroma must survive as exactly one
        // ten-bit limited-range step above black through the linear EOTF.
        ctx.colorMode=OutputColorMode::Sdr;
        renderer->Renderer::setOutputContext(ctx);
        renderer->setSourceColorDescription({P::Bt2020,T::Linear});
        renderer->setSourceYuvRepresentation(yuv420::Metadata{yuv420::Matrix::Bt709,
                yuv420::Range::Limited,yuv420::Siting::Type2});
        renderer->clear({0,0,0,0});
        renderer->drawTexture(&texture,ctx.logicalViewport,1.);
        float nearBlack[4]{};
        glReadPixels(0,5,1,1,GL_RGBA,GL_FLOAT,nearBlack);
        ASSERT_EQ(glGetError(),GL_NO_ERROR);
        for(int c=0;c<3;++c) EXPECT_NEAR(nearBlack[c],1./876,3e-6);
    }
    // A raw plane is never displayed accidentally as a red RGB image, nor
    // crossfaded using a single representation for two independent surfaces.
    if (ten) {
        renderer->drawCrossFade(&texture,base::RectF(ctx.logicalViewport),&texture,
                                base::RectF(ctx.logicalViewport),.5f,1.f);
    } else {
        renderer->setSourceYuvRepresentation({});
        renderer->drawTexture(&texture,ctx.logicalViewport,1.);
    }
    EXPECT_TRUE(EglRendererTestAccess::frameFailed(*renderer));
    renderer->cancelFrame();
}
INSTANTIATE_TEST_SUITE_P(Storage,Yuv420RendererTest,testing::Values(Y::Nv12,Y::P010));

class TestRawTexture : public render::Texture {
public:
    explicit TestRawTexture(base::Size size) : m_size(size) {}
    base::Size size() const override { return m_size; }
private:
    base::Size m_size;
};
class TestYuvDevice : public render::DmaBufDevice {
public:
    const DmaBufFormats &dmaBufFormats() const override { return m_formats; }
    dev_t dmaBufMainDevice() const override { return 0; }
    std::shared_ptr<Texture> importDmaBuf(const DmaBufAttributes &a) override
    {
        ++legacy;
        return std::make_shared<TestRawTexture>(a.size);
    }
    std::shared_ptr<Texture> importRawYuv420(const DmaBufAttributes &a) override
    {
        ++raw;
        return fail ? nullptr : std::make_shared<TestRawTexture>(a.size);
    }
    DmaBufFormats m_formats;
    unsigned legacy=0,raw=0;
    bool fail=false;
};
TEST(Yuv420Import, BufferRetainsSeparateLazyRawViewAndNeverSubstitutesLegacy)
{
    TestYuvDevice device;
    auto buffer=compositor::DmaBufBuffer::create(&device,fakePlanes(Y::Nv12));
    ASSERT_TRUE(buffer);
    EXPECT_EQ(device.legacy,1u);
    EXPECT_EQ(device.raw,0u);
    auto original=buffer->texture();
    const auto explicitView=buffer->rawYuv420Texture(device);
    ASSERT_TRUE(explicitView);
    EXPECT_NE(explicitView,original);
    EXPECT_EQ(buffer->rawYuv420Texture(device),explicitView);
    EXPECT_EQ(buffer->texture(),original);
    EXPECT_EQ(device.raw,1u);
    TestYuvDevice incapable;
    incapable.fail=true;
    EXPECT_FALSE(buffer->rawYuv420Texture(incapable));
    EXPECT_FALSE(buffer->rawYuv420Texture(incapable));
    EXPECT_EQ(incapable.raw,1u);
    EXPECT_EQ(buffer->texture(),original);
}

class TestRawRenderer : public testsupport::FakeRenderer, public TestYuvDevice {};
TEST(YuvSurfaceState, TaggedSurfacePinsRawStorageAndNeverReusesLegacyOrScanout)
{
    scene::Node scene("surfaces");
    compositor::Compositor compositor(&scene);
    auto surface=compositor.createSurface();
    auto other=compositor.createSurface();
    TestRawRenderer renderer;
    std::shared_ptr<compositor::DmaBufBuffer> buffer=
        compositor::DmaBufBuffer::create(&renderer,fakePlanes(Y::Nv12));
    ASSERT_TRUE(buffer);
    auto legacy=buffer->texture().get();
    surface->attach(buffer,{});
    surface->commit();
    ASSERT_TRUE(surface->updateTexture(renderer));
    EXPECT_EQ(surface->node()->texture(),legacy);
    ASSERT_TRUE(surface->node()->scanoutBuffer());

    surface->setYuvRepresentation(yuv420::Metadata{yuv420::Matrix::Bt709,yuv420::Range::Limited,
                                                    yuv420::Siting::Type0});
    surface->commit();
    ASSERT_TRUE(surface->updateTexture(renderer));
    EXPECT_NE(surface->node()->texture(),legacy);
    EXPECT_FALSE(surface->node()->scanoutBuffer());
    EXPECT_TRUE(surface->requiresManagedColor());
    auto raw=surface->node()->texture();
    EXPECT_EQ(renderer.raw,1u);

    // Same storage, but the independent untagged surface uses the old view.
    other->attach(buffer,{});
    other->commit();
    ASSERT_TRUE(other->updateTexture(renderer));
    EXPECT_EQ(other->node()->texture(),legacy);
    EXPECT_TRUE(other->node()->scanoutBuffer());
    surface->setYuvRepresentation(yuv420::Metadata{yuv420::Matrix::Bt2020Ncl,yuv420::Range::Full,
                                                    yuv420::Siting::Type5});
    surface->commit();
    EXPECT_FALSE(surface->updateTexture(renderer)); // metadata only, no new import
    EXPECT_EQ(surface->node()->texture(),raw);
    EXPECT_EQ(renderer.raw,1u);

    surface->setYuvRepresentation({});
    surface->commit();
    ASSERT_TRUE(surface->updateTexture(renderer));
    EXPECT_EQ(surface->node()->texture(),legacy);
    EXPECT_TRUE(surface->node()->scanoutBuffer());
    surface->setYuvRepresentation(yuv420::Metadata{yuv420::Matrix::Bt709,yuv420::Range::Full,
                                                    yuv420::Siting::Type2});
    surface->commit();
    ASSERT_TRUE(surface->updateTexture(renderer));
    EXPECT_EQ(surface->node()->texture(),raw);
    EXPECT_FALSE(surface->node()->scanoutBuffer());
    EXPECT_EQ(renderer.raw,1u);

    std::weak_ptr<compositor::DmaBufBuffer> weak=buffer;
    other->attach(nullptr,{});
    other->commit();
    other->updateTexture(renderer);
    buffer.reset(); // client resource destroyed, raw node still pins storage
    EXPECT_FALSE(weak.expired());
    surface->attach(nullptr,{});
    surface->commit();
    surface->updateTexture(renderer);
    EXPECT_TRUE(weak.expired());

    renderer.fail=true;
    std::shared_ptr<compositor::DmaBufBuffer> failed=
        compositor::DmaBufBuffer::create(&renderer,fakePlanes(Y::Nv12));
    ASSERT_TRUE(failed);
    surface->attach(failed,{});
    surface->commit();
    EXPECT_FALSE(surface->updateTexture(renderer));
    EXPECT_EQ(surface->node()->texture(),nullptr); // no wrong driver-converted fallback
    EXPECT_FALSE(surface->node()->scanoutBuffer());
}

TEST(YuvSurfaceState, SynchronizedChildKeepsIndependentRepresentationUntilParentCommit)
{
    scene::Node parent("surfaces");
    compositor::Compositor compositor(&parent);
    auto root=compositor.createSurface();
    auto child=compositor.createSurface();
    auto role=compositor::SubSurface::create(child.get(),root.get());
    ASSERT_TRUE(role);
    const yuv420::Metadata a{yuv420::Matrix::Bt709,yuv420::Range::Full,yuv420::Siting::Type2};
    const yuv420::Metadata b{yuv420::Matrix::Bt2020Ncl,yuv420::Range::Limited,yuv420::Siting::Type5};
    root->setYuvRepresentation(a);
    child->setYuvRepresentation(b);
    child->commit();
    EXPECT_FALSE(child->yuvRepresentation());
    root->commit();
    EXPECT_EQ(root->yuvRepresentation(),a);
    EXPECT_EQ(child->yuvRepresentation(),b);
}

TEST(YuvSurfaceState, MetadataCommitsAndForcesCompositionIndependentlyOfColorimetry)
{
    scene::Node parent("surfaces");
    compositor::Compositor compositor(&parent);
    auto surface=compositor.createSurface();
    const yuv420::Metadata tagged{yuv420::Matrix::Bt2020Ncl,yuv420::Range::Limited,yuv420::Siting::Type1};
    EXPECT_TRUE(surface->setYuvRepresentation(tagged));
    auto malformed=tagged;
    malformed.matrix=static_cast<yuv420::Matrix>(99);
    EXPECT_FALSE(surface->setYuvRepresentation(malformed));
    EXPECT_FALSE(surface->yuvRepresentation());
    EXPECT_FALSE(surface->requiresManagedColor());
    surface->commit();
    EXPECT_EQ(surface->yuvRepresentation(),tagged);
    EXPECT_TRUE(surface->requiresManagedColor());
    EXPECT_TRUE(surface->node()->hasNonDefaultColorDescription());
    EXPECT_EQ(surface->colorDescription(),ColorDescription{});
    surface->setYuvRepresentation({});
    EXPECT_TRUE(surface->requiresManagedColor());
    surface->commit();
    EXPECT_FALSE(surface->requiresManagedColor());
    EXPECT_FALSE(surface->node()->hasNonDefaultColorDescription());
}
} // namespace
