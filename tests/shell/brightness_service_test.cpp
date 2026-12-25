// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "base/dbus.h"
#include "core/main_loop.h"
#include "dbus_test_client.h"
#include "shell/menubar/brightness.h"

using namespace cutefish;

TEST(BrightnessService, UsesCoreFeedbackAndWithdrawsTheControlWhenCoreLeaves)
{
    constexpr auto service = "org.cutefish.Services";
    // CTest supplies a private bus. No logind, system bus or sysfs is involved.
    test::DBusTestClient core;
    ASSERT_TRUE(core.connection);
    base::dbus::Object provider(core.connection.get(), "/org/cutefish/Services/Brightness",
                                "org.cutefish.Services.Brightness");
    int32_t level = 30;
    int32_t lastRequested = -1;
    int writes = 0;
    provider.addProperty("brightness", [&] { return level; });
    provider.addProperty("brightnessEnabled", [] { return true; });
    provider.addSignal("brightnessChanged", "");
    provider.addMethod("setValue", [&](int32_t value) {
        ++writes;
        lastRequested = value;
    });
    ASSERT_TRUE(provider.publish());
    ASSERT_TRUE(core.connection->requestName(service, base::dbus::Connection::DoNotQueue));

    auto *session = base::dbus::Connection::session(core::mainLoop());
    shell::Brightness client(session);
    ASSERT_TRUE(test::runUntil([&] { return client.isEnabled() && client.value() == 30; }));

    client.setValue(-1);
    client.setValue(101);
    client.setValue(50);
    ASSERT_TRUE(test::runUntil([&] { return writes != 0; }));
    EXPECT_EQ(writes, 1);
    EXPECT_EQ(lastRequested, 50);
    EXPECT_EQ(client.value(), 30); // a request does not confirm the resulting level
    level = 49;
    provider.emitSignal("brightnessChanged");
    ASSERT_TRUE(test::runUntil([&] { return client.value() == 49; }));

    level = -1; // the reported endpoint is no longer usable
    provider.emitSignal("brightnessChanged");
    ASSERT_TRUE(test::runUntil([&] { return !client.isEnabled(); }));
    client.setValue(40);
    test::roundTrip(session);
    EXPECT_EQ(writes, 1);

    level = 0;
    provider.emitSignal("brightnessChanged");
    ASSERT_TRUE(test::runUntil([&] { return client.isEnabled() && client.value() == 0; }));
    core.connection->releaseName(service);
    ASSERT_TRUE(test::runUntil([&] { return !client.isEnabled(); }));
}
