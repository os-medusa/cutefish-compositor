// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <functional>
#include <memory>
#include <string>

namespace cutefish::display {

// A prepared, per-output transaction. The native participant owns old and new
// resources. switchTo reports success only for a proven scanout generation.
struct OutputColorPreview {
    using Done = std::function<void(bool)>;
    std::function<void(bool restoring, Done)> switchTo;
    std::function<bool(std::string &error)> persist;
    std::function<void()> invalidated;
    std::string failure; // Path-free diagnostic for a failed asynchronous stage.
};
// Preserve the existing internal/profile API while sharing one native lease.
using IccPreview = OutputColorPreview;
}
