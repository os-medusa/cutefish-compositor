// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once
#include <lcms2.h>
#include <cstdint>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string_view>
#include <vector>
#include <utility>

namespace icctest {
inline std::vector<uint8_t> profile(bool linear, bool vcgt = false, bool swapRedBlue = false, bool singular = false)
{
    cmsHPROFILE p;
    if (linear) {
        const cmsCIExyY white {0.3127, 0.329, 1.0};
        cmsCIExyYTRIPLE primaries {{0.64,0.33,1.0},{0.30,0.60,1.0},{0.15,0.06,1.0}};
        if (swapRedBlue)
            std::swap(primaries.Red, primaries.Blue);
        auto *gamma = cmsBuildGamma(nullptr, 1);
        cmsToneCurve *curves[] = {gamma, gamma, gamma};
        p = cmsCreateRGBProfile(&white, &primaries, curves);
        cmsFreeToneCurve(gamma);
    } else {
        p = cmsCreate_sRGBProfile();
    }
    if (!p)
        return {};
    if (singular)
        cmsLinkTag(p, cmsSigBlueColorantTag, cmsSigGreenColorantTag);
    if (vcgt) {
        constexpr uint8_t tag[20] = {'v','c','g','t'};
        cmsWriteRawTag(p, cmsSigVcgtTag, tag, sizeof(tag));
    }
    cmsUInt32Number n = 0;
    cmsSaveProfileToMem(p, nullptr, &n);
    std::vector<uint8_t> bytes(n);
    cmsSaveProfileToMem(p, bytes.data(), &n);
    cmsCloseProfile(p);
    return bytes;
}

enum class LutEncoding { V2Lut8, V2Lut16, V4LutBtoA, V4LutBtoAMatrix8 };
inline uint32_t read32(const uint8_t *p)
{
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
inline void write32(std::vector<uint8_t> &v, size_t pos, uint32_t n)
{
    for (int i = 0; i < 4; ++i)
        v[pos + i] = uint8_t(n >> (24 - 8*i));
}
inline size_t tagEntry(const std::vector<uint8_t> &bytes, std::string_view tag)
{
    for (size_t i = 0; i < read32(bytes.data()+128); ++i) {
        const auto pos = 132 + 12*i;
        if (!std::memcmp(bytes.data()+pos,tag.data(),4))
            return pos;
    }
    return 0;
}

// Synthetic, non-separable PCS->device CLUT. It deliberately is not a
// measured or usable monitor profile. No external ICC files are needed.
inline std::vector<uint8_t> lutProfile(LutEncoding encoding, bool lab, bool swapped = false,
                                      bool relative = true, bool calibration = false,
                                      bool includeMatrixFallback = false)
{
    const bool mba = encoding == LutEncoding::V4LutBtoA || encoding == LutEncoding::V4LutBtoAMatrix8;
    const bool lut8 = encoding == LutEncoding::V2Lut8 || encoding == LutEncoding::V4LutBtoAMatrix8;
    std::vector<uint8_t> data(mba ? 32 : lut8 ? 48 : 52);
    const char *type = mba ? "mBA " : lut8 ? "mft1" : "mft2";
    std::copy_n(type,4,data.begin());
    data[8] = data[9] = 3;
    const auto component = [&](double x) {
        if (lut8) data.push_back(uint8_t(std::lround(x * 255.)));
        else {
            const auto n = uint16_t(std::lround(x * 65535.));
            data.push_back(uint8_t(n >> 8));
            data.push_back(uint8_t(n));
        }
    };
    const auto pad = [&] { while (data.size() % 4) data.push_back(0); };
    const auto curves = [&] {
        for (int i=0; i<3; ++i) data.insert(data.end(), {'c','u','r','v',0,0,0,0,0,0,0,0});
    };
    const auto tables = [&] {
        for (int i=0; i<3; ++i)
            for (int j=0; j<(lut8?256:2); ++j)
                component(double(j) / (lut8?255:1));
    };
    constexpr int grid = 3;
    if (mba) {
        write32(data,12,data.size()); curves(); // B curves
        if (encoding == LutEncoding::V4LutBtoAMatrix8) {
            const auto start=data.size();
            write32(data,16,start); data.resize(start+48);
            for (int i=0;i<3;++i) write32(data,start+4*(i*3+i),65536);
            write32(data,20,data.size()); curves();  // M curves
        }
        write32(data,24,data.size());          // CLUT
        data.insert(data.end(), {grid,grid,grid,0,0,0,0,0,0,0,0,0,0,0,0,0,
                                 uint8_t(lut8?1:2),0,0,0});
    } else {
        data[10] = grid;
        for (int i=0;i<3;++i) write32(data,12+4*(i*3+i),65536);
        if (!lut8) { data[49]=2; data[51]=2; }
        tables();
    }
    for (int a=0;a<grid;++a) for (int b=0;b<grid;++b) for (int c=0;c<grid;++c) {
        // Each output is a different weighted mix of PCS axes.
        std::array<double,3> rgb{
            double(a+c)/4., double(b)/2., double(a+3*c)/8.};
        if (swapped) std::swap(rgb[0],rgb[2]);
        for (double x:rgb) component(x);
    }
    if (mba) { pad(); write32(data,28,data.size()); curves(); }
    else tables();
    auto p = includeMatrixFallback ? cmsCreate_sRGBProfile() : cmsCreateProfilePlaceholder(nullptr);
    if (!p)
        return {};
    cmsSetDeviceClass(p,cmsSigDisplayClass);
    cmsSetColorSpace(p,cmsSigRgbData);
    cmsSetPCS(p,lab?cmsSigLabData:cmsSigXYZData);
    cmsSetProfileVersion(p,mba?4.3:2.1);
    cmsSetHeaderRenderingIntent(p,INTENT_RELATIVE_COLORIMETRIC);
    bool ok = cmsWriteTag(p,cmsSigMediaWhitePointTag,cmsD50_XYZ())
        && cmsWriteRawTag(p,relative?cmsSigBToA1Tag:cmsSigBToA0Tag,data.data(),data.size());
    if (relative)
        ok = ok && cmsLinkTag(p,cmsSigBToA0Tag,cmsSigBToA1Tag);
    // Exercise the matching forward tag parser too. These synthetic pipelines
    // are deliberately not a pair of measured inverse transforms.
    if (mba) { data[1]='A'; data[2]='B'; }
    ok = ok && cmsWriteRawTag(p,cmsSigAToB1Tag,data.data(),data.size());
    if (calibration) {
        constexpr uint8_t vcgt[12]={'v','c','g','t'};
        ok = ok && cmsWriteRawTag(p,cmsSigVcgtTag,vcgt,sizeof(vcgt));
    }
    cmsUInt32Number n=0;
    if (!ok || !cmsSaveProfileToMem(p,nullptr,&n)) { cmsCloseProfile(p); return {}; }
    std::vector<uint8_t> bytes(n);
    ok = cmsSaveProfileToMem(p,bytes.data(),&n);
    cmsCloseProfile(p);
    return ok ? bytes : std::vector<uint8_t>{};
}
} // namespace icctest
