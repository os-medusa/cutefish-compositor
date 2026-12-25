// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "render/icc_profile.h"
#include "base/hash.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <atomic>
#include <memory>
#include <limits>
#include <type_traits>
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
using Bytes = std::span<const uint8_t>;
constexpr size_t maxCurveEntries = 65536;
constexpr size_t maxClutGrid = 65;

uint32_t u32(const uint8_t *p)
{
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
uint16_t u16(const uint8_t *p) { return uint16_t(p[0]) << 8 | p[1]; }
double fixed(const uint8_t *p) { return double(std::bit_cast<int32_t>(u32(p))) / 65536.; }
bool signature(Bytes data, size_t offset, std::string_view value)
{
    return offset <= data.size() && value.size() <= data.size() - offset
            && !std::memcmp(data.data() + offset, value.data(), value.size());
}
bool zero(Bytes data) { return std::all_of(data.begin(), data.end(), [](auto v) { return v == 0; }); }
bool paddedLength(Bytes data, size_t n)
{
    return n <= data.size() && data.size() - n <= 3 && zero(data.subspan(n));
}

// Declared curve data may be shared across tags or nested in a lutA/B type.
// Return its exact logical length without ever advancing beyond the range.
size_t curveLength(Bytes data)
{
    if (data.size() < 12 || !zero(data.subspan(4, 4)))
        return 0;
    if (signature(data, 0, "curv")) {
        const size_t count = u32(data.data() + 8);
        if (count > maxCurveEntries || count > (data.size() - 12) / 2)
            return 0;
        if (count == 1 && (u16(data.data() + 12) == 0 || u16(data.data() + 12) > 4096))
            return 0; // u8Fixed8 gamma.
        return 12 + count * 2;
    }
    if (signature(data, 0, "para")) {
        constexpr std::array<size_t, 5> params{1, 3, 4, 5, 7};
        const size_t type = u16(data.data() + 8);
        if (type >= params.size() || !zero(data.subspan(10, 2))
            || data.size() < 12 + params[type] * 4)
            return 0;
        const double gamma = fixed(data.data() + 12);
        if (gamma <= 0. || gamma > 16.)
            return 0;
        // Bounded conventional parameter curves only. Other interval
        // coefficients can be signed, but the scale a must be positive.
        for (size_t i = 1; i < params[type]; ++i) {
            const double x = fixed(data.data() + 12 + 4 * i);
            if (std::abs(x) > 32. || (i == 1 && x <= 0.))
                return 0;
        }
        return 12 + params[type] * 4;
    }
    return 0;
}

bool validCurveSet(Bytes data)
{
    for (int i = 0; i < 3; ++i) {
        const size_t n = curveLength(data);
        if (!n)
            return false;
        if (i == 2)
            return paddedLength(data, n);
        const size_t padded = (n + 3) & ~size_t(3);
        if (padded > data.size() || !zero(data.subspan(n, padded - n)))
            return false;
        data = data.subspan(padded);
    }
    return false;
}

bool boundedMatrix(Bytes data)
{
    if (data.size() % 4)
        return false;
    for (size_t pos=0; pos<data.size(); pos+=4)
        if (std::abs(fixed(data.data()+pos)) > 16.)
            return false;
    return true;
}

bool validLutType(Bytes data, bool output, unsigned version)
{
    if (data.size() < 12 || data[8] != 3 || data[9] != 3 || !zero(data.subspan(4, 4)))
        return false;
    const bool lut8 = signature(data, 0, "mft1");
    const bool lut16 = signature(data, 0, "mft2");
    if (lut8 || lut16) {
        const size_t header = lut8 ? 48 : 52;
        const size_t grid = data[10];
        if (data.size() < header || grid < 2 || grid > maxClutGrid || data[11] != 0
            || !boundedMatrix(data.subspan(12,36)))
            return false;
        const size_t in = lut8 ? 256 : u16(data.data() + 48);
        const size_t out = lut8 ? 256 : u16(data.data() + 50);
        if (in < 2 || out < 2 || in > 4096 || out > 4096)
            return false;
        // All operands have hard upper limits before multiplication.
        return paddedLength(data, header + 3 * (in + out + grid * grid * grid) * (lut8 ? 1 : 2));
    }
    if (version != 4 || data.size() < 32 || !zero(data.subspan(10, 2))
        || !signature(data, 0, output ? "mBA " : "mAB "))
        return false;
    // lutBtoA/lutAtoB: B curves required; support the complete A/CLUT/B
    // pipeline, optionally M curves + 3x3 matrix and three offsets.
    // Nested stages never overlap, point into the header or allocate by a
    // dimension outside the three known channels.
    enum Element { B, Matrix, M, Clut, A };
    std::array<size_t, 5> positions{};
    for (size_t i = 0; i < positions.size(); ++i) {
        positions[i] = u32(data.data() + 12 + 4 * i);
        if (positions[i] && (positions[i] < 32 || positions[i] % 4 || positions[i] >= data.size()))
            return false;
    }
    if (!positions[B] || !positions[Clut] || !positions[A] || bool(positions[Matrix]) != bool(positions[M]))
        return false;
    for (size_t i = 0; i < positions.size(); ++i) {
        const size_t start = positions[i];
        if (!start)
            continue;
        size_t end = data.size();
        for (size_t j = 0; j < positions.size(); ++j) {
            if (j != i && positions[j] == start)
                return false;
            if (positions[j] > start)
                end = std::min(end, positions[j]);
        }
        const auto section = data.subspan(start, end - start);
        if (i == Matrix) {
            if (section.size() != 48 || !boundedMatrix(section))
                return false;
        } else if (i == Clut) {
            if (section.size() < 20 || !zero(section.subspan(3, 13)) || !zero(section.subspan(17, 3))
                || (section[16] != 1 && section[16] != 2))
                return false;
            size_t points = 1;
            for (size_t d = 0; d < 3; ++d) {
                if (section[d] < 2 || section[d] > maxClutGrid)
                    return false;
                points *= section[d];
            }
            if (!paddedLength(section, 20 + 3 * points * section[16]))
                return false;
        } else if (!validCurveSet(section)) {
            return false;
        }
    }
    size_t first = data.size();
    for (size_t position : positions)
        if (position)
            first = std::min(first, position);
    return zero(data.subspan(32, first - 32));
}

struct ValidatedProfile {
    enum class Route { Matrix, Lut } route = Route::Matrix;
    std::vector<uint8_t> bytes;
};

std::optional<ValidatedProfile> validateProfile(Bytes file)
{
    if (file.size() < 132 || file.size() > maxProfileBytes || u32(file.data()) != file.size()
        || (file[8] != 2 && file[8] != 4) || !zero(file.subspan(10, 2))
        || !signature(file, 12, "mntrRGB ") || !signature(file, 36, "acsp")
        || (!signature(file, 20, "XYZ ") && !signature(file, 20, "Lab "))
        || u32(file.data() + 64) > 3
        || std::abs(fixed(file.data()+68)-0.9642) > .02
        || std::abs(fixed(file.data()+72)-1.) > .02
        || std::abs(fixed(file.data()+76)-0.8249) > .02)
        return std::nullopt;
    const size_t count = u32(file.data() + 128);
    if (!count || count > 128 || count > (file.size() - 132) / 12)
        return std::nullopt;
    struct Tag { std::string_view name; size_t index, pos, len; };
    std::vector<Tag> tags, consumed;
    std::array<bool, 7> found{};
    constexpr std::array<std::string_view, 7> matrixRequired = {
        "rXYZ", "gXYZ", "bXYZ", "wtpt", "rTRC", "gTRC", "bTRC"};
    bool hasLut = false, relativeOutput = false;
    for (size_t i = 0; i < count; ++i) {
        const size_t index = 132 + i * 12;
        const auto *ent = file.data() + index;
        const std::string_view name(reinterpret_cast<const char *>(ent), 4);
        const size_t pos = u32(ent + 4), len = u32(ent + 8);
        if (pos < 132 + 12 * count || pos % 4 || pos > file.size() || len < 8
            || len > file.size() - pos || name.starts_with("D2B") || name.starts_with("B2D")
            || name == "vcgt" || name == "cicp")
            return std::nullopt;
        for (const auto &other : tags) {
            if (other.name == name
                || (pos < other.pos + other.len && other.pos < pos + len
                    && (pos != other.pos || len != other.len)))
                return std::nullopt; // Exact shared payloads (linked tags) are allowed.
        }
        const Tag t{name, index, pos, len};
        tags.push_back(t);
        const auto data = file.subspan(pos, len);
        if (name.starts_with("A2B") || name.starts_with("B2A")) {
            if (name.back() < '0' || name.back() > '2'
                || !validLutType(data, name.starts_with("B2A"), file[8]))
                return std::nullopt;
            hasLut = true;
            relativeOutput |= name == "B2A1";
            consumed.push_back(t);
            continue;
        }
        const auto idx = std::find(matrixRequired.begin(), matrixRequired.end(), name) - matrixRequired.begin();
        if (idx != int(matrixRequired.size())) {
            if (idx < 4) {
                if (len != 20 || !signature(data, 0, "XYZ ") || !zero(data.subspan(4, 4)))
                    return std::nullopt;
            } else {
                const size_t length = curveLength(data);
                if (!length || !paddedLength(data, length))
                    return std::nullopt;
            }
            found[idx] = true;
        } else if (name == "chad") {
            if (len != 44 || !signature(data, 0, "sf32") || !zero(data.subspan(4, 4)))
                return std::nullopt;
            std::array<double,9> m{};
            for (size_t j=0; j<m.size(); ++j) {
                m[j]=fixed(data.data()+8+4*j);
                if (std::abs(m[j]) > 16.)
                    return std::nullopt;
            }
            const double det = m[0]*(m[4]*m[8]-m[5]*m[7])
                    - m[1]*(m[3]*m[8]-m[5]*m[6]) + m[2]*(m[3]*m[7]-m[4]*m[6]);
            if (std::abs(det) < 1e-8)
                return std::nullopt;
        } else if (name == "bkpt" || name == "lumi") {
            if (len != 20 || !signature(data, 0, "XYZ ") || !zero(data.subspan(4, 4)))
                return std::nullopt;
        } else {
            continue; // Human-readable metadata and unused tags are not parsed by LittleCMS.
        }
        consumed.push_back(t);
    }
    if (!found[3] || (hasLut ? !relativeOutput
                            : (!signature(file, 20, "XYZ ")
                               || !std::all_of(found.begin(), found.end(), [](bool v) { return v; }))))
        return std::nullopt; // No fallback to perceptual B2A0 or a partial matrix.
    // LittleCMS lazily parses tags. Give it only the already validated tags
    // needed for the chosen conversion, without exposing arbitrary metadata
    // types to its parser. Offsets and shared payload positions stay unchanged.
    // Save and reload still use the original, validated profile bytes.
    // For a LUT route remove matrix/TRC tags so LittleCMS cannot accidentally
    // fall back to a matrix when a malformed B2A1 could not be instantiated.
    if (hasLut) {
        std::erase_if(consumed, [&](const Tag &t) {
            return t.name != "wtpt" && std::find(matrixRequired.begin(), matrixRequired.end(), t.name)
                    != matrixRequired.end();
        });
    }
    ValidatedProfile result{hasLut ? ValidatedProfile::Route::Lut : ValidatedProfile::Route::Matrix,
                            {file.begin(), file.end()}};
    std::fill_n(result.bytes.begin() + 132, 12 * count, 0);
    for (size_t i = 0; i < consumed.size(); ++i)
        std::copy_n(file.begin() + consumed[i].index, 12, result.bytes.begin() + 132 + i * 12);
    const auto n = static_cast<uint32_t>(consumed.size());
    for (int i = 0; i < 4; ++i) result.bytes[128 + i] = uint8_t(n >> ((3 - i) * 8));
    return result;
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
    why = "Unsupported or invalid SDR RGB display profile (relative colorimetric path required)";
    auto checked = validateProfile(file);
    if (!checked)
        return std::nullopt;
    // Never install a process-global LittleCMS error handler or plugins.
    // This context is private to a single bounded transform (including worker
    // jobs); errors are returned as a path-free rejection.
    bool lcmsError = false;
    using Context = std::unique_ptr<std::remove_pointer_t<cmsContext>, decltype(&cmsDeleteContext)>;
    Context context(cmsCreateContext(nullptr, &lcmsError), cmsDeleteContext);
    if (!context)
        return std::nullopt;
    cmsSetLogErrorHandlerTHR(context.get(), [](cmsContext ctx, cmsUInt32Number, const char *) {
        if (auto *flag = static_cast<bool *>(cmsGetContextUserData(ctx)))
            *flag = true;
    });
    using Profile = std::unique_ptr<void, decltype(&cmsCloseProfile)>;
    Profile dest(cmsOpenProfileFromMemTHR(context.get(), checked->bytes.data(),
                  static_cast<cmsUInt32Number>(checked->bytes.size())), cmsCloseProfile);
    if (!dest || cmsGetDeviceClass(dest.get()) != cmsSigDisplayClass
        || cmsGetColorSpace(dest.get()) != cmsSigRgbData
        || (cmsGetPCS(dest.get()) != cmsSigXYZData && cmsGetPCS(dest.get()) != cmsSigLabData)
        || !cmsIsIntentSupported(dest.get(), INTENT_RELATIVE_COLORIMETRIC, LCMS_USED_AS_OUTPUT))
        return std::nullopt;
    const auto *white = static_cast<const cmsCIEXYZ *>(cmsReadTag(dest.get(), cmsSigMediaWhitePointTag));
    if (!white || !std::isfinite(white->X) || !std::isfinite(white->Y) || !std::isfinite(white->Z)
        || white->X <= 0 || white->Y <= 0 || white->Z <= 0
        || white->X > 4 || white->Y > 4 || white->Z > 4)
        return std::nullopt;
    if (checked->route == ValidatedProfile::Route::Matrix) {
        if (!cmsIsMatrixShaper(dest.get()))
            return std::nullopt;
        // Reject degenerate color spaces rather than treating an unusable
        // inverse matrix as a valid display conversion.
        std::array<const cmsCIEXYZ *, 3> xyz{};
        constexpr std::array colorants = {cmsSigRedColorantTag, cmsSigGreenColorantTag,
                                          cmsSigBlueColorantTag};
        for (size_t i = 0; i < xyz.size(); ++i) {
            xyz[i] = static_cast<const cmsCIEXYZ *>(cmsReadTag(dest.get(), colorants[i]));
            if (!xyz[i])
                return std::nullopt;
            for (double component : {xyz[i]->X, xyz[i]->Y, xyz[i]->Z})
                if (!std::isfinite(component) || std::abs(component) > 4.)
                    return std::nullopt;
        }
        const auto &r = *xyz[0], &g = *xyz[1], &b = *xyz[2];
        const double det = r.X * (g.Y*b.Z - g.Z*b.Y) - g.X * (r.Y*b.Z - r.Z*b.Y)
                         + b.X * (r.Y*g.Z - r.Z*g.Y);
        if (std::abs(det) < 1e-8)
            return std::nullopt;
        for (const auto tag : {cmsSigRedTRCTag, cmsSigGreenTRCTag, cmsSigBlueTRCTag}) {
            const auto *curve = static_cast<const cmsToneCurve *>(cmsReadTag(dest.get(), tag));
            if (!curve || !cmsIsToneCurveMonotonic(curve) || cmsIsToneCurveDescending(curve))
                return std::nullopt;
            const float black = cmsEvalToneCurveFloat(curve, 0), white = cmsEvalToneCurveFloat(curve, 1);
            if (!std::isfinite(black) || !std::isfinite(white) || white - black < 0.1f)
                return std::nullopt;
        }
    } else {
        constexpr std::array allowed{cmsSigCurveSetElemType, cmsSigMatrixElemType,
                                     cmsSigCLutElemType, cmsSigIdentityElemType};
        // Force parsing of every retained transform, not only the selected
        // one; then require a genuine 3D relative-colorimetric output LUT.
        for (const auto tag : {cmsSigAToB0Tag, cmsSigAToB1Tag, cmsSigAToB2Tag,
                              cmsSigBToA0Tag, cmsSigBToA1Tag, cmsSigBToA2Tag}) {
            if (!cmsIsTag(dest.get(), tag))
                continue;
            const auto *pipeline = static_cast<const cmsPipeline *>(cmsReadTag(dest.get(), tag));
            if (!pipeline || cmsPipelineInputChannels(pipeline) != 3 || cmsPipelineOutputChannels(pipeline) != 3
                || cmsPipelineStageCount(pipeline) > 5)
                return std::nullopt;
            size_t cluts = 0;
            for (const auto *stage = cmsPipelineGetPtrToFirstStage(pipeline); stage; stage = cmsStageNext(stage)) {
                const auto type = cmsStageType(stage);
                if (cmsStageInputChannels(stage) != 3 || cmsStageOutputChannels(stage) != 3
                    || std::find(allowed.begin(), allowed.end(), type) == allowed.end())
                    return std::nullopt;
                cluts += type == cmsSigCLutElemType;
            }
            if (cluts != 1)
                return std::nullopt;
        }
    }
    Profile src(cmsCreate_sRGBProfileTHR(context.get()), cmsCloseProfile);
    if (!src || lcmsError)
        return std::nullopt;
    using Transform = std::unique_ptr<void, decltype(&cmsDeleteTransform)>;
    Transform transform(cmsCreateTransformTHR(context.get(), src.get(), TYPE_RGB_16, dest.get(), TYPE_RGB_FLT,
                        INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE | cmsFLAGS_NOCACHE), cmsDeleteTransform);
    if (!transform || lcmsError)
        return std::nullopt;
    constexpr int n = IccLut::edge;
    IccLut result;
    result.rgb.resize(IccLut::bytes);
    std::array<uint16_t, n * 3> row;
    std::array<float, n * 3> converted;
    std::array<uint8_t,3> minimum{255,255,255}, maximum{};
    const auto code = [](int value) { return uint16_t((value * 65535 + (n-1)/2) / (n-1)); };
    for (int g = 0; g < n; ++g) {
        for (int b = 0; b < n; ++b) {
            for (int r = 0; r < n; ++r) {
                row[3*r] = code(r);
                row[3*r+1] = code(g);
                row[3*r+2] = code(b);
            }
            converted.fill(std::numeric_limits<float>::quiet_NaN());
            cmsDoTransform(transform.get(), row.data(), converted.data(), n);
            if (lcmsError)
                return std::nullopt;
            for (size_t i = 0; i < converted.size(); ++i) {
                if (!std::isfinite(converted[i]))
                    return std::nullopt;
                // Relative-colorimetric RGB has a bounded display encoding.
                // A finite, out-of-gamut float is clipped, never cast to an
                // integer before checking its range.
                const auto value = uint8_t(std::lround(std::clamp(converted[i], 0.f, 1.f) * 255.f));
                result.rgb[(g*n+b)*n*3 + i] = value;
                minimum[i%3] = std::min(minimum[i%3], value);
                maximum[i%3] = std::max(maximum[i%3], value);
            }
        }
    }
    // A constant device channel (including an accidental all-black library
    // result) is not a usable measured three-channel display transform.
    for (size_t c=0; c<3; ++c)
        if (minimum[c] == maximum[c])
            return std::nullopt;
    why.clear();
    return result;
#endif
}

} // namespace cutefish::render
