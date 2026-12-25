// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>
#include <unistd.h>
#include "base/file.h"
#include "base/json.h"

#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>

#include "base/dbus.h"
#include "core/main_loop.h"
#include "display/display_configuration_controller.h"
#include "display/display_manager.h"
#include "fake_native_display_delegate.h"
#include "ipc/display_config_service.h"
#include "loop_test_util.h"

using namespace cutefish;
namespace dbus = cutefish::base::dbus;

namespace {

constexpr const char *kService = "org.cutefish.DisplayConfig.ServiceTest";

struct NightLightCall {
    double strength;
    std::chrono::milliseconds duration;
};

class PowerRecordingDelegate : public test::FakeNativeDisplayDelegate
{
public:
    int powerCalls = 0;

    void setDisplayPower(const std::vector<display::DisplayId> &displays, PowerState state,
                         ConfigureCallback callback) override
    {
        ++powerCalls;
        test::FakeNativeDisplayDelegate::setDisplayPower(displays, state, std::move(callback));
    }
};

struct Service {
    display::DisplayManager manager;
    PowerRecordingDelegate delegate;
    display::DisplayConfigurationController controller {&manager, &delegate};
    bool sessionActive = false;
    display::ipc::DisplayConfigService service {&manager, &controller,
                                                dbus::Connection::session(core::mainLoop()),
                                                [this] { return sessionActive; }};
    std::optional<NightLightCall> nightLight;

    Service()
    {
        service.setNightLightHandler([this](double strength, std::chrono::milliseconds duration) {
            nightLight = NightLightCall {strength, duration};
        });
    }
};

class DisplayConfigServiceTest : public ::testing::Test
{
protected:
    void SetUp() override { ASSERT_NE(client, nullptr); }

    // Waits with the loops running: the service answers from this thread.
    template<typename... Args>
    dbus::Reply call(const char *method, const Args &...arguments)
    {
        dbus::Proxy proxy(client.get(), kService, "/org/cutefish/DisplayConfig1",
                          "org.cutefish.DisplayConfig1");
        std::optional<dbus::Reply> reply;
        auto pending = proxy.callAsync(
                method, [&reply](const dbus::Reply &result) { reply = result; }, arguments...);
        if (!test::runUntil([&reply] { return reply.has_value(); }))
            return {};
        return *reply;
    }

    std::unique_ptr<dbus::Connection> client =
            dbus::Connection::open(dbus::Connection::Bus::Session, core::mainLoop());
};

struct HdrService {
    const display::DisplayId id {"external"};
    display::DisplayManager manager;
    test::FakeNativeDisplayDelegate delegate;
    display::DisplayConfigurationController controller {&manager, &delegate};
    display::ipc::DisplayConfigService service {&manager, &controller,
                                                dbus::Connection::session(core::mainLoop()),
                                                [] { return true; }};

    bool installDisplay()
    {
        display::DisplaySnapshot output;
        output.sessionId = id;
        output.persistentKey = "edid-external";
        output.portKey = "port-external";
        output.connectorName = "DP-1";
        output.devicePath = "/dev/dri/card0";
        output.physicalSizeMm = {600, 340};
        output.modes = {{{1920, 1080}, 60000, 148500, 2200, 1125, 0, "mode", true}};
        return manager.installHardware({"instance", "seat0", 1, {output}});
    }
};

} // namespace

TEST_F(DisplayConfigServiceTest, NightLightReachesTheCompositorWhileTheSessionIsInactive)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const auto reply = call("SetNightLight", 0.5, uint32_t(1000));
    EXPECT_FALSE(reply.isError()) << reply.error().name;
    ASSERT_TRUE(service.nightLight);
    EXPECT_EQ(service.nightLight->strength, 0.5);
    EXPECT_EQ(service.nightLight->duration.count(), 1000);
}

TEST_F(DisplayConfigServiceTest, TheStrengthIsClampedToTheRange)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    call("SetNightLight", 2.5, uint32_t(0));
    ASSERT_TRUE(service.nightLight);
    EXPECT_EQ(service.nightLight->strength, 1.0);
    call("SetNightLight", -1.0, uint32_t(0));
    EXPECT_EQ(service.nightLight->strength, 0.0);
}

TEST_F(DisplayConfigServiceTest, AStrengthThatIsNotANumberIsRefused)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const auto reply =
            call("SetNightLight", std::numeric_limits<double>::quiet_NaN(), uint32_t(0));
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.freedesktop.DBus.Error.InvalidArgs");
    EXPECT_FALSE(service.nightLight);
}

TEST_F(DisplayConfigServiceTest, OtherWritesStillNeedTheSessionOnScreen)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const auto reply = call("RevertConfiguration", std::string());
    EXPECT_TRUE(reply.isError());
    EXPECT_EQ(reply.error().name, "org.cutefish.DisplayConfig1.Error.Unauthorized");
}

TEST_F(DisplayConfigServiceTest, DockedLidDoesNotChangePowerOnAnExternalOnlySystem)
{
    Service service;
    service.sessionActive = true;
    const display::DisplayId id("external");
    display::DisplaySnapshot output;
    output.sessionId = id;
    output.persistentKey = "edid-external";
    output.portKey = "port-external";
    output.connectorName = "DP-1";
    output.devicePath = "/dev/dri/card0";
    output.physicalSizeMm = {600, 340};
    output.connectionType = display::DisplayConnectionType::External;
    output.modes = {{{1920, 1080}, 60000, 148500, 2200, 1125, 0, "mode", true}};
    output.currentMode = output.modes.front();
    ASSERT_TRUE(service.manager.installHardware({"instance", "seat0", 1, {output}}));
    ASSERT_TRUE(service.manager.installApplied(
            {"instance", 1, 1, {output},
             {{id, {id}, "DP-1", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, {},
               display::DisplayRotation::Normal, true}},
             {}}));
    ASSERT_TRUE(service.service.registerService(kService));

    for (bool closed : {true, false}) {
        std::string token;
        const auto reply = call("SetDockedLidClosed", closed);
        ASSERT_TRUE(reply.read(token)) << reply.error().name;
        EXPECT_TRUE(token.starts_with("rejected-")) << token;
        EXPECT_EQ(service.delegate.powerCalls, 0);
    }
}

TEST_F(DisplayConfigServiceTest, StateKeepsItsSignature)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    const auto reply = call("GetState");
    ASSERT_FALSE(reply.isError()) << reply.error().name;
    EXPECT_EQ(reply.message().signature(),
              "sstta(sssssssasssiiuuua(iiiiiiubbs))a(ssasiiiiiiiiuub)a(ssui)st");
}

TEST_F(DisplayConfigServiceTest, IntrospectionNamesTheArguments)
{
    Service service;
    ASSERT_TRUE(service.service.registerService(kService));

    dbus::Proxy introspectable(client.get(), kService, "/org/cutefish/DisplayConfig1",
                               "org.freedesktop.DBus.Introspectable");
    std::optional<dbus::Reply> reply;
    auto pending = introspectable.callAsync(
            "Introspect", [&reply](const dbus::Reply &result) { reply = result; });
    ASSERT_TRUE(test::runUntil([&reply] { return reply.has_value(); }));
    std::string xml;
    ASSERT_TRUE(reply->read(xml)) << reply->error().name;
    for (const char *argument :
         {R"x(type="a(sb(iiiiiiubs)uu)" name="displays" direction="in")x",
          R"x(type="s" name="operationToken" direction="out")x",
          R"x(type="a(sssssssasssiiuuua(iiiiiiubbs))" name="physicalDisplays" direction="out")x",
          R"x(type="t" name="previewDeadlineMs" direction="out")x",
          R"x(type="d" name="strength" direction="in")x",
          R"x(type="as" name="affectedDisplayIds")x", R"x(type="t" name="deadlineMs")x"})
        EXPECT_NE(xml.find(argument), std::string::npos) << argument;
}

TEST_F(DisplayConfigServiceTest, HdrStateDoesNotClaimARequestIsActive)
{
    HdrService hdr;
    ASSERT_TRUE(hdr.installDisplay());
    display::HdrOutputState state {true, false, false, display::HdrStatus::Off, ""};
    int writes = 0;
    hdr.service.setHdrHandlers(
            [&](const auto &) { return state; },
            [&](const auto &, bool enabled) {
                ++writes;
                state.requested = enabled;
                state.status = enabled ? display::HdrStatus::Requested : display::HdrStatus::Off;
                state.detail = enabled ? "Waiting for verified output" : "";
                return display::HdrRequestResult {true, state};
            });
    ASSERT_TRUE(hdr.service.registerService(kService));

    auto reply = call("SetHdrEnabled", hdr.id.value(), true);
    EXPECT_EQ(reply.message().signature(), "b(sbbbss)");
    bool accepted = false;
    display::ipc::HdrState row;
    ASSERT_TRUE(reply.read(accepted, row)) << reply.error().name;
    EXPECT_TRUE(accepted);
    EXPECT_EQ(row.id, hdr.id.value());
    EXPECT_TRUE(row.supported);
    EXPECT_TRUE(row.requested);
    EXPECT_FALSE(row.active);
    EXPECT_EQ(row.status, "requested");

    std::vector<display::ipc::HdrState> rows;
    reply = call("GetHdrState");
    EXPECT_EQ(reply.message().signature(), "a(sbbbss)");
    ASSERT_TRUE(reply.read(rows)) << reply.error().name;
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows.front().status, row.status);
    EXPECT_EQ(rows.front().detail, "Waiting for verified output");

    hdr.controller.setTopologyPending(true);
    ASSERT_TRUE(call("SetHdrEnabled", hdr.id.value(), false).read(accepted, row));
    EXPECT_FALSE(accepted);
    EXPECT_EQ(writes, 1);
    hdr.controller.setTopologyPending(false);

    ASSERT_TRUE(call("SetHdrEnabled", hdr.id.value(), false).read(accepted, row));
    EXPECT_TRUE(accepted);
    EXPECT_FALSE(row.requested);
    EXPECT_FALSE(row.active);
    EXPECT_EQ(row.status, "off");
    EXPECT_EQ(writes, 2);

    EXPECT_TRUE(call("SetHdrEnabled", std::string(), true).isError());
    EXPECT_TRUE(call("SetHdrEnabled", std::string("not-a-display"), true).isError());
    EXPECT_EQ(writes, 2);
}

TEST_F(DisplayConfigServiceTest, SdrProfileDiagnosticsAreOptionalAndReadOnly)
{
    HdrService fixture;
    ASSERT_TRUE(fixture.installDisplay());
    ASSERT_TRUE(fixture.service.registerService(kService));
    const auto read = [&] {
        return base::json::Value::parse(call("GetOutputColorState").value<std::string>().value_or(""));
    };
    const auto old = read();
    ASSERT_TRUE(old && (*old)["outputs"].size() == 1);
    EXPECT_TRUE((*old)["outputs"].toArray().front()["sdrIcc"].isNull());
    fixture.service.setSdrIccReader([&](const auto &id) -> std::optional<display::SdrIccOutputSnapshot> {
        if (id != fixture.id)
            return std::nullopt;
        return display::SdrIccOutputSnapshot{true, false, "pending"};
    });
    const auto doc = read();
    ASSERT_TRUE(doc && (*doc)["outputs"].size() == 1);
    const auto &row = (*doc)["outputs"].toArray().front();
    EXPECT_FALSE(row["iccSelectable"].toBool(true));
    EXPECT_TRUE(row["sdrIcc"]["configured"].toBool());
    EXPECT_FALSE(row["sdrIcc"]["active"].toBool(true));
    EXPECT_EQ(row["sdrIcc"]["status"].toString(), "pending");
}

TEST_F(DisplayConfigServiceTest, ColorDiagnosticsNeverInventPhysicalLinkDepth)
{
    HdrService hdr;
    ASSERT_TRUE(hdr.installDisplay());
    display::HdrOutputState state {true, true, false, display::HdrStatus::Requested, "waiting"};
    state.presentation = display::OutputPresentationState{
        display::CrtcState::Disabled, display::PresentationRoute::None, true};
    state.peakLuminance = 1000; // Renderer target, not a measurement of the display.
    hdr.service.setHdrHandlers([&](const auto &) { return state; }, {});
    ASSERT_TRUE(hdr.service.registerService(kService));
    const auto doc = base::json::Value::parse(call("GetOutputColorState").value<std::string>().value_or(""));
    ASSERT_TRUE(doc);
    ASSERT_EQ((*doc)["outputs"].size(), 1u);
    const auto row = (*doc)["outputs"].toArray().front();
    EXPECT_TRUE(row["requested"].toBool());
    EXPECT_FALSE(row["active"].toBool());
    EXPECT_TRUE(row["configuredHdrTransport"].toBool());
    EXPECT_EQ(row["crtcState"].toString(), "disabled");
    EXPECT_EQ(row["presentationRoute"].toString(), "none");
    EXPECT_NE(row["outputEncoding"].toString(), "SDR");
    EXPECT_TRUE(row["linkBitsPerChannel"].isNull());
    EXPECT_TRUE(row["scanoutBitsPerChannel"].isNull());
    EXPECT_TRUE(row["effectiveReferenceWhite"].isNull());
    EXPECT_EQ(row["targetPeakLuminance"].toInt(), 1000);
    EXPECT_TRUE(row["targetHeadroom"].isNull());
    state.active = true;
    state.presentation = display::OutputPresentationState{
        display::CrtcState::Enabled, display::PresentationRoute::HdrPq, true};
    state.referenceWhite = 200;
    const auto active = base::json::Value::parse(call("GetOutputColorState").value<std::string>().value_or(""));
    ASSERT_TRUE(active);
    ASSERT_EQ((*active)["outputs"].size(), 1u);
    const auto activeRow = (*active)["outputs"].toArray().front();
    ASSERT_TRUE(activeRow["targetHeadroom"].isNumber());
    EXPECT_DOUBLE_EQ(activeRow["targetHeadroom"].toDouble(), 5.);
    EXPECT_TRUE(activeRow["linkBitsPerChannel"].isNull());
    EXPECT_TRUE(call("PreviewOutputColor", std::string("stale"), uint64_t(1), uint64_t(0),
                     hdr.id.value(), true, int32_t(203)).isError());
    EXPECT_TRUE(call("PreviewOutputColor", std::string("instance"), uint64_t(1), uint64_t(0),
                     hdr.id.value(), true, int32_t(401)).isError());
}

TEST_F(DisplayConfigServiceTest, IccPreviewPassesUnixFdAndClearNeedsNoDummyDescriptor)
{
    HdrService h;
    ASSERT_TRUE(h.installDisplay());
    ASSERT_TRUE(h.manager.installApplied({"instance",1,1,h.manager.hardware()->displays,
        {{h.id,{h.id},"DP-1",{0,0,1920,1080},{0,0,1920,1080},{},display::DisplayRotation::Normal,true}}, {}}));
    ASSERT_TRUE(h.service.registerService(kService));
    h.service.setSdrIccReader([&](const auto &) {return display::SdrIccOutputSnapshot{false,false,"idle",true};});
    bool received=false, cleared=false, saved=false;
    h.service.setSdrIccStager([&](const auto &id, int fd, bool clear, std::string &)->std::shared_ptr<display::IccPreview>{
        EXPECT_EQ(id,h.id);
        if (clear) { EXPECT_EQ(fd,-1); cleared=true; }
        else { char b=0; EXPECT_EQ(pread(fd,&b,1,0),1); EXPECT_EQ(b,'P'); received=true; }
        auto tx=std::make_shared<display::IccPreview>();
        tx->switchTo=[](bool,auto done){done(true);};
        tx->persist=[&](std::string&){saved=true; return true;};
        return tx;
    });
    const auto json = base::json::Value::parse(call("GetOutputColorState").value<std::string>().value_or(""));
    ASSERT_TRUE(json);
    EXPECT_TRUE((*json)["outputs"].toArray().front()["iccSelectable"].toBool());
    base::file::TemporaryFile file("/tmp");
    ASSERT_TRUE(file.write("P"));
    const auto fd = dbus::UnixFd::duplicate(file.fd());
    std::string op;
    ASSERT_TRUE(call("PreviewOutputIcc",std::string("instance"),uint64_t(1),uint64_t(1),h.id.value(),fd).read(op));
    EXPECT_TRUE(received); EXPECT_FALSE(saved);
    ASSERT_FALSE(h.controller.previewToken().empty());
    ASSERT_TRUE(call("ConfirmConfigurationWithResult",h.controller.previewToken()).read(op));
    EXPECT_TRUE(saved);
    ASSERT_TRUE(call("PreviewClearOutputIcc",std::string("instance"),uint64_t(1),uint64_t(2),h.id.value()).read(op));
    EXPECT_TRUE(cleared);
    ASSERT_TRUE(call("RevertConfigurationWithResult",h.controller.previewToken()).read(op));
    EXPECT_EQ(h.manager.applied()->revision,4);
}

TEST_F(DisplayConfigServiceTest, SoftwareLuminanceIsOptionalAndStrictlyPreviewed)
{
    HdrService h;
    ASSERT_TRUE(h.installDisplay());
    ASSERT_TRUE(h.manager.installApplied({"instance",1,1,h.manager.hardware()->displays,
        {{h.id,{h.id},"DP-1",{0,0,1920,1080},{0,0,1920,1080},{},display::DisplayRotation::Normal,true}}, {}}));
    ASSERT_TRUE(h.service.registerService(kService));
    const auto read = [&] {
        return base::json::Value::parse(call("GetOutputColorState").value<std::string>().value_or(""));
    };
    const auto old = read();
    ASSERT_TRUE(old);
    EXPECT_TRUE((*old)["outputs"].toArray().front()["softwareLuminance"].isNull());

    h.service.setSoftwareLuminanceHandlers(
        [](const auto &) {
            display::SoftwareLuminanceSnapshot s;
            s.selectable = true;
            s.reason = "idle";
            return s;
        }, [&](const auto &id, render::LuminanceGain gain, std::string &) {
            EXPECT_EQ(id,h.id);
            EXPECT_EQ(gain.permille(), 250);
            auto tx = std::make_shared<display::OutputColorPreview>();
            tx->switchTo=[](bool,auto done){done(true);};
            tx->persist=[](std::string&){return true;};
            return tx;
        });
    const auto json = read();
    ASSERT_TRUE(json);
    const auto row = (*json)["outputs"].toArray().front()["softwareLuminance"];
    EXPECT_TRUE(row["selectable"].toBool());
    EXPECT_EQ(row["requestedPermille"].toInt(),1000);
    EXPECT_TRUE(row["effectivePermille"].isNull());
    EXPECT_EQ(row["confirmedPermille"].toInt(),1000);
    EXPECT_TRUE(call("PreviewOutputSoftwareLuminance",std::string("instance"),uint64_t(1),
                    uint64_t(1),h.id.value(),int32_t(99)).isError());
    std::string op;
    ASSERT_TRUE(call("PreviewOutputSoftwareLuminance",std::string("instance"),uint64_t(1),
                     uint64_t(1),h.id.value(),int32_t(250)).read(op));
    ASSERT_FALSE(h.controller.previewToken().empty());
    ASSERT_TRUE(call("ConfirmConfigurationWithResult",h.controller.previewToken()).read(op));
    EXPECT_EQ(h.manager.applied()->revision,2);
}
