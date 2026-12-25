// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "render/output_color_pipeline.h"

#include <gtest/gtest.h>

#include <limits>

using namespace cutefish::render;

namespace {

constexpr OutputColorRequest kWarm {ColorDomain::OutputEncoded, {1.0f, 0.75f, 0.5f}};
constexpr OutputColorCapabilities kAll {true, true, true};

TEST(OutputColorPipeline, UnityGainsNeedNoColorStageOrExecutor)
{
    for (const auto domain : {ColorDomain::OutputEncoded, ColorDomain::DisplayLinear}) {
        EXPECT_EQ(compileOutputColor({domain, {}}, {}), OutputColorPlan());
        EXPECT_EQ(compileOutputColor({domain, {}}, kAll), OutputColorPlan());
    }
}

TEST(OutputColorPipeline, OneExecutorAppliesTheOriginalEncodedGains)
{
    struct Case {
        OutputColorCapabilities available;
        OutputColorPath expected;
    };
    for (const auto &candidate : {Case {kAll, OutputColorPath::Ctm},
                                  Case {{false, true, true}, OutputColorPath::GammaLut},
                                  Case {{false, false, true}, OutputColorPath::Compositor}}) {
        const auto plan = compileOutputColor(kWarm, candidate.available);
        EXPECT_EQ(plan.path, candidate.expected);
        EXPECT_EQ(plan.gains, kWarm.gains);
    }
    const auto noExecutor = compileOutputColor(kWarm, {});
    EXPECT_EQ(noExecutor.path, OutputColorPath::Unsupported);
    EXPECT_TRUE(noExecutor.gains.isIdentity());
}

TEST(OutputColorPipeline, DistinguishesDisplayLinearFromEncodedEvenWhenHardwareIsPresent)
{
    // An encoded blue of .5 with the Night Light gain of .5 gives .25.
    // A gain on physical light would instead require a known decode/encode.
    const auto plan = compileOutputColor(kWarm, kAll);
    EXPECT_FLOAT_EQ(0.5f * plan.gains.blue, 0.25f);
    const auto linear = compileOutputColor({ColorDomain::DisplayLinear, kWarm.gains}, kAll);
    EXPECT_EQ(linear.path, OutputColorPath::Unsupported);
    EXPECT_TRUE(linear.gains.isIdentity());
}

TEST(OutputColorPipeline, RejectsInvalidGainsInsteadOfClippingOrFallingBack)
{
    for (float invalid : {-0.01f, 1.01f, std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity(),
                          -std::numeric_limits<float>::infinity()}) {
        for (const auto &gains : {ColorTransform {invalid, 1, 1},
                                  ColorTransform {1, invalid, 1},
                                  ColorTransform {1, 1, invalid}}) {
            const auto plan = compileOutputColor({ColorDomain::OutputEncoded, gains}, kAll);
            EXPECT_EQ(plan.path, OutputColorPath::Unsupported);
            EXPECT_TRUE(plan.gains.isIdentity());
        }
    }
    const auto black = compileOutputColor({ColorDomain::OutputEncoded, {0, 0, 0}}, kAll);
    EXPECT_EQ(black.path, OutputColorPath::Ctm);
    EXPECT_EQ(black.gains, (ColorTransform {0, 0, 0}));
}

TEST(OutputColorPipeline, UnknownDomainIsNeverAUsableRequest)
{
    const auto unknown = static_cast<ColorDomain>(123);
    EXPECT_EQ(compileOutputColor({unknown, {}}, kAll).path, OutputColorPath::Unsupported);
    EXPECT_EQ(compileOutputColor({unknown, kWarm.gains}, kAll).path, OutputColorPath::Unsupported);
}

TEST(OutputColorPipeline, OnlyAnExplicitPairedNightLightIntentCanTintHdr)
{
    EXPECT_TRUE(supportsHdrOutputColor({}));
    EXPECT_FALSE(supportsHdrOutputColor(kWarm));
    const auto request = nightLightRequest(.5);
    ASSERT_TRUE(supportsHdrOutputColor(request));
    EXPECT_FLOAT_EQ(request.gains.green, .75f);
    EXPECT_FLOAT_EQ(request.gains.blue, .5f);
    EXPECT_EQ(compileOutputColor(request, kAll).path, OutputColorPath::Ctm);
    for (double invalid : {-1., 2., std::numeric_limits<double>::quiet_NaN()}) {
        EXPECT_FALSE(isSupportedOutputColorRequest(nightLightRequest(invalid)));
        EXPECT_FALSE(supportsHdrOutputColor(nightLightRequest(invalid)));
    }
    auto forged = request;
    forged.gains.red = .8f;
    EXPECT_FALSE(supportsHdrOutputColor(forged));
}

} // namespace
