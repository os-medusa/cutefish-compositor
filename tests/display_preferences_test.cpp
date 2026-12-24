// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "base/file.h"
#include "display/display_preferences.h"

using namespace cutefish;

namespace {

class DisplayPreferencesTest : public ::testing::Test
{
protected:
    std::string path() const { return m_directory.path() + "/display.json"; }

private:
    base::file::TemporaryDirectory m_directory {std::filesystem::temp_directory_path().string()};
};

display::HardwareSnapshot hardware()
{
    display::DisplaySnapshot display;
    display.sessionId = display::DisplayId("output-a");
    display.persistentKey = "edid-a";
    display.portKey = "port-a";
    display.connectorName = "eDP-1";
    display.devicePath = "/dev/dri/card0";
    display.physicalSizeMm = base::Size(300, 190);
    display.modes = {{base::Size(1920, 1080), 60000, 148500, 2020, 1130, 0, "mode", true}};
    display.currentMode = display.modes.front();
    return {"instance", "seat0", 1, {display}};
}

display::DisplayConfiguration configuration(const display::HardwareSnapshot &hardware)
{
    display::DisplayConfiguration result;
    result.base = {hardware.compositorInstanceId, hardware.topologyGeneration, 1};
    result.primary = display::DisplayId("output-a");
    result.displays = {{result.primary, true, hardware.displays.front().modes.front(),
                        *compositor::OutputScale::fromNumerator(150),
                        display::DisplayRotation::Normal}};
    return result;
}

} // namespace

TEST_F(DisplayPreferencesTest, SavedFileKeepsItsFormat)
{
    const auto snapshot = hardware();
    ASSERT_TRUE(display::DisplayPreferences(path()).save(snapshot, configuration(snapshot)));
    EXPECT_EQ(base::file::read(path()).value_or(""),
              R"({
    "monitors": {
        "edid-a": {
            "mode": {
                "flags": 0,
                "height": 1080,
                "horizontalTotal": 2020,
                "name": "mode",
                "pixelClockKHz": 148500,
                "refreshMilliHz": 60000,
                "verticalTotal": 1130,
                "width": 1920
            },
            "preferredPort": "port-a",
            "rotation": 0,
            "scale120": 150
        }
    },
    "topologies": {
        "edid-a": {
            "enabled": [
                "edid-a"
            ],
            "mirrorGroups": [
            ],
            "placements": [
            ],
            "primary": "edid-a"
        }
    },
    "version": 2
}
)");
}

TEST_F(DisplayPreferencesTest, RestoresWhatItSaved)
{
    const auto snapshot = hardware();
    display::DisplayPreferences preferences(path());
    ASSERT_TRUE(preferences.save(snapshot, configuration(snapshot)));
    const auto restored = preferences.restore(snapshot, 4);
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->displays.size(), 1u);
    EXPECT_EQ(restored->displays.front().scale.numerator(), 150u);
    EXPECT_EQ(restored->primary, display::DisplayId("output-a"));
    EXPECT_EQ(restored->base.appliedRevision, 4u);
    EXPECT_EQ(preferences.persistentKeys(), std::vector<std::string> {"edid-a"});
}

TEST_F(DisplayPreferencesTest, FractionalNumbersFallBack)
{
    ASSERT_TRUE(base::file::writeAtomically(path(), R"({"version": 2.0,
        "monitors": {"edid-a": {"scale120": 150.5, "rotation": 1}},
        "topologies": {"edid-a": {"enabled": ["edid-a"], "primary": "edid-a"}}})"));
    const auto restored = display::DisplayPreferences(path()).restore(hardware(), 1);
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->displays.size(), 1u);
    EXPECT_EQ(restored->displays.front().scale.numerator(), 180u);
    EXPECT_EQ(restored->displays.front().rotation, display::DisplayRotation::Rotate90);
}

TEST_F(DisplayPreferencesTest, LegacyLayoutWritePreservesColorForTheSameMonitor)
{
    auto devices = hardware();
    auto request = configuration(devices);
    display::DisplayPreferences preferences(path());
    request.displays[0].color = display::OutputColorSettings{true, 300};
    ASSERT_TRUE(preferences.save(devices, request));
    request.displays[0].color.reset();
    ASSERT_TRUE(preferences.save(devices, request));
    devices.displays[0].sessionId = display::DisplayId("after-replug");
    auto restored = preferences.restore(devices, 2);
    ASSERT_TRUE(restored);
    ASSERT_EQ(restored->displays.size(), 1u);
    const auto &output = restored->displays.front();
    EXPECT_EQ(output.display.value(), "after-replug");
    ASSERT_TRUE(output.color);
    EXPECT_TRUE(output.color->hdr);
    EXPECT_EQ(output.color->referenceWhite, 300);
}

TEST_F(DisplayPreferencesTest, InvalidColorDoesNotDiscardGeometryOrRequestHdr)
{
    ASSERT_TRUE(base::file::writeAtomically(path(), R"({"version":2,
        "monitors":{"edid-a":{"color":{"hdr":true,"referenceWhite":220.5},"scale120":180}},
        "topologies":{"edid-a":{"enabled":["edid-a"],"primary":"edid-a"}}})"));
    const auto result = display::DisplayPreferences(path()).restore(hardware(), 1);
    ASSERT_TRUE(result);
    ASSERT_EQ(result->displays.size(), 1u);
    EXPECT_EQ(result->displays[0].scale.numerator(), 180u);
    EXPECT_FALSE(result->displays[0].color);
}

TEST_F(DisplayPreferencesTest, NewMonitorPairInheritsOnlyTheKnownMonitorsConfirmedColor)
{
    auto devices = hardware();
    auto request = configuration(devices);
    display::DisplayPreferences prefs(path());
    request.displays.front().color = display::OutputColorSettings{true, 254};
    ASSERT_TRUE(prefs.save(devices, request));
    auto other = devices.displays.front();
    other.sessionId = display::DisplayId("output-b");
    other.persistentKey = "edid-b";
    other.portKey = "port-b";
    devices.displays.push_back(other);
    ASSERT_FALSE(prefs.restore(devices, 5)); // New pair has no saved geometry.
    request.displays.front().color.reset();
    auto addition = request.displays.front(); addition.display = other.sessionId;
    request.displays.push_back(addition);
    prefs.restoreKnownColors(devices, request);
    ASSERT_TRUE(request.displays[0].color);
    EXPECT_TRUE(request.displays[0].color->hdr);
    EXPECT_EQ(request.displays[0].color->referenceWhite, 254);
    EXPECT_FALSE(request.displays[1].color);
    request.displays[0].color = display::OutputColorSettings{false, 203};
    prefs.restoreKnownColors(devices, request);
    EXPECT_FALSE(request.displays[0].color->hdr); // Explicit choice wins.
}
