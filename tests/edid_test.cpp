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

// Build DisplayID sections independently of the parser. A DisplayID section
// inside an EDID extension has its own checksum in addition to EDID byte 127.
std::string embeddedCta(std::string data, unsigned revision = 0)
{
    return std::string{char(0x81), char(revision), char(data.size())} + data;
}

std::string displayId(std::string data, unsigned continuations = 0,
                      unsigned version = 0x20, unsigned use = 2)
{
    std::string block{char(0x70), char(version), char(data.size()), char(use), char(continuations)};
    block += data;
    unsigned sum = 0;
    for (unsigned char c : std::string_view(block).substr(1))
        sum += c;
    block += char((-sum) & 255);
    block.resize(128, '\0');
    setChecksum(block);
    return block;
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

TEST(Edid, ReadsDisplayIdEmbeddedCtaWithTheSameUnitsAsTopLevelCta)
{
    const auto collection = hex("e305c000e6060c01908010");
    for (unsigned version : {0x13, 0x20, 0x21}) {
        SCOPED_TRACE(version);
        // Skip an unrelated block, then decode CTA and permitted trailing filler.
        auto nested = displayId(hex("7e0003abcdef") + embeddedCta(collection) + hex("0000"), 0, version);
        const auto info = parseEdid(withCta(nested));
        const auto direct = parseEdid(withCta(cta(collection)));
        ASSERT_TRUE(info.hdr.complete);
        EXPECT_EQ(info.key, direct.key);
        EXPECT_TRUE(info.hdr.supportsHdr10());
        EXPECT_TRUE(info.hdr.hlg);
        EXPECT_TRUE(info.hdr.bt2020Ycc);
        EXPECT_EQ(info.hdr.desiredMaxLuminance, direct.hdr.desiredMaxLuminance);
        EXPECT_EQ(info.hdr.desiredMaxFrameAverageLuminance, direct.hdr.desiredMaxFrameAverageLuminance);
        EXPECT_EQ(info.hdr.desiredMinLuminance, direct.hdr.desiredMinLuminance);
    }
}

TEST(Edid, CanCombineTopLevelAndEmbeddedCtaAndHandleDisplayIdContinuations)
{
    const auto rgb = hex("e3058000"), pq = hex("e3060401");
    EXPECT_TRUE(parseEdid(withCta(cta(rgb) + displayId(embeddedCta(pq)), 2)).hdr.supportsHdr10());
    auto first = displayId(embeddedCta(rgb), 1);
    auto second = displayId(embeddedCta(pq), 0, 0x20, 0);
    EXPECT_TRUE(parseEdid(withCta(first + second, 2)).hdr.supportsHdr10());
    EXPECT_FALSE(parseEdid(withCta(first)).hdr.complete);
    EXPECT_FALSE(parseEdid(withCta(first + displayId(embeddedCta(pq), 0, 0x13, 0), 2)).hdr.complete);
    EXPECT_FALSE(parseEdid(withCta(first + displayId(embeddedCta(pq), 1), 2)).hdr.complete);
}

TEST(Edid, DistinguishesAbsentCapabilitiesFromIncompleteOrContradictoryInput)
{
    EXPECT_TRUE(parseEdid(edid("Monitor")).hdr.complete);
    EXPECT_FALSE(parseEdid(edid("Monitor")).hdr.supportsHdr10());
    const auto valid = cta(hex("e3058000e3060401"));
    // Do not keep the valid first block if the advertised remainder is missing or invalid.
    for (const auto &input : {withCta(valid, 2), withCta(valid + valid, 1),
                              withCta(valid + valid.substr(0, 127), 2),
                              withCta(valid + cta(hex("e106")), 2),
                              withCta(valid + cta(hex("e20580")), 2),
                              withCta(valid + cta(hex("00e3060401")), 2),
                              withCta(cta(hex("e3058000e406040141")) + cta(hex("e406040140")), 2)}) {
        const auto info = parseEdid(input);
        EXPECT_FALSE(info.hdr.complete);
        EXPECT_FALSE(info.hdr.pq);
        EXPECT_FALSE(info.hdr.supportsHdr10());
        EXPECT_EQ(info.key, kDellKey);
    }
    const auto richer = cta(hex("e3060401e406040140"));
    for (const auto &blocks : {valid + richer, richer + valid}) {
        const auto caps = parseEdid(withCta(blocks, 2)).hdr;
        ASSERT_TRUE(caps.supportsHdr10());
        EXPECT_EQ(caps.desiredMaxLuminance, 200.0);
    }
    const auto split = parseEdid(withCta(cta(hex("e3058000e3060400e3060801")))).hdr;
    EXPECT_TRUE(split.complete);
    EXPECT_TRUE(split.pq);
    EXPECT_TRUE(split.staticMetadataType1);
    EXPECT_FALSE(split.supportsHdr10());
}

TEST(Edid, ChecksBothChecksumsAndAllNestedLengthBoundaries)
{
    const auto hdrBlock = embeddedCta(hex("e3058000e3060401"));
    const auto good = displayId(hdrBlock);
    auto inner = good, outer = good, excessiveLength = good;
    inner[5 + hdrBlock.size()] ^= 1;
    setChecksum(inner); // Only the DisplayID checksum is now invalid.
    outer[127] ^= 1;   // Only the EDID checksum is now invalid.
    excessiveLength[2] = 122;
    setChecksum(excessiveLength);
    for (const auto &section : {inner, outer, excessiveLength,
                                displayId(hex("810009e3058000e3060401")), // outer block too long
                                displayId(embeddedCta(hex("e3058000e4060401"))), // CTA block too long
                                displayId(hdrBlock + hex("0001")), // nonzero filler
                                displayId(embeddedCta(hex("e3058000e3060401"), 1)),
                                displayId(hdrBlock, 0, 0x30)}) {
        const auto caps = parseEdid(withCta(section)).hdr;
        EXPECT_FALSE(caps.complete);
        EXPECT_FALSE(caps.supportsHdr10());
    }
    // Exactly 121 data bytes put the DisplayID checksum at byte 126.
    EXPECT_TRUE(parseEdid(withCta(displayId(hdrBlock + std::string(121 - hdrBlock.size(), '\0'))))
                        .hdr.supportsHdr10());
}

TEST(Edid, HonorsFirstCtaHdmiForumExtensionCountOverrideButNotUnadvertisedTail)
{
    auto override = cta(hex("e27802e3058000"));
    auto second = displayId(embeddedCta(hex("e3060401")));
    EXPECT_TRUE(parseEdid(withCta(override + second, 1)).hdr.supportsHdr10());
    EXPECT_FALSE(parseEdid(withCta(override, 1)).hdr.complete);
    EXPECT_TRUE(parseEdid(withCta(override + second, 3)).hdr.supportsHdr10());
    EXPECT_FALSE(parseEdid(withCta(cta(hex("e27802e27802")) + second, 1)).hdr.complete);
    EXPECT_FALSE(parseEdid(withCta(displayId(embeddedCta(hex("e27802"))))).hdr.complete);
    EXPECT_FALSE(parseEdid(withCta(cta(hex("e3058000e27802")) + second, 1)).hdr.complete);
}
