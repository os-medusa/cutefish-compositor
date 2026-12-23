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
    const char *glyph;
};

// A fixed tab, not a desktop-entry category.
inline constexpr LaunchpadCategory kLaunchpadFavorites {"Favorites", i18n::trNoop("Favorites"), "launchpad-nav-Favorites"};

// XDG menu-spec main categories. Audio and Video are presented together
// with AudioVideo. Additional/vendor categories do not create new groups.
inline constexpr LaunchpadCategory kLaunchpadCategories[] = {
    {"All", i18n::trNoop("All applications"), "launchpad-nav-All"},
    {"AudioVideo", i18n::trNoop("Multimedia"), "launchpad-nav-AudioVideo"},
    {"Development", i18n::trNoop("Development"), "launchpad-nav-Development"},
    {"Education", i18n::trNoop("Education"), "launchpad-nav-Education"},
    {"Game", i18n::trNoop("Games"), "launchpad-nav-Game"},
    {"Graphics", i18n::trNoop("Graphics"), "launchpad-nav-Graphics"},
    {"Network", i18n::trNoop("Internet"), "launchpad-nav-Network"},
    {"Office", i18n::trNoop("Office"), "launchpad-nav-Office"},
    {"Science", i18n::trNoop("Science"), "launchpad-nav-Science"},
    {"HealthFitness", i18n::trNoop("Health and fitness"), "launchpad-nav-HealthFitness"},
    {"Settings", i18n::trNoop("Settings"), "launchpad-nav-Settings"},
    {"System", i18n::trNoop("System"), "launchpad-nav-System"},
    {"Utility", i18n::trNoop("Utilities"), "launchpad-nav-Utility"},
    {"Other", i18n::trNoop("Other"), "launchpad-nav-Other"},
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
