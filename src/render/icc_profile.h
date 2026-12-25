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
// A stable physical route + EDID, not a boot-dependent DRM card number.
std::string iccSelectionPath(const std::string &dir, std::string_view stableDevice,
                             std::string_view port, std::string_view edidKey);
std::optional<IccLut> loadIccSelection(const std::string &selection, const std::string &manual,
                                       bool &configured, std::string &diagnostic);
bool saveIccSelection(const std::string &path, std::span<const uint8_t> bytes, bool clear,
                      std::string &diagnostic);
bool iccCompilerAvailable();
std::optional<std::vector<uint8_t>> snapshotIccFd(int fd, std::string &diagnostic);
// Called only for confirmation. Empty data deliberately removes the profile.
bool persistIccProfile(const std::string &path, std::span<const uint8_t> data, std::string &diagnostic);
// Missing files mean "not configured" (empty diagnostic).
std::optional<IccLut> loadIccProfile(const std::string &path, std::string &diagnostic);
std::optional<IccLut> compileIccProfile(std::span<const uint8_t> file, std::string &diagnostic);

} // namespace cutefish::render
