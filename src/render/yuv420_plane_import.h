// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include "render/dmabuf.h"
#include "render/yuv420_color.h"

#include <drm_fourcc.h>
#include <limits>
#include <optional>

namespace cutefish::render {

struct RawYuvPlane {
    uint32_t fourcc;
    base::Size size;
    int fd;
    uint32_t offset;
    uint32_t stride;
    unsigned components;
    unsigned bits;
    uint64_t end;
};
struct RawYuv420Plan {
    yuv420::Layout layout;
    std::array<RawYuvPlane,2> planes;
};

// Only explicitly LINEAR native layouts. No guess about modifier, layout or
// size: every padded row and the last visible sample must be inside storage.
// Sizes are externally obtained for the actual two borrowed descriptors.
inline std::optional<RawYuv420Plan> planRawYuv420(
        const DmaBufAttributes &a, std::array<uint64_t,2> fdSizes)
{
    if (a.size.isEmpty() || a.modifier != DRM_FORMAT_MOD_LINEAR
        || a.planes.size()!=2 || a.yInvert)
        return std::nullopt;
    const bool ten=a.format==DRM_FORMAT_P010;
    if (!ten && a.format!=DRM_FORMAT_NV12)
        return std::nullopt;
    const auto layout=ten ? yuv420::Layout::P010 : yuv420::Layout::Nv12;
    const unsigned bytes=ten?2:1;
    const int w=a.size.width(),h=a.size.height();
    if(w<=0 || h<=0) return std::nullopt;
    std::array<RawYuvPlane,2> result;
    for (unsigned i=0;i<2;++i) {
        const auto &p=a.planes[i];
        const int pw=i?w/2+w%2:w, ph=i?h/2+h%2:h;
        const unsigned components=i?2:1;
        const uint64_t row=uint64_t(pw)*components*bytes;
        if (!p.fd.isValid() || !fdSizes[i] || p.stride<row || p.stride%(bytes*components)
            || p.offset%(bytes*components) || p.offset>uint32_t(std::numeric_limits<int32_t>::max())
            || p.stride>uint32_t(std::numeric_limits<int32_t>::max()))
            return std::nullopt;
        const uint64_t end=uint64_t(p.offset)+uint64_t(p.stride)*uint64_t(ph);
        if (end>fdSizes[i])
            return std::nullopt;
        result[i]={ten?(i?DRM_FORMAT_GR1616:DRM_FORMAT_R16):(i?DRM_FORMAT_GR88:DRM_FORMAT_R8),
                   {pw,ph},p.fd.get(),p.offset,p.stride,components,bytes*8,end};
    }
    // Actual duplicated file descriptions are compared by the importer using
    // fstat. This fast path also rejects identical integer descriptors.
    if (result[0].fd==result[1].fd && result[0].offset<result[1].end
        && result[1].offset<result[0].end)
        return std::nullopt;
    return RawYuv420Plan{layout,result};
}

inline bool rawPlaneImportAdvertised(const DmaBufFormats &texture2DFormats, uint32_t format)
{
    const auto it=texture2DFormats.find(format);
    return it!=texture2DFormats.end() && std::ranges::find(it->second,DRM_FORMAT_MOD_LINEAR)!=it->second.end();
}
} // namespace cutefish::render
