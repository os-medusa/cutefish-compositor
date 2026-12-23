// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "base/i18n.h"

namespace cutefish::shell {

struct LaunchpadCategory {
    const char *id;
    const char *label;
    const char *icon;
};

// XDG menu-spec main categories. Audio and Video are presented together
// with AudioVideo. Additional/vendor categories do not create new groups.
inline constexpr LaunchpadCategory kLaunchpadCategories[] = {
    {"All", i18n::trNoop("All applications"), "applications-all"},
    {"AudioVideo", i18n::trNoop("Multimedia"), "applications-multimedia"},
    {"Development", i18n::trNoop("Development"), "applications-development"},
    {"Education", i18n::trNoop("Education"), "applications-education"},
    {"Game", i18n::trNoop("Games"), "applications-games"},
    {"Graphics", i18n::trNoop("Graphics"), "applications-graphics"},
    {"Network", i18n::trNoop("Internet"), "internet-web-browser"},
    {"Office", i18n::trNoop("Office"), "applications-office"},
    {"Science", i18n::trNoop("Science"), "applications-science"},
    {"HealthFitness", i18n::trNoop("Health and fitness"), "preferences-desktop-accessibility"},
    {"Settings", i18n::trNoop("Settings"), "preferences-system"},
    {"System", i18n::trNoop("System"), "utilities-system-monitor"},
    {"Utility", i18n::trNoop("Utilities"), "applications-utilities"},
    {"Other", i18n::trNoop("Other"), "applications-other"},
};

inline std::vector<std::string> launchpadCategories(const std::vector<std::string> &tags)
{
    std::vector<std::string> groups;
    for (const auto &group : kLaunchpadCategories) {
        const std::string_view id(group.id);
        if (id == "All" || id == "Other")
            continue;
        if (std::any_of(tags.begin(), tags.end(), [id](const std::string &tag) {
                return tag == id || (id == "AudioVideo" && (tag == "Audio" || tag == "Video"));
            }))
            groups.emplace_back(id);
    }
    if (groups.empty())
        groups.emplace_back("Other");
    return groups;
}

} // namespace cutefish::shell
