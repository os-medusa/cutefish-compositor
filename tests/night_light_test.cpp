// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gtest/gtest.h>

#include <vector>

#include "display/night_light.h"

using namespace cutefish;
using namespace std::chrono_literals;

namespace {

class NightLightTest : public ::testing::Test
{
protected:
    NightLightTest()
        : m_nightLight(
                  [this](const render::OutputColorRequest &request) {
                      m_applied.push_back(request);
                  },
                  [this] {
                      return m_now;
                  })
    {
    }

    void advance(std::chrono::milliseconds by)
    {
        m_now += by;
        m_nightLight.stepForTesting();
    }

    std::chrono::steady_clock::time_point m_now {};
    std::vector<render::OutputColorRequest> m_applied;
    display::NightLight m_nightLight;
};

} // namespace

// Red unchanged, blue to 1 - t, green to 1 - t / 2.
TEST(NightLightScales, BlueGoesFirstAndGreenHalfAsFast)
{
    EXPECT_TRUE(display::NightLight::requestFor(0).gains.isIdentity());
    const auto half = display::NightLight::requestFor(0.5);
    EXPECT_EQ(half.domain, render::ColorDomain::OutputEncoded);
    EXPECT_FLOAT_EQ(half.gains.red, 1.0f);
    EXPECT_FLOAT_EQ(half.gains.green, 0.75f);
    EXPECT_FLOAT_EQ(half.gains.blue, 0.5f);
    const auto full = display::NightLight::requestFor(1);
    EXPECT_FLOAT_EQ(full.gains.green, 0.5f);
    EXPECT_FLOAT_EQ(full.gains.blue, 0.0f);
}

TEST_F(NightLightTest, WithoutADurationTheTintAppliesAtOnce)
{
    m_nightLight.animateTo(0.5, 0ms);

    EXPECT_FALSE(m_nightLight.isAnimating());
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 0.5);
    ASSERT_EQ(m_applied.size(), 1u);
    EXPECT_EQ(m_applied.back(), display::NightLight::requestFor(0.5));
}

TEST_F(NightLightTest, TheStrengthMovesLinearlyOverTheDuration)
{
    m_nightLight.animateTo(0.8, 1000ms);
    EXPECT_TRUE(m_nightLight.isAnimating());
    EXPECT_TRUE(m_applied.empty());

    advance(250ms);
    EXPECT_NEAR(m_nightLight.strength(), 0.2, 1e-9);
    advance(500ms);
    EXPECT_NEAR(m_nightLight.strength(), 0.6, 1e-9);
    EXPECT_TRUE(m_nightLight.isAnimating());

    advance(300ms);
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 0.8);
    EXPECT_FALSE(m_nightLight.isAnimating());
    EXPECT_EQ(m_applied.back(), display::NightLight::requestFor(0.8));
}

TEST_F(NightLightTest, ANewTargetStartsFromTheCurrentStrength)
{
    m_nightLight.animateTo(1, 1000ms);
    advance(500ms);
    ASSERT_NEAR(m_nightLight.strength(), 0.5, 1e-9);

    m_nightLight.animateTo(0, 1000ms);
    EXPECT_DOUBLE_EQ(m_nightLight.target(), 0);
    advance(500ms);
    EXPECT_NEAR(m_nightLight.strength(), 0.25, 1e-9);
    advance(500ms);
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 0);
    EXPECT_TRUE(m_applied.back().gains.isIdentity());
}

TEST_F(NightLightTest, TheStrengthIsClampedToTheRange)
{
    m_nightLight.animateTo(3, 0ms);
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 1);
    m_nightLight.animateTo(-1, 0ms);
    EXPECT_DOUBLE_EQ(m_nightLight.strength(), 0);
}

TEST_F(NightLightTest, AnimatingToTheCurrentStrengthDoesNotTick)
{
    m_nightLight.animateTo(0.5, 0ms);
    m_nightLight.animateTo(0.5, 1000ms);
    EXPECT_FALSE(m_nightLight.isAnimating());
}

TEST_F(NightLightTest, EveryStrengthCompilesToTheLegacyEncodedGain)
{
    constexpr render::OutputColorCapabilities gpuOnly {.compositor = true};
    for (int step = 0; step <= 100; ++step) {
        const double strength = step / 100.0;
        m_nightLight.animateTo(strength, 0ms);
        const auto plan = render::compileOutputColor(m_applied.back(), gpuOnly);

        ASSERT_EQ(plan.path, step == 0 ? render::OutputColorPath::Identity
                                       : render::OutputColorPath::Compositor);
        EXPECT_EQ(plan.gains, (render::ColorTransform {
                                  1.0f, float(1.0 - 0.5 * strength), float(1.0 - strength)}));
    }
}
