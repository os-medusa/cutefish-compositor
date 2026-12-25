// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include "display/hdr_state.h"
#include "shell/menubar/panel_brightness_state.h"

namespace cutefish {
namespace {

TEST(OutputLuminance, OnlyCommittedHdrHasTargetHeadroom)
{
    display::HdrOutputState state;
    state.supported = state.requested = true;
    state.peakLuminance = 1000;
    state.referenceWhite = 200;
    EXPECT_FALSE(state.targetHeadroom()); // EDID support or a request does not light the link.
    state.active = true;
    EXPECT_EQ(state.targetHeadroom(), 5.);
    state.referenceWhite = 1000;
    EXPECT_EQ(state.targetHeadroom(), 1.);
    state.referenceWhite = 203;
    ASSERT_TRUE(state.targetHeadroom());
    EXPECT_DOUBLE_EQ(*state.targetHeadroom(), 1000. / 203.);
    state.active = false;
    EXPECT_FALSE(state.targetHeadroom()); // suspend, over to SDR, or rollback
}

TEST(OutputLuminance, InvalidLuminancesAreUnknownNotAUnitRatio)
{
    display::HdrOutputState state;
    state.active = true;
    for (const auto &[peak, white] : {std::pair{0, 203}, {-1, 203}, {100, 203},
                                    {1000, 0}, {1000, -1}, {10001, 200}}) {
        state.peakLuminance = peak;
        state.referenceWhite = white;
        EXPECT_FALSE(state.targetHeadroom()) << peak << "/" << white;
    }
}

TEST(PanelBrightnessState, LossOrReplacementInvalidatesOutstandingReadAndWrite)
{
    shell::PanelBrightnessState state;
    EXPECT_FALSE(state.beginRead());
    EXPECT_FALSE(state.canRequest(30));
    state.ownerChanged(true);
    const auto read = state.beginRead().value();
    state.completeRead(read, true, 45);
    EXPECT_EQ(state.percent(), 45);
    EXPECT_TRUE(state.canRequest(0));
    EXPECT_TRUE(state.canRequest(100));
    EXPECT_FALSE(state.canRequest(-1));
    EXPECT_FALSE(state.canRequest(101));
    // A direct old->new transition has no intervening empty-name notification.
    state.ownerChanged(true);
    state.completeRead(read, true, 92);
    EXPECT_FALSE(state.percent());
    EXPECT_FALSE(state.canRequest(30));
    auto current = state.beginRead().value();
    state.completeRead(current, true, 0); // valid reported black versus unavailable
    EXPECT_EQ(state.percent(), 0);
    EXPECT_TRUE(state.canRequest(30));
    current = state.beginRead().value();
    state.ownerChanged(false);
    state.completeRead(current, true, 85);
    EXPECT_FALSE(state.percent());
    EXPECT_FALSE(state.canRequest(30));
}

TEST(PanelBrightnessState, DelayedRepliesAndIncompleteReadsDoNotInventCapability)
{
    shell::PanelBrightnessState state;
    state.ownerChanged(true);
    const auto old = state.beginRead().value();
    const auto current = state.beginRead().value();
    state.completeRead(current, true, 77);
    state.completeRead(old, true, 25);
    EXPECT_EQ(state.percent(), 77);
    for (const auto bad : {std::optional<int>{}, std::optional<int>{-1}, std::optional<int>{101}}) {
        state.completeRead(state.beginRead().value(), true, bad);
        EXPECT_FALSE(state.percent());
    }
    state.completeRead(state.beginRead().value(), std::nullopt, 10);
    EXPECT_FALSE(state.percent());
    state.completeRead(state.beginRead().value(), false, 10);
    EXPECT_FALSE(state.percent());
    state.completeRead(state.beginRead().value(), true, 52);
    EXPECT_EQ(state.percent(), 52);
}

} // namespace
} // namespace cutefish
