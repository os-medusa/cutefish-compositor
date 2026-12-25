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

TEST(IccProfile, RelativeColorimetricLutsSupportBothPcsAndCrossChannelMixing)
{
    using Encoding = icctest::LutEncoding;
    for (const auto encoding : {Encoding::V2Lut8, Encoding::V2Lut16, Encoding::V4LutBtoA, Encoding::V4LutBtoAMatrix8}) {
        for (bool lab : {false,true}) {
            SCOPED_TRACE(int(encoding)*2+lab);
            const auto profile = icctest::lutProfile(encoding,lab);
            ASSERT_FALSE(profile.empty());
            const auto b0=icctest::tagEntry(profile,"B2A0"), b1=icctest::tagEntry(profile,"B2A1");
            ASSERT_GE(b0,132u); ASSERT_GE(b1,132u);
            EXPECT_EQ(icctest::read32(profile.data()+b0+4),icctest::read32(profile.data()+b1+4));
            std::string why;
            const auto lut = compileIccProfile(profile,why);
            ASSERT_TRUE(lut) << why;
            const auto swap = compileIccProfile(icctest::lutProfile(encoding,lab,true),why);
            ASSERT_TRUE(swap) << why;
            auto src = cmsCreate_sRGBProfile();
            auto dst = cmsOpenProfileFromMem(profile.data(),profile.size());
            ASSERT_TRUE(src && dst);
            ASSERT_FALSE(cmsIsMatrixShaper(dst)); // No matrix/TRC fallback exists.
            auto transform = cmsCreateTransform(src,TYPE_RGB_16,dst,TYPE_RGB_8,
                    INTENT_RELATIVE_COLORIMETRIC,cmsFLAGS_NOOPTIMIZE);
            ASSERT_TRUE(transform);
            constexpr int n=IccLut::edge;
            size_t distinct=0;
            // The direct LittleCMS 8-bit reference is independent of the
            // production atlas builder, tag sanitizer and floating conversion.
            for (const std::array<int,3> coord : {std::array{0,0,0},
                    std::array{4,28,16},std::array{32,8,20},std::array{16,16,16},
                    std::array{23,19,7},std::array{32,32,32}}) {
                const auto code=[](int v){return uint16_t((v*65535+16)/32);};
                const std::array<uint16_t,3> in{code(coord[0]),code(coord[1]),code(coord[2])};
                std::array<uint8_t,3> expected{};
                cmsDoTransform(transform,in.data(),expected.data(),1);
                const auto ix=3*((coord[1]*n+coord[2])*n+coord[0]);
                for (int c=0;c<3;++c) EXPECT_NEAR(lut->rgb[ix+c],expected[c],1);
                EXPECT_NEAR(swap->rgb[ix],lut->rgb[ix+2],1);
                EXPECT_NEAR(swap->rgb[ix+1],lut->rgb[ix+1],1);
                EXPECT_NEAR(swap->rgb[ix+2],lut->rgb[ix],1);
                distinct += lut->rgb[ix]!=lut->rgb[ix+2];
            }
            EXPECT_GE(distinct,2u);
            cmsDeleteTransform(transform); cmsCloseProfile(dst); cmsCloseProfile(src);
        }
    }
}

TEST(IccProfile, LutDoesNotFallBackToAnotherIntentOrAcceptUnsupportedProfiles)
{
    using Encoding=icctest::LutEncoding;
    std::string why;
    auto valid=icctest::lutProfile(Encoding::V4LutBtoA,true);
    ASSERT_TRUE(compileIccProfile(valid,why)) << why;
    EXPECT_FALSE(compileIccProfile(icctest::lutProfile(Encoding::V4LutBtoA,true,false,false),why));
    EXPECT_FALSE(compileIccProfile(icctest::lutProfile(Encoding::V4LutBtoA,true,false,true,true),why));
    for (size_t i:{12u,16u,20u}) {
        auto wrong=valid;
        const char *replacement=i==12?"link":i==16?"CMYK":"RGB ";
        std::copy_n(replacement,4,wrong.begin()+i);
        EXPECT_FALSE(compileIccProfile(wrong,why));
    }
}

TEST(IccProfile, HybridLutProfileNeverReplacesBrokenRelativePathWithItsMatrix)
{
    using Encoding=icctest::LutEncoding;
    std::string why;
    auto bytes=icctest::lutProfile(Encoding::V4LutBtoA,false,false,true,false,true);
    ASSERT_FALSE(bytes.empty());
    auto parsed=cmsOpenProfileFromMem(bytes.data(),bytes.size());
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(cmsIsTag(parsed,cmsSigRedColorantTag));
    EXPECT_TRUE(cmsIsTag(parsed,cmsSigBToA1Tag));
    cmsCloseProfile(parsed);
    const auto converted=compileIccProfile(bytes,why);
    ASSERT_TRUE(converted) << why;
    // This deliberately non-identity B2A1 must win, not the embedded sRGB matrix.
    const auto matrix=compileIccProfile(icctest::profile(false),why);
    ASSERT_TRUE(matrix);
    EXPECT_NE(converted->rgb,matrix->rgb);
    const size_t tag=icctest::tagEntry(bytes,"B2A1");
    ASSERT_GE(tag,132u);
    const size_t pos=icctest::read32(bytes.data()+tag+4);
    bytes[pos+8]=4;
    EXPECT_FALSE(compileIccProfile(bytes,why));
    EXPECT_FALSE(compileIccProfile(icctest::lutProfile(Encoding::V4LutBtoA,
                    false,false,false,false,true),why));
}

TEST(IccProfile, LutTagAndNestedElementBoundsRejectBeforeParsing)
{
    std::string why;
    using Encoding=icctest::LutEncoding;
    const auto valid=icctest::lutProfile(Encoding::V4LutBtoA,true);
    const size_t entry=icctest::tagEntry(valid,"B2A1");
    ASSERT_GE(entry,132u);
    const size_t lut=icctest::read32(valid.data()+entry+4);
    const size_t clut=lut+icctest::read32(valid.data()+lut+24);
    const size_t curve=lut+icctest::read32(valid.data()+lut+12);
    const size_t rel=icctest::read32(valid.data()+lut+24);
    for (const auto [offset,value] : {std::pair{lut+8,4u}, std::pair{clut,255u},
                 std::pair{clut+3,2u}, std::pair{clut+16,4u}, std::pair{curve+8,255u}}) {
        auto bad=valid; bad[offset]=uint8_t(value);
        EXPECT_FALSE(compileIccProfile(bad,why)) << offset;
    }
    for (auto offset: {uint32_t(12),uint32_t(rel),uint32_t(0xfffffffc)}) {
        auto bad=valid; icctest::write32(bad,lut+12,offset);
        EXPECT_FALSE(compileIccProfile(bad,why));
    }
    auto bad=valid;
    icctest::write32(bad,entry+8,icctest::read32(valid.data()+entry+8)-20);
    EXPECT_FALSE(compileIccProfile(bad,why));
    bad=valid;
    auto clutSize=3u*bad[clut]*bad[clut+1]*bad[clut+2]*bad[clut+16];
    std::fill_n(bad.begin()+clut+20,clutSize,0); // Structurally valid, but no display variation.
    EXPECT_FALSE(compileIccProfile(bad,why));
    bad=valid;
    const size_t wtpt=icctest::tagEntry(valid,"wtpt");
    ASSERT_GE(wtpt,132u);
    icctest::write32(bad,wtpt+4,lut+4); // partial overlap, not linked tag
    EXPECT_FALSE(compileIccProfile(bad,why));
    bad=valid;
    std::copy_n("B2A1",4,bad.begin()+wtpt); // duplicate signature
    EXPECT_FALSE(compileIccProfile(bad,why));
    bad=icctest::lutProfile(Encoding::V2Lut16,false);
    const size_t v2=icctest::read32(bad.data()+icctest::tagEntry(bad,"B2A1")+4);
    bad[v2+48]=255; // Declares an impossible input table.
    EXPECT_FALSE(compileIccProfile(bad,why));
    bad=icctest::lutProfile(Encoding::V4LutBtoAMatrix8,false);
    const auto v4=icctest::read32(bad.data()+icctest::tagEntry(bad,"B2A1")+4);
    const auto matrix=v4+icctest::read32(bad.data()+v4+16);
    icctest::write32(bad,matrix,0x7fffffff);
    EXPECT_FALSE(compileIccProfile(bad,why));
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
