// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_BACKEND_DRM_DRM_OUTPUT_H_
#define CUTEFISH_BACKEND_DRM_DRM_OUTPUT_H_

#include <algorithm>
#include <chrono>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xf86drmMode.h>

#include "backend/drm/drm_commit_coordinator.h"
#include "base/geometry.h"
#include "base/signal.h"
#include "base/timer.h"
#include "base/weak_ptr.h"
#include "compositor/output.h"
#include "core/main_loop.h"
#include "display/hdr_state.h"
#include "display/icc_preview.h"
#include "display/software_luminance_state.h"
#include "backend/drm/drm_plane.h"
#include "backend/drm/drm_properties.h"
#include "backend/drm/presentation_tracker.h"
#include "backend/drm/scanout_controller.h"
#include "render/cursor_sink.h"
#include "render/gpu_timer.h"
#include "render/output_render_context.h"
#include "render/output_scheduler.h"
#include "render/texture.h"
#include "scene/overlay_candidate.h"

struct gbm_bo;
struct gbm_surface;

namespace cutefish::render {

class EglRenderer;
class IccDisplayPass;
class EglRenderTarget;
class Renderer;
} // namespace cutefish::render

namespace cutefish::backend {

class DrmBackend;
class DrmCursor;
class DrmDeviceApi;

class DrmOutput : public render::CursorSink
{
public:
    struct Config {
        uint32_t connectorId = 0;
        uint32_t crtcId = 0;
        // Index into drmModeRes, which is what possible_crtcs refers to.
        int crtcIndex = -1;
        uint32_t planeId = 0;
        drmModeModeInfo mode = {};
        std::vector<drmModeModeInfo> modes;
        std::string name;
        std::string edid;
        std::string portPath;
        base::Size physicalSizeMm;
        int subpixel = DRM_MODE_SUBPIXEL_UNKNOWN;
        DrmPropertyMap connectorProperties;
        DrmPropertyMap crtcProperties;
        DrmPropertyMap planeProperties;
        std::vector<DrmPlane> planes;
        bool allowHdr = false;
    };

    static std::vector<std::string> requiredConnectorProperties();
    static std::vector<std::string> requiredCrtcProperties();
    static std::vector<std::string> requiredPlaneProperties();

    DrmOutput(DrmBackend *backend, Config config);
    DrmOutput(DrmDeviceApi *device, Config config, std::function<bool()> sessionActive,
              bool monotonicClock,
              std::function<render::OutputScheduler::Time()> now =
                      render::OutputScheduler::Clock::now);
    ~DrmOutput() override;

    struct CompositedBuffer {
        CompositedBuffer() = default;
        CompositedBuffer(const CompositedBuffer &) = delete;
        CompositedBuffer &operator=(const CompositedBuffer &) = delete;
        PlaneContent primary;
        std::function<void()> release;

        ~CompositedBuffer()
        {
            if (release)
                release();
        }
    };

    using AcquireBuffer = std::function<std::unique_ptr<CompositedBuffer>()>;
    using CreateTarget = std::function<std::unique_ptr<render::EglRenderTarget>(base::Size)>;
    bool init(render::EglRenderer *renderer, std::unique_ptr<render::EglRenderTarget> target,
              AcquireBuffer acquire, CreateTarget createTarget = {},
              std::function<bool()> hasFreeBuffer = {});

    uint32_t connectorId() const { return m_config.connectorId; }

    uint32_t crtcId() const { return m_config.crtcId; }

    uint32_t primaryPlaneId() const { return m_config.planeId; }

    // In CRTC pixels: the cursor the previous DRM master left at startup.
    std::optional<base::Point> probedCursor() const;

    const std::string &edid() const { return m_config.edid; }

    const std::string &portPath() const
    {
        return m_config.portPath.empty() ? m_config.name : m_config.portPath;
    }

    // `keepRoute`: the replacement drives the same connector from the same
    // CRTC. Leave it lit only if the replacement can reuse its pixels safely.
    bool retireForReprobe(bool connectorExists, bool keepRoute = false);

    const std::string &name() const { return m_config.name; }

    std::string publicName() const;

    DrmBackend *backend() const { return m_backend; }

    base::Size size() const;

    // An empty list means the plane only has a legacy format list.
    std::map<uint32_t, std::vector<uint64_t>> primaryPlaneFormats() const;

    base::Size physicalSizeMm() const { return m_config.physicalSizeMm; }

    compositor::Output::Subpixel subpixel() const;

    double refreshRate() const;

    // The mode's refresh, or 60 Hz once flips show the device has no vblank.
    double pacingRate() const;

    const drmModeModeInfo &mode() const { return m_config.mode; }

    const std::vector<drmModeModeInfo> &modes() const { return m_config.modes; }

    bool init(render::EglRenderer *renderer);

    bool enable();

    // Keeps potentially scanned-out BOs until KMS retires them.
    void disable();

    bool isEnabled() const { return m_enabled; }

    bool isBlanked() const { return m_blanked; }

    bool requiresSoftwareBlanking() const;

    void setLinearBuffers(bool linear) { m_linearBuffers = linear; }
    gbm_surface *createSurface(const base::Size &size, uint32_t format = 0) const;

    bool supportsHdr() const;
    bool sdrIccConfigured() const { return m_iccSavedConfigured; }
    bool sdrIccSelectable() const;
    bool sdrIccPreviewing() const { return m_iccRestoring || !m_liveIcc.expired(); }
    bool sdrIccPreviewPresented() const;
    std::shared_ptr<display::IccPreview> prepareIccPreview(int fd, bool clear, std::string &why);
    base::Signal<> iccCursorCompositionChanged;
    bool sdrIccActive() const;
    std::string_view sdrIccStatus() const;
    base::Signal<> sdrIccChanged;
    render::LuminanceGain requestedSoftwareLuminance() const { return m_luminanceRequested; }
    void setSoftwareLuminanceAllowed(bool allowed);
    display::SoftwareLuminanceSnapshot softwareLuminanceState() const;
    std::shared_ptr<display::OutputColorPreview> prepareLuminancePreview(render::LuminanceGain, std::string &);
    base::Signal<> softwareLuminanceChanged;
    bool hdrActive() const { return m_enabled && !m_blanked && m_hdrMetadataBlob; }
    display::OutputPresentationState presentationState() const;
    base::Signal<> presentationStateChanged;
    // A hint, never proof that a particular buffer can be promoted.
    bool scanoutFeedbackEligible() const;
    base::Signal<> scanoutFeedbackEligibilityChanged;
    float requestedHdrNightLightStrength() const
    {
        return float(m_colorRequest.hdrNightLightStrength.value_or(0.));
    }
    // Carry our saved SDR cap across reprobe while the HDR link is still lit.
    std::optional<uint64_t> hdrOriginalMaxBpc() const
    {
        return m_hdrMetadataBlob && m_hdrProperties
                ? std::optional(m_hdrProperties->previousMaxBpc) : std::nullopt;
    }
    float hdrPeakLuminance() const { return m_hdrPeakLuminance; }
    int requestedReferenceWhite() const { return m_referenceWhite; }
    float hdrReferenceWhite() const { return std::min(float(m_referenceWhite), m_hdrPeakLuminance); }
    // After repeated unsuccessful HDR frames; request a return to SDR.
    base::Signal<> hdrRenderFailed;

    struct Configuration {
        DrmOutput *output;
        drmModeModeInfo mode;
        bool enabled;
        bool blanked = false;
        bool hdr = false;
        int referenceWhite = 203;
    };

    static bool configure(const std::vector<Configuration> &configuration, bool testOnly,
                          DrmCommitStatus *status = nullptr, std::string *diagnostic = nullptr,
                          DrmDeviceApi **failedDevice = nullptr);

    void setRenderCallback(std::function<void(render::Renderer &, uint64_t)> callback);

    // Runs with the GL context current, before the scene is painted, whether or
    // not it is composited.
    void setPrepareCallback(std::function<void(render::Renderer &, uint64_t)> callback);

    // `double` is the frame time in milliseconds; returns whether the output
    // has anything to draw.
    // The second argument is true when an actual output submission is forced.
    void setBeginFrameCallback(std::function<bool(double, bool)> callback);

    // Absent, or returning an empty plan, means everything is composited.
    void setScanoutPlanner(std::function<scene::OverlayPlan(const base::Size &, size_t)> planner);

    // Nothing is presented; the next frame repaints in full.
    std::unique_ptr<render::Texture>
    renderOffscreen(const render::OutputRenderContext &context,
                    const std::function<void(render::Renderer &)> &paint);

    void setDirectScanoutEnabled(bool enabled);

    void setKeepCarriedFrame(bool keep) { m_keepCarriedFrame = keep; }

    std::unique_ptr<render::Texture> takeCarriedFrame() { return std::move(m_carriedFrame); }

    void setCarryOverWhileSecure(bool carry) { m_carryOverWhileSecure = carry; }

    // Set before the transition's first frame: every commit then turns off
    // every plane but the composited primary.
    void setSecureScanout(bool secure);

    // Frames drawn before a session transition began must not complete it.
    void withdrawSecurePresentation();

    // A frame drawn mid-fade is not secure, whatever its planes.
    void setSecureContentCheck(std::function<bool(double)> check)
    {
        m_secureContentCheck = std::move(check);
    }

    // The session's presentation barrier waits for this; a dark output counts
    // as secure.
    bool lastPresentedFrameWasSecure() const;

    static bool isSecureConfiguration(const std::vector<PlaneContent> &planes);

    // SDR output adjustment only; not an ICC/HDR or panel-brightness flag.
    bool canApplyOutputColor() const { return m_scanout && m_renderer && m_target; }
    const render::OutputColorPlan &colorPlan() const { return m_colorPlan; }
    void setOutputColorRequest(const render::OutputColorRequest &request);

    bool setCursorImage(const render::CursorImage &image) override;
    void hideCursor() override;
    void moveCursor(const base::PointF &position) override;

    uint64_t directScanoutFrames() const { return m_directScanoutFrames; }

    uint64_t overlayFrames() const { return m_overlayFrames; }

    using Reason = render::OutputScheduler::Reason;
    void scheduleFrame(Reason reason = Reason::Scene);
    void warmUp();
    // Answers whether the frame requested next redraws the whole output, for
    // the scheduler to begin it early enough.
    void setFullRepaintQuery(std::function<bool()> query) { m_fullRepaintQuery = std::move(query); }

    base::WeakPtr<DrmOutput> weakPtr() { return m_weakFactory.getWeakPtr(); }

    struct FlipEvent {
        base::WeakPtr<DrmOutput> output;
        uint64_t frame;
        bool delivered = false;
    };

    void setEventRetirementHandler(std::function<void(std::unique_ptr<FlipEvent>)> handler)
    {
        m_retireEvent = std::move(handler);
    }

    void setFlipTimeout(std::chrono::milliseconds timeout) { m_flipTimeout.setInterval(timeout); }

    static void dispatchPageFlip(FlipEvent event, uint32_t seconds, uint32_t microseconds,
                                 uint32_t sequence);
    void onPageFlip(uint64_t frame, uint32_t seconds, uint32_t microseconds, uint32_t sequence);
    std::shared_ptr<render::PresentationOutput> presentationOutput;
    std::function<void(const render::PresentationSubmission &)> presentationSubmitted;
    void noteCompositorChange() { m_compositorChange = true; }
    std::function<void()> compositorFrameDrawn;
    void reportStats() const;
    std::string statsLine() const;

    // The second value is the refresh it was drawn for, in monotonic
    // nanoseconds.
    base::Signal<uint64_t, uint64_t> frameDrawn;
    // Time in milliseconds, then generation.
    base::Signal<uint32_t, uint64_t> framePresented;
    // Monotonic nanoseconds.
    base::Signal<uint64_t, uint64_t> imagePresented;
    base::Signal<uint64_t> frameDiscarded;
    // The last thing the destructor does; the output still answers.
    base::Signal<> destroyed;

private:
    friend class DrmOutputTestAccess;
    struct SubmittedFrame {
        render::PresentationSubmission presentation;
        std::vector<PlaneContent> planes;
        // Null when the frame scanned a client buffer out directly.
        std::unique_ptr<CompositedBuffer> composited;
        // Signals when this commit reaches the screen, so it is the previous
        // frame's release fence.
        render::SyncFence releaseFence;
        render::GpuTimer::Mark drawnMark;
        render::SyncFence drawnFence;
        render::ColorTransform bakedGains;
        float hdrNightLightStrength = 0.f;
        bool secure = false;
        bool profiled = false;
        uint64_t iccEpoch = 0;
        // A separate monotonic epoch for the gain. Both epochs must match
        // when reusing pixels; the native preview lease prevents concurrent changes.
        uint64_t luminanceEpoch = 0;
        render::LuminanceGain presentationLuminance;
        bool luminanceScene = false;
        bool luminancePresented = false;
    };

    // KMS holds one flip per CRTC, so this is committed the moment the pending
    // flip lands.
    struct QueuedFrame {
        uint64_t frame = 0;
        SubmittedFrame submitted;
    };

    std::unique_ptr<CompositedBuffer> acquireComposited(gbm_surface *surface);
    void commitQueued();
    void prepareOutputColor();
    render::ColorTransform bakedGains() const
    {
        return !hdrActive() && m_colorPlan.path == render::OutputColorPath::Compositor
                ? m_colorPlan.gains : render::ColorTransform{};
    }
    // The kernel can latch a pending flip before we dispatch its event. Either
    // primary FB might be returned by GETCRTC, or inherited by a new route.
    bool scanoutMayHaveBakedColor() const
    {
        // The currently requested neutral state cannot cleanse any held
        // framebuffer. Reject every possibly visible old ICC/tint/gain image.
        const auto nonNeutral = [this](const SubmittedFrame &frame) {
            return !frame.planes.empty() && (!frame.bakedGains.isIdentity() || frame.profiled
                    || (frame.iccEpoch && frame.iccEpoch != m_iccEpoch)
                    || frame.hdrNightLightStrength != 0.f
                    || !frame.presentationLuminance.isIdentity()
                    || (frame.luminanceEpoch && frame.luminanceEpoch != m_luminanceEpoch));
        };
        return nonNeutral(m_scanoutFrame) || nonNeutral(m_pendingFrame)
                || (m_uncertainPrior && nonNeutral(*m_uncertainPrior))
                || (m_queuedFrame && nonNeutral(m_queuedFrame->submitted));
    }
    // Returns their tokens for frameDiscarded once the caller's state is
    // consistent.
    std::vector<uint64_t> dropOutstandingFrames();
    bool renderFrame(uint64_t frame, bool modeset);
    bool renderAttempt(uint64_t frame, bool modeset, bool allowPromotion, bool &prepared,
                       bool retry = false);
    void wakeup();
    void armWakeup();
    // The refresh the frame begun last is drawn for, in monotonic nanoseconds.
    uint64_t aimedNs() const;
    enum class FlipEvidence { KernelEvent, Watchdog };
    void finishFlip(uint64_t frame, uint32_t timeMs, FlipEvidence evidence,
                    std::optional<render::OutputScheduler::Time> presented);
    void onFlipTimeout();
    // The kernel keeps the event's address as its cookie, so it must outlive
    // this output.
    void retireEvent(std::unique_ptr<FlipEvent> event);
    bool commit(const std::vector<PlaneContent> &planes, bool modeset, uint64_t frame = 0,
                bool keepAppliedColor = false, bool hasBakedGains = false);
    // Copies the CRTC's current framebuffer when the sizes match and clears it
    // black otherwise.
    bool fillModesetBuffer(render::EglRenderTarget *target, const base::Size &size, bool copyScanout,
                           bool hdr = false, int referenceWhite = 203);
    std::vector<uint32_t> hdrFormats() const;
    void destroyHdrBlob();
    void notifyIccChange();
    void notifyPresentationState();
    void noteHdrFailure();
    bool createModeBlob();
    void destroyModeBlob();
    void releaseScanoutBuffers();
    void clearPromotions();
    // Hands the buffers of a retired frame back, with the fence that says when
    // the display actually stopped reading them.
    void retire(SubmittedFrame &frame, const render::SyncFence &fence);

    DrmBackend *m_backend = nullptr;
    Config m_config;
    DrmDeviceApi *m_device = nullptr;
    std::function<bool()> m_sessionActive;
    bool m_monotonicClock = false;
    AcquireBuffer m_acquireBuffer;
    CreateTarget m_createTarget;
    std::function<bool()> m_hasFreeBuffer;

    render::EglRenderer *m_renderer = nullptr;
    gbm_surface *m_gbmSurface = nullptr;
    std::unique_ptr<render::EglRenderTarget> m_target;

    uint32_t m_modeBlobId = 0;
    uint32_t m_hdrMetadataBlob = 0;
    unsigned m_hdrFailures = 0;
    bool m_hdrSink = false;
    bool m_clearInheritedHdr = false;
    int m_referenceWhite = 203;
    float m_hdrPeakLuminance = 1000.0f;
    std::optional<DrmHdrProperties> m_hdrProperties;

    // Scanning out now; released only once KMS has moved on.
    gbm_bo *m_scanoutBuffer = nullptr;
    gbm_bo *m_pendingBuffer = nullptr;

    std::function<void(render::Renderer &, uint64_t)> m_renderCallback;
    std::function<void(render::Renderer &, uint64_t)> m_prepareCallback;
    std::function<bool(double, bool)> m_beginFrameCallback;
    std::function<bool()> m_fullRepaintQuery;
    bool m_forceFrame = true;
    bool m_retryFullRepaint = false;
    bool m_compositorChange = false;
    std::function<scene::OverlayPlan(const base::Size &, size_t)> m_scanoutPlanner;

    std::unique_ptr<ScanoutController> m_scanout;
    // Local SDR profile loaded once per connector incarnation. A reprobe
    // revalidates the new display identity before any profile is used.
    std::shared_ptr<render::IccDisplayPass> m_iccPass;
    std::weak_ptr<display::IccPreview> m_liveIcc;
    std::string m_iccPath;
    uint64_t m_iccEpoch = 1;
    display::IccPreview::Done m_iccAck;
    std::function<void()> m_iccRollbackIntent;
    bool m_iccCapable = false, m_iccSavedConfigured = false, m_iccRestoring = false;
    bool m_iccPreparing = false, m_iccRevoked = false;
    bool m_reportedIccSelectable = false, m_reportedIccConfigured = false;
    bool iccRouteUsable() const;
    void updateIccTransaction();
    void rejectIccAck();
    void revokeIccCandidate();
    std::string m_iccDiagnostic;
    std::string m_reportedIccStatus = "Not configured";
    bool m_iccConfigured = false;
    bool m_reportedIccActive = false;
    std::string m_luminancePath, m_luminanceReason;
    render::LuminanceGain m_luminanceConfirmed, m_luminanceRequested, m_luminancePrevious;
    uint64_t m_luminanceEpoch = 1;
    std::weak_ptr<display::OutputColorPreview> m_liveLuminance;
    display::OutputColorPreview::Done m_luminanceAck;
    std::optional<display::SoftwareLuminanceSnapshot> m_reportedLuminance;
    bool m_luminanceCapable = false, m_luminanceRestoring = false, m_luminanceAllowed = false;
    bool m_luminanceRevoked = false, m_restoreSavedLuminance = false;
    bool m_luminanceRestorePosted = false;
    bool m_luminanceCursorBlocked = false;
    void initializeSoftwareLuminance();
    bool luminanceRouteUsable() const;
    bool luminanceSelectable() const;
    bool luminancePresented() const;
    bool setLuminanceGain(render::LuminanceGain);
    void updateLuminanceTransaction();
    void rejectLuminanceAck();
    void failLuminanceFrame();
    void publishLuminanceState();
    bool m_reportedScanoutFeedbackEligible = false;
    void notifyScanoutFeedbackEligibility();
    bool needsLuminanceComposition() const
    {
        return !m_luminanceRequested.isIdentity() || m_luminanceCursorBlocked
                || m_luminanceRestoring || m_luminanceAck || !m_liveLuminance.expired()
                || (m_restoreSavedLuminance && m_luminanceAllowed);
    }

    std::unique_ptr<DrmCursor> m_cursor;
    // Cleared once the frame is committed, so a later fallback composites them
    // again.
    std::vector<scene::SurfaceNode *> m_promoted;
    // Which surface pixels were omitted from the last swapped composited
    // buffer. This follows EGL buffer history, not the last completed KMS flip.
    std::vector<std::pair<uint64_t, base::Rect>> m_compositedOverlays;
    PresentationTracker m_presentations;
    SubmittedFrame m_pendingFrame;
    SubmittedFrame m_scanoutFrame;
    // At most one extra FB owner. After an unproved flip the next submission
    // is blocking, so a second ambiguous retirement cannot accumulate.
    std::optional<SubmittedFrame> m_uncertainPrior;
    bool m_pendingLatchGuaranteed = false;
    void retireUncertainPrior(const render::SyncFence &fence);
    std::optional<QueuedFrame> m_queuedFrame;
    render::SyncFence m_lastReleaseFence;
    bool m_directScanoutEnabled = true;
    render::OutputColorRequest m_colorRequest;
    render::OutputColorPlan m_colorPlan;
    bool m_sdrColorPending = false; // Request changed while PQ bypasses SDR stages.
    // Full repaints still owed after a blended tint ends, one per buffer the
    // GBM surface may still hold tinted.
    int m_untintedRepaints = 0;
    bool m_secureScanout = false;
    std::function<bool(double)> m_secureContentCheck;
    bool m_keepCarriedFrame = false;
    bool m_carryOverWhileSecure = false;
    std::unique_ptr<render::Texture> m_carriedFrame;
    bool m_lastPresentedSecure = false;
    // KMS accepted a nonblocking commit, but neither its event nor a
    // successfully signaled CRTC out-fence confirmed what is now visible.
    bool m_scanoutUncertain = false;
    display::CrtcState m_crtcState = display::CrtcState::Unknown;
    // A flip proves framebuffer latching, not connector encoding. A lost
    // native route/failed compensation needs a new confirmed modeset.
    bool m_transportConfirmed = false;
    display::OutputPresentationState m_reportedPresentationState;
    bool m_needsRecoveryModeset = false;
    uint64_t m_directScanoutFrames = 0, m_overlayFrames = 0;

    bool m_enabled = false;
    bool m_blanked = false;
    bool m_linearBuffers = false;
    bool m_transferUnavailable = false;
    int m_transferRoute = -1;
    bool m_retiring = false;
    bool m_configuring = false;
    std::function<render::OutputScheduler::Time()> m_now;
    render::OutputScheduler m_scheduler;
    base::Timer m_wakeup {core::mainLoop()};
    render::OutputScheduler::Time m_armedDeadline {};
    base::Timer m_flipTimeout {core::mainLoop()};
    std::map<uint64_t, std::unique_ptr<FlipEvent>> m_events;
    std::function<void(std::unique_ptr<FlipEvent>)> m_retireEvent;
    uint64_t m_bufferFrame = 0;
    // Frames whose wl_surface.frame callbacks are still owed, oldest first:
    // committed, queued, or a modeset's; gone once presented or discarded.
    std::vector<uint64_t> m_outstanding;
    uint64_t m_frameCount = 0, m_commits = 0, m_flipCommits = 0, m_completions = 0;
    std::clock_t m_cpuStart = std::clock();
    uint32_t m_lastSequence = 0, m_lastTimeMs = 0;
    bool m_unsynced = false;
    std::chrono::steady_clock::time_point m_statsStart = std::chrono::steady_clock::now();
    // Last, so flip events lose this output before anything else of it goes.
    base::WeakPtrFactory<DrmOutput> m_weakFactory {this};
};

} // namespace cutefish::backend

#endif // CUTEFISH_BACKEND_DRM_DRM_OUTPUT_H_
