// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace cutefish::render::yuv420 {

// Electrical reconstruction before any transfer function. These are only the
// non-constant-luminance matrices; constant luminance / ICtCp are different.
enum class Matrix { Bt601, Bt709, Bt2020Ncl };
enum class Range { Full, Limited };
enum class Layout { Nv12, P010 };
enum class Siting { Type0, Type1, Type2, Type3, Type4, Type5 };

// Per-surface metadata; storage layout belongs to the buffer, not clients.
struct Metadata {
    Matrix matrix;
    Range range;
    Siting siting;
    bool operator==(const Metadata &) const = default;
};

constexpr bool validMetadata(Metadata m)
{
    return (m.matrix==Matrix::Bt601 || m.matrix==Matrix::Bt709 || m.matrix==Matrix::Bt2020Ncl)
            && (m.range==Range::Full || m.range==Range::Limited)
            && m.siting>=Siting::Type0 && m.siting<=Siting::Type5;
}

struct Description {
    Matrix matrix;
    Range range;
    Layout layout;
    Siting siting;
};

constexpr std::array<double,2> weights(Matrix m)
{
    switch (m) {
    case Matrix::Bt601: return {.299,.114};
    case Matrix::Bt709: return {.2126,.0722};
    case Matrix::Bt2020Ncl: return {.2627,.0593};
    }
    return {};
}

constexpr std::array<double,2> offset(Siting s)
{
    switch (s) {
    case Siting::Type0: return {0.,.5};
    case Siting::Type1: return {.5,.5};
    case Siting::Type2: return {0.,0.};
    case Siting::Type3: return {.5,0.};
    case Siting::Type4: return {0.,1.};
    case Siting::Type5: return {.5,1.};
    }
    return {};
}

constexpr unsigned shift(Layout l) { return l == Layout::P010 ? 6 : 0; }
constexpr unsigned depth(Layout l) { return l == Layout::P010 ? 10 : 8; }

// Y, Cb and Cr are already unpacked to significant unsigned code values.
// Bilinear chroma reconstruction may produce fractional code values.
inline std::array<double,3> toElectricalRgb(double y, double cb, double cr, Description d)
{
    const unsigned bits=depth(d.layout);
    const double center=1u << (bits-1);
    const double scale=1u << (bits-8);
    if (d.range == Range::Limited) {
        y=(y-16.*scale)/(219.*scale);
        cb=(cb-center)/(224.*scale);
        cr=(cr-center)/(224.*scale);
    } else {
        const double maxCode=(1u << bits)-1;
        y/=maxCode;
        cb=(cb-center)/maxCode;
        cr=(cr-center)/maxCode;
    }
    const auto [kr,kb]=weights(d.matrix);
    const double r=y+2.*(1.-kr)*cr;
    const double b=y+2.*(1.-kb)*cb;
    const double g=(y-kr*r-kb*b)/(1.-kr-kb);
    return {r,g,b}; // Preserve footroom, headroom and negatives, do not clamp.
}

struct Planes {
    // Plane data in sample order, already row-pitch normalized, containing
    // raw code words: low 8 bits for NV12 or high 10 bits for P010.
    std::span<const uint16_t> y;
    std::span<const std::array<uint16_t,2>> cbcr;
    int width;
    int height;

    bool valid() const
    {
        if (width<=0 || height<=0) return false;
        const size_t w=width,h=height;
        const size_t cw=(w+1)/2,ch=(h+1)/2;
        return y.size()/w >= h && cbcr.size()/cw >= ch;
    }

    // Reconstruction at a luma texel center; do not bilinearly interpolate
    // electrical RGB between luma centers. The caller should apply the source
    // EOTF first and then spatially filter optical samples.
    std::array<double,3> rgbAt(int x, int yIndex, Description d) const
    {
        if (!valid()) return {};
        x=std::clamp(x,0,width-1);
        yIndex=std::clamp(yIndex,0,height-1);
        const size_t cw=(size_t(width)+1)/2,ch=(size_t(height)+1)/2;
        const auto [dx,dy]=offset(d.siting);
        const double u=(x-dx)/2.,v=(yIndex-dy)/2.;
        const int i=std::floor(u),j=std::floor(v);
        const double fu=u-i,fv=v-j;
        const auto sample=[&](int a,int b,size_t c)->double {
            a=std::clamp(a,0,int(cw)-1);
            b=std::clamp(b,0,int(ch)-1);
            return cbcr[size_t(b)*cw+size_t(a)][c] >> shift(d.layout);
        };
        const auto chroma=[&](size_t c) {
            const double a=std::lerp(sample(i,j,c),sample(i+1,j,c),fu);
            const double b=std::lerp(sample(i,j+1,c),sample(i+1,j+1,c),fu);
            return std::lerp(a,b,fv);
        };
        return toElectricalRgb(y[size_t(yIndex)*size_t(width)+size_t(x)]>>shift(d.layout),
                               chroma(0),chroma(1),d);
    }
};
} // namespace cutefish::render::yuv420
