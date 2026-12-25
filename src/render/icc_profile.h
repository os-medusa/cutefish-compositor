// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cutefish::render {

// Normalized, encoded SDR sRGB -> encoded display RGB. Each blue slice is a
// horizontal tile, red increases across the tile and green increases up rows.
struct IccLut {
    static constexpr int edge = 33;
    static constexpr size_t bytes = size_t(edge) * edge * edge * 3;
    std::vector<uint8_t> rgb;
};

std::string iccProfilePath(const std::string &configDir, std::string_view connector,
                           std::string_view edidKey);
// Missing files mean "not configured" (empty diagnostic).
std::optional<IccLut> loadIccProfile(const std::string &path, std::string &diagnostic);
std::optional<IccLut> compileIccProfile(std::span<const uint8_t> file, std::string &diagnostic);

} // namespace cutefish::render
