// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

namespace cutefish::render {

enum class ColorPrimaries { Srgb, Bt2020 };
enum class ColorTransfer { Srgb, Pq, Linear };

struct ColorDescription {
    ColorPrimaries primaries = ColorPrimaries::Srgb;
    ColorTransfer transfer = ColorTransfer::Srgb;

    bool operator==(const ColorDescription &) const = default;
};

enum class OutputColorMode { Sdr, HdrPq };

} // namespace cutefish::render
