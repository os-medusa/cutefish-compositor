// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <cstdint>
#include <optional>

namespace cutefish::shell {

// Cache of Core's default physical brightness endpoint, not a color transform.
// An absent value means no usable provider. Zero is a valid reported level.
class PanelBrightnessState
{
public:
    std::optional<int> percent() const { return m_percent; }

    void ownerChanged(bool present)
    {
        ++m_version; // Discard in-flight replies, even across direct replacement.
        m_present = present;
        m_percent.reset();
    }

    std::optional<uint64_t> beginRead()
    {
        if (!m_present)
            return std::nullopt;
        return ++m_version;
    }

    void completeRead(uint64_t version, std::optional<bool> enabled, std::optional<int> percent)
    {
        if (!m_present || version != m_version)
            return;
        m_percent = enabled.value_or(false) && percent && valid(*percent) ? percent : std::nullopt;
    }

    bool canRequest(int percent) const { return m_percent.has_value() && valid(percent); }

private:
    static bool valid(int percent) { return percent >= 0 && percent <= 100; }

    uint64_t m_version = 0;
    bool m_present = false;
    std::optional<int> m_percent;
};

} // namespace cutefish::shell
