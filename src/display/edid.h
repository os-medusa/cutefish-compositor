// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace cutefish::display {

struct EdidHdrCapabilities {
    // False for incomplete or invalid EDID color data. Positive flags are
    // never retained from a partial collection. This is sink metadata only.
    bool complete = false;
    bool pq = false;
    bool hlg = false;  // EDID capability, not a promise of an HLG output transform.
    bool bt2020Ycc = false;
    bool staticMetadataType1 = false;
    bool bt2020Rgb = false;
    bool pqWithStaticMetadataType1 = false;
    // CTA desired input luminances, in cd/m². Zero codes mean unspecified.
    std::optional<double> desiredMaxLuminance;
    std::optional<double> desiredMaxFrameAverageLuminance;
    std::optional<double> desiredMinLuminance;

    bool supportsHdr10() const { return complete && pqWithStaticMetadataType1 && bt2020Rgb; }
};

// Empty when the block is missing, has no EDID header or fails its checksum.
struct EdidInfo {
    // SHA-256 over the vendor/product/serial bytes and the serial string.
    std::string key;
    // The three-letter PNP manufacturer ID, such as "DEL".
    std::string make;
    // The monitor name descriptor; panels often leave it out.
    std::string model;
    EdidHdrCapabilities hdr;
};

EdidInfo parseEdid(std::string_view edid);

} // namespace cutefish::display
