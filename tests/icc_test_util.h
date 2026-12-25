// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once
#include <lcms2.h>
#include <cstdint>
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
} // namespace icctest
