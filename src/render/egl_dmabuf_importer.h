// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "render/dmabuf.h"
#include "render/gl_texture.h"
#include "render/yuv420_plane_import.h"
#include <EGL/eglext.h>
#include "base/geometry.h"
struct gbm_device;

namespace cutefish::render {
class EglImageTexture : public GlTexture
{
public:
    EglImageTexture(std::shared_ptr<EglContext> context, EGLImageKHR image, uint32_t name,
                    const base::Size &size, PixelFormat format, uint32_t target = 0x8D65);
    ~EglImageTexture() override;

private:
    EGLImageKHR m_image = EGL_NO_IMAGE_KHR;
};

class EglDmaBufImporter
{
public:
    EglDmaBufImporter(std::shared_ptr<EglContext> context, gbm_device *device);

    const DmaBufFormats &formats() const { return m_dmaBufFormats; }

    dev_t mainDevice() const { return m_dmaBufMainDevice; }
    dev_t scanoutDevice() const { return m_dmaBufScanoutDevice; }

    std::shared_ptr<Texture> import(const DmaBufAttributes &attributes);
    // Explicit separately sampleable LINEAR planes only. Never substitute the
    // whole-image external RGB conversion for this route.
    std::shared_ptr<Texture> importRawYuv420(const DmaBufAttributes &attributes);
    // Query result excludes external-only modifiers; creation and exact
    // GL component format are still checked for each plane.
    const DmaBufFormats &texture2DFormats() const { return m_texture2DFormats; }

    // Or EGL_NO_IMAGE_KHR; the caller destroys it with eglDestroyImageKHR.
    EGLImageKHR createImage(const DmaBufAttributes &attributes) const;

private:
    friend class EglRendererTestAccess;
    // Takes ownership of image in every case. Binds and checks normalized
    // component format independently of the source of the EGLImage.
    std::shared_ptr<GlTexture> adoptNormalizedPlane(EGLImageKHR image,
                                                      const RawYuvPlane &plane);
    std::shared_ptr<EglContext> m_context;
    DmaBufFormats m_dmaBufFormats;
    DmaBufFormats m_texture2DFormats;
    dev_t m_dmaBufMainDevice = 0;
    dev_t m_dmaBufScanoutDevice = 0;
};
} // namespace cutefish::render
