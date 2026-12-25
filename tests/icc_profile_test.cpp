// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "render/icc_profile.h"
#include "icc_test_util.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include "base/file.h"

namespace cutefish::render {
namespace {
TEST(IccProfile, IdentityAndTransferAreSampledInAllThreeCoordinates)
{
    std::string why;
    const auto s = compileIccProfile(icctest::profile(false), why);
    ASSERT_TRUE(s) << why;
    const auto linear = compileIccProfile(icctest::profile(true), why);
    ASSERT_TRUE(linear) << why;
    constexpr int n = IccLut::edge;
    const size_t i = ((8 * n + 24) * n + 16) * 3;
    EXPECT_NEAR(s->rgb[i], 128, 1);
    EXPECT_NEAR(s->rgb[i+1], 64, 1);
    EXPECT_NEAR(s->rgb[i+2], 191, 1);
    EXPECT_NEAR(linear->rgb[i], 55, 1);
    EXPECT_NEAR(linear->rgb[i+1], 13, 1);
    EXPECT_NEAR(linear->rgb[i+2], 133, 1);
    const auto permuted = compileIccProfile(icctest::profile(true, false, true), why);
    ASSERT_TRUE(permuted) << why;
    EXPECT_NEAR(permuted->rgb[i], 133, 1);
    EXPECT_NEAR(permuted->rgb[i+1], 13, 1);
    EXPECT_NEAR(permuted->rgb[i+2], 55, 1);
}

TEST(IccProfile, UnsupportedCalibrationOrBadTagBoundsAreNotSilentlyApplied)
{
    std::string why;
    EXPECT_FALSE(compileIccProfile(icctest::profile(true, true), why));
    EXPECT_FALSE(why.empty());
    EXPECT_FALSE(compileIccProfile(icctest::profile(true, false, false, true), why));
    auto data = icctest::profile(true);
    ASSERT_GT(data.size(), 144u);
    std::fill_n(data.begin() + 136, 4, 255); // an impossible first tag position
    EXPECT_FALSE(compileIccProfile(data, why));
    data.resize(12);
    EXPECT_FALSE(compileIccProfile(data, why));
}

TEST(IccProfile, AssociationRequiresExactLocalEdidAndConnector)
{
    const std::string id(64,'a');
    EXPECT_EQ(iccProfilePath("/cfg","DP-1",id), "/cfg/color-profiles/DP-1-"+id+".icc");
    EXPECT_TRUE(iccProfilePath("/cfg","../DP-1",id).empty());
    EXPECT_TRUE(iccProfilePath("/cfg","DP-1","").empty());
    EXPECT_TRUE(iccProfilePath("relative","DP-1",id).empty());
}

TEST(IccProfile, FdSnapshotDoesNotConsumeSharedOffsetAndWritesOnlyOnCommit)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    ASSERT_TRUE(dir.isValid());
    const auto target = dir.path() + "/cutefish/color-profiles/DP-1-profile.icc";
    const auto bytes = icctest::profile(true);
    std::string why;
    ASSERT_TRUE(persistIccProfile(target, bytes, why)) << why;
    struct stat st{};
    ASSERT_EQ(stat(target.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600);
    const int fd = open(target.c_str(), O_RDONLY|O_CLOEXEC);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(lseek(fd, 9, SEEK_SET), 9);
    EXPECT_EQ(snapshotIccFd(fd, why), bytes);
    EXPECT_EQ(lseek(fd, 0, SEEK_CUR), 9);
    close(fd);
    ASSERT_TRUE(persistIccProfile(target, {}, why));
    EXPECT_FALSE(std::filesystem::exists(target));
    std::filesystem::create_symlink(dir.path()+"/elsewhere", target);
    EXPECT_FALSE(persistIccProfile(target, bytes, why));
    EXPECT_TRUE(std::filesystem::is_symlink(target));
    int pipefd[2];
    ASSERT_EQ(pipe(pipefd), 0);
    EXPECT_FALSE(snapshotIccFd(pipefd[0], why));
    close(pipefd[0]); close(pipefd[1]);
}

TEST(IccProfile, ConfirmedChoiceUsesStableGpuAndPortAndNeverResurrectsManualProfileAfterClear)
{
    base::file::TemporaryDirectory dir(std::filesystem::temp_directory_path().string());
    const auto cfg = dir.path() + "/cutefish";
    const std::string key(64,'a');
    const auto manual = iccProfilePath(cfg,"DP-1",key);
    const auto stable = iccSelectionPath(cfg,"/sys/devices/0000:00:03.0","DP-1",key);
    ASSERT_FALSE(stable.empty());
    EXPECT_NE(stable, iccSelectionPath(cfg,"/sys/devices/0000:00:04.0","DP-1",key));
    EXPECT_NE(stable, iccSelectionPath(cfg,"/sys/devices/0000:00:03.0","DP-2",key));
    EXPECT_TRUE(iccSelectionPath(cfg,"/dev/dri/card1","DP-1",key).empty());
    std::string why;
    bool configured = false;
    ASSERT_TRUE(persistIccProfile(manual, icctest::profile(true), why));
    ASSERT_TRUE(loadIccSelection(stable,manual,configured,why));
    EXPECT_TRUE(configured);
    ASSERT_TRUE(saveIccSelection(stable,icctest::profile(false),false,why));
    ASSERT_TRUE(loadIccSelection(stable,manual,configured,why));
    EXPECT_TRUE(configured);
    ASSERT_TRUE(saveIccSelection(stable,{},true,why));
    EXPECT_FALSE(loadIccSelection(stable,manual,configured,why));
    EXPECT_FALSE(configured); EXPECT_TRUE(why.empty());
    EXPECT_TRUE(std::filesystem::exists(manual));
    { std::ofstream bad(stable); bad << "broken"; }
    EXPECT_FALSE(loadIccSelection(stable,manual,configured,why));
    EXPECT_TRUE(configured); EXPECT_FALSE(why.empty());
}

TEST(IccProfile, InvalidOrMissingFilesLeaveCalibrationDisabled)
{
    base::file::TemporaryDirectory tmp(std::filesystem::temp_directory_path().string(), "cutefish-icc-");
    ASSERT_TRUE(tmp.isValid());
    const auto path = tmp.path() + "/profile.icc";
    std::string why;
    EXPECT_FALSE(loadIccProfile(path, why));
    EXPECT_TRUE(why.empty());
    const auto data = icctest::profile(true);
    { std::ofstream file(path, std::ios::binary); file.write(reinterpret_cast<const char*>(data.data()), data.size()); }
    ASSERT_TRUE(loadIccProfile(path, why)) << why;
    std::filesystem::create_symlink(path, path + ".link");
    EXPECT_FALSE(loadIccProfile(path + ".link", why));
    EXPECT_FALSE(why.empty());
    ASSERT_EQ(mkfifo((path + ".fifo").c_str(), 0600), 0);
    EXPECT_FALSE(loadIccProfile(path + ".fifo", why));
    std::filesystem::resize_file(path, 4u * 1024 * 1024 + 1u);
    EXPECT_FALSE(loadIccProfile(path, why));
}
}
}
