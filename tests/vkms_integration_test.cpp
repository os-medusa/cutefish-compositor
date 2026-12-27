// SPDX-License-Identifier: BSD-3-Clause
//
// Standalone opt-in native DRM smoke test. Never open a real GPU for modesets.
// VKMS exercises actual DRM ioctls, not panel or variable-refresh behavior.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "backend/drm/drm_commit_coordinator.h"
#include "backend/drm/drm_device.h"
#include "backend/drm/drm_flip_timestamp.h"
#include "backend/drm/drm_framebuffer.h"
#include "backend/drm/drm_plane.h"
#include "backend/drm/scanout_controller.h"
#include "core/scoped_fd.h"
#include "scene/surface_node.h"

using namespace cutefish;
using namespace cutefish::backend;
using namespace std::chrono_literals;

namespace {

struct Unavailable : std::runtime_error { using std::runtime_error::runtime_error; };

void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

template <typename T, void (*Free)(T *)>
using DrmPtr = std::unique_ptr<T, decltype(Free)>;

struct Route {
    ScanoutController::Config config;
    drmModeModeInfo mode {};
    uint32_t primary = 0;
};

// Re-enumerate the actual CRTC, formats, properties and modifier blob. Never
// assume a particular VKMS kernel exposes the same cursor or overlay planes.
Route discover(int fd, bool testOwned)
{
    DrmPtr<drmModeRes, drmModeFreeResources> resources(drmModeGetResources(fd), drmModeFreeResources);
    if (!resources)
        throw Unavailable("no KMS resources on VKMS");
    Route route;
    for (int i = 0; i < resources->count_connectors && !route.config.connectorId; ++i) {
        DrmPtr<drmModeConnector, drmModeFreeConnector> connector(
                drmModeGetConnector(fd, resources->connectors[i]), drmModeFreeConnector);
        if (!connector || connector->connection != DRM_MODE_CONNECTED || connector->count_modes <= 0)
            continue;
        uint32_t crtcs = 0;
        for (int j = 0; j < connector->count_encoders; ++j) {
            DrmPtr<drmModeEncoder, drmModeFreeEncoder> encoder(
                    drmModeGetEncoder(fd, connector->encoders[j]), drmModeFreeEncoder);
            if (encoder)
                crtcs |= encoder->possible_crtcs;
        }
        for (int j = 0; j < resources->count_crtcs && j < 32; ++j) {
            if (!(crtcs & (1u << j)))
                continue;
            const auto crtcId = resources->crtcs[j];
            const auto properties = DrmPropertyMap::fromObject(fd, crtcId, DRM_MODE_OBJECT_CRTC);
            // Only the newly test-created VKMS card may start with a kernel
            // fbdev console. Never take an existing active virtual device.
            if (!properties.id("ACTIVE") || (!testOwned && properties.value("ACTIVE")) || !properties.id("MODE_ID"))
                continue;
            const auto *first = connector->modes;
            const auto *end = first + connector->count_modes;
            const auto usable = [](const drmModeModeInfo &mode) {
                return mode.clock > 0 && mode.hdisplay >= 64 && mode.vdisplay >= 64
                        && mode.hdisplay <= 1920 && mode.vdisplay <= 1080
                        && !(mode.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN));
            };
            // A conservative 1024x768-ish mode is enough to exercise KMS.
            const auto *mode = std::find_if(first, end, [&](const auto &candidate) {
                return usable(candidate) && candidate.hdisplay == 1024 && candidate.vdisplay == 768;
            });
            if (mode == end)
                mode = std::find_if(first, end, usable);
            if (mode == end)
                continue;
            route.mode = *mode;
            route.config.crtcId = crtcId;
            route.config.crtcIndex = j;
            route.config.crtcProperties = properties;
            route.config.connectorId = connector->connector_id;
            route.config.connectorProperties = DrmPropertyMap::fromObject(fd,
                    connector->connector_id, DRM_MODE_OBJECT_CONNECTOR);
            route.config.modeSize = {int(mode->hdisplay), int(mode->vdisplay)};
            break;
        }
    }
    const auto attachedCrtc = route.config.connectorProperties.value("CRTC_ID");
    if (!route.config.crtcId || !route.config.connectorProperties.id("CRTC_ID")
        || (attachedCrtc && (!testOwned || attachedCrtc != route.config.crtcId)))
        throw Unavailable("no safe connected VKMS output with a usable mode");

    DrmPtr<drmModePlaneRes, drmModeFreePlaneResources> planes(
            drmModeGetPlaneResources(fd), drmModeFreePlaneResources);
    if (!planes)
        throw Unavailable("no universal planes on VKMS");
    for (uint32_t i = 0; i < planes->count_planes; ++i) {
        DrmPtr<drmModePlane, drmModeFreePlane> plane(drmModeGetPlane(fd, planes->planes[i]), drmModeFreePlane);
        if (!plane || !(plane->possible_crtcs & (1u << route.config.crtcIndex)))
            continue;
        DrmPlane info;
        info.id = plane->plane_id;
        info.possibleCrtcs = plane->possible_crtcs;
        info.properties = DrmPropertyMap::fromObject(fd, info.id, DRM_MODE_OBJECT_PLANE);
        if (!info.properties.missing(DrmPlane::requiredProperties()).empty()) {
            if (plane->crtc_id || plane->fb_id)
                throw Unavailable("VKMS has an active plane without complete properties");
            continue;
        }
        const auto crtc = info.properties.value("CRTC_ID");
        const auto fb = info.properties.value("FB_ID");
        if ((crtc || fb) && (!testOwned || crtc != route.config.crtcId || !fb))
            throw Unavailable("VKMS has an inherited/foreign active plane; refusing to take it");
        info.type = uint32_t(info.properties.value("type"));
        for (uint32_t j = 0; j < plane->count_formats; ++j)
            info.formats.emplace(plane->formats[j], std::vector<uint64_t>{});
        if (const auto blobId = info.properties.value("IN_FORMATS")) {
            DrmPtr<drmModePropertyBlobRes, drmModeFreePropertyBlob> blob(
                    drmModeGetPropertyBlob(fd, uint32_t(blobId)), drmModeFreePropertyBlob);
            if (blob) {
                drmModeFormatModifierIterator iter {};
                while (drmModeFormatModifierBlobIterNext(blob.get(), &iter))
                    info.formats[iter.fmt].push_back(iter.mod);
            }
        }
        route.config.planes.push_back(std::move(info));
    }
    std::ranges::sort(route.config.planes, {}, &DrmPlane::id);
    const auto primary = std::ranges::find_if(route.config.planes, [](const auto &plane) {
        return plane.type == DRM_PLANE_TYPE_PRIMARY;
    });
    if (primary == route.config.planes.end()
        || !primary->supportsFormat(DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR))
        throw Unavailable("no compatible XRGB8888 linear VKMS primary");
    route.primary = primary->id;
    return route;
}

void add(AtomicRequest &req, uint32_t object, const DrmPropertyMap &properties,
         std::string_view name, uint64_t value)
{
    const auto id = properties.id(std::string(name));
    require(id != 0, "required DRM property absent");
    req.add(object, id, value);
}

AtomicRequest initialRequest(const Route &route, uint32_t blob, uint32_t fb)
{
    AtomicRequest req;
    const auto &cfg = route.config;
    add(req, cfg.connectorId, cfg.connectorProperties, "CRTC_ID", cfg.crtcId);
    add(req, cfg.crtcId, cfg.crtcProperties, "MODE_ID", blob);
    add(req, cfg.crtcId, cfg.crtcProperties, "ACTIVE", 1);
    for (const auto &plane : cfg.planes) {
        const bool primary = plane.id == route.primary;
        add(req, plane.id, plane.properties, "FB_ID", primary ? fb : 0);
        add(req, plane.id, plane.properties, "CRTC_ID", primary ? cfg.crtcId : 0);
        if (!primary)
            continue;
        add(req, plane.id, plane.properties, "SRC_X", 0);
        add(req, plane.id, plane.properties, "SRC_Y", 0);
        add(req, plane.id, plane.properties, "SRC_W", uint64_t(cfg.modeSize.width()) << 16);
        add(req, plane.id, plane.properties, "SRC_H", uint64_t(cfg.modeSize.height()) << 16);
        add(req, plane.id, plane.properties, "CRTC_X", 0);
        add(req, plane.id, plane.properties, "CRTC_Y", 0);
        add(req, plane.id, plane.properties, "CRTC_W", cfg.modeSize.width());
        add(req, plane.id, plane.properties, "CRTC_H", cfg.modeSize.height());
    }
    return req;
}

AtomicRequest offRequest(const Route &route)
{
    AtomicRequest req;
    const auto &cfg = route.config;
    add(req, cfg.connectorId, cfg.connectorProperties, "CRTC_ID", 0);
    add(req, cfg.crtcId, cfg.crtcProperties, "MODE_ID", 0);
    add(req, cfg.crtcId, cfg.crtcProperties, "ACTIVE", 0);
    for (const auto &plane : cfg.planes) {
        add(req, plane.id, plane.properties, "FB_ID", 0);
        add(req, plane.id, plane.properties, "CRTC_ID", 0);
    }
    return req;
}

bool attached(const DrmDevice &device, uint32_t plane, uint32_t crtc, uint32_t fb)
{
    const auto properties = device.planeProperties(plane);
    return properties.id("CRTC_ID") && properties.id("FB_ID")
            && properties.value("CRTC_ID") == crtc && properties.value("FB_ID") == fb;
}

bool dark(const DrmDevice &device, const Route &route)
{
    const auto &cfg = route.config;
    const auto crtc = DrmPropertyMap::fromObject(device.fd(), cfg.crtcId, DRM_MODE_OBJECT_CRTC);
    const auto connector = DrmPropertyMap::fromObject(device.fd(), cfg.connectorId, DRM_MODE_OBJECT_CONNECTOR);
    return crtc.id("ACTIVE") && !crtc.value("ACTIVE")
            && connector.id("CRTC_ID") && !connector.value("CRTC_ID")
            && std::ranges::all_of(cfg.planes, [&](const auto &plane) {
                   return attached(device, plane.id, 0, 0);
               });
}

struct Blob {
    DrmDevice &device;
    uint32_t id = 0;
    ~Blob() { if (id) device.destroyPropertyBlob(id); }
};

struct Receipt {
    bool seen = false;
    unsigned sequence = 0, seconds = 0, usecs = 0, crtc = 0;
    NativeFlipTime receivedAt;
    static void receive(int, unsigned sequence, unsigned seconds, unsigned usecs,
                        unsigned crtc, void *cookie)
    {
        auto &receipt = *static_cast<Receipt *>(cookie);
        receipt = {true, sequence, seconds, usecs, crtc, std::chrono::steady_clock::now()};
    }
};

void waitFlip(int fd, Receipt &receipt, uint32_t expectedCrtc)
{
    drmEventContext context {};
    context.version = 3;
    context.page_flip_handler2 = Receipt::receive;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!receipt.seen && std::chrono::steady_clock::now() < deadline) {
        pollfd fds {fd, POLLIN, 0};
        const int ready = poll(&fds, 1, 100);
        if (ready < 0 && errno == EINTR)
            continue;
        require(ready >= 0 && !(fds.revents & (POLLERR | POLLHUP | POLLNVAL)),
                "error polling DRM event");
        if (ready > 0 && (fds.revents & POLLIN))
            require(drmHandleEvent(fd, &context) == 0, "drmHandleEvent failed");
    }
    require(receipt.seen && receipt.crtc == expectedCrtc && receipt.usecs < 1000000u,
            "no correlated page-flip receipt or invalid CRTC/timestamp");
}

struct NativeFlip {
    DrmDevice &device;
    const Route &route;
    ScanoutController &controller;
    uint32_t blob;
    bool monotonicClock = false;
    std::optional<uint32_t> previousSequence;
    std::optional<NativeFlipTime> previousPhase;
    unsigned rejectedPhases = 0;
    uint32_t previousFb = 0;

    ScanoutController::CommitResult submit(const PlaneSet &planes, bool allowOptionalRejection = false)
    {
        Receipt receipt;
        render::SyncFence fence;
        NativeFlipTime start;
        const auto result = controller.commitFrame(planes, false, &receipt, blob, &fence,
                false, {}, [] { return true; }, [&] { start = std::chrono::steady_clock::now(); });
        if (allowOptionalRejection && (result == ScanoutController::CommitResult::TestRejected
                || result == ScanoutController::CommitResult::InvalidPlaneSet)) {
            require(start == NativeFlipTime() && !receipt.seen
                    && attached(device, route.primary, route.config.crtcId, previousFb),
                    "optional TEST rejection changed native owner");
            return result;
        }
        require(result == ScanoutController::CommitResult::Accepted, "exact TEST/real flip rejected");
        waitFlip(device.fd(), receipt, route.config.crtcId);
        require(nativeFlipSequenceAdvances(receipt.sequence, previousSequence),
                "native vblank sequence did not advance");
        previousSequence = receipt.sequence;
        // Receipt proves ownership. Clock suitability remains separate:
        // synthetic VKMS vblank phase is not physical monitor qualification.
        const auto phase = classifyNativeFlipTimestamp(monotonicClock, receipt.seconds, receipt.usecs,
                start, receipt.receivedAt, previousPhase, route.mode, false);
        if (phase.stamp)
            previousPhase = phase.stamp;
        else
            ++rejectedPhases;
        require(attached(device, route.primary, route.config.crtcId, planes.primary.framebufferId),
                "real page-flip receipt does not match primary FB readback");
        previousFb = planes.primary.framebufferId;
        if (planes.cursor)
            require(attached(device, planes.cursor->planeId, route.config.crtcId, planes.cursor->framebufferId),
                    "actual cursor FB did not land");
        if (route.config.crtcProperties.id("OUT_FENCE_PTR"))
            require(fence.isValid() && fence.wait(1000), "native output fence failed to signal");
        return result;
    }
};

std::shared_ptr<DrmFramebuffer> dumb(DrmDevice &device, const base::Size &size, uint32_t pixel,
                                    uint32_t format = DRM_FORMAT_XRGB8888)
{
    std::vector<uint32_t> pixels(size_t(size.width()) * size.height(), pixel);
    return DrmFramebuffer::fromPixels(&device, size, reinterpret_cast<const uint8_t *>(pixels.data()),
                                     uint32_t(size.width() * 4), format);
}

PlaneContent primary(const Route &route, const DrmFramebuffer &fb)
{
    PlaneContent plane;
    plane.role = PlaneRole::Primary;
    plane.planeId = route.primary;
    plane.framebufferId = fb.id();
    plane.format = fb.format();
    plane.modifier = fb.modifier();
    plane.sourceRect = base::Rect(fb.size());
    plane.displayRect = plane.sourceRect;
    return plane;
}

class ClientBuffer final : public render::ScanoutBuffer
{
public:
    render::DmaBufAttributes attributes;
    const render::DmaBufAttributes &scanoutAttributes() const override { return attributes; }
};

// Only a genuine VKMS node is accepted; no render-node or physical fallback.
void smoke(ScopedFd &fd, std::string_view name, const char *path, bool testOwned)
{
    require(name == "vkms", "refusing non-VKMS DRM device");
    if (!drmIsMaster(fd.get()) && drmSetMaster(fd.get()) != 0)
        throw Unavailable("cannot obtain master on isolated VKMS card");
    if (drmSetClientCap(fd.get(), DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0
        || drmSetClientCap(fd.get(), DRM_CLIENT_CAP_ATOMIC, 1) != 0)
        throw Unavailable("VKMS card does not expose atomic KMS");
    const Route route = discover(fd.get(), testOwned);
    DrmDevice device(fd.get(), nullptr);
    if (!dark(device, route)) {
        if (!testOwned)
            throw Unavailable("pre-existing VKMS route active");
        // Fresh VKMS can instantiate a kernel framebuffer console on load.
        // Only the exact card our isolated wrapper just created is authorized
        // for this initial reset. No global fbdev/VT changes are needed.
        DrmCommitCoordinator reset(&device);
        require(reset.testAndCommit(offRequest(route), DRM_MODE_ATOMIC_ALLOW_MODESET)
                && dark(device, route), "cannot clear test-owned VKMS framebuffer console");
        std::cout << "Test-owned VKMS framebuffer console detached\n";
    }
    std::cout << "VKMS " << route.mode.name << " CRTC=" << route.config.crtcId
              << " primary=" << route.primary << " planes=" << route.config.planes.size() << '\n';

    ScanoutController controller(&device, route.config);
    Blob blob {device};
    require(device.createPropertyBlob(&route.mode, sizeof(route.mode), &blob.id), "cannot create mode blob");
    // Keep every native source alive until verified Off. On an exceptional
    // failed Off close the DRM file before these leases can destruct.
    std::vector<std::shared_ptr<DrmFramebuffer>> owners;
    std::vector<std::shared_ptr<ClientBuffer>> clients;
    struct Cleanup {
        ScopedFd &fd; DrmDevice &device; ScanoutController &controller; const Route &route;
        ~Cleanup()
        {
            if (!dark(device, route) && (!controller.disable() || !dark(device, route))) {
                std::cerr << "VKMS cleanup: failed Off; revoking test descriptor\n";
                device.invalidate();
                fd.reset();
            }
        }
    } cleanup {fd, device, controller, route};

    owners.push_back(dumb(device, route.config.modeSize, 0xff204060));
    owners.push_back(dumb(device, route.config.modeSize, 0xff508020));
    require(owners[0] && owners[1] && owners[0]->id() != owners[1]->id(),
            "failed to allocate distinct VKMS dumb framebuffers");
    PlaneSet first {primary(route, *owners[0]), {}, {}};
    PlaneSet next {primary(route, *owners[1]), {}, {}};
    DrmCommitCoordinator coordinator(&device);
    const auto request = initialRequest(route, blob.id, first.primary.framebufferId);
    require(coordinator.execute(request, true, DRM_MODE_ATOMIC_ALLOW_MODESET) == DrmCommitStatus::Success
            && coordinator.revision() == 0 && dark(device, route), "TEST_ONLY changed native state");
    int checks = 0;
    require(coordinator.execute(request, false, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr,
                                [&] { return ++checks == 1; }) == DrmCommitStatus::Invalidated
            && coordinator.revision() == 0 && dark(device, route), "invalidated coordinator committed");
    require(coordinator.testAndCommit(request, DRM_MODE_ATOMIC_ALLOW_MODESET)
            && coordinator.revision() == 1
            && attached(device, route.primary, route.config.crtcId, first.primary.framebufferId),
            "blocking coordinator modeset did not establish image");

    require(controller.commitFrame(next, true, nullptr, blob.id, nullptr, false, {}, [] { return true; })
                == ScanoutController::CommitResult::Accepted
            && attached(device, route.primary, route.config.crtcId, next.primary.framebufferId),
            "typed blocking modeset did not establish exact image");
    uint64_t monotonic = 0;
    drmGetCap(fd.get(), DRM_CAP_TIMESTAMP_MONOTONIC, &monotonic);
    NativeFlip flip {device, route, controller, blob.id, monotonic != 0};
    flip.previousFb = next.primary.framebufferId;
    flip.submit(first);
    flip.submit(next);
    flip.submit(first);

    // Candidate survives userspace role checks, but KMS cannot read beyond
    // its exact framebuffer. The nonblocking real ioctl must not run.
    PlaneSet bad = next;
    bad.primary.sourceRect.translate(1, 0);
    Receipt rejected;
    bool realAttempt = false;
    require(controller.commitFrame(bad, false, &rejected, blob.id, nullptr, false, {},
                                   [] { return true; }, [&] { realAttempt = true; })
                == ScanoutController::CommitResult::TestRejected
            && !realAttempt && !rejected.seen
            && attached(device, route.primary, route.config.crtcId, first.primary.framebufferId),
            "kernel TEST rejection did not preserve accepted native owner");
    checks = 0;
    require(controller.commitFrame(next, false, &rejected, blob.id, nullptr, false, {},
                                   [&] { return ++checks == 1; }, [&] { realAttempt = true; })
                == ScanoutController::CommitResult::Invalidated
            && !realAttempt && attached(device, route.primary, route.config.crtcId, first.primary.framebufferId),
            "typed plan invalidation reached the real ioctl");
    std::cout << "PASS: real atomic modeset, exact TEST rejection/veto, three page-flips and native FB readback\n";

    // Optional client DMA-BUF import. Separate producer fd avoids aliasing
    // the master file's GEM handle. No EGL render node is needed.
    uint64_t prime = 0;
    if (drmGetCap(fd.get(), DRM_CAP_PRIME, &prime) == 0
        && (prime & (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT)) == (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT)) {
        ScopedFd producer(::open(path, O_RDWR | O_CLOEXEC));
        if (producer.isValid()) {
            DrmDevice producerDevice(producer.get(), nullptr);
            DumbBufferInfo data;
            if (producerDevice.createDumbBuffer(route.config.modeSize, &data)) {
                int exportFd = -1;
                const bool exported = drmPrimeHandleToFD(producer.get(), data.handle, DRM_CLOEXEC, &exportFd) == 0;
                producerDevice.destroyDumbBuffer(data.handle);
                if (exported) {
                    auto client = std::make_shared<ClientBuffer>();
                    client->attributes.size = route.config.modeSize;
                    client->attributes.format = DRM_FORMAT_XRGB8888;
                    client->attributes.modifier = DRM_FORMAT_MOD_LINEAR;
                    client->attributes.planes.push_back({ScopedFd(exportFd), 0, data.stride});
                    auto node = std::make_unique<scene::SurfaceNode>();
                    node->setGeometry(base::Rect(route.config.modeSize));
                    node->setScanoutBuffer(client);
                    scene::OverlayCandidate candidate;
                    candidate.buffer = client;
                    candidate.opaque = true;
                    candidate.displayRect = candidate.sourceRect = base::Rect(route.config.modeSize);
                    candidate.captureNode(*node);
                    if (auto content = controller.preparePrimaryScanout(candidate)) {
                        clients.push_back(client);
                        PlaneSet direct {*content, {}, {}};
                        if (flip.submit(direct, true) == ScanoutController::CommitResult::Accepted) {
                            node.reset(); // scene witness retired; native source is still owned
                            require(attached(device, route.primary, route.config.crtcId,
                                             direct.primary.framebufferId), "direct FB disappeared with scene node");
                            flip.submit(first);
                            std::cout << "PASS: real DMA-BUF import/direct primary/replacement receipt\n";
                        } else {
                            std::cout << "SKIP: VKMS rejected optional direct DMA-BUF plane\n";
                        }
                    } else {
                        std::cout << "SKIP: VKMS could not import optional direct DMA-BUF\n";
                    }
                } else {
                    std::cout << "SKIP: VKMS optional PRIME export unavailable\n";
                }
            } else {
                std::cout << "SKIP: separate VKMS producer has no dumb allocation\n";
            }
        } else {
            std::cout << "SKIP: separate VKMS producer fd unavailable\n";
        }
    } else {
        std::cout << "SKIP: VKMS PRIME import/export unavailable\n";
    }

    if (auto cursor = controller.cursorPlane(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR)) {
        const auto size = device.maxCursorSize();
        if (!size.isEmpty() && size.width() + 24 <= route.config.modeSize.width()
            && size.height() + 24 <= route.config.modeSize.height()) {
            auto image = dumb(device, size, 0xffffc020, DRM_FORMAT_ARGB8888);
            if (image) {
                owners.push_back(image);
                PlaneContent content;
                content.role = PlaneRole::Cursor;
                content.planeId = *cursor;
                content.framebufferId = image->id();
                content.format = image->format();
                content.modifier = image->modifier();
                content.sourceRect = base::Rect(size);
                content.displayRect = base::Rect(base::Point(8, 8), size);
                content.cursorFramebuffer = image;
                PlaneSet withCursor = first;
                withCursor.cursor = content;
                if (flip.submit(withCursor, true) == ScanoutController::CommitResult::Accepted) {
                    withCursor.cursor->displayRect.translate(12, 12);
                    flip.submit(withCursor);
                    const auto props = device.planeProperties(*cursor);
                    require(props.value("CRTC_X") == 20 && props.value("CRTC_Y") == 20,
                            "cursor-only update did not land at requested coordinates");
                    flip.submit(first);
                    require(attached(device, *cursor, 0, 0), "cursor detach not proved by actual replacement");
                    std::cout << "PASS: native cursor attach/move with retained primary/detach\n";
                } else {
                    std::cout << "SKIP: VKMS rejected optional atomic cursor plan\n";
                }
            } else {
                std::cout << "SKIP: VKMS optional cursor FB allocation failed\n";
            }
        } else {
            std::cout << "SKIP: no compatible VKMS cursor size\n";
        }
    } else {
        std::cout << "SKIP: no compatible VKMS atomic cursor plane\n";
    }
    require(controller.disable() && dark(device, route), "blocking Off did not detach native images");
    std::cout << "PASS: verified blocking Off and detached plane readback\n";
    std::cout << "Native receipt clock: monotonic=" << (monotonic != 0)
              << ", rejected phase observations=" << flip.rejectedPhases << '\n';
    if (!route.config.crtcProperties.id("OUT_FENCE_PTR"))
        std::cout << "SKIP: native OUT_FENCE_PTR unavailable\n";
    std::cout << "VKMS cannot qualify physical GPU/panel, HDR, VRR, sleep or battery behavior.\n";
}

} // namespace

int main(int argc, char **argv)
{
    const bool testOwned = argc == 3 && std::string_view(argv[2]) == "--test-owned";
    if (argc != 2 && !testOwned) {
        std::cerr << "usage: vkms_integration_test /dev/dri/cardN [--test-owned] (VKMS only)\n";
        return 1;
    }
    try {
        ScopedFd fd(::open(argv[1], O_RDWR | O_CLOEXEC | O_NONBLOCK));
        if (!fd.isValid())
            throw Unavailable(std::string("cannot open test card: ") + std::strerror(errno));
        DrmPtr<drmVersion, drmFreeVersion> version(drmGetVersion(fd.get()), drmFreeVersion);
        require(bool(version) && version->name, "not a DRM card");
        smoke(fd, std::string_view(version->name, size_t(version->name_len)), argv[1], testOwned);
        return 0;
    } catch (const Unavailable &error) {
        std::cout << "SKIP: " << error.what() << '\n';
        return 77;
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
