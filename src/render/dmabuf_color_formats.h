// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <cstdint>
#include <drm_fourcc.h>

namespace cutefish::render {

// FourCC describes sample layout, not a transfer function. The external
// sampler can honor these buffers' named RGB primaries/transfer without a
// preceding, implementation-defined YCbCr-to-RGB conversion.
inline bool hasNamedRgbSamples(uint32_t format)
{
    switch (format) {
    case DRM_FORMAT_RGB565:
    case DRM_FORMAT_BGR565:
    case DRM_FORMAT_RGB888:
    case DRM_FORMAT_BGR888:
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_RGBA8888:
    case DRM_FORMAT_BGRX8888:
    case DRM_FORMAT_BGRA8888:
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_XBGR2101010:
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_RGBX1010102:
    case DRM_FORMAT_RGBA1010102:
    case DRM_FORMAT_BGRX1010102:
    case DRM_FORMAT_BGRA1010102:
    case DRM_FORMAT_XRGB16161616:
    case DRM_FORMAT_ARGB16161616:
    case DRM_FORMAT_XBGR16161616:
    case DRM_FORMAT_ABGR16161616:
    case DRM_FORMAT_XRGB16161616F:
    case DRM_FORMAT_ARGB16161616F:
    case DRM_FORMAT_XBGR16161616F:
    case DRM_FORMAT_ABGR16161616F:
        return true;
    default:
        return false;
    }
}

// Direct scanout currently programs no plane matrix/range or source EOTF.
inline bool isUnconvertedSdrScanoutFormat(uint32_t format)
{
    return format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888
            || format == DRM_FORMAT_XBGR8888 || format == DRM_FORMAT_ABGR8888;
}

} // namespace cutefish::render
