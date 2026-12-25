// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "render/icc_profile.h"
#include "base/hash.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <atomic>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#ifdef CUTEFISH_HAVE_LCMS2
#include <lcms2.h>
#endif

namespace cutefish::render {
namespace {
constexpr size_t maxProfileBytes = 4 * 1024 * 1024;
struct Fd {
    int value;
    ~Fd() { if (value >= 0) close(value); }
};

#ifdef CUTEFISH_HAVE_LCMS2
uint32_t u32(const uint8_t *p)
{
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

bool validMatrixProfile(std::span<const uint8_t> file)
{
    if (file.size() < 132 || file.size() > maxProfileBytes || u32(file.data()) != file.size()
        || (file[8] != 2 && file[8] != 4)
        || std::memcmp(file.data() + 12, "mntrRGB XYZ ", 12) != 0
        || std::memcmp(file.data() + 36, "acsp", 4) != 0)
        return false;
    const size_t count = u32(file.data() + 128);
    if (!count || count > 128 || count > (file.size() - 132) / 12)
        return false;
    // Only the bounded matrix/shaper route. A LUT profile, calibration table,
    // or HDR transfer must not be presented as a successfully applied profile.
    std::array<bool, 7> found{};
    constexpr std::array<std::string_view, 7> required = {
        "rXYZ", "gXYZ", "bXYZ", "wtpt", "rTRC", "gTRC", "bTRC"};
    for (size_t i = 0; i < count; ++i) {
        const auto *ent = file.data() + 132 + i * 12;
        const std::string_view name(reinterpret_cast<const char *>(ent), 4);
        const size_t pos = u32(ent + 4), len = u32(ent + 8);
        if (pos < 132 + 12 * count || pos % 4 || pos > file.size() || len < 8
            || len > file.size() - pos || name.starts_with("A2B") || name.starts_with("B2A")
            || name.starts_with("D2B") || name.starts_with("B2D") || name == "vcgt"
            || name == "cicp")
            return false;
        const auto idx = std::find(required.begin(), required.end(), name) - required.begin();
        if (idx == int(required.size()))
            continue;
        if (found[idx])
            return false;
        found[idx] = true;
        const auto *tag = file.data() + pos;
        if (idx < 4) {
            if (len != 20 || std::memcmp(tag, "XYZ ", 4))
                return false;
        } else if (len >= 12 && !std::memcmp(tag, "curv", 4)) {
            const size_t n = u32(tag + 8);
            if (n > 65536 || n > (len - 12) / 2)
                return false;
        } else if (len >= 12 && !std::memcmp(tag, "para", 4)) {
            constexpr int params[] = {1, 3, 4, 5, 7};
            const unsigned type = unsigned(tag[8]) << 8 | tag[9];
            if (type > 4 || len < 12 + unsigned(params[type]) * 4)
                return false;
        } else {
            return false;
        }
    }
    return std::all_of(found.begin(), found.end(), [](bool v) { return v; });
}
#endif
} // namespace

std::string iccProfilePath(const std::string &dir, std::string_view connector, std::string_view key)
{
    const auto ascii = [](char ch) { return (ch >= 'a' && ch <= 'z')
            || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_'; };
    const auto hex = [](char ch) { return (ch >= 'a' && ch <= 'f') || (ch >= '0' && ch <= '9'); };
    if (dir.empty() || dir.front() != '/' || connector.empty() || connector.size() > 80
        || !std::all_of(connector.begin(), connector.end(), ascii)
        || key.size() != 64 || !std::all_of(key.begin(), key.end(), hex))
        return {};
    return dir + "/color-profiles/" + std::string(connector) + '-' + std::string(key) + ".icc";
}

std::string iccSelectionPath(const std::string &dir, std::string_view device,
                             std::string_view port, std::string_view key)
{
    // The literal PCI/platform sysfs path is never exported; NUL separates
    // components without producing a path that can be interpreted by the OS.
    if (iccProfilePath(dir, "display", key).empty() || device.empty() || port.empty()
        || device.starts_with("/dev/") || device.size() > 4096 || port.size() > 512
        || device.find('\0') != device.npos || port.find('\0') != port.npos)
        return {};
    const std::string identity = std::string(device) + '\0' + std::string(port);
    return dir + "/color-profiles/" + std::string(key) + "-" + base::CryptographicHash::hashHex(
            identity, base::CryptographicHash::Algorithm::Sha256) + ".selection";
}

bool iccCompilerAvailable()
{
#ifdef CUTEFISH_HAVE_LCMS2
    return true;
#else
    return false;
#endif
}

std::optional<std::vector<uint8_t>> snapshotIccFd(int fd, std::string &why)
{
    struct stat st{};
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 132
        || static_cast<uint64_t>(st.st_size) > maxProfileBytes) {
        why = "Profile must be a regular ICC file of at most 4 MiB";
        return std::nullopt;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(st.st_size));
    for (size_t pos = 0; pos < bytes.size();) {
        const ssize_t n = pread(fd, bytes.data() + pos, bytes.size() - pos, off_t(pos));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) { why = "Profile snapshot failed"; return std::nullopt; }
        pos += size_t(n);
    }
    why.clear();
    return bytes;
}

bool persistIccProfile(const std::string &path, std::span<const uint8_t> data, std::string &why)
{
    namespace fs = std::filesystem;
    why = "Could not save the display profile";
    if (path.empty() || data.size() > maxProfileBytes)
        return false;
    const fs::path target(path), parent = target.parent_path();
    const std::string name = target.filename().string();
    std::error_code ec;
    fs::create_directories(parent.parent_path(), ec);
    if (ec || (mkdir(parent.c_str(), 0700) < 0 && errno != EEXIST))
        return false;
    Fd dir{open(parent.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY)};
    struct stat st{};
    if (dir.value < 0 || fstat(dir.value, &st) < 0 || st.st_uid != geteuid() || (st.st_mode & 0022))
        return false;
    if (fstatat(dir.value, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid())
            return false;
    } else if (errno != ENOENT) {
        return false;
    }
    if (data.empty()) {
        if (unlinkat(dir.value, name.c_str(), 0) < 0 && errno != ENOENT)
            return false;
    } else {
        static std::atomic<uint64_t> sequence{0};
        const auto tmp = ".icc-pending-" + std::to_string(getpid()) + "-" + std::to_string(++sequence);
        Fd out{openat(dir.value, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
        if (out.value < 0)
            return false;
        struct Cleanup {
            int d; const std::string &n; bool armed = true;
            ~Cleanup() { if (armed) unlinkat(d, n.c_str(), 0); }
        } cleanup{dir.value, tmp};
        for (size_t pos = 0; pos < data.size();) {
            const ssize_t n = write(out.value, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return false;
            pos += size_t(n);
        }
        if (fsync(out.value) < 0 || renameat(dir.value, tmp.c_str(), dir.value, name.c_str()) < 0)
            return false;
        cleanup.armed = false;
    }
    // A successful rename/unlink is the visibility commit point: never report
    // a failed switch after the pathname already changed.
    (void)fsync(dir.value);
    why.clear();
    return true;
}

std::optional<IccLut> loadIccProfile(const std::string &path, std::string &why)
{
    why.clear();
    if (path.empty())
        return std::nullopt;
    Fd fd {open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (fd.value < 0) {
        if (errno != ENOENT)
            why = "cannot open configured profile";
        return std::nullopt;
    }
    auto bytes = snapshotIccFd(fd.value, why);
    return bytes ? compileIccProfile(*bytes, why) : std::nullopt;
}

bool saveIccSelection(const std::string &path, std::span<const uint8_t> bytes, bool clear,
                      std::string &why)
{
    constexpr std::array<uint8_t, 4> off{'o','f','f','\n'};
    if (!clear && bytes.empty()) { why = "No staged profile"; return false; }
    return persistIccProfile(path, clear ? std::span<const uint8_t>(off) : bytes, why);
}

std::optional<IccLut> loadIccSelection(const std::string &selection, const std::string &manual,
                                       bool &configured, std::string &why)
{
    why.clear();
    configured = false;
    if (!selection.empty()) {
        Fd fd{open(selection.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
        if (fd.value >= 0) {
            struct stat st{};
            char marker[4]{};
            if (fstat(fd.value, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 4
                && pread(fd.value, marker, 4, 0) == 4 && !std::memcmp(marker, "off\n", 4))
                return std::nullopt;
            configured = true;
            auto bytes = snapshotIccFd(fd.value, why);
            return bytes ? compileIccProfile(*bytes, why) : std::nullopt;
        }
        if (errno != ENOENT) {
            configured = true;
            why = "Cannot open saved display profile selection";
            return std::nullopt;
        }
    }
    auto lut = loadIccProfile(manual, why);
    configured = lut.has_value() || !why.empty();
    return lut;
}

std::optional<IccLut> compileIccProfile(std::span<const uint8_t> file, std::string &why)
{
#ifndef CUTEFISH_HAVE_LCMS2
    (void)file;
    why = "built without LittleCMS2";
    return std::nullopt;
#else
    why = "unsupported or invalid SDR RGB matrix/TRC display profile";
    if (!validMatrixProfile(file))
        return std::nullopt;
    using Profile = std::unique_ptr<void, decltype(&cmsCloseProfile)>;
    Profile dest(cmsOpenProfileFromMem(file.data(), static_cast<cmsUInt32Number>(file.size())), cmsCloseProfile);
    if (!dest || !cmsIsMatrixShaper(dest.get()))
        return std::nullopt;
    // Reject degenerate color spaces rather than treating an unusable inverse
    // matrix as a valid display conversion.
    std::array<const cmsCIEXYZ *, 4> xyz{};
    constexpr std::array colorants = {cmsSigRedColorantTag, cmsSigGreenColorantTag,
                                      cmsSigBlueColorantTag, cmsSigMediaWhitePointTag};
    for (size_t i = 0; i < xyz.size(); ++i) {
        xyz[i] = static_cast<const cmsCIEXYZ *>(cmsReadTag(dest.get(), colorants[i]));
        if (!xyz[i])
            return std::nullopt;
        for (double component : {xyz[i]->X, xyz[i]->Y, xyz[i]->Z})
            if (!std::isfinite(component) || std::abs(component) > 4.)
                return std::nullopt;
    }
    const auto &r = *xyz[0], &g = *xyz[1], &b = *xyz[2], &w = *xyz[3];
    const double det = r.X * (g.Y*b.Z - g.Z*b.Y) - g.X * (r.Y*b.Z - r.Z*b.Y)
                       + b.X * (r.Y*g.Z - r.Z*g.Y);
    if (std::abs(det) < 1e-8 || w.X <= 0 || w.Y <= 0 || w.Z <= 0)
        return std::nullopt;
    for (const auto tag : {cmsSigRedTRCTag, cmsSigGreenTRCTag, cmsSigBlueTRCTag}) {
        const auto *curve = static_cast<const cmsToneCurve *>(cmsReadTag(dest.get(), tag));
        if (!curve || !cmsIsToneCurveMonotonic(curve) || cmsIsToneCurveDescending(curve))
            return std::nullopt;
        const float black = cmsEvalToneCurveFloat(curve, 0), white = cmsEvalToneCurveFloat(curve, 1);
        if (!std::isfinite(black) || !std::isfinite(white) || white - black < 0.1f)
            return std::nullopt;
    }
    Profile src(cmsCreate_sRGBProfile(), cmsCloseProfile);
    if (!src)
        return std::nullopt;
    using Transform = std::unique_ptr<void, decltype(&cmsDeleteTransform)>;
    Transform transform(cmsCreateTransform(src.get(), TYPE_RGB_16, dest.get(), TYPE_RGB_8,
                                            INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE),
                        cmsDeleteTransform);
    if (!transform)
        return std::nullopt;
    constexpr int n = IccLut::edge;
    IccLut result;
    result.rgb.resize(IccLut::bytes);
    std::array<uint16_t, n * 3> row;
    const auto code = [](int value) { return uint16_t((value * 65535 + (n-1)/2) / (n-1)); };
    for (int g = 0; g < n; ++g) {
        for (int b = 0; b < n; ++b) {
            for (int r = 0; r < n; ++r) {
                row[3*r] = code(r);
                row[3*r+1] = code(g);
                row[3*r+2] = code(b);
            }
            cmsDoTransform(transform.get(), row.data(), result.rgb.data() + (g*n+b)*n*3, n);
        }
    }
    why.clear();
    return result;
#endif
}

} // namespace cutefish::render
