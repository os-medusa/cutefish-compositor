// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_COMMON_DISPLAY_BRIGHTNESS_H_
#define CUTEFISH_SHELL_COMMON_DISPLAY_BRIGHTNESS_H_

#include <string>

namespace cutefish::shell {

struct DisplayBrightness {
    // DRM sysfs connector name; empty only for the legacy single-display API.
    std::string connector;
    int value = -1;
    std::string label; // optional EDID model plus connector

    bool operator==(const DisplayBrightness &) const = default;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_COMMON_DISPLAY_BRIGHTNESS_H_
