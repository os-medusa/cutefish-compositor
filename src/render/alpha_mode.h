// Use of this source code is governed by the BSD-style license that can be
// found in the LICENSE file.
#pragma once

namespace cutefish::render {

// The interpretation of an alpha channel is independent of source colorimetry.
enum class AlphaMode { PremultipliedElectrical, PremultipliedOptical, Straight };

} // namespace cutefish::render
