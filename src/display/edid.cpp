// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/edid.h"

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

// The same CTA Data Block Collection occurs in EDID extension 0x02 and
// in DisplayID's 0x81 data block. It never includes the CTA extension header.
bool readCtaCollection(std::string_view blocks, EdidHdrCapabilities &result, bool firstExtension = false)
{
    const size_t collectionSize = blocks.size();
    while (!blocks.empty()) {
        const unsigned header = byte(blocks, 0);
        blocks.remove_prefix(1);
        if (header == 0)
            return blocks.find_first_not_of('\0') == std::string_view::npos;
        const size_t length = header & 31;
        if (length > blocks.size())
            return false;
        const auto payload = blocks.substr(0, length);
        blocks.remove_prefix(length);
        if ((header >> 5) != 7)
            continue;
        if (payload.empty())
            return false;
        switch (byte(payload, 0)) {
        case 0x78: // The sole allowed HF-EEODB location; count handled by readHdr().
            if (!firstExtension || length != 2 || blocks.size() + length + 1 != collectionSize
                || byte(payload, 1) == 0)
                return false;
            break;
        case 0x05: // Colorimetry Data Block
            if (length < 3)
                return false;
            result.bt2020Rgb |= (byte(payload, 1) & 0x80) != 0;
            result.bt2020Ycc |= (byte(payload, 1) & 0x40) != 0;
            break;
        case 0x06: { // HDR Static Metadata Data Block (CTA-861.3)
            if (length < 3)
                return false;
            const bool pq = (byte(payload, 1) & 0x04) != 0;
            const bool type1 = (byte(payload, 2) & 0x01) != 0;
            result.pq |= pq;
            result.hlg |= (byte(payload, 1) & 0x08) != 0;
            result.staticMetadataType1 |= type1;
            // Do not combine PQ from one block with type 1 from another.
            if (!pq || !type1)
                break;
            const auto maximum = length >= 4 ? maxLuminance(byte(payload, 3)) : std::nullopt;
            const auto average = length >= 5 ? maxLuminance(byte(payload, 4)) : std::nullopt;
            std::optional<double> minimum;
            if (length >= 6 && maximum && byte(payload, 5)) {
                const double fraction = double(byte(payload, 5)) / 255.0;
                minimum = *maximum * fraction * fraction / 100.0;
            }
            // A repeated block can omit optional hints (e.g. CTA versus
            // embedded CTA). Keep the richer whole block if one is a subset
            // of the other. Never splice inconsistent/incomparable targets.
            if (result.pqWithStaticMetadataType1) {
                const auto matches = [](const auto &hint, const auto &other) {
                    return !hint || hint == other;
                };
                if (matches(maximum, result.desiredMaxLuminance)
                    && matches(average, result.desiredMaxFrameAverageLuminance)
                    && matches(minimum, result.desiredMinLuminance))
                    break;
                if (!matches(result.desiredMaxLuminance, maximum)
                    || !matches(result.desiredMaxFrameAverageLuminance, average)
                    || !matches(result.desiredMinLuminance, minimum))
                    return false;
            }
            result.pqWithStaticMetadataType1 = true;
            result.desiredMaxLuminance = maximum;
            result.desiredMaxFrameAverageLuminance = average;
            result.desiredMinLuminance = minimum;
            break;
        }
        default:
            break;
        }
    }
    return true;
}

bool readDisplayId(std::string_view extension, EdidHdrCapabilities &result)
{
    // DisplayID v1.3 Appendix C and v2.0 sec. 4.10: the 0x81 block
    // contains CTA blocks directly, not a recursively embedded EDID.
    const unsigned version = byte(extension, 1);
    if (version != 0x13 && (version >> 4) != 2)
        return false;
    const size_t bytes = byte(extension, 2);
    // Bytes 1..4 are the DisplayID header, followed by data and its own
    // checksum. Do not consume the independent EDID checksum at byte 127.
    if (bytes > 121 || !validChecksum(extension.substr(1, 4 + bytes + 1)))
        return false;
    auto blocks = extension.substr(5, bytes);
    while (!blocks.empty()) {
        if (blocks.size() < 3 || (byte(blocks, 0) == 0 && byte(blocks, 2) == 0))
            return blocks.find_first_not_of('\0') == std::string_view::npos; // DisplayID filler.
        const unsigned tag = byte(blocks, 0);
        const unsigned revisionAndFlags = byte(blocks, 1);
        const size_t length = byte(blocks, 2);
        blocks.remove_prefix(3);
        if (length > blocks.size())
            return false;
        if (tag == 0x81 && (revisionAndFlags != 0
                            || !readCtaCollection(blocks.substr(0, length), result)))
            return false;
        blocks.remove_prefix(length);
    }
    return true;
}

EdidHdrCapabilities readHdr(std::string_view edid)
{
    EdidHdrCapabilities result;
    size_t count = byte(edid, 126);
    // HDMI Forum EDID Extension Override Data Block: if present, its
    // official location is the first data block in the first CTA extension.
    if (count && edid.size() >= 256) {
        auto first = edid.substr(128, 128);
        if (byte(first, 0) == 0x02 && byte(first, 1) >= 3 && byte(first, 2) >= 7
            && byte(first, 4) == 0xe2 && byte(first, 5) == 0x78) {
            if (!validChecksum(first) || byte(first, 6) == 0)
                return {};
            count = byte(first, 6);
        }
    }
    if (edid.size() != 128 * (count + 1))
        return {}; // Never infer HDR from a subset or an unadvertised block.

    std::optional<unsigned> displayIdVersion;
    unsigned displayIdSectionsLeft = 0;
    for (size_t i = 1; i <= count; ++i) {
        const auto extension = edid.substr(i * 128, 128);
        if (!validChecksum(extension))
            return {};
        if (byte(extension, 0) == 0x70) {
            if (!displayIdVersion) {
                displayIdVersion = byte(extension, 1);
                displayIdSectionsLeft = byte(extension, 4);
            } else {
                if (!displayIdSectionsLeft || byte(extension, 1) != *displayIdVersion
                    || byte(extension, 4) != 0)
                    return {};
                --displayIdSectionsLeft;
            }
            if (!readDisplayId(extension, result))
                return {};
        } else if (byte(extension, 0) == 0x02 && byte(extension, 1) >= 3) {
            const size_t end = byte(extension, 2);
            if (!end)
                continue; // No data block collection.
            if (end < 4 || end > 127
                || !readCtaCollection(extension.substr(4, end - 4), result, i == 1))
                return {};
        }
    }
    if (displayIdSectionsLeft != 0)
        return {};
    result.complete = true;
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
