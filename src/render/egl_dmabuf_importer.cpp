// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/egl_dmabuf_importer.h"
#include "render/dmabuf_color_formats.h"

#include <EGL/eglext.h>
#include <GLES3/gl31.h>
// Extension declarations require the core GL types first.
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include "core/logging.h"
#include "base/geometry.h"

namespace cutefish::render {

namespace {

bool drmFormatHasAlpha(uint32_t format)
{
    switch (format) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_BGRX8888:
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_XBGR2101010:
    case DRM_FORMAT_RGBX1010102:
    case DRM_FORMAT_BGRX1010102:
    case DRM_FORMAT_XRGB16161616:
    case DRM_FORMAT_XBGR16161616:
    case DRM_FORMAT_XRGB16161616F:
    case DRM_FORMAT_XBGR16161616F:
    case DRM_FORMAT_RGB565:
    case DRM_FORMAT_BGR565:
    case DRM_FORMAT_RGB888:
    case DRM_FORMAT_BGR888:
    case DRM_FORMAT_XYUV8888:
    case DRM_FORMAT_YUYV:
    case DRM_FORMAT_YVYU:
    case DRM_FORMAT_UYVY:
    case DRM_FORMAT_VYUY:
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_NV21:
    case DRM_FORMAT_NV16:
    case DRM_FORMAT_NV61:
    case DRM_FORMAT_NV24:
    case DRM_FORMAT_NV42:
    case DRM_FORMAT_P010:
    case DRM_FORMAT_P012:
    case DRM_FORMAT_P016:
    case DRM_FORMAT_P210:
    case DRM_FORMAT_YUV420:
    case DRM_FORMAT_YVU420:
    case DRM_FORMAT_YUV422:
    case DRM_FORMAT_YVU422:
    case DRM_FORMAT_YUV444:
    case DRM_FORMAT_YVU444:
        return false;
    default:
        return true;
    }
}

} // namespace

EglImageTexture::EglImageTexture(std::shared_ptr<EglContext> context, EGLImageKHR image,
                                 uint32_t name, const base::Size &size, PixelFormat format, uint32_t target)
    : GlTexture(name, size, format, target, std::move(context))
    , m_image(image)
{
}

EglImageTexture::~EglImageTexture()
{
    ScopedEglCurrent current(*m_context);
    if (!current.valid())
        CF_FATAL(cfRender) << "Cannot make EGL context current for image retirement";
    auto destroyImage =
            reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    if (m_image != EGL_NO_IMAGE_KHR && destroyImage)
        destroyImage(m_context->display(), m_image);
}

EglDmaBufImporter::EglDmaBufImporter(std::shared_ptr<EglContext> context, gbm_device *device)
    : m_context(std::move(context))
{
    if (!m_context->supports("EGL_EXT_image_dma_buf_import")) {
        CF_INFO(cfRender) << "EGL_EXT_image_dma_buf_import is missing; no linux-dmabuf";
        return;
    }

    // Scanout tranches name the KMS device the gbm device was opened on.
    struct stat deviceStat = {};
    const int gbmFd = device ? gbm_device_get_fd(device) : -1;
    if (gbmFd >= 0 && fstat(gbmFd, &deviceStat) == 0)
        m_dmaBufScanoutDevice = deviceStat.st_rdev;

    // Without it the protocol falls back to the pre-feedback version. Display-only
    // KMS devices have no render node, so prefer the one EGL renders on.
    auto queryDisplayAttrib = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(
            eglGetProcAddress("eglQueryDisplayAttribEXT"));
    auto queryDeviceString = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
            eglGetProcAddress("eglQueryDeviceStringEXT"));
    EGLAttrib eglDevice = 0;
    if (queryDisplayAttrib && queryDeviceString
        && queryDisplayAttrib(m_context->display(), EGL_DEVICE_EXT, &eglDevice) && eglDevice) {
        const char *renderNode = queryDeviceString(reinterpret_cast<EGLDeviceEXT>(eglDevice),
                                                   EGL_DRM_RENDER_NODE_FILE_EXT);
        if (renderNode && stat(renderNode, &deviceStat) == 0) {
            m_dmaBufMainDevice = deviceStat.st_rdev;
            CF_INFO(cfRender) << "linux-dmabuf main device (EGL render node):" << renderNode;
        }
    }
    if (!m_dmaBufMainDevice)
        m_dmaBufMainDevice = m_dmaBufScanoutDevice;

    auto queryFormats = reinterpret_cast<PFNEGLQUERYDMABUFFORMATSEXTPROC>(
            eglGetProcAddress("eglQueryDmaBufFormatsEXT"));
    auto queryModifiers = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
            eglGetProcAddress("eglQueryDmaBufModifiersEXT"));

    if (!m_context->supports("EGL_EXT_image_dma_buf_import_modifiers") || !queryFormats
        || !queryModifiers) {
        // Without the query extension only implicit modifiers can be imported,
        // and only for the formats every driver on this platform handles.
        static const uint32_t kImplicitFormats[] = {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888,
                                                    DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888};
        for (uint32_t format : kImplicitFormats)
            m_dmaBufFormats.emplace(format, std::vector<uint64_t> {});
        CF_INFO(cfRender) << "EGL cannot enumerate dmabuf modifiers; implicit modifiers only";
        return;
    }

    EGLint formatCount = 0;
    if (!queryFormats(m_context->display(), 0, nullptr, &formatCount) || formatCount <= 0)
        return;

    std::vector<EGLint> formats(formatCount);
    if (!queryFormats(m_context->display(), formatCount, formats.data(), &formatCount))
        return;
    formats.resize(formatCount);

    for (EGLint format : formats) {
        EGLint modifierCount = 0;
        if (!queryModifiers(m_context->display(), format, 0, nullptr, nullptr, &modifierCount))
            continue;

        std::vector<EGLuint64KHR> modifiers(modifierCount > 0 ? modifierCount : 0);
        std::vector<EGLBoolean> externalOnly(modifiers.size(),EGL_TRUE);
        if (modifierCount > 0
            && !queryModifiers(m_context->display(), format, modifierCount, modifiers.data(),
                               externalOnly.data(), &modifierCount)) {
            continue;
        }
        modifiers.resize(std::min(modifiers.size(),size_t(std::max(0,modifierCount))));

        m_dmaBufFormats.emplace(static_cast<uint32_t>(format),
                                std::vector<uint64_t>(modifiers.begin(), modifiers.end()));
        auto &raw = m_texture2DFormats[static_cast<uint32_t>(format)];
        for (size_t i=0;i<modifiers.size();++i)
            if (externalOnly[i]==EGL_FALSE)
                raw.push_back(modifiers[i]);
    }

    CF_INFO(cfRender).printf("EGL can import %zu DMA-BUF formats", m_dmaBufFormats.size());
}

EGLImageKHR EglDmaBufImporter::createImage(const DmaBufAttributes &attributes) const
{
    if (attributes.size.isEmpty() || attributes.planes.empty()
        || attributes.planes.size() > kMaxDmaBufPlanes) {
        return EGL_NO_IMAGE_KHR;
    }

    auto createImage =
            reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    if (!createImage)
        return EGL_NO_IMAGE_KHR;

    const bool explicitModifier = attributes.modifier != DRM_FORMAT_MOD_INVALID;

    // Per-plane attribute names are not consecutive, so they are spelled out.
    static const EGLint kPlaneFdAttrs[] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
                                           EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
    static const EGLint kPlaneOffsetAttrs[] = {
            EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
            EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
    static const EGLint kPlanePitchAttrs[] = {
            EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
            EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
    static const EGLint kPlaneModifierLoAttrs[] = {
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
            EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
    static const EGLint kPlaneModifierHiAttrs[] = {
            EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
            EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};

    std::vector<EGLint> attribs = {
            EGL_WIDTH,
            attributes.size.width(),
            EGL_HEIGHT,
            attributes.size.height(),
            EGL_LINUX_DRM_FOURCC_EXT,
            static_cast<EGLint>(attributes.format),
    };

    for (size_t i = 0; i < attributes.planes.size(); ++i) {
        const DmaBufPlane &plane = attributes.planes[i];
        attribs.push_back(kPlaneFdAttrs[i]);
        attribs.push_back(plane.fd.get());
        attribs.push_back(kPlaneOffsetAttrs[i]);
        attribs.push_back(static_cast<EGLint>(plane.offset));
        attribs.push_back(kPlanePitchAttrs[i]);
        attribs.push_back(static_cast<EGLint>(plane.stride));
        if (explicitModifier) {
            attribs.push_back(kPlaneModifierLoAttrs[i]);
            attribs.push_back(static_cast<EGLint>(attributes.modifier & 0xffffffff));
            attribs.push_back(kPlaneModifierHiAttrs[i]);
            attribs.push_back(static_cast<EGLint>(attributes.modifier >> 32));
        }
    }
    attribs.push_back(EGL_NONE);

    // EGL dups the fds it needs, so the caller keeps ownership of its own.
    EGLImageKHR image = createImage(m_context->display(), EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                    static_cast<EGLClientBuffer>(nullptr), attribs.data());
    if (image == EGL_NO_IMAGE_KHR)
        CF_WARNING(cfRender).printf("eglCreateImageKHR failed for a DMA-BUF: 0x%04x", eglGetError());
    return image;
}

std::shared_ptr<Texture> EglDmaBufImporter::import(const DmaBufAttributes &attributes)
{
    auto imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!imageTargetTexture)
        return nullptr;
    EGLImageKHR image = createImage(attributes);
    if (image == EGL_NO_IMAGE_KHR)
        return nullptr;

    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, name);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    imageTargetTexture(GL_TEXTURE_EXTERNAL_OES, image);
    const GLenum error = glGetError();
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    if (error != GL_NO_ERROR) {
        CF_WARNING(cfRender).printf("glEGLImageTargetTexture2DOES failed: 0x%04x", error);
        glDeleteTextures(1, &name);
        auto destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
                eglGetProcAddress("eglDestroyImageKHR"));
        if (destroyImage)
            destroyImage(m_context->display(), image);
        return nullptr;
    }

    const PixelFormat format =
            drmFormatHasAlpha(attributes.format) ? PixelFormat::Rgba8888 : PixelFormat::Rgbx8888;
    auto texture =
            std::make_shared<EglImageTexture>(m_context, image, name, attributes.size, format);
    texture->inverted = attributes.yInvert;
    texture->namedColorRgb = hasNamedRgbSamples(attributes.format);
    return texture;
}


std::shared_ptr<GlTexture> EglDmaBufImporter::adoptNormalizedPlane(
        EGLImageKHR image, const RawYuvPlane &plane)
{
    if (image==EGL_NO_IMAGE_KHR)
        return {};
    auto bindImage=reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    auto destroyImage=reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
    const auto reject=[&] {
        if (destroyImage) destroyImage(m_context->display(),image);
        return std::shared_ptr<GlTexture>{};
    };
    if (!bindImage || !destroyImage || !m_context->isCurrent())
        return reject();
    GLint major=0,minor=0;
    glGetIntegerv(GL_MAJOR_VERSION,&major);
    glGetIntegerv(GL_MINOR_VERSION,&minor);
    if (major<3 || (major==3 && minor<1))
        return reject();
    GLint oldUnit=GL_TEXTURE0,oldTexture=0;
    glGetIntegerv(GL_ACTIVE_TEXTURE,&oldUnit);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D,&oldTexture);
    struct Restore {
        GLint unit,texture;
        ~Restore() { glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,texture);
                     glActiveTexture(unit); }
    } restore{oldUnit,oldTexture};
    GLuint name=0;
    glGenTextures(1,&name);
    glBindTexture(GL_TEXTURE_2D,name);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    bindImage(GL_TEXTURE_2D,image);
    // A driver may substitute a format. Require normalized red and red/
    // green at the exact raw word depth; this is *not* an external RGB
    // conversion or an unqualified integer-texture assumption.
    const auto query=[](GLenum key) {
        GLint value=0; glGetTexLevelParameteriv(GL_TEXTURE_2D,0,key,&value);
        return value;
    };
    const bool exact=name && query(GL_TEXTURE_WIDTH)==plane.size.width()
            && query(GL_TEXTURE_HEIGHT)==plane.size.height()
            && query(GL_TEXTURE_RED_SIZE)==int(plane.bits)
            && query(GL_TEXTURE_RED_TYPE)==GL_UNSIGNED_NORMALIZED
            && query(GL_TEXTURE_GREEN_SIZE)==(plane.components==2?int(plane.bits):0)
            && (plane.components!=2 || query(GL_TEXTURE_GREEN_TYPE)==GL_UNSIGNED_NORMALIZED)
            && query(GL_TEXTURE_BLUE_SIZE)==0 && query(GL_TEXTURE_ALPHA_SIZE)==0;
    const auto error=glGetError();
    if (!exact || error!=GL_NO_ERROR) {
        glDeleteTextures(1,&name);
        return reject();
    }
    auto texture=std::make_shared<EglImageTexture>(m_context,image,name,plane.size,
                                                   PixelFormat::Rgbx8888,GL_TEXTURE_2D);
    texture->namedColorRgb=false;
    return texture;
}

std::shared_ptr<Texture> EglDmaBufImporter::importRawYuv420(const DmaBufAttributes &attributes)
{
    if (!m_context->isCurrent() || attributes.planes.size()!=2)
        return {};
    if (attributes.format!=DRM_FORMAT_NV12 && attributes.format!=DRM_FORMAT_P010)
        return {};
    // EGL raw normalized component introspection is GLES 3.1+.
    GLint major=0,minor=0;
    glGetIntegerv(GL_MAJOR_VERSION,&major);
    glGetIntegerv(GL_MINOR_VERSION,&minor);
    if (major<3 || (major==3 && minor<1))
        return {};
    std::array<uint64_t,2> lengths{};
    std::array<struct stat,2> stats{};
    for (unsigned i=0;i<2;++i) {
        const int fd=attributes.planes[i].fd.get();
        if (fstat(fd,&stats[i])!=0)
            return {};
        const off_t length=stats[i].st_size>0 ? stats[i].st_size : lseek(fd,0,SEEK_END);
        if (length<=0) return {};
        if (stats[i].st_size<=0) (void)lseek(fd,0,SEEK_SET);
        lengths[i]=uint64_t(length);
    }
    const auto plan=planRawYuv420(attributes,lengths);
    if (!plan || !rawPlaneImportAdvertised(m_texture2DFormats,plan->planes[0].fourcc)
        || !rawPlaneImportAdvertised(m_texture2DFormats,plan->planes[1].fourcc))
        return {};
    if (stats[0].st_dev==stats[1].st_dev && stats[0].st_ino==stats[1].st_ino
        && plan->planes[0].offset<plan->planes[1].end && plan->planes[1].offset<plan->planes[0].end)
        return {};
    if (!eglGetProcAddress("eglDestroyImageKHR"))
        return {};
    const auto makePlane=[&](const RawYuvPlane &plane)->std::shared_ptr<GlTexture> {
        DmaBufAttributes one;
        one.size=plane.size;
        one.format=plane.fourcc;
        one.modifier=DRM_FORMAT_MOD_LINEAR;
        // Duplicate before createImage: the supplied DmaBufBuffer owns its
        // original fd, and EGL owns the internal reference made by import.
        ScopedFd fd(fcntl(plane.fd,F_DUPFD_CLOEXEC,0));
        if (!fd.isValid()) return {};
        one.planes.push_back({std::move(fd),plane.offset,plane.stride});
        return adoptNormalizedPlane(createImage(one),plane);
    };
    auto luma=makePlane(plan->planes[0]);
    if (!luma) return {};
    auto chroma=makePlane(plan->planes[1]);
    if (!chroma) return {};
    luma->rawYuvLayout=plan->layout;
    luma->rawYuvChroma=std::move(chroma);
    luma->contentOpaque=true;
    return luma;
}
} // namespace cutefish::render
