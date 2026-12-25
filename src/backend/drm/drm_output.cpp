// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "backend/drm/drm_output.h"


#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <set>

#include "backend/drm/drm_backend.h"
#include "backend/drm/drm_cursor.h"
#include "backend/drm/drm_device_api.h"
#include "backend/drm/drm_framebuffer.h"
#include "backend/drm/drm_multi_device_planner.h"
#include "backend/drm/drm_selection.h"
#include "base/auto_reset.h"
#include "base/event_loop.h"
#include "base/strings.h"
#include "backend/session/session.h"
#include "core/logging.h"
#include "core/preferences.h"
#include "display/edid.h"
#include "render/egl_renderer.h"
#include "render/icc_display_pass.h"
#include "scene/surface_node.h"

namespace cutefish::backend {

namespace {

// Mesa's GBM surfaces hold up to four colour buffers.
constexpr int kSwapBuffers = 4;

// A mode without timings has no rate and gets 60 Hz; llround(inf) is undefined.
render::OutputScheduler::Duration framePeriod(double hz)
{
    return std::chrono::nanoseconds(static_cast<int64_t>(std::llround(1e9 / (hz > 0 ? hz : 60.0))));
}

} // namespace

std::vector<std::string> DrmOutput::requiredConnectorProperties()
{
    return {"CRTC_ID"};
}

std::vector<std::string> DrmOutput::requiredCrtcProperties()
{
    return {"MODE_ID", "ACTIVE"};
}

std::vector<std::string> DrmOutput::requiredPlaneProperties()
{
    return {
            "FB_ID",  "CRTC_ID", "SRC_X",  "SRC_Y",  "SRC_W",
            "SRC_H",  "CRTC_X",  "CRTC_Y", "CRTC_W", "CRTC_H",
    };
}

DrmOutput::DrmOutput(DrmBackend *backend, Config config)
    : DrmOutput(
              backend->device(), std::move(config),
              [backend] {
                  return backend->session() && backend->session()->isActive();
              },
              backend->hasMonotonicPresentationClock())
{
    m_backend = backend;
}

DrmOutput::DrmOutput(DrmDeviceApi *device, Config config, std::function<bool()> sessionActive,
                     bool monotonicClock,
                     std::function<render::OutputScheduler::Time()> now)
    : m_config(std::move(config))
    , m_device(device)
    , m_sessionActive(std::move(sessionActive))
    , m_monotonicClock(monotonicClock)
    , m_now(std::move(now))
    , m_scheduler(framePeriod(refreshRate()), m_now)
{
    m_wakeup.setSingleShot(true);
    m_wakeup.onTimeout = [this] { wakeup(); };
    // Nothing restarts this process, so a lost flip event would stall every
    // later frame.
    m_flipTimeout.setSingleShot(true);
    m_flipTimeout.setInterval(std::chrono::seconds(1));
    m_flipTimeout.onTimeout = [this] { onFlipTimeout(); };
    m_scheduler.setMaxPendingFrames(2);
    m_hdrProperties = DrmHdrProperties::fromConnector(m_config.connectorProperties);
    m_clearInheritedHdr = DrmHdrProperties::needsSdrReset(m_config.connectorProperties);
    if (m_config.allowHdr) {
        const auto sink = display::parseEdid(m_config.edid).hdr;
        m_hdrSink = sink.supportsHdr10();
        m_hdrPeakLuminance = float(std::clamp(std::round(sink.desiredMaxLuminance.value_or(1000)),
                                             80.0, 10000.0));
    }
}

DrmOutput::~DrmOutput()
{
    m_retiring = true;
    // The output is going away; its topology removal is published separately.
    m_reportedPresentationState = presentationState();
    updateIccTransaction();
    updateLuminanceTransaction();
    disable();
    destroyHdrBlob();
    for (auto &entry : m_events)
        retireEvent(std::move(entry.second));
    reportStats();
    m_cursor.reset();
    m_iccPass.reset();
    releaseScanoutBuffers();

    if (m_renderer)
        m_renderer->releaseTarget(m_target.get());
    m_target.reset();
    if (m_gbmSurface)
        gbm_surface_destroy(m_gbmSurface);
    destroyed();
}

std::string DrmOutput::publicName() const
{
    return m_backend && m_backend->usesForeignRenderer()
            ? std::filesystem::path(m_backend->devicePath()).filename().string() + '-'
                    + m_config.name
            : m_config.name;
}

std::unique_ptr<DrmOutput::CompositedBuffer> DrmOutput::acquireComposited(gbm_surface *surface)
{
    m_transferUnavailable = false;
    auto *bo = gbm_surface_lock_front_buffer(surface);
    if (!bo)
        return nullptr;
    DrmFramebuffer *framebuffer = nullptr;
    const base::Size size(gbm_bo_get_width(bo), gbm_bo_get_height(bo));
    auto route = chooseCrossGpuTransfer({!m_backend->usesForeignRenderer(), true, false, false,
                                         int64_t(size.width()) * size.height()});
    if (route == CrossGpuTransfer::Direct) {
        framebuffer = DrmFramebuffer::forBuffer(m_device, bo);
    } else {
        framebuffer = DrmFramebuffer::importForBuffer(m_device, bo);
        if (!framebuffer) {
            const uint32_t boFormat = gbm_bo_get_format(bo);
            route = chooseCrossGpuTransfer({false, false, false,
                                            boFormat == DRM_FORMAT_XRGB8888
                                                    || boFormat == DRM_FORMAT_ARGB8888,
                                            int64_t(size.width()) * size.height()});
            if (route == CrossGpuTransfer::CpuCopy) {
                glFinish();
                uint32_t stride = 0;
                void *mapData = nullptr;
                auto *pixels =
                        static_cast<uint8_t *>(gbm_bo_map(bo, 0, 0, size.width(), size.height(),
                                                          GBM_BO_TRANSFER_READ, &stride, &mapData));
                if (pixels) {
                    framebuffer = DrmFramebuffer::copyForBuffer(m_device, bo, pixels, stride);
                    gbm_bo_unmap(bo, mapData);
                }
            }
        }
    }
    if (!framebuffer) {
        m_transferUnavailable = m_backend->usesForeignRenderer();
        gbm_surface_release_buffer(surface, bo);
        CF_WARNING(cfDrm) << "No scanout transfer path for" << publicName()
                          << size;
        return nullptr;
    }
    if (m_transferRoute != int(route)) {
        m_transferRoute = int(route);
        CF_INFO(cfDrm) << "Scanout transfer for" << publicName()
                       << (route == CrossGpuTransfer::Direct                 ? "direct"
                                  : route == CrossGpuTransfer::DmaBufImport ? "DMA-BUF import"
                                                                            : "bounded CPU copy");
    }
    auto buffer = std::make_unique<CompositedBuffer>();
    buffer->primary = {m_config.planeId,        framebuffer->id(),     framebuffer->format(),
                       framebuffer->modifier(), base::Rect(size), base::Rect(size)};
    buffer->release = [surface, bo] {
        gbm_surface_release_buffer(surface, bo);
    };
    return buffer;
}

base::Size DrmOutput::size() const
{
    return base::Size(m_config.mode.hdisplay, m_config.mode.vdisplay);
}

compositor::Output::Subpixel DrmOutput::subpixel() const
{
    using S = compositor::Output::Subpixel;
    switch (m_config.subpixel) {
    case DRM_MODE_SUBPIXEL_NONE:
        return S::None;
    case DRM_MODE_SUBPIXEL_HORIZONTAL_RGB:
        return S::HorizontalRgb;
    case DRM_MODE_SUBPIXEL_HORIZONTAL_BGR:
        return S::HorizontalBgr;
    case DRM_MODE_SUBPIXEL_VERTICAL_RGB:
        return S::VerticalRgb;
    case DRM_MODE_SUBPIXEL_VERTICAL_BGR:
        return S::VerticalBgr;
    default:
        return S::Unknown;
    }
}

double DrmOutput::refreshRate() const
{
    return cutefish::backend::refreshRate(m_config.mode);
}

double DrmOutput::pacingRate() const
{
    return m_unsynced ? 60.0 : refreshRate();
}

void DrmOutput::setRenderCallback(std::function<void(render::Renderer &, uint64_t)> callback)
{
    m_renderCallback = std::move(callback);
}

void DrmOutput::setPrepareCallback(std::function<void(render::Renderer &, uint64_t)> callback)
{
    m_prepareCallback = std::move(callback);
}

void DrmOutput::setBeginFrameCallback(std::function<bool(double, bool)> callback)
{
    m_beginFrameCallback = std::move(callback);
}

void DrmOutput::setScanoutPlanner(std::function<scene::OverlayPlan(const base::Size &, size_t)> planner)
{
    m_scanoutPlanner = std::move(planner);
}

std::unique_ptr<render::Texture>
DrmOutput::renderOffscreen(const render::OutputRenderContext &context,
                           const std::function<void(render::Renderer &)> &paint)
{
    if (!m_enabled || m_blanked || m_retiring || !m_renderer || !m_target)
        return {};
    if (hdrActive()) {
        if (m_secureScanout || !m_sessionActive || !m_sessionActive())
            return {};
        return m_renderer->captureTransitionTexture(m_target.get(), context,
                                                    [&] { paint(*m_renderer); });
    }
    m_renderer->setOutputContext(context);
    if (!m_renderer->beginFrame(m_target.get()))
        return {};
    std::unique_ptr<render::Texture> texture;
    const bool rendered = m_renderer->renderToTexture(texture, context.logicalViewport, [&] {
        base::AutoReset<bool> capturing(m_renderer->capturing, true);
        paint(*m_renderer);
    });
    m_renderer->cancelFrame();
    if (!rendered)
        texture.reset();
    return texture;
}

void DrmOutput::setDirectScanoutEnabled(bool enabled)
{
    if (m_directScanoutEnabled == enabled)
        return;
    m_directScanoutEnabled = enabled;
    notifyScanoutFeedbackEligibility();
    // Leaving a client buffer on the primary plane after scanout is switched
    // off would freeze the screen on that buffer; ask for a composited frame.
    m_forceFrame = true;
    scheduleFrame(Reason::Scene);
}

bool DrmOutput::sdrIccActive() const
{
    return presentationState().route == display::PresentationRoute::Sdr
            && m_scanoutFrame.profiled;
}

std::string_view DrmOutput::sdrIccStatus() const
{
    if (m_iccRevoked && !m_liveIcc.expired())
        return "SDR profile preview revoked; restoring previous selection";
    if (m_iccPreparing)
        return "Preparing SDR display profile";
    if (m_iccRestoring)
        return "Restoring previous SDR display selection";
    if (!m_liveIcc.expired()) {
        if (m_scanoutUncertain || m_scanoutFrame.iccEpoch != m_iccEpoch)
            return "Waiting for SDR profile preview presentation";
        return m_scanoutFrame.profiled ? "SDR display profile preview presented"
                                      : "Unprofiled SDR preview presented";
    }
    if (!m_iccConfigured)
        return "Not configured";
    if (!m_iccDiagnostic.empty())
        return m_iccDiagnostic;
    if (hdrActive())
        return "Suspended during HDR";
    if (m_enabled && !m_blanked && m_scanoutUncertain)
        return "SDR presentation unconfirmed";
    return sdrIccActive() ? "Applied to SDR scanout" : "Waiting for SDR presentation";
}

display::OutputPresentationState DrmOutput::presentationState() const
{
    using display::CrtcState;
    using display::PresentationRoute;
    display::OutputPresentationState state;
    if (m_retiring)
        return state;
    state.configuredHdrTransport = m_hdrMetadataBlob != 0;
    // Losing the session invalidates visible KMS evidence, not the retained
    // native configuration needed for recovery.
    if (!m_sessionActive || !m_sessionActive())
        return state;
    state.crtc = m_crtcState;
    if (state.crtc == CrtcState::Disabled)
        state.route = PresentationRoute::None;
    else if (state.crtc == CrtcState::Enabled && m_transportConfirmed
             && m_enabled && !m_scanoutUncertain
             && !m_scanoutFrame.planes.empty()) {
        state.route = m_blanked ? PresentationRoute::Blanked
                : hdrActive() ? PresentationRoute::HdrPq : PresentationRoute::Sdr;
    }
    return state;
}

void DrmOutput::notifyPresentationState()
{
    const auto state = presentationState();
    if (state == m_reportedPresentationState)
        return;
    m_reportedPresentationState = state;
    presentationStateChanged();
}

bool DrmOutput::scanoutFeedbackEligible() const
{
    return m_directScanoutEnabled && !m_iccPass && bakedGains().isIdentity()
            && !needsLuminanceComposition() && !m_secureScanout && !m_needsRecoveryModeset
            && presentationState().route == display::PresentationRoute::Sdr;
}

void DrmOutput::notifyScanoutFeedbackEligibility()
{
    const bool eligible = scanoutFeedbackEligible();
    if (eligible == m_reportedScanoutFeedbackEligible)
        return;
    m_reportedScanoutFeedbackEligible = eligible;
    scanoutFeedbackEligibilityChanged();
}

void DrmOutput::notifyIccChange()
{
    updateIccTransaction();
    updateLuminanceTransaction();
    notifyPresentationState();
    notifyScanoutFeedbackEligibility();
    const auto status = sdrIccStatus();
    const bool active = sdrIccActive(), selectable = sdrIccSelectable();
    if (status == m_reportedIccStatus && active == m_reportedIccActive
        && selectable == m_reportedIccSelectable && m_iccSavedConfigured == m_reportedIccConfigured)
        return;
    m_reportedIccStatus = status;
    m_reportedIccActive = active;
    m_reportedIccSelectable = selectable;
    m_reportedIccConfigured = m_iccSavedConfigured;
    sdrIccChanged();
}

void DrmOutput::setOutputColorRequest(const render::OutputColorRequest &request)
{
    if (request == m_colorRequest
        || !render::isSupportedOutputColorRequest(request))
        return;
    const float previousNightLight = requestedHdrNightLightStrength();
    m_colorRequest = request;
    if (hdrActive()) {
        m_sdrColorPending = true;
        // This SDR plan is not needed on a PQ route. Do not allocate a fresh
        // CTM/LUT for every animation step; stage the latest request on exit.
        if (previousNightLight != requestedHdrNightLightStrength()
            && m_sessionActive && m_sessionActive())
            warmUp();
        return;
    }
    prepareOutputColor();
}

void DrmOutput::prepareOutputColor()
{
    if (!m_scanout)
        return; // init() will compile the saved request for this CRTC.
    const auto plan = m_scanout->prepareColor(m_colorRequest, canApplyOutputColor());
    if (plan.path == render::OutputColorPath::Unsupported)
        return;
    m_sdrColorPending = false;
    if (plan == m_colorPlan)
        return;
    if (m_colorPlan.path == render::OutputColorPath::Compositor
        && plan.path != render::OutputColorPath::Compositor)
        m_untintedRepaints = kSwapBuffers;
    m_colorPlan = plan;
    notifyScanoutFeedbackEligibility();
    if (!hdrActive() && m_enabled && m_sessionActive && m_sessionActive())
        warmUp();
}

void DrmOutput::setSecureScanout(bool secure)
{
    if (m_secureScanout == secure)
        return;
    m_secureScanout = secure;
    notifyIccChange();
    // What is on screen was composed under the old policy, so nothing is secure
    // until a new frame is presented.
    withdrawSecurePresentation();
}

void DrmOutput::withdrawSecurePresentation()
{
    m_lastPresentedSecure = false;
    m_scanoutFrame.secure = false;
    m_pendingFrame.secure = false;
    if (m_queuedFrame)
        m_queuedFrame->submitted.secure = false;
    m_forceFrame = true;
    scheduleFrame(Reason::Scene);
}

bool DrmOutput::lastPresentedFrameWasSecure() const
{
    // A DPMS-off or disabled output must not stall a lock waiting for a frame.
    if (!m_enabled || m_blanked)
        return true;
    return m_lastPresentedSecure;
}

bool DrmOutput::isSecureConfiguration(const std::vector<PlaneContent> &planes)
{
    return planes.size() == 1 && !planes.front().isDirectScanout();
}

std::vector<uint32_t> DrmOutput::hdrFormats() const
{
    std::vector<uint32_t> formats;
    if ((!m_backend && !m_createTarget) || (m_backend && m_backend->usesForeignRenderer())
        || !m_renderer || !m_hdrSink || !m_hdrProperties)
        return formats;
    const auto plane = primaryPlaneFormats();
    for (const uint32_t fourcc : {DRM_FORMAT_XRGB2101010, DRM_FORMAT_ARGB2101010,
                                  DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010}) {
        // An injected target factory supplies its own fixed EGL config. Always check
        // the real RGB precision and the acquired framebuffer again before TEST_ONLY.
        const bool tenBit = plane.contains(fourcc)
                && (m_createTarget ? render::EglRenderTarget::configHasTenBitColor(
                                             m_renderer->eglDisplay(), m_renderer->eglConfig())
                                   : m_renderer->supportsTenBitTargetFormat(fourcc));
        if (tenBit)
            formats.push_back(fourcc);
    }
    return formats;
}

bool DrmOutput::supportsHdr() const
{
    return !hdrFormats().empty() && m_renderer->supportsManagedColor();
}

gbm_surface *DrmOutput::createSurface(const base::Size &size, uint32_t format) const
{
    if (!format)
        format = m_backend->format();
    const auto create = [&](uint32_t flags) {
        return gbm_surface_create(m_backend->gbmDevice(), size.width(), size.height(), format,
                                  flags);
    };
    const uint32_t scanoutFlags = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;
    // Linear is the one layout every scanout device imports from another GPU.
    const bool foreign = m_backend->usesForeignRenderer();
    gbm_surface *surface =
            create(scanoutFlags | ((m_linearBuffers || foreign) ? GBM_BO_USE_LINEAR : 0));
    if (!surface && foreign && !m_linearBuffers)
        surface = create(scanoutFlags);
    // Some GBM backends (such as nvidia-drm) reject implicit-modifier surface
    // allocation with SCANOUT | RENDERING, so try explicit primary-plane
    // modifiers and narrower usage flags before giving up.
    if (!surface && !m_linearBuffers) {
        const auto formats = primaryPlaneFormats();
        if (const auto it = formats.find(format);
            it != formats.end() && !it->second.empty()) {
            surface = gbm_surface_create_with_modifiers(
                    m_backend->gbmDevice(), size.width(), size.height(), format,
                    it->second.data(), static_cast<unsigned int>(it->second.size()));
        }
    }
    if (!surface && !m_linearBuffers)
        surface = create(GBM_BO_USE_RENDERING);
    if (!surface && !m_linearBuffers)
        surface = create(0);
    return surface;
}

bool DrmOutput::init(render::EglRenderer *renderer)
{
    m_renderer = renderer;

    m_gbmSurface = createSurface(size());
    if (!m_gbmSurface) {
        CF_CRITICAL(cfDrm) << "Failed to create a GBM surface for" << m_config.name;
        return false;
    }

    m_target = m_renderer->createTarget(m_gbmSurface, size());
    if (!m_target)
        return false;

    auto acquire = [this] {
        return acquireComposited(m_gbmSurface);
    };
    return init(renderer, std::move(m_target), std::move(acquire));
}

bool DrmOutput::init(render::EglRenderer *renderer, std::unique_ptr<render::EglRenderTarget> target,
                     AcquireBuffer acquire, CreateTarget createTarget, std::function<bool()> hasFreeBuffer)
{
    m_renderer = renderer;
    m_target = std::move(target);
    m_acquireBuffer = std::move(acquire);
    m_createTarget = std::move(createTarget);
    m_hasFreeBuffer = std::move(hasFreeBuffer);
    if (!m_renderer || !m_target || !m_acquireBuffer)
        return false;
    ScanoutController::Config scanoutConfig;
    scanoutConfig.crtcId = m_config.crtcId;
    scanoutConfig.crtcIndex = m_config.crtcIndex;
    scanoutConfig.connectorId = m_config.connectorId;
    scanoutConfig.crtcProperties = m_config.crtcProperties;
    scanoutConfig.connectorProperties = m_config.connectorProperties;
    scanoutConfig.planes = m_config.planes;
    scanoutConfig.modeSize = size();
    m_scanout = std::make_unique<ScanoutController>(m_device, std::move(scanoutConfig));

    prepareOutputColor();

    const auto edidKey = display::parseEdid(m_config.edid).key;
    const auto manualProfile = render::iccProfilePath(preferencesDirectory(), publicName(), edidKey);
    m_iccPath = render::iccSelectionPath(preferencesDirectory(),
            m_backend ? m_backend->deviceKey() : "injected-drm-device", portPath(), edidKey);
    m_iccCapable = !m_iccPath.empty() && m_renderer->canStageIcc(m_target->size());
    auto lut = render::loadIccSelection(m_iccPath, manualProfile, m_iccConfigured, m_iccDiagnostic);
    m_iccSavedConfigured = m_iccConfigured;
    if (lut) {
        m_iccPass = m_renderer->createIccPass(*lut, m_target->size());
        if (!m_iccPass)
            m_iccDiagnostic = "Display profile GPU setup failed; using unprofiled SDR";
    }
    if (!m_iccDiagnostic.empty())
        CF_WARNING(cfDrm) << "SDR display profile on" << publicName() << ":" << m_iccDiagnostic;
    if (!m_iccPass)
        m_cursor = DrmCursor::create(m_device, m_config.crtcId);
    initializeSoftwareLuminance();
    notifyIccChange();
    m_scanout->setHardwareCursor(m_cursor != nullptr);

    CF_INFO(cfDrm).printf("Render target initialized for %s: %zu overlay planes, hardware cursor %s",
                          m_config.name.c_str(), m_scanout->maxOverlays(),
                          m_cursor ? "available" : "unavailable");
    return true;
}

bool DrmOutput::requiresSoftwareBlanking() const
{
    if (!m_backend)
        return false;
    const auto driver = m_backend->driverName();
    return driver == "virtio_gpu" || driver == "vmwgfx"
            || driver == "qxl";
}

bool DrmOutput::configure(const std::vector<Configuration> &configuration, bool testOnly,
                          DrmCommitStatus *status, std::string *diagnostic,
                          DrmDeviceApi **failedDevice)
{
    std::string detail;
    DrmDeviceApi *device = nullptr;
    auto report = [status, diagnostic, failedDevice, &device, &detail](DrmCommitStatus result) {
        if (status)
            *status = result;
        if (failedDevice)
            *failedDevice = result == DrmCommitStatus::Success ? nullptr : device;
        if (diagnostic)
            *diagnostic = drmCommitMessage(result) + (detail.empty() ? "" : "; " + detail);
        return result == DrmCommitStatus::Success;
    };
    std::set<std::pair<DrmDeviceApi *, uint32_t>> connectors, crtcs, primaryPlanes;
    std::set<DrmDeviceApi *> devices;
    bool adoptsHdr = false;
    bool requestsHdr = false;
    bool allDark = true;
    bool needsSecureFrame = false;
    const auto uncertified = [](const DrmOutput *out) {
        if (!out->m_secureScanout || !out->m_enabled || out->m_blanked)
            return false;
        const auto &previous = out->m_pendingFrame.planes.empty() ? out->m_scanoutFrame
                                                                  : out->m_pendingFrame;
        return !out->m_lastPresentedSecure || !previous.secure
                || !isSecureConfiguration(previous.planes);
    };
    std::map<DrmBackend *, uint64_t> epochs;
    std::vector<std::unique_ptr<base::AutoReset<bool>>> guards;
    for (const auto &change : configuration) {
        auto *output = change.output;
        if (!output || !output->m_scanout || !output->m_device || output->m_configuring
            || connectors.contains({output->m_device, output->m_config.connectorId})
            || crtcs.contains({output->m_device, output->m_config.crtcId})
            || primaryPlanes.contains({output->m_device, output->m_config.planeId}))
            return report(DrmCommitStatus::InvalidRequest);
        device = output->m_device;
        devices.insert(device);
        // On first takeover, a previous master's framebuffer and metadata blob
        // are not ours to replay after a later GPU fails. Do not risk changing
        // an inherited HDR route as a side effect of a cross-device HDR request.
        adoptsHdr |= output->m_clearInheritedHdr;
        requestsHdr |= change.hdr;
        allDark &= !change.enabled || change.blanked;
        needsSecureFrame |= uncertified(output);
        connectors.insert({device, output->m_config.connectorId});
        crtcs.insert({device, output->m_config.crtcId});
        primaryPlanes.insert({device, output->m_config.planeId});
        if (output->m_backend)
            epochs[output->m_backend] = output->m_backend->topologyEpoch();
        guards.push_back(std::make_unique<base::AutoReset<bool>>(output->m_configuring, true));
    }
    const auto valid = [&] {
        for (const auto &[backend, epoch] : epochs)
            if (backend->topologyEpoch() != epoch)
                return false;
        return std::all_of(configuration.begin(), configuration.end(), [](const auto &change) {
            return !change.output->m_retiring && change.output->m_sessionActive
                    && change.output->m_sessionActive();
        });
    };
    if (!device)
        return report(DrmCommitStatus::InvalidRequest);
    if (!valid())
        return report(DrmCommitStatus::Invalidated);
    if (devices.size() > 1 && needsSecureFrame && !allDark) {
        detail = "Wait for a secure frame before reconfiguring multiple DRM devices";
        return report(DrmCommitStatus::Invalidated);
    }
    if (devices.size() > 1 && adoptsHdr && requestsHdr) {
        detail = "Establish an owned SDR route before changing HDR across multiple GPUs";
        return report(DrmCommitStatus::InvalidRequest);
    }
    report(DrmCommitStatus::PreparationFailed);

    struct Prepared {
        DrmOutput *output = nullptr;
        drmModeModeInfo mode = {};
        bool enabled = false;
        bool blanked = false;
        gbm_surface *surface = nullptr;
        std::unique_ptr<render::EglRenderTarget> target;
        std::unique_ptr<CompositedBuffer> buffer;
        uint32_t blob = 0;
        uint32_t hdrBlob = 0;
        int referenceWhite = 203;
        bool parkOnCompensation = false;

        ~Prepared()
        {
            buffer.reset();
            if (target)
                output->m_renderer->releaseTarget(target.get());
            target.reset();
            if (surface)
                gbm_surface_destroy(surface);
            if (blob)
                output->m_device->destroyPropertyBlob(blob);
            if (hdrBlob)
                output->m_device->destroyPropertyBlob(hdrBlob);
        }
    };

    std::vector<std::unique_ptr<Prepared>> prepared;

    struct DeviceBatch {
        DrmDeviceApi *device = nullptr;
        AtomicRequest candidate;
        AtomicRequest previous;
        bool committed = false;
        bool restored = false;
        bool inherited = false;
        bool parksUncertifiedRoute = false;
    };

    std::vector<std::unique_ptr<DeviceBatch>> batches;
    const auto batchFor = [&](DrmDeviceApi *device) -> DeviceBatch * {
        for (const auto &batch : batches)
            if (batch->device == device)
                return batch.get();
        auto batch = std::make_unique<DeviceBatch>();
        batch->device = device;
        batches.push_back(std::move(batch));
        return batches.back().get();
    };
    for (const auto &change : configuration) {
        auto *output = change.output;
        device = output->m_device;
        report(DrmCommitStatus::PreparationFailed);
        auto *batch = batchFor(device);
        batch->inherited |= output->m_clearInheritedHdr;
        auto item = std::make_unique<Prepared>();
        item->output = output;
        item->mode = change.mode;
        item->enabled = change.enabled;
        item->blanked = change.enabled && change.blanked;
        if (change.referenceWhite < 80 || change.referenceWhite > 400) {
            detail = "SDR reference white must be in the range 80..400 cd/m²";
            return report(DrmCommitStatus::InvalidRequest);
        }
        item->referenceWhite = change.referenceWhite;
        if (change.hdr && (!change.enabled || change.blanked || !output->supportsHdr())) {
            detail = "HDR10 requires an enabled native output with a managed 10-bit pipeline";
            return report(DrmCommitStatus::InvalidRequest);
        }
        std::vector<PlaneContent> planes;
        if (change.enabled) {
            const base::Size size(change.mode.hdisplay, change.mode.vdisplay);
            if (size.isEmpty() || (!output->m_backend && !output->m_createTarget)
                || !device->createPropertyBlob(&change.mode, sizeof(change.mode), &item->blob))
                return false;
            if (change.hdr) {
                for (uint32_t format : output->hdrFormats()) {
                    if (output->m_createTarget) {
                        item->target = output->m_createTarget(size);
                    } else {
                        item->surface = output->createSurface(size, format);
                        if (item->surface)
                            item->target = output->m_renderer->createTarget(item->surface, size, format);
                    }
                    if (item->target && output->m_renderer->supportsHdrOutput(item->target.get())
                        && output->fillModesetBuffer(item->target.get(), size, false, true,
                                                     change.referenceWhite)) {
                        item->buffer = output->m_createTarget ? output->m_acquireBuffer()
                                                             : output->acquireComposited(item->surface);
                        const auto *primary = output->m_scanout->planeById(output->m_config.planeId);
                        if (item->buffer && primary && item->buffer->primary.format == format
                            && primary->supportsFormat(format, item->buffer->primary.modifier)) {
                            item->buffer->primary.planeId = primary->id;
                            item->buffer->primary.displayRect = base::Rect(size);
                            break;
                        }
                    }
                    item->buffer.reset();
                    if (item->target)
                        output->m_renderer->releaseTarget(item->target.get());
                    item->target.reset();
                    if (item->surface)
                        gbm_surface_destroy(std::exchange(item->surface, nullptr));
                }
                if (!item->buffer) {
                    detail = "Could not produce a compatible 10-bit PQ framebuffer";
                    return report(DrmCommitStatus::PreparationFailed);
                }
                const auto metadata = makeHdr10Metadata(uint16_t(output->hdrPeakLuminance()));
                if (!device->createPropertyBlob(&metadata, sizeof(metadata), &item->hdrBlob)) {
                    detail = "Could not allocate the HDR static metadata blob";
                    return report(DrmCommitStatus::PreparationFailed);
                }
            } else if (output->m_createTarget) {
                item->target = output->m_createTarget(size);
            } else {
                item->surface = output->createSurface(size);
                if (!item->surface)
                    return false;
                item->target = output->m_renderer->createTarget(item->surface, size);
            }
            if (!change.hdr) {
                // Retained primary FBs may already contain baked software color.
                // Never export one as an untinted desktop after a modeset.
                const bool canCopy = !output->m_scanoutUncertain && !output->m_uncertainPrior
                        && !output->scanoutMayHaveBakedColor()
                        && output->m_liveLuminance.expired() && !output->m_luminanceRestoring
                        && output->m_luminanceRequested.isIdentity()
                        && output->bakedGains().isIdentity();
                if (!item->target
                    || !output->fillModesetBuffer(item->target.get(), size,
                                                  !item->blanked && !testOnly && canCopy
                                                          && !output->m_hdrMetadataBlob
                                                          && !output->m_clearInheritedHdr
                                                          && !output->m_iccConfigured
                                                          && !output->sdrIccPreviewing()))
                    return false;
                if (output->m_createTarget) {
                    item->buffer = output->m_acquireBuffer();
                    if (!item->buffer)
                        return false;
                    item->buffer->primary.planeId = output->m_config.planeId;
                    item->buffer->primary.displayRect = base::Rect(size);
                } else {
                    item->buffer = output->acquireComposited(item->surface);
                    if (!item->buffer)
                        return report(output->m_transferUnavailable
                                              ? DrmCommitStatus::TransferUnavailable
                                              : DrmCommitStatus::PreparationFailed);
                }
            }
            planes.push_back(item->buffer->primary);
        }
        // A blocked session must clear the application planes here, or a DPMS
        // wake shows the previous session's frame.
        if (change.enabled && !change.hdr && output->m_sdrColorPending)
            output->prepareOutputColor(); // SDR executor prepared before the SDR atomic commit.
        const bool colorTransition =
                item->hdrBlob || output->m_hdrMetadataBlob || output->m_clearInheritedHdr;
        const auto request = output->m_scanout->buildRequest(
                planes, true, item->blob, !change.enabled, output->m_secureScanout,
                colorTransition ? std::optional(item->hdrBlob) : std::nullopt);
        batch->candidate.properties.insert(batch->candidate.properties.end(),
                                           request.properties.begin(), request.properties.end());
        auto oldPlanes = output->m_pendingFrame.planes.empty() ? output->m_scanoutFrame.planes
                                                               : output->m_pendingFrame.planes;
        if (!output->m_enabled && oldPlanes.empty()) {
            PlaneContent disabled;
            disabled.planeId = output->m_config.planeId;
            oldPlanes.push_back(disabled);
        }
        // Power-off must not wait for a secure frame. If a later GPU rejects
        // its commit, keep an uncertified route dark, never replay its planes.
        item->parkOnCompensation = devices.size() > 1 && uncertified(output);
        batch->parksUncertifiedRoute |= item->parkOnCompensation;
        const bool park = item->parkOnCompensation;
        const auto previous = output->m_scanout->buildRequest(
                park ? std::vector<PlaneContent>() : oldPlanes, true,
                park ? 0 : output->m_modeBlobId, park || !output->m_enabled,
                output->m_secureScanout,
                colorTransition ? std::optional(park ? 0u : output->m_hdrMetadataBlob) : std::nullopt,
                &output->m_scanout->m_color);
        batch->previous.properties.insert(batch->previous.properties.end(),
                                          previous.properties.begin(), previous.properties.end());
        prepared.push_back(std::move(item));
    }
    DrmCommitStatus outcome = DrmCommitStatus::Success;
    if (testOnly) {
        for (const auto &batch : batches) {
            device = batch->device;
            DrmCommitCoordinator coordinator(batch->device);
            outcome = coordinator.execute(batch->candidate, true, DRM_MODE_ATOMIC_ALLOW_MODESET,
                                          nullptr, valid);
            if (outcome != DrmCommitStatus::Success)
                break;
        }
        return report(outcome);
    }
    std::vector<DrmDeviceTransaction> transactions;
    for (const auto &owned : batches) {
        auto *batch = owned.get();
        std::string key = std::to_string(transactions.size());
        for (const auto &change : configuration)
            if (change.output->m_device == batch->device && change.output->m_backend)
                key = change.output->m_backend->devicePath();
        transactions.push_back({key,
                             [&, batch] {
                                 device = batch->device;
                                 DrmCommitCoordinator coordinator(batch->device);
                                 outcome = coordinator.execute(batch->candidate, true,
                                                               DRM_MODE_ATOMIC_ALLOW_MODESET,
                                                               nullptr, valid);
                                 return outcome == DrmCommitStatus::Success;
                             },
                             [&, batch] {
                                 device = batch->device;
                                 if (!valid()) {
                                     outcome = DrmCommitStatus::Invalidated;
                                     return false;
                                 }
                                 batch->committed = batch->device->atomicCommit(
                                         batch->candidate, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                                 if (!batch->committed)
                                     outcome = DrmCommitStatus::CommitFailed;
                                 return batch->committed;
                             },
                             [batch] {
                                 batch->restored = batch->device->atomicCommit(
                                         batch->previous, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                                 // For an unowned route this compensation parks
                                 // the CRTC; it cannot restore the old master's frame.
                                 return batch->restored && !batch->inherited
                                         && !batch->parksUncertifiedRoute;
                             }});
    }
    const auto committed = DrmMultiDeviceCommitCoordinator::run(transactions, 0, [&] {
        return valid() ? 0 : 1;
    });
    if (!committed.succeeded) {
        detail = committed.failedDevice + ": " + committed.message;
        CF_WARNING(cfDrm) << detail;
        if (outcome == DrmCommitStatus::Success)
            outcome = DrmCommitStatus::Invalidated;
        for (const auto &batch : batches)
            if (batch->committed
                && (!batch->restored || batch->inherited || batch->parksUncertifiedRoute))
                outcome = DrmCommitStatus::RollbackFailed;
        if (outcome != DrmCommitStatus::RollbackFailed)
            return report(outcome);
    }
    std::vector<std::pair<DrmOutput *, uint64_t>> discarded;
    for (auto &item : prepared) {
        auto *output = item->output;
        auto *batch = batchFor(output->m_device);
        if (!committed.succeeded) {
            if (!batch->committed || (batch->restored && !item->parkOnCompensation))
                continue;
            if (batch->restored) {
                // The safe compensation was acknowledged: the head is detached
                // until reprobe. Do not publish an attempted mode or new white.
                item->enabled = item->blanked = false;
                item->referenceWhite = output->requestedReferenceWhite();
            }
        }
        output->m_wakeup.stop();
        output->m_scheduler.suspend();
        for (const uint64_t frame : output->dropOutstandingFrames())
            discarded.push_back({output, frame});
        output->releaseScanoutBuffers();
        output->m_bufferFrame = 0;
        output->destroyModeBlob();
        output->destroyHdrBlob();
        output->m_hdrMetadataBlob = std::exchange(item->hdrBlob, 0u);
        output->m_hdrFailures = 0;
        output->m_referenceWhite = item->referenceWhite;
        output->m_clearInheritedHdr = false;
        output->m_enabled = item->enabled;
        output->m_blanked = item->blanked;
        // Proven blocking candidate, or a proven dark compensation. A
        // failed compensation invalidates the claim until another commit.
        output->m_transportConfirmed = committed.succeeded || batch->restored;
        output->m_crtcState = output->m_transportConfirmed
                ? (item->enabled ? display::CrtcState::Enabled : display::CrtcState::Disabled)
                : display::CrtcState::Unknown;
        if (!item->enabled || item->blanked || output->hdrActive())
            output->hideCursor();
        output->m_scanout->m_activePlanes.clear();
        if (!item->enabled)
            continue;
        output->m_renderer->releaseTarget(output->m_target.get());
        output->m_target.reset();
        if (output->m_gbmSurface)
            gbm_surface_destroy(output->m_gbmSurface);
        output->m_gbmSurface = std::exchange(item->surface, nullptr);
        output->m_target = std::move(item->target);
        output->m_iccCapable = !output->m_iccPath.empty()
                && output->m_renderer->canStageIcc(output->m_target->size());
        output->m_modeBlobId = std::exchange(item->blob, 0);
        output->m_config.mode = item->mode;
        output->m_scanout->m_config.modeSize = output->size();
        output->m_scanout->m_activePlanes = {output->m_config.planeId};
        if (output->hdrActive()) {
            const bool held = output->m_scanout->m_heldRequest.has_value();
            output->m_scanout->acceptHdrBypass();
            if (held)
                output->prepareOutputColor();
        } else {
            output->m_scanout->acceptPendingColor();
        }
        output->m_scanoutFrame.planes = {item->buffer->primary};
        output->m_scanoutFrame.composited = std::move(item->buffer);
        if (output->m_cursor)
            output->m_cursor->setTint(output->m_scanoutFrame.bakedGains);
        output->m_scanoutFrame.secure =
                output->m_secureScanout && isSecureConfiguration(output->m_scanoutFrame.planes);
        output->m_needsRecoveryModeset = false;
        output->m_scanoutUncertain = false; // Successful blocking modeset.
        output->m_lastPresentedSecure = output->m_scanoutFrame.secure;
        output->m_scheduler.setPeriod(framePeriod(output->pacingRate()));
        if (committed.succeeded && !item->blanked) {
            output->m_scheduler.resume();
            output->m_forceFrame = true;
            output->scheduleFrame(Reason::Scene);
        }
    }
    // All outputs now reflect the transaction, including black first frames.
    for (const auto &item : prepared)
        item->output->notifyIccChange();
    // Observers must see every route updated before any completion notification.
    for (const auto &[output, frame] : discarded)
        output->frameDiscarded(frame);
    return report(outcome);
}

bool DrmOutput::fillModesetBuffer(render::EglRenderTarget *target, const base::Size &size,
                                  bool copyScanout, bool hdr, int referenceWhite)
{
    const auto previous = m_renderer->outputContext();
    auto context = render::OutputRenderContext {m_config.name, base::Rect(size), size, 1, 0, 0};
    if (hdr) {
        context.colorMode = render::OutputColorMode::HdrPq;
        context.peakLuminance = hdrPeakLuminance();
        context.referenceWhite = std::min(float(referenceWhite), hdrPeakLuminance());
        context.hdrNightLightStrength = requestedHdrNightLightStrength();
    }
    m_renderer->setOutputContext(context);
    // The CRTC's current frame carries over into the new mode; a blocked
    // session stays black.
    render::DmaBufAttributes current;
    const bool copy = copyScanout && !scanoutMayHaveBakedColor()
            && m_liveLuminance.expired() && !m_luminanceRestoring && m_luminanceRequested.isIdentity()
            && (!m_secureScanout || m_carryOverWhileSecure)
            && m_device->exportCrtcFramebuffer(m_config.crtcId, &current) && current.size == size;
    if (!m_renderer->beginFrame(target)) {
        m_renderer->setOutputContext(previous);
        return false;
    }
    m_renderer->clear({0, 0, 0, 1});
    // Imported once the target is current, and kept until the frame has ended.
    std::shared_ptr<render::Texture> texture = copy ? m_renderer->importDmaBuf(current) : nullptr;
    const base::Rect viewport(size);
    if (texture && m_keepCarriedFrame) {
        // A copy, not the import: the other master may still draw into its buffer.
        m_renderer->renderToTexture(m_carriedFrame, viewport, [&] {
            m_renderer->drawTexture(texture.get(), viewport, 1.0f);
        });
        if (m_carriedFrame)
            m_carriedFrame->label = "carried frame";
    }
    if (texture)
        m_renderer->drawTexture(texture.get(), viewport, 1.0f);
    const bool succeeded = m_renderer->endFrame();
    m_renderer->setOutputContext(previous);
    return succeeded;
}

bool DrmOutput::createModeBlob()
{
    destroyModeBlob();
    if (!m_device->createPropertyBlob(&m_config.mode, sizeof(m_config.mode), &m_modeBlobId)) {
        CF_CRITICAL(cfDrm) << "Failed to create the mode property blob";
        return false;
    }
    return true;
}

void DrmOutput::destroyModeBlob()
{
    if (m_modeBlobId) {
        m_device->destroyPropertyBlob(m_modeBlobId);
        m_modeBlobId = 0;
    }
}

void DrmOutput::destroyHdrBlob()
{
    if (m_hdrMetadataBlob)
        m_device->destroyPropertyBlob(std::exchange(m_hdrMetadataBlob, 0u));
}

void DrmOutput::noteHdrFailure()
{
    if (!hdrActive() || ++m_hdrFailures != 3)
        return;
    CF_WARNING(cfDrm) << "HDR rendering failed on" << publicName() << "; requesting SDR";
    core::mainLoop()->post([output = weakPtr()] {
        if (output && output->hdrActive() && output->m_hdrFailures >= 3)
            output->hdrRenderFailed();
    });
}

bool DrmOutput::enable()
{
    if (m_enabled)
        return true;
    if (!m_target || !m_renderer || !m_scanout || !m_acquireBuffer || !createModeBlob())
        return false;
    if (!m_hdrMetadataBlob && m_sdrColorPending)
        prepareOutputColor();
    auto &resume = !m_pendingFrame.planes.empty() ? m_pendingFrame : m_scanoutFrame;
    if (!resume.planes.empty() && ((resume.iccEpoch && resume.iccEpoch != m_iccEpoch)
        || (resume.luminanceEpoch && resume.luminanceEpoch != m_luminanceEpoch)
        || (m_secureScanout && !resume.secure))) {
        // Never light a revoked calibration/session just to free a GBM slot.
        if (!m_scanout->disable(m_hdrMetadataBlob ? std::optional(0u) : std::nullopt))
            return false;
        releaseScanoutBuffers();
        m_crtcState = display::CrtcState::Disabled;
        m_transportConfirmed = true;
        m_scanoutUncertain = false;
        m_bufferFrame = 0;
        notifyPresentationState();
    }
    if (!m_pendingFrame.planes.empty() || !m_scanoutFrame.planes.empty()) {
        // Resume without requiring a third GBM buffer while both old frames may
        // still be held. A blocking modeset first establishes known scanout.
        const bool keepPending = !m_pendingFrame.planes.empty();
        SubmittedFrame &retained = keepPending ? m_pendingFrame : m_scanoutFrame;
        m_scheduler.resume();
        const auto frame = m_scheduler.begin();
        // The retained buffer cannot be repainted until we release one of the
        // GBM slots. If its baked gains are stale, restore the matching old
        // hardware state for this modeset; Resume draws the new plan once.
        const bool keepColor = retained.bakedGains != bakedGains();
        if (!frame || !commit(retained.planes, true, frame, keepColor, !retained.bakedGains.isIdentity())) {
            m_scheduler.suspend();
            return false;
        }
        m_presentations.submitted(frame, retained.presentation);
        if (m_cursor)
            m_cursor->setTint(retained.bakedGains);
        if (keepPending) {
            retire(m_scanoutFrame, render::SyncFence());
            m_scanoutFrame = std::move(m_pendingFrame);
            m_pendingFrame = SubmittedFrame();
        }
        m_bufferFrame = 0;
        m_enabled = true;
        retireUncertainPrior(render::SyncFence());
        m_scanoutUncertain = false; // The retained FB was synchronously reasserted.
        m_lastPresentedSecure = m_scanoutFrame.secure;
        notifyIccChange();
        m_outstanding.push_back(frame);
        m_scheduler.submitted(frame);
        scheduleFrame(Reason::Resume);
        CF_INFO(cfDrm) << "Output resumed with retained scanout:" << m_config.name;
        return true;
    }
    m_enabled = true;
    m_scheduler.resume();
    const auto frame = m_scheduler.begin();
    if (!frame || !renderFrame(frame, true)) {
        if (frame)
            frameDiscarded(frame);
        std::erase(m_outstanding, frame);
        m_enabled = false;
        m_scheduler.suspend();
        notifyPresentationState();
        return false;
    }
    m_scheduler.submitted(frame);
    frameDrawn(frame, aimedNs());
    // A successful blocking bootstrap is not a newly presented scene. A
    // saved non-identity preference needs one real normal frame even idle.
    if (m_restoreSavedLuminance && m_luminanceAllowed)
        warmUp();
    CF_INFO(cfDrm) << "Output enabled:" << m_config.name;
    return true;
}

bool DrmOutput::retireForReprobe(bool connectorExists, bool keepRoute)
{
    m_retiring = true;
    updateIccTransaction();
    updateLuminanceTransaction();
    notifyPresentationState();
    m_wakeup.stop();
    m_flipTimeout.stop();
    m_scheduler.suspend();
    hideCursor();
    if (!m_sessionActive || !m_sessionActive())
        return false;
    const auto showsClientBuffer = [this] {
        std::vector<const SubmittedFrame *> frames {&m_scanoutFrame, &m_pendingFrame};
        if (m_queuedFrame)
            frames.push_back(&m_queuedFrame->submitted);
        return std::any_of(frames.begin(), frames.end(), [](const SubmittedFrame *frame) {
            return std::any_of(frame->planes.begin(), frame->planes.end(),
                               [](const PlaneContent &content) {
                                   return content.isDirectScanout();
                               });
        });
    };
    // The replacement has no metadata for these FBs. Don't let it export a
    // color-adjusted image as if it were an unadjusted desktop.
    const bool canRetain = keepRoute && connectorExists && !m_scanoutUncertain
            && !m_uncertainPrior && !scanoutMayHaveBakedColor()
            && !m_iccConfigured && !sdrIccPreviewing() && !m_hdrMetadataBlob
            && !showsClientBuffer() && m_liveLuminance.expired() && !m_luminanceRestoring
            && m_luminanceRequested.isIdentity();
    if (m_scanout && !canRetain) {
        auto request = m_scanout->buildRequest({}, true, 0, true, false,
                                               m_hdrMetadataBlob ? std::optional(0u) : std::nullopt);
        if (!connectorExists) {
            std::erase_if(request.properties, [this](const auto &property) {
                return property.objectId == m_config.connectorId;
            });
        }
        if (!m_device->atomicCommit(request, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr))
            return false;
    }
    m_enabled = false;
    notifyIccChange();
    for (const uint64_t frame : dropOutstandingFrames())
        frameDiscarded(frame);
    releaseScanoutBuffers();
    m_bufferFrame = 0;
    destroyModeBlob();
    destroyHdrBlob();
    m_presentations.abandon();
    m_prepareCallback = {};
    m_renderCallback = {};
    m_beginFrameCallback = {};
    m_scanoutPlanner = {};
    presentationSubmitted = {};
    return true;
}

void DrmOutput::disable()
{
    m_wakeup.stop();
    m_flipTimeout.stop();
    m_scheduler.suspend();
    for (const uint64_t frame : dropOutstandingFrames())
        frameDiscarded(frame);
    // An inactive session may still have old scanout references; both frames
    // are kept until their flip retires or a modeset replaces them.
    if (m_enabled) {
        if (m_sessionActive && m_sessionActive() && m_scanout
            && m_scanout->disable(m_hdrMetadataBlob ? std::optional(0u) : std::nullopt)) {
            m_crtcState = display::CrtcState::Disabled;
            m_transportConfirmed = true;
            destroyHdrBlob();
            releaseScanoutBuffers();
            m_bufferFrame = 0;
        } else {
            m_crtcState = display::CrtcState::Unknown;
            m_transportConfirmed = false;
        }
    } else if (!m_sessionActive || !m_sessionActive()) {
        m_crtcState = display::CrtcState::Unknown;
        m_transportConfirmed = false;
    }
    if (m_cursor)
        m_cursor->hide();
    m_enabled = false;
    notifyIccChange();
    m_lastPresentedSecure = false;
    destroyModeBlob();
}

void DrmOutput::retire(SubmittedFrame &frame, const render::SyncFence &fence)
{
    for (PlaneContent &content : frame.planes) {
        if (content.buffer)
            content.buffer->onScanoutReleased(fence.duplicate());
    }
    frame.composited.reset();
    frame = SubmittedFrame();
}

void DrmOutput::retireUncertainPrior(const render::SyncFence &fence)
{
    if (!m_uncertainPrior)
        return;
    retire(*m_uncertainPrior, fence);
    m_uncertainPrior.reset();
}

void DrmOutput::releaseScanoutBuffers()
{
    retireUncertainPrior(render::SyncFence());
    if (m_queuedFrame) {
        retire(m_queuedFrame->submitted, render::SyncFence());
        m_queuedFrame.reset();
    }
    retire(m_pendingFrame, render::SyncFence());
    retire(m_scanoutFrame, render::SyncFence());
}

std::vector<uint64_t> DrmOutput::dropOutstandingFrames()
{
    if (m_queuedFrame) {
        retire(m_queuedFrame->submitted, render::SyncFence());
        m_queuedFrame.reset();
    }
    return std::exchange(m_outstanding, {});
}

void DrmOutput::commitQueued()
{
    if (!m_queuedFrame)
        return;
    QueuedFrame queued = std::move(*m_queuedFrame);
    m_queuedFrame.reset();
    // A queued image predates the latest request. Hardware-only changes can
    // ride its flip, but baked pixels cannot be untinted (or tinted) by that
    // flip. Recompose rather than applying two different executors.
    const bool staleColor = queued.submitted.bakedGains != bakedGains()
            || queued.submitted.iccEpoch != m_iccEpoch
            || queued.submitted.luminanceEpoch != m_luminanceEpoch
            || queued.submitted.hdrNightLightStrength
                != (hdrActive() ? requestedHdrNightLightStrength() : 0.f);
    const bool shouldCommit = m_enabled && !m_blanked && !staleColor
            && (!queued.submitted.profiled || m_iccPass);
    const bool commitFailed = shouldCommit
            && !commit(queued.submitted.planes, false, queued.frame, false,
                       !queued.submitted.bakedGains.isIdentity());
    if (!shouldCommit || commitFailed) {
        if (commitFailed && queued.submitted.luminanceEpoch == m_luminanceEpoch)
            failLuminanceFrame();
        retire(queued.submitted, render::SyncFence());
        std::erase(m_outstanding, queued.frame);
        frameDiscarded(queued.frame);
        m_scheduler.failed(queued.frame);
        if (m_enabled && !m_blanked) {
            // Rendering this queued frame already consumed the demand and
            // advanced the scene's damage history. Submit its replacement
            // even if nothing in the scene changes again.
            m_forceFrame = m_retryFullRepaint = true;
            m_scheduler.request(Reason::Scene, true);
            if (hdrActive() && commitFailed)
                noteHdrFailure(); // An intentionally discarded stale animation frame is not a failed HDR transport.
        }
        return;
    }
    m_presentations.submitted(queued.frame, queued.submitted.presentation);
    queued.submitted.releaseFence = std::move(m_lastReleaseFence);
    retire(m_pendingFrame, render::SyncFence());
    m_pendingFrame = std::move(queued.submitted);
    m_bufferFrame = queued.frame;
}

void DrmOutput::clearPromotions()
{
    for (scene::SurfaceNode *node : m_promoted)
        node->setPromotedToOverlay(false);
    m_promoted.clear();
}

void DrmOutput::scheduleFrame(Reason reason)
{
    if (m_retiring || m_blanked)
        return;
    if (reason == Reason::Startup || reason == Reason::Resume)
        m_forceFrame = true;
    m_scheduler.request(reason, m_fullRepaintQuery && m_fullRepaintQuery());
    armWakeup();
}

void DrmOutput::warmUp()
{
    if (m_retiring || m_blanked)
        return;
    m_forceFrame = true;
    scheduleFrame(Reason::Scene);
}

void DrmOutput::armWakeup()
{
    const auto deadline = m_scheduler.deadline();
    if (!deadline) {
        m_wakeup.stop();
        return;
    }
    // Damage cannot push a deadline back; a flip that moved the slots can
    // bring it forward.
    if (m_wakeup.isActive() && *deadline >= m_armedDeadline)
        return;
    m_armedDeadline = *deadline;
    // Rounded down: OutputScheduler::begin() takes a wakeup within its slack
    // of the deadline, where rounding up would start the frame late.
    const auto remaining = *deadline - m_now();
    const auto ms = std::chrono::floor<std::chrono::milliseconds>(remaining).count();
    m_wakeup.start(std::chrono::milliseconds(std::max<int64_t>(0, ms)));
}

uint64_t DrmOutput::aimedNs() const
{
    const auto aimed = m_scheduler.frameTime() + m_scheduler.period();
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(aimed.time_since_epoch())
                           .count());
}

void DrmOutput::wakeup()
{
    const auto frame = m_scheduler.begin();
    const bool compositorChange = frame && std::exchange(m_compositorChange, false);
    const bool drawn = frame
            && (!m_beginFrameCallback
                || m_beginFrameCallback(std::chrono::duration<double, std::milli>(
                                                m_scheduler.sampleTime().time_since_epoch())
                                                .count(), m_forceFrame)
                || m_forceFrame);
    if (frame && !drawn) {
        m_scheduler.skipped(frame);
    } else if (frame) {
        const auto started = m_now();
        // A rejected KMS color stage may request one corrective frame during
        // commit. Consume this frame's demand, not the new one.
        const bool forced = std::exchange(m_forceFrame, false);
        const auto attemptedLuminanceEpoch = m_luminanceEpoch;
        const auto attemptedIccEpoch = m_iccEpoch;
        if (renderFrame(frame, false)) {
            m_retryFullRepaint = false;
            m_scheduler.submitted(frame);
            frameDrawn(frame, aimedNs());
            if (compositorChange && compositorFrameDrawn)
                compositorFrameDrawn();
            const auto took = m_now() - started;
            if (took > m_scheduler.period()) {
                CF_DEBUG(cfDrm) << "Composited frame" << frame << "for" << m_config.name << "in"
                                << std::chrono::duration<double, std::milli>(took).count()
                                << "ms, longer than its refresh period";
            }
        } else {
            m_forceFrame = m_forceFrame || forced;
            std::erase(m_outstanding, frame);
            frameDiscarded(frame);
            m_scheduler.failed(frame);
            if (attemptedIccEpoch == m_iccEpoch)
                rejectIccAck();
            if (attemptedLuminanceEpoch == m_luminanceEpoch)
                failLuminanceFrame();
            else {
                // A new presentation request staged during drawing has not
                // failed just because an older frame failed to commit.
                m_forceFrame = m_retryFullRepaint = true;
                m_scheduler.request(Reason::Scene, true);
            }
            if (hdrActive() && attemptedLuminanceEpoch == m_luminanceEpoch
                && attemptedIccEpoch == m_iccEpoch) {
                m_forceFrame = true;
                noteHdrFailure();
            }
        }
    }
    armWakeup();
}

bool DrmOutput::renderFrame(uint64_t frame, bool modeset)
{
    bool prepared = false;
    if (renderAttempt(frame, modeset, m_directScanoutEnabled, prepared))
        return true;
    if (!m_directScanoutEnabled || hdrActive() || !m_enabled)
        return false;

    // A configuration that passed TEST_ONLY can still fail the real commit; the
    // frame is then composited.
    CF_WARNING(cfDrm) << "Hardware plane commit failed; compositing this frame instead";
    return renderAttempt(frame, modeset, false, prepared, true);
}

bool DrmOutput::renderAttempt(uint64_t frame, bool modeset, bool allowPromotion, bool &prepared,
                              bool retry)
{
    if (!m_enabled || m_blanked)
        return false;
    // A double-buffered GBM surface may have no FB left to paint while the
    // ambiguous front and its successor are both held. Reassert the latter
    // synchronously without allocating or mislabelling its color/security.
    if (m_scanoutUncertain && m_uncertainPrior && !m_bufferFrame
        && !(m_hasFreeBuffer ? m_hasFreeBuffer()
                            : !m_gbmSurface || gbm_surface_has_free_buffers(m_gbmSurface))) {
        if ((m_secureScanout && !m_scanoutFrame.secure)
            || (m_scanoutFrame.iccEpoch && m_scanoutFrame.iccEpoch != m_iccEpoch)
            || (m_scanoutFrame.luminanceEpoch && m_scanoutFrame.luminanceEpoch != m_luminanceEpoch)) {
            // Never reassert the old session to free its FB. A confirmed
            // blocking disable detaches every plane from this CRTC. Keep it
            // dark until fresh secure pixels are ready; failures keep all holds.
            if (!m_scanout->disable(m_hdrMetadataBlob ? std::optional(0u) : std::nullopt))
                return false;
            hideCursor();
            releaseScanoutBuffers();
            m_crtcState = display::CrtcState::Disabled;
            m_transportConfirmed = true;
            m_scanoutUncertain = false;
            m_needsRecoveryModeset = true;
            m_lastPresentedSecure = false;
        } else {
            if (!commit(m_scanoutFrame.planes, true, 0, true, !m_scanoutFrame.bakedGains.isIdentity()))
                return false;
            retireUncertainPrior(render::SyncFence());
            m_scanoutUncertain = false;
            m_lastPresentedSecure = m_scanoutFrame.secure;
            if (m_cursor)
                m_cursor->setTint(m_scanoutFrame.bakedGains);
        }
        notifyIccChange();
    }
    modeset |= m_needsRecoveryModeset;
    const auto mode = hdrActive() ? render::OutputColorMode::HdrPq : render::OutputColorMode::Sdr;
    // beginFrame chooses a target and may allocate the working space; never use
    // the previous head's transfer, viewport, white level or tagged-content flag.
    // A composition retry still needs the geometry installed by this frame's prepare.
    if (!prepared) {
        render::OutputRenderContext context {m_config.name, base::Rect(size()), size(), 1, 0, frame};
        context.colorMode = mode;
        context.presentationLuminance = m_luminanceRequested;
        if (mode == render::OutputColorMode::HdrPq) {
            context.peakLuminance = hdrPeakLuminance();
            context.referenceWhite = hdrReferenceWhite();
            context.hdrNightLightStrength = requestedHdrNightLightStrength();
        }
        m_renderer->setOutputContext(std::move(context));
    }
    if (!m_renderer->beginFrame(m_target.get()))
        return false;

    render::PresentationSubmission presentation;

    struct ResetCapture {
        render::Renderer *renderer;

        ~ResetCapture()
        {
            renderer->presentationSubmission = nullptr;
            renderer->frameTime = -1;
            renderer->framePeriod = 0;
        }
    } resetCapture {m_renderer};

    m_renderer->presentationSubmission = &presentation;
    m_renderer->frameTime = std::chrono::duration<double, std::milli>(
                                    m_scheduler.sampleTime().time_since_epoch())
                                    .count();
    m_renderer->framePeriod =
            std::chrono::duration<double, std::milli>(m_scheduler.period()).count();
    ++m_frameCount;
    if (std::find(m_outstanding.begin(), m_outstanding.end(), frame) == m_outstanding.end())
        m_outstanding.push_back(frame);
    if (!prepared && m_prepareCallback)
        m_prepareCallback(*m_renderer, frame);
    prepared = true;
    if (m_renderer->outputContext().colorMode != mode
        || m_renderer->outputContext().presentationLuminance != m_luminanceRequested
        || (mode == render::OutputColorMode::HdrPq
            && m_renderer->outputContext().hdrNightLightStrength != requestedHdrNightLightStrength())) {
        m_renderer->cancelFrame();
        return false;
    }

    // Freeze the exact output transform represented by these pixels before
    // any scene/plane/presentation callback can stage a new color request.
    const auto renderedIccEpoch = m_iccEpoch;
    const auto renderedLuminanceEpoch = m_luminanceEpoch;
    const auto renderedLuminance = m_renderer->outputContext().presentationLuminance;
    const auto renderedNightLight = mode == render::OutputColorMode::HdrPq
            ? m_renderer->outputContext().hdrNightLightStrength : 0.f;
    const auto renderScene = m_renderCallback;

    // The primary plane's current framebuffer stands in for this frame's: same
    // size, format and modifier.
    PlaneContent composited;
    if (!m_scanoutFrame.planes.empty() && !m_scanoutFrame.planes.front().isDirectScanout())
        composited = m_scanoutFrame.planes.front();

    scene::OverlayPlan plan;
    std::vector<PlaneContent> planes;
    // A plane the blend cannot reach would show untinted; the cursor's image
    // carries the tint instead.
    const auto gains = bakedGains();
    const bool blended = !gains.isIdentity();
    // Hold the selected GPU pass even if another request clears it during a
    // scene callback. It belongs to this frame's immutable color epoch.
    const auto profile = hdrActive() ? std::shared_ptr<render::IccDisplayPass>() : m_iccPass;
    if (allowPromotion && !hdrActive() && !profile && !blended && !needsLuminanceComposition()
        && !m_secureScanout && !modeset && m_scanout
        && m_scanoutPlanner) {
        plan = m_scanoutPlanner(size(), m_scanout->maxOverlays());
        planes = m_scanout->validate(plan, composited, m_modeBlobId);
    }

    const bool direct = !planes.empty() && planes.front().isDirectScanout();
    for (PlaneContent &content : planes) {
        if (!content.node)
            continue;
        content.node->setPromotedToOverlay(true);
        m_promoted.push_back(content.node);
        presentation.add(content.node->presentationContent(), true);
    }

    std::unique_ptr<CompositedBuffer> compositedBuffer;
    render::GpuTimer::Mark drawnMark;
    render::SyncFence drawnFence;
    if (direct) {
        m_renderer->cancelFrame();
        m_compositedOverlays.clear();
    } else {
        std::vector<std::pair<uint64_t, base::Rect>> overlays;
        for (size_t i = 1; i < planes.size(); ++i) {
            const auto &plane = planes[i];
            if (plane.node)
                overlays.emplace_back(plane.node->damageId(), plane.displayRect);
        }
        // Changes in which pixels are composited are not necessarily scene
        // mutations. Rebuild on a layout change (and on retry), but let EGL
        // repair ordinary damage if only a stable overlay's buffer changed.
        if (retry || overlays != m_compositedOverlays) {
            const auto viewport = m_renderer->outputContext().logicalViewport;
            m_renderer->prepareDamage(viewport.isEmpty() ? base::Rect(size()) : viewport,
                                      {});
        }
        // A buffer kept from an earlier frame holds another tint, or none.
        if (m_retryFullRepaint || blended || profile || m_untintedRepaints > 0)
            m_renderer->invalidateFrame();
        if (renderScene)
            renderScene(*m_renderer, frame);
        if (m_renderer->outputContext().colorMode != mode
            || m_renderer->outputContext().presentationLuminance != renderedLuminance
            || (mode == render::OutputColorMode::HdrPq
                && m_renderer->outputContext().hdrNightLightStrength != renderedNightLight)) {
            m_renderer->cancelFrame();
            clearPromotions();
            return false;
        }
        // After the scene and the captures that copy it, which stay untinted.
        if (blended && !profile)
            m_renderer->tintFrame(gains);
        if (m_renderer->marksDrawn())
            drawnMark = m_renderer->markDrawn();
        else
            drawnFence = m_renderer->createReleaseFence();
        bool iccFailed = false;
        if (!m_enabled || !m_renderer->endDisplayFrame(profile.get(), gains, iccFailed)) {
            clearPromotions();
            if (iccFailed && profile) {
                // An obsolete pass must not tear down a different live profile.
                if (renderedIccEpoch != m_iccEpoch || m_iccPass != profile)
                    return false;
                m_iccPass.reset();
                m_iccDiagnostic = "Display profile GPU pass failed; using unprofiled SDR";
                // Revoke the failed candidate before any gain callback can
                // publish state: a synchronous observer may try to Keep.
                // Do not clear the restored pass after local rollback.
                revokeIccCandidate();
                // A failed downstream stage cannot certify these gain pixels.
                if (renderedLuminanceEpoch == m_luminanceEpoch)
                    failLuminanceFrame();
                CF_WARNING(cfDrm) << "Display profile GPU pass failed; restoring previous selection or unprofiled SDR on"
                                  << publicName();
                m_untintedRepaints = kSwapBuffers;
                notifyIccChange();
                // Repaint from the original scene, not a partially processed buffer.
                return renderAttempt(frame, modeset, false, prepared, true);
            }
            return false;
        }
        m_compositedOverlays = std::move(overlays);
        if (blended)
            m_untintedRepaints = 0;
        else if (m_untintedRepaints > 0)
            --m_untintedRepaints;
        compositedBuffer = m_acquireBuffer();
        if (!compositedBuffer) {
            CF_WARNING(cfDrm) << "Failed to obtain a framebuffer for the composited frame";
            clearPromotions();
            return false;
        }
        PlaneContent primary = compositedBuffer->primary;
        primary.planeId = planes.empty() ? m_config.planeId : planes.front().planeId;
        primary.displayRect = base::Rect(size());
        if (planes.empty())
            planes.push_back(std::move(primary));
        else
            planes.front() = std::move(primary);
    }

    const bool secure = m_secureScanout && isSecureConfiguration(planes)
            && (!m_secureContentCheck || m_secureContentCheck(m_renderer->frameTime));
    if (m_needsRecoveryModeset && m_secureScanout && !secure) {
        clearPromotions();
        return false; // Recovery stays dark; a later lock frame retries the modeset.
    }
    const bool queue = !modeset && m_bufferFrame != 0;
    if (!queue && !commit(planes, modeset, frame, false, blended)) {
        clearPromotions();
        return false;
    }

    if (direct)
        ++m_directScanoutFrames;
    if (planes.size() > 1)
        ++m_overlayFrames;
    if (presentationSubmitted)
        presentationSubmitted(presentation);
    SubmittedFrame submitted;
    submitted.bakedGains = gains;
    submitted.hdrNightLightStrength = renderedNightLight;
    submitted.profiled = bool(profile);
    submitted.iccEpoch = renderedIccEpoch;
    submitted.luminanceEpoch = renderedLuminanceEpoch;
    submitted.presentationLuminance = renderedLuminance;
    submitted.luminanceScene = !direct && bool(renderScene);
    submitted.presentation = std::move(presentation);
    if (!queue)
        m_presentations.submitted(frame, submitted.presentation);
    submitted.planes = std::move(planes);
    submitted.composited = std::move(compositedBuffer);
    submitted.drawnMark = std::move(drawnMark);
    submitted.drawnFence = std::move(drawnFence);
    if (!queue)
        submitted.releaseFence = std::move(m_lastReleaseFence);
    submitted.secure = secure;
    for (PlaneContent &content : submitted.planes) {
        if (content.buffer)
            content.buffer->onScanoutAcquired();
    }

    if (queue) {
        if (m_queuedFrame) {
            const uint64_t stale = m_queuedFrame->frame;
            retire(m_queuedFrame->submitted, render::SyncFence());
            m_queuedFrame.reset();
            frameDiscarded(stale);
            m_scheduler.failed(stale);
        }
        m_queuedFrame = QueuedFrame {frame, std::move(submitted)};
    } else if (modeset) {
        // A blocking modeset has already taken effect, so the previous frame is
        // done being read the moment it returns.
        releaseScanoutBuffers();
        m_scanoutFrame = std::move(submitted);
        if (m_cursor)
            m_cursor->setTint(m_scanoutFrame.bakedGains);
        m_scanoutUncertain = false;
        notifyIccChange();
        m_lastPresentedSecure = m_scanoutFrame.secure;
        m_bufferFrame = 0;
    } else {
        retire(m_pendingFrame, render::SyncFence());
        m_pendingFrame = std::move(submitted);
        m_bufferFrame = frame;
    }

    clearPromotions();
    return true;
}

void DrmOutput::dispatchPageFlip(FlipEvent event, uint32_t seconds, uint32_t microseconds,
                                 uint32_t sequence)
{
    if (event.output)
        event.output->onPageFlip(event.frame, seconds, microseconds, sequence);
}

void DrmOutput::onPageFlip(uint64_t frame, uint32_t seconds, uint32_t microseconds,
                           uint32_t sequence)
{
    if (!m_events.erase(frame))
        return; // One unique kernel event per token.
    // virtio-gpu stamps every flip with sequence 0 under a made-up refresh, so
    // such an output is paced at 60 Hz.
    if (!m_unsynced && sequence == 0 && m_lastSequence == 0 && m_completions > 0
        && !m_device->flipTimesMarkRefresh()) {
        m_unsynced = true;
        m_scheduler.setPeriod(framePeriod(pacingRate()));
        CF_INFO(cfDrm) << m_config.name << "has no vblank; pacing at" << pacingRate()
                       << "Hz instead of the mode's" << refreshRate();
    }
    m_presentations.complete(frame, seconds, microseconds, sequence, m_monotonicClock,
                             pacingRate(), presentationOutput);
    const uint32_t timeMs = seconds * 1000u + microseconds / 1000u;
    ++m_completions;
    m_lastSequence = sequence;
    m_lastTimeMs = timeMs;
    // std::steady_clock is CLOCK_MONOTONIC on Linux, the clock a monotonic
    // DRM device stamps its events with.
    std::optional<render::OutputScheduler::Time> presented;
    if (m_monotonicClock && microseconds < 1000000) {
        presented = render::OutputScheduler::Time(std::chrono::seconds(seconds)
                                                  + std::chrono::microseconds(microseconds));
    }
    finishFlip(frame, timeMs, FlipEvidence::KernelEvent, presented);
}

void DrmOutput::finishFlip(uint64_t frame, uint32_t timeMs, FlipEvidence evidence,
                           std::optional<render::OutputScheduler::Time> presented)
{
    if (m_events.empty())
        m_flipTimeout.stop();
    else
        m_flipTimeout.start();
    // A legacy cursor ioctl is independent of the atomic primary flip. Use
    // the gains of the buffer KMS actually accepted, not a frame being
    // rendered or queued: that frame may be rejected or discarded. Set the
    // gain before releasing deferred cursor uploads for this flip.
    const bool hasPending = frame == m_bufferFrame && !m_pendingFrame.planes.empty();
    // A genuine event can lack a usable timestamp. Conversely, a watchdog
    // tick is not presentation evidence. Only accept its CRTC out-fence if
    // the kernel actually identifies it as a successfully signaled sync_file.
    const bool latched = evidence == FlipEvidence::KernelEvent
            || (hasPending && (m_pendingLatchGuaranteed
                               || m_pendingFrame.releaseFence.signalTimeNs().has_value()));
    if (m_cursor && hasPending && latched)
        m_cursor->setTint(m_pendingFrame.bakedGains);
    if (m_cursor && m_events.empty())
        m_cursor->setFlipPending(false);
    if (hasPending) {
        if (const auto done = m_renderer ? m_renderer->drawnAt(m_pendingFrame.drawnMark)
                                         : std::nullopt) {
            m_scheduler.drawn(frame, *done);
        } else if (const auto done = m_pendingFrame.drawnFence.signalTimeNs()) {
            m_scheduler.drawn(frame,
                              render::OutputScheduler::Time(std::chrono::nanoseconds(*done)));
        }
        m_pendingFrame.drawnMark = {};
        m_pendingFrame.drawnFence.reset();
        // Returning the previous client's buffer or GBM slot before knowing
        // KMS stopped reading it can alter pixels still on screen. Hold it
        // alongside the last submission until a verified replacement (the
        // next commit blocks) or a successful modeset/disable.
        if (latched) {
            retireUncertainPrior(m_pendingFrame.releaseFence);
            retire(m_scanoutFrame, m_pendingFrame.releaseFence);
        } else {
            m_uncertainPrior.emplace(std::move(m_scanoutFrame));
        }
        m_scanoutFrame = std::move(m_pendingFrame);
        // Even a latched watchdog/fence is not sufficient to accept an
        // interactive color preview. Wait for a newly rendered kernel flip.
        m_scanoutFrame.luminancePresented = evidence == FlipEvidence::KernelEvent;
        if (evidence != FlipEvidence::KernelEvent)
            rejectLuminanceAck();
        const bool replace = !latched && !m_scanoutUncertain && !m_queuedFrame;
        m_scanoutUncertain = !latched;
        if (latched)
            m_crtcState = display::CrtcState::Enabled;
        m_lastPresentedSecure = latched && m_scanoutFrame.secure;
        notifyIccChange();
        m_pendingFrame = SubmittedFrame();
        m_bufferFrame = 0;
        // Before anyone hears of this completion: the next frame is already
        // drawn, and every microsecond it waits here is latency.
        commitQueued();
        if (replace && m_enabled && !m_blanked)
            warmUp(); // Try once on an idle desktop, never loop on a stuck CRTC.
    }
    // A device without vblank stamps when the host finished, which is no
    // refresh to lay the slots on.
    if (m_scheduler.complete(frame, m_unsynced ? std::nullopt : presented)) {
        std::erase(m_outstanding, frame);
        if (evidence == FlipEvidence::KernelEvent) {
            imagePresented(frame, presented ? uint64_t(std::chrono::nanoseconds(
                                                       presented->time_since_epoch()).count()) : 0);
            framePresented(timeMs, frame);
        } else {
            // Free the scheduler slot without reporting a fabricated display
            // time, presentation feedback or session-lock completion.
            frameDiscarded(frame);
        }
    }
    armWakeup();
}

void DrmOutput::onFlipTimeout()
{
    if (m_events.empty())
        return;
    const auto oldest = m_events.begin();
    const uint64_t frame = oldest->first;
    CF_WARNING(cfDrm) << "No page flip event on" << m_config.name << "for frame" << frame
                      << "within"
                      << std::chrono::duration_cast<std::chrono::milliseconds>(m_flipTimeout.interval())
                                .count()
                     << "ms; no longer waiting for it";
    retireEvent(std::move(oldest->second));
    m_events.erase(oldest);
    m_presentations.abandon(frame);
    finishFlip(frame, 0, FlipEvidence::Watchdog, std::nullopt);
}

void DrmOutput::retireEvent(std::unique_ptr<FlipEvent> event)
{
    event->output = nullptr;
    if (m_backend)
        m_backend->retainFlipEvent(std::move(event));
    else if (m_retireEvent)
        m_retireEvent(std::move(event));
}

void DrmOutput::reportStats() const
{
    CF_INFO(base::LogCategory::defaultCategory()) << statsLine();
}

std::string DrmOutput::statsLine() const
{
    const auto &s = m_scheduler.stats();
    const auto ms = [](std::chrono::steady_clock::duration duration) {
        return std::chrono::duration<double, std::milli>(duration).count();
    };
    std::string line;
    const auto add = [&line](const auto &value) {
        if (!line.empty())
            line += ' ';
        using Value = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, bool>)
            line += value ? "true" : "false";
        else if constexpr (std::is_floating_point_v<Value>)
            line += base::strings::number(double(value));
        else if constexpr (std::is_arithmetic_v<Value>)
            line += std::to_string(value);
        else
            line += value;
    };
    add("Output scheduling");
    add('"' + m_config.name + '"');
    add("duration-ms");
    add(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                              - m_statsStart)
                .count());
    add("process-CPU-ms");
    add(1000.0 * (std::clock() - m_cpuStart) / CLOCKS_PER_SEC);
    add("refresh-Hz");
    add(refreshRate());
    add("pacing-Hz");
    add(pacingRate());
    add("period-ns");
    add(std::chrono::duration_cast<std::chrono::nanoseconds>(m_scheduler.period()).count());
    for (const auto &[label, value] : {std::pair<const char *, uint64_t> {"renders", m_frameCount},
                                       {"KMS-commits", m_commits},
                                       {"normal-commits", m_flipCommits},
                                       {"unique-completions", m_completions},
                                       {"missed-slots", s.missed},
                                       {"late-demand", s.lateDemand},
                                       {"requests", s.requests},
                                       {"coalesced", s.coalesced},
                                       {"failures", s.failures},
                                       {"stale-completions", s.staleCompletions},
                                       {"skipped", s.skips},
                                       {"direct-scanout-frames", m_directScanoutFrames},
                                       {"overlay-frames", m_overlayFrames},
                                       {"plane-test-failures",
                                        m_scanout ? m_scanout->testFailures() : 0},
                                       {"scanout-import-failures",
                                        m_scanout ? m_scanout->importFailures() : 0}}) {
        add(label);
        add(value);
    }
    add("hardware-cursor");
    add(m_cursor != nullptr);
    add("last-kernel-sequence");
    add(m_lastSequence);
    add("last-kernel-time-ms");
    add(m_lastTimeMs);
    add("draw-budget-ms");
    add(ms(m_scheduler.drawBudget()));
    add("slowest-draw-ms");
    add(ms(m_scheduler.slowestDrawTime()));
    add("reasons startup/resume/scene/surface/decoration");
    for (int i = 0; i < 5; ++i)
        add(s.reasons[i]);
    return line;
}

bool DrmOutput::commit(const std::vector<PlaneContent> &planes, bool modeset, uint64_t frame,
                       bool keepAppliedColor, bool hasBakedGains)
{
    if (!m_scanout)
        return false;

    FlipEvent *token = nullptr;
    if (frame) {
        auto event = std::make_unique<FlipEvent>(FlipEvent {weakPtr(), frame});
        token = event.get();
        m_events.emplace(frame, std::move(event));
    }

    render::SyncFence releaseFence;
    const std::optional<uint32_t> hdr = m_hdrMetadataBlob || m_clearInheritedHdr
            ? std::optional(m_hdrMetadataBlob) : std::nullopt;
    const bool previouslyHeld = m_scanout->m_heldRequest.has_value();
    const bool ok = m_scanout->commit(planes, modeset, token, m_modeBlobId,
                                      modeset ? nullptr : &releaseFence, m_secureScanout, hdr,
                                      keepAppliedColor, hasBakedGains, m_scanoutUncertain);
    // A refused neutral reset may require dropping this baked FB and
    // recomposing against the previous acknowledged hardware gain. Keep
    // rendering the scene, without reporting the unfulfilled request as active.
    if (m_scanout->m_heldRequest || previouslyHeld)
        prepareOutputColor();
    if (!ok) {
        if (frame)
            m_events.erase(frame);
        CF_WARNING(cfDrm).printf("Atomic commit failed (%s): %s", modeset ? "modeset" : "flip",
                                 strerror(errno));
        return false;
    }

    if (!modeset)
        m_pendingLatchGuaranteed = m_scanoutUncertain;
    // The commit may have succeeded only with the previous CRTC color. The
    // image was prepared for hardware; explicitly schedule exactly one frame
    // using the next executor, even when the scene is completely idle.
    const auto caps = m_scanout->colorCapabilities();
    if ((m_colorPlan.path == render::OutputColorPath::Ctm && !caps.ctm)
        || (m_colorPlan.path == render::OutputColorPath::GammaLut && !caps.gammaLut))
        prepareOutputColor();

    if (frame && m_cursor)
        m_cursor->setFlipPending(true);
    if (frame && !m_flipTimeout.isActive())
        m_flipTimeout.start();
    if (modeset) {
        m_crtcState = display::CrtcState::Enabled;
        m_transportConfirmed = true;
        m_needsRecoveryModeset = false;
        m_presentations.discontinuity();
        m_clearInheritedHdr = false;
    }
    m_lastReleaseFence = std::move(releaseFence);
    if (hdrActive())
        m_hdrFailures = 0;
    ++m_commits;
    if (!modeset)
        ++m_flipCommits;
    return true;
}

std::map<uint32_t, std::vector<uint64_t>> DrmOutput::primaryPlaneFormats() const
{
    for (const DrmPlane &plane : m_config.planes) {
        if (plane.id == m_config.planeId)
            return plane.formats;
    }
    return {};
}

std::optional<base::Point> DrmOutput::probedCursor() const
{
    for (const DrmPlane &plane : m_config.planes) {
        if (plane.type != DRM_PLANE_TYPE_CURSOR || plane.properties.value("FB_ID") == 0
            || plane.properties.value("CRTC_ID") != m_config.crtcId)
            continue;
        // Signed properties: an image may hang off the top or left edge.
        return base::Point(int(int64_t(plane.properties.value("CRTC_X"))),
                      int(int64_t(plane.properties.value("CRTC_Y"))));
    }
    return std::nullopt;
}

bool DrmOutput::setCursorImage(const render::CursorImage &image)
{
    if (m_blanked || !m_enabled)
        return true;
    if (!m_cursor || hdrActive() || m_luminanceCursorBlocked)
        return false;
    return m_cursor->setImage(image.pixels, image.size, image.stride, image.hotspot);
}

void DrmOutput::hideCursor()
{
    if (m_cursor)
        m_cursor->hide();
}

void DrmOutput::moveCursor(const base::PointF &position)
{
    if (m_cursor)
        m_cursor->move(position.toPoint());
}

} // namespace cutefish::backend
