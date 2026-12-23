// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/edid.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "base/hash.h"
#include "base/strings.h"

namespace cutefish::display {

namespace {

bool isAsciiSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

// Latin-1 whitespace at either end, the two non-ASCII spaces included.
std::string_view trimmedLatin1(std::string_view text)
{
    const auto space = [](char c) {
        return isAsciiSpace(c) || static_cast<unsigned char>(c) == 0x85
                || static_cast<unsigned char>(c) == 0xa0;
    };
    while (!text.empty() && space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && space(text.back()))
        text.remove_suffix(1);
    return text;
}

std::string_view trimmedAscii(std::string_view text)
{
    while (!text.empty() && isAsciiSpace(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && isAsciiSpace(text.back()))
        text.remove_suffix(1);
    return text;
}

uint8_t byte(std::string_view block, size_t index)
{
    return static_cast<unsigned char>(block[index]);
}

bool validChecksum(std::string_view block)
{
    unsigned sum = 0;
    for (unsigned char value : block)
        sum += value;
    return (sum & 255) == 0;
}

std::optional<double> maxLuminance(uint8_t code)
{
    return code ? std::optional(50.0 * std::exp2(double(code) / 32.0)) : std::nullopt;
}

// CTA-861 CTA extension data blocks. Do not use a partially parsed extension
// if a length crosses the boundary of the detailed timings or checksum.
std::optional<EdidHdrCapabilities> readCta(std::string_view block)
{
    constexpr uint8_t kCta = 0x02;
    constexpr uint8_t kExtendedTag = 7;
    constexpr uint8_t kColorimetry = 0x05;
    constexpr uint8_t kHdrStaticMetadata = 0x06;
    const size_t end = byte(block, 2);
    if (byte(block, 0) != kCta || byte(block, 1) < 3 || end < 4 || end > 127
        || !validChecksum(block))
        return std::nullopt;

    EdidHdrCapabilities result;
    for (size_t offset = 4; offset < end;) {
        const uint8_t header = byte(block, offset++);
        const size_t length = header & 31;
        if (length > end - offset)
            return std::nullopt;
        const auto payload = block.substr(offset, length);
        offset += length;
        if ((header >> 5) != kExtendedTag || length < 3)
            continue;
        if (byte(payload, 0) == kColorimetry) {
            result.bt2020Rgb |= (byte(payload, 1) & 0x80) != 0;
            result.bt2020Ycc |= (byte(payload, 1) & 0x40) != 0; // Non-constant luminance.
        } else if (byte(payload, 0) == kHdrStaticMetadata) {
            const bool pq = (byte(payload, 1) & 0x04) != 0;
            const bool type1 = (byte(payload, 2) & 0x01) != 0;
            result.pq |= pq;
            result.hlg |= (byte(payload, 1) & 0x08) != 0;
            result.staticMetadataType1 |= type1;
            // The two capabilities must come from the same metadata block.
            if (pq && type1 && !result.pqWithStaticMetadataType1) {
                result.pqWithStaticMetadataType1 = true;
                if (length >= 4)
                    result.desiredMaxLuminance = maxLuminance(byte(payload, 3));
                if (length >= 5)
                    result.desiredMaxFrameAverageLuminance = maxLuminance(byte(payload, 4));
                if (length >= 6 && result.desiredMaxLuminance && byte(payload, 5)) {
                    const double relative = double(byte(payload, 5)) / 255.0;
                    result.desiredMinLuminance =
                            *result.desiredMaxLuminance * relative * relative / 100.0;
                }
            }
        }
    }
    return result;
}

EdidHdrCapabilities readHdr(std::string_view edid)
{
    EdidHdrCapabilities result;
    const size_t extensions = std::min<size_t>(byte(edid, 126), edid.size() / 128 - 1);
    for (size_t i = 1; i <= extensions; ++i) {
        const auto cta = readCta(edid.substr(i * 128, 128));
        if (!cta)
            continue;
        result.bt2020Rgb |= cta->bt2020Rgb;
        result.pq |= cta->pq;
        result.hlg |= cta->hlg;
        result.bt2020Ycc |= cta->bt2020Ycc;
        result.staticMetadataType1 |= cta->staticMetadataType1;
        if (cta->pqWithStaticMetadataType1 && !result.pqWithStaticMetadataType1) {
            result.pqWithStaticMetadataType1 = true;
            result.desiredMaxLuminance = cta->desiredMaxLuminance;
            result.desiredMaxFrameAverageLuminance = cta->desiredMaxFrameAverageLuminance;
            result.desiredMinLuminance = cta->desiredMinLuminance;
        }
    }
    return result;
}

} // namespace

EdidInfo parseEdid(std::string_view edid)
{
    EdidInfo info;
    constexpr std::string_view header("\x00\xff\xff\xff\xff\xff\xff\x00", 8);
    if (edid.size() < 128 || edid.substr(0, 8) != header)
        return info;
    if (!validChecksum(edid.substr(0, 128)))
        return info;
    info.hdr = readHdr(edid);

    std::string key(edid.substr(8, 8));
    for (size_t offset = 54; offset + 18 <= 126; offset += 18) {
        if (edid.substr(offset, 4) == std::string_view("\x00\x00\x00\xff", 4))
            key += trimmedAscii(edid.substr(offset + 5, 13));
        if (edid.substr(offset, 5) == std::string_view("\x00\x00\x00\xfc\x00", 5))
            info.model = base::strings::latin1ToUtf8(trimmedLatin1(edid.substr(offset + 5, 13)));
    }
    info.key = base::CryptographicHash::hashHex(
            key, base::CryptographicHash::Algorithm::Sha256);

    // Three 5-bit letters, big endian, 1 for 'A'.
    const unsigned manufacturer = (unsigned(static_cast<unsigned char>(edid[8])) << 8)
            | static_cast<unsigned char>(edid[9]);
    if (manufacturer) {
        for (int shift : {10, 5, 0})
            info.make += char('A' - 1 + ((manufacturer >> shift) & 31));
    }
    return info;
}

} // namespace cutefish::display
