// SPDX-License-Identifier: BSD-3-Clause

#include <chrono>
#include <filesystem>
#include <vector>

#include <gtest/gtest.h>

#include "base/dbus.h"
#include "base/file.h"
#include "base/json.h"
#include "core/main_loop.h"
#include "display/display_configuration_controller.h"
#include "display/display_manager.h"
#include "fake_native_display_delegate.h"
#include "ipc/display_config_service.h"
#include "loop_test_util.h"
#include "process_test_util.h"

using namespace cutefish;

namespace {

constexpr const char *serviceName = "org.cutefish.DisplayConfig.ToolTest";

TEST(DisplayctlOfflineEdid, ReportsCapabilitiesWithoutAServiceOrSerialAndKeepsUnknownDistinct)
{
    base::file::TemporaryDirectory dir{std::filesystem::temp_directory_path().string()};
    ASSERT_TRUE(dir.isValid());
    const std::string file = dir.path() + "/panel.edid";
    std::string block(128, '\0');
    for (size_t i = 1; i <= 6; ++i)
        block[i] = char(0xff);
    block[57] = char(0xff); // Serial descriptor; never include it in the report.
    block.replace(59, 10, "SERIAL0001");
    for (bool missingExtension : {false, true}) {
        block[126] = char(missingExtension);
        unsigned sum = 0;
        for (unsigned char b : std::string_view(block).substr(0, 127))
            sum += b;
        block[127] = char((-sum) & 255);
        ASSERT_TRUE(base::file::writeAtomically(file, block));
        test::ChildProcess child;
        ASSERT_TRUE(child.start(DISPLAYCTL_EXECUTABLE,
            {"--service", "invalid.unregistered.Service", "edid", file, "--json"}));
        ASSERT_TRUE(test::runUntil([&] { return !child.running(); }, std::chrono::seconds(10)));
        EXPECT_EQ(child.exitCode, missingExtension ? 1 : 0) << child.errors();
        EXPECT_EQ(child.output().find("SERIAL0001"), std::string::npos);
        const auto doc = base::json::Value::parse(child.output());
        ASSERT_TRUE(doc) << child.output();
        EXPECT_FALSE(doc->contains("persistentKey"));
        EXPECT_FALSE(doc->contains("serial"));
        EXPECT_EQ((*doc)["status"].toString(), missingExtension ? "incomplete-invalid-or-unsupported" : "ok");
        if (missingExtension) {
            EXPECT_TRUE((*doc)["advertisesRgbHdr10"].isNull());
        } else {
            EXPECT_TRUE((*doc)["advertisesRgbHdr10"].isBool());
            EXPECT_FALSE((*doc)["advertisesRgbHdr10"].toBool());
        }
        EXPECT_TRUE((*doc)["desiredMaxNits"].isNull());
    }
}

class DisplayctlToolTest : public testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(directory.isValid());
        ASSERT_TRUE(service.registerService(serviceName));
    }

    void attachOutput()
    {
        display::DisplayMode mode {{1920, 1080}, 60000, 148500, 2020, 1130, 0, "mode", true};
        const display::DisplayId id("internal");
        display::DisplaySnapshot output;
        output.sessionId = id;
        output.persistentKey = "edid-internal";
        output.portKey = "port-internal";
        output.connectorName = "internal";
        output.devicePath = "/dev/dri/card0";
        output.physicalSizeMm = {600, 340};
        output.modes = {mode};
        output.currentMode = mode;
        output.capabilities = display::DisplayCapability::Scale;
        const display::HardwareSnapshot hardware {"instance", "seat0", 3, {output}};
        const display::AppliedConfiguration applied {
            "instance", 3, 7, {output},
            {{id, {id}, "eDP-1", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, {},
              display::DisplayRotation::Normal, true}}, {},
        };
        delegate.setSnapshot(hardware);
        ASSERT_TRUE(manager.installHardware(hardware));
        ASSERT_TRUE(manager.installApplied(applied));
        ASSERT_TRUE(base::file::writeAtomically(configuration, R"({
            "instanceId":"instance","topologyGeneration":"3","appliedRevision":"7",
            "primary":"internal","displays":[{"id":"internal","enabled":true,"scale120":150,
                "mode":{"width":1920,"height":1080,"refreshMilliHz":60000,"pixelClockKHz":148500,
                    "horizontalTotal":2020,"verticalTotal":1130,"flags":0,"name":"mode",
                    "preferred":true}}]
        })"));
    }

    void runTool(test::ChildProcess &child, const std::string &command, const char *answer = nullptr)
    {
        const std::vector<std::string> args {"--service", serviceName, command, configuration};
        if (answer) {
            std::vector<std::string> helper {DISPLAYCTL_PTY_HELPER, answer, DISPLAYCTL_EXECUTABLE};
            helper.insert(helper.end(), args.begin(), args.end());
            ASSERT_TRUE(child.start(DISPLAYCTL_PYTHON, helper));
        } else {
            ASSERT_TRUE(child.start(DISPLAYCTL_EXECUTABLE, args));
        }
        ASSERT_TRUE(test::runUntil([&] { return !child.running(); }, std::chrono::seconds(30)));
    }

    base::file::TemporaryDirectory directory {std::filesystem::temp_directory_path().string()};
    const std::string configuration = directory.path() + "/request.json";
    const std::string settings = directory.path() + "/display.json";
    display::DisplayManager manager;
    test::FakeNativeDisplayDelegate delegate;
    display::DisplayConfigurationController controller {&manager, &delegate,
                                                        display::DisplayPreferences(settings)};
    display::ipc::DisplayConfigService service {&manager, &controller,
                                                base::dbus::Connection::session(core::mainLoop()),
                                                [] { return true; }};
};

TEST_F(DisplayctlToolTest, AMethodReplyDoesNotMeanTheOperationSucceeded)
{
    ASSERT_TRUE(base::file::writeAtomically(configuration, "{}"));
    test::ChildProcess child;
    runTool(child, "test");
    EXPECT_EQ(child.exitCode, 1) << child.errors();
    EXPECT_TRUE(child.output().empty());
    EXPECT_NE(child.errors().find("No display hardware state"), std::string::npos);
}

TEST_F(DisplayctlToolTest, ThePreviewIsConfirmedOnTheConnectionThatAppliedIt)
{
    ASSERT_NO_FATAL_FAILURE(attachOutput());
    test::ChildProcess child;
    runTool(child, "apply", "y");
    EXPECT_EQ(child.exitCode, 0) << child.errors();
    EXPECT_TRUE(child.output().starts_with("apply-"));
    EXPECT_TRUE(controller.previewToken().empty());
    EXPECT_TRUE(std::filesystem::exists(settings));
    ASSERT_TRUE(manager.applied());
    EXPECT_EQ(manager.applied()->logicalDisplays.front().scale.numerator(), 150u);
}

TEST_F(DisplayctlToolTest, ADeclinedPreviewRestoresThePreviousConfiguration)
{
    ASSERT_NO_FATAL_FAILURE(attachOutput());
    test::ChildProcess child;
    runTool(child, "apply", "n");
    EXPECT_EQ(child.exitCode, 1) << child.errors();
    EXPECT_NE(child.errors().find("not saved"), std::string::npos);
    EXPECT_TRUE(controller.previewToken().empty());
    EXPECT_FALSE(std::filesystem::exists(settings));
    ASSERT_TRUE(manager.applied());
    EXPECT_EQ(manager.applied()->logicalDisplays.front().scale.numerator(), 120u);
}

TEST_F(DisplayctlToolTest, FilteredColorJsonDoesNotReportLinkDepth)
{
    ASSERT_NO_FATAL_FAILURE(attachOutput());
    test::ChildProcess child;
    ASSERT_TRUE(
        child.start(DISPLAYCTL_EXECUTABLE, { "--service", serviceName, "hdr", "internal", "--json" }));
    ASSERT_TRUE(test::runUntil([&] { return !child.running(); }, std::chrono::seconds(10)));
    ASSERT_EQ(child.exitCode, 0) << child.errors();
    const auto doc = base::json::Value::parse(child.output());
    ASSERT_TRUE(doc);
    ASSERT_EQ((*doc)["outputs"].size(), 1u);
    const auto output = (*doc)["outputs"].toArray().front();
    EXPECT_EQ(output["id"].toString(), "internal");
    EXPECT_TRUE(output["linkBitsPerChannel"].isNull());
    EXPECT_TRUE(output["configuredHdrTransport"].isNull());
    EXPECT_EQ(output["crtcState"].toString(), "unknown");
    EXPECT_EQ(output["presentationRoute"].toString(), "unknown");
    EXPECT_EQ(output["outputEncoding"].toString(), "Unknown");
}

TEST_F(DisplayctlToolTest, ColorPreviewCanBeDeclinedOrConfirmedOnTheSameConnection)
{
    ASSERT_NO_FATAL_FAILURE(attachOutput());
    for (const char *answer : { "n", "y" }) {
        test::ChildProcess child;
        ASSERT_TRUE(child.start(DISPLAYCTL_PYTHON,
            { DISPLAYCTL_PTY_HELPER, answer, DISPLAYCTL_EXECUTABLE, "--service", serviceName, "hdr",
                "preview", "internal", "on", "260" }));
        ASSERT_TRUE(test::runUntil([&] { return !child.running(); }, std::chrono::seconds(30)));
        const bool keep = std::string_view(answer) == "y";
        ASSERT_EQ(child.exitCode, keep ? 0 : 1) << child.errors();
        EXPECT_TRUE(controller.previewToken().empty());
        ASSERT_TRUE(manager.applied());
        ASSERT_EQ(manager.applied()->physicalDisplays.size(), 1u);
        EXPECT_EQ(manager.applied()->physicalDisplays.front().color.hdr, keep);
        EXPECT_EQ(manager.applied()->physicalDisplays.front().color.referenceWhite, keep ? 260 : 203);
        EXPECT_EQ(std::filesystem::exists(settings), keep);
    }
}

} // namespace
