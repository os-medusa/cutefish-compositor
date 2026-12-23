// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <optional>
#include <string>

#include "base/strings.h"
#include "display/edid.h"

using namespace cutefish::display;
using cutefish::base::strings::fromHex;

namespace {

std::string hex(std::string_view text)
{
    return fromHex(text).value();
}

std::string descriptor(unsigned char tag, const std::string &text)
{
    std::string result = hex("000000") + char(tag) + '\0';
    std::string padded = (text + '\n').substr(0, 13);
    padded.resize(13, ' ');
    return result + padded;
}

std::string edid(const std::optional<std::string> &name, bool validChecksum = true)
{
    std::string block = hex("00ffffffffffff00");
    block += hex("10ac7ea04c4d5a30"); // "DEL", product, serial number
    block += std::string(54 - block.size(), '\0');
    block += hex("565e00a0a0a029503020350055502100001a"); // Detailed timing.
    block += descriptor(0xff, "ABC1234");
    block += name ? descriptor(0xfc, *name) : descriptor(0x10, {});
    block += descriptor(0x10, {});
    block += std::string(127 - block.size(), '\0');
    unsigned sum = 0;
    for (char byte : block)
        sum += static_cast<unsigned char>(byte);
    block += char((256 - sum % 256) % 256 + (validChecksum ? 0 : 1));
    return block;
}

// SHA-256 of the vendor, product and serial bytes and "ABC1234".
constexpr const char *kDellKey = "1cef42bf6b30eeafa4758e08eee61214ebde6f51215038162873d639632e2b3c";

void setChecksum(std::string &block)
{
    unsigned sum = 0;
    for (unsigned char byte : std::string_view(block).substr(0, 127))
        sum += byte;
    block[127] = char((256 - sum % 256) % 256);
}

std::string cta(std::string_view blocks)
{
    std::string extension(128, '\0');
    extension[0] = 2;
    extension[1] = 3;
    extension[2] = char(4 + blocks.size());
    extension.replace(4, blocks.size(), blocks);
    setChecksum(extension);
    return extension;
}

std::string withCta(std::string extension, int advertised = 1)
{
    auto base = edid("Monitor");
    base[126] = char(advertised);
    setChecksum(base);
    return base + extension;
}

} // namespace

TEST(Edid, ReadsManufacturerAndMonitorName)
{
    const auto info = parseEdid(edid("DELL U2720Q"));
    EXPECT_EQ(info.make, "DEL");
    EXPECT_EQ(info.model, "DELL U2720Q");
}

TEST(Edid, KeyCoversVendorProductSerialOnly)
{
    EXPECT_EQ(parseEdid(edid("DELL U2720Q")).key, kDellKey);
    EXPECT_EQ(parseEdid(edid("Other name")).key, kDellKey);
}

TEST(Edid, ModelIsLatin1TrimmedAsText)
{
    EXPECT_EQ(parseEdid(edid("Caf\xe9\xa0")).model, "Caf\xc3\xa9");
}

TEST(Edid, PanelWithoutNameDescriptorHasEmptyModel)
{
    const auto info = parseEdid(edid(std::nullopt));
    EXPECT_EQ(info.make, "DEL");
    EXPECT_TRUE(info.model.empty());
    EXPECT_FALSE(info.key.empty());
}

TEST(Edid, RejectsBadChecksumShortBlockAndMissingHeader)
{
    EXPECT_TRUE(parseEdid(edid("DELL U2720Q", false)).key.empty());
    EXPECT_TRUE(parseEdid(edid("DELL U2720Q").substr(0, 127)).make.empty());
    std::string noHeader = edid("DELL U2720Q");
    noHeader[0] = 1;
    EXPECT_TRUE(parseEdid(noHeader).model.empty());
}

TEST(Edid, ReadsPqStaticMetadataBt2020AndOptionalLuminances)
{
    // Colorimetry: BT.2020 RGB. HDR static metadata: ST2084, Type 1,
    // and the CTA desired maximum/average/minimum luminance codes.
    const auto hdr = parseEdid(withCta(cta(hex("e3058000e6060401a08080")))).hdr;
    EXPECT_TRUE(hdr.supportsHdr10());
    ASSERT_TRUE(hdr.desiredMaxLuminance);
    ASSERT_TRUE(hdr.desiredMaxFrameAverageLuminance);
    ASSERT_TRUE(hdr.desiredMinLuminance);
    EXPECT_DOUBLE_EQ(*hdr.desiredMaxLuminance, 1600.0);
    EXPECT_DOUBLE_EQ(*hdr.desiredMaxFrameAverageLuminance, 800.0);
    EXPECT_NEAR(*hdr.desiredMinLuminance, 4.0314, 0.001);
}

TEST(Edid, RejectsHlgOnlyYcbcrOnlyAndMalformedHdrData)
{
    EXPECT_FALSE(parseEdid(withCta(cta(hex("e3058000e3060801")))).hdr.supportsHdr10());
    EXPECT_FALSE(parseEdid(withCta(cta(hex("e3054000e3060401")))).hdr.supportsHdr10());
    EXPECT_FALSE(parseEdid(withCta(cta(hex("e3058000e3060400")))).hdr.supportsHdr10());
    EXPECT_FALSE(parseEdid(withCta(cta(hex("e3058000e3060401ef")))).hdr.supportsHdr10());

    auto badChecksum = cta(hex("e3058000e3060401"));
    badChecksum[127] ^= 1;
    EXPECT_FALSE(parseEdid(withCta(badChecksum)).hdr.supportsHdr10());
    const auto valid = cta(hex("e3058000e3060401"));
    EXPECT_FALSE(parseEdid(withCta(valid.substr(0, 127))).hdr.supportsHdr10());
    EXPECT_FALSE(parseEdid(withCta(valid, 0)).hdr.supportsHdr10());
    const auto noLuminance = parseEdid(withCta(valid)).hdr;
    EXPECT_TRUE(noLuminance.supportsHdr10());
    EXPECT_FALSE(noLuminance.desiredMaxLuminance);
}

TEST(Edid, ReadsColorimetryAndMetadataAcrossValidatedCtaExtensions)
{
    const auto hdr = parseEdid(withCta(cta(hex("e3058000")) + cta(hex("e3060401")), 2)).hdr;
    EXPECT_TRUE(hdr.supportsHdr10());
}

TEST(Edid, ReportsHlgAndBt2020YccAsSinkCapabilitiesNotAsRgbPqEligibility)
{
    const auto hdr = parseEdid(withCta(cta(hex("e3054000e3060801")))).hdr;
    EXPECT_TRUE(hdr.hlg);
    EXPECT_TRUE(hdr.bt2020Ycc);
    EXPECT_FALSE(hdr.pq);
    EXPECT_FALSE(hdr.supportsHdr10());
}
