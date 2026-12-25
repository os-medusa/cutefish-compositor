// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "display/display_runtime.h"
#include "backend/drm/drm_backend.h"
#include "backend/drm/drm_mode_fallback_planner.h"
#include "backend/drm/drm_output.h"
#include "backend/drm/drm_selection.h"
#include "base/auto_reset.h"
#include "base/event_loop.h"
#include "base/strings.h"
#include "compositor/compositor.h"
#include "compositor/output.h"
#include "compositor/surface.h"
#include "core/logging.h"
#include "cursor/cursor.h"
#include "cursor/output_cursor_router.h"
#include "display/display_configuration_validator.h"
#include "display/display_manager.h"
#include "display/display_preferences.h"
#include "display/edid.h"
#include "display/mirror_transform.h"
#include "input/input_manager.h"
#include "render/egl_renderer.h"
#include "render/renderer.h"
#include "scene/scene.h"
#include "scene/screen_transition_node.h"
#include "wayland/protocols/wl_output.h"
#include "wayland/server_util.h"
#include "wm/window.h"
#include "wm/window_manager.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <format>

namespace cutefish::display {

namespace {

cutefish::base::Rect logicalBounds(const cutefish::compositor::Output &model)
{
    return cutefish::base::Rect(model.position, model.logicalSize());
}

cutefish::render::OutputRenderContext renderContext(const cutefish::compositor::Output &model,
                                                    uint64_t frame)
{
    return {model.name, logicalBounds(model), model.pixelSize, model.renderScale,
            static_cast<uint32_t>(model.transform), frame, model.nativeContentRect};
}

// How long the outgoing frame may wait for the shell to redraw.
constexpr std::chrono::milliseconds kScreenTransitionTimeout(1000);

// How long the startup cover waits for the desktop's wallpaper.
constexpr std::chrono::milliseconds kStartupCoverTimeout(5000);
// At most four automatic retries after a wake triggered by user activity.
// Afterwards a new input can try again, but a continuous stream is still capped.
constexpr unsigned kAutomaticWakeRetries = 4;
constexpr auto kFirstWakeRetryDelay = std::chrono::milliseconds(100);
constexpr auto kWakeRetryCooldown = std::chrono::seconds(2);

} // namespace

DisplayRuntime::DisplayRuntime(DisplayManager &manager, backend::DrmBackend *nativeBackend,
                               std::vector<compositor::Output *> models,
                               std::vector<wl_global *> &globals, wl_global *&primaryGlobal,
                               wl_display *display, compositor::Compositor &compositor,
                               input::InputManager &input, wm::WindowManager &wm,
                               scene::Scene &scene, cursor::Cursor &cursor,
                               cursor::OutputCursorRouter *router, bool &updating)
    : displayManager(manager)
    , backend(nativeBackend)
    , nativePresentationEpoch(nativeBackend ? nativeBackend->topologyEpoch() : 0)
    , outputModels(std::move(models))
    , outputGlobals(globals)
    , outputGlobal(primaryGlobal)
    , waylandDisplay(display)
    , compositor(compositor)
    , inputManager(input)
    , windowManager(wm)
    , scene(scene)
    , cursor(cursor)
    , cursorRouter(router)
    , updatingOutput(updating)
{
    wakeRetry.setSingleShot(true);
    wakeRetry.onTimeout = [this] { wakeDisplays(); };
    activityConnection = inputManager.userActivity.connect([this] {
        if (!wakeRetry.isActive() && std::chrono::steady_clock::now() >= wakeRetryNotBefore)
            wakeDisplays();
    });
    identity.seed(displayManager.hardware()->displays);
    transitionDeadline.setSingleShot(true);
    transitionDeadline.onTimeout = [this] {
        if (screenTransition)
            screenTransition->notifyChanged();
    };
    startupCoverDeadline.setSingleShot(true);
    startupCoverDeadline.onTimeout = [this] {
        if (startupCover)
            startupCover->notifyChanged();
    };
    bindFrames();
    displayManager.setPublisher([this] {
        publish();
    });
    inputManager.setDisplayManager(&displayManager);
    publish();
}

void DisplayRuntime::resetWakeRetry()
{
    wakeRetry.stop();
    wakeRetryNotBefore = {};
    wakeFailures = 0;
}

void DisplayRuntime::wakeDisplays()
{
    if (wakeOnInput.empty() || wakeInProgress)
        return;
    const base::AutoReset<bool> waking(wakeInProgress, true);
    const auto result = setPower({wakeOnInput.begin(), wakeOnInput.end()},
                                 NativeDisplayDelegate::PowerState::On);
    if (result.succeeded)
        return;
    CF_WARNING(base::LogCategory::defaultCategory())
            << "Unable to wake displays:" << result.error.message;
    if (wakeOnInput.empty()) {
        resetWakeRetry();
        return;
    }
    if (wakeFailures < kAutomaticWakeRetries) {
        const auto delay = kFirstWakeRetryDelay * (1u << wakeFailures++);
        wakeRetry.start(delay);
    } else {
        wakeFailures = 0;
        wakeRetryNotBefore = std::chrono::steady_clock::now() + kWakeRetryCooldown;
    }
}

DisplayRuntime::~DisplayRuntime()
{
    activityConnection.reset();
    wakeRetry.stop();
    if (backend) {
        const auto detach = [](const auto &outputs) {
            for (const auto &output : outputs) {
                output->presentationSubmitted = {};
                output->setSecureContentCheck({});
                output->setBeginFrameCallback({});
                output->setPrepareCallback({});
                output->setRenderCallback({});
                output->setScanoutPlanner({});
                output->setFullRepaintQuery({});
            }
        };
        detach(backend->allOutputs());
        detach(backend->allOutputs(true));
    }
    for (auto &[output, binding] : boundOutputs)
        binding.repaint.reset();
    boundOutputs.clear();
    cursor.setSink(nullptr);
    displayManager.setPublisher({});
    inputManager.setDisplayManager(nullptr);
    // The readiness check refers to this runtime.
    if (screenTransition)
        screenTransition->releaseRenderResources();
}

HardwareSnapshot DisplayRuntime::discover(backend::DrmBackend *backend,
                                          const std::vector<compositor::Output *> &models,
                                          const std::string &instance, uint64_t generation,
                                          DisplayIdentity &identity)
{
    std::vector<cutefish::display::DisplaySnapshot> physicalDisplays;
    for (size_t index = 0; index < models.size(); ++index) {
        const auto *model = models[index];
        auto *nativeBackend = backend && index < backend->allOutputs().size()
                ? backend->allOutputs()[index]->backend()
                : nullptr;
        const auto displayMode = [](const drmModeModeInfo &nativeMode) {
            cutefish::display::DisplayMode mode;
            mode.pixelSize = base::Size(nativeMode.hdisplay, nativeMode.vdisplay);
            mode.refreshMilliHz = static_cast<int>(
                    std::lround(cutefish::backend::refreshRate(nativeMode) * 1000.0));
            mode.pixelClockKHz = nativeMode.clock;
            mode.horizontalTotal = nativeMode.htotal;
            mode.verticalTotal = nativeMode.vtotal;
            mode.flags = nativeMode.flags;
            mode.name = base::strings::latin1ToUtf8(std::string_view(
                    nativeMode.name, strnlen(nativeMode.name, sizeof(nativeMode.name))));
            mode.preferred = nativeMode.type & DRM_MODE_TYPE_PREFERRED;
            return mode;
        };
        cutefish::display::DisplayMode mode;
        std::vector<cutefish::display::DisplayMode> modes;
        if (backend && index < backend->allOutputs().size()) {
            const auto *drmOutput = backend->allOutputs()[index];
            mode = displayMode(drmOutput->mode());
            for (const auto &nativeMode : drmOutput->modes())
                modes.push_back(displayMode(nativeMode));
        } else {
            mode.pixelSize = model->pixelSize;
            mode.refreshMilliHz = model->refreshMilliHz;
            mode.pixelClockKHz = model->pixelSize.width() * model->pixelSize.height() * 60 / 1000;
            mode.horizontalTotal = model->pixelSize.width();
            mode.verticalTotal = model->pixelSize.height();
            mode.name = std::format("{}x{}@{}", mode.pixelSize.width(), mode.pixelSize.height(),
                                    mode.refreshMilliHz);
            mode.preferred = model->preferred;
            modes = {mode};
            for (const base::Size size : {base::Size(1600, 900), base::Size(1280, 720)}) {
                auto alternative = mode;
                alternative.pixelSize = size;
                alternative.pixelClockKHz = size.width() * size.height() * 60 / 1000;
                alternative.horizontalTotal = size.width();
                alternative.verticalTotal = size.height();
                alternative.name = std::format("{}x{}@60000", size.width(), size.height());
                alternative.preferred = false;
                if (alternative.stableKey() != mode.stableKey())
                    modes.push_back(alternative);
            }
        }
        cutefish::display::DisplaySnapshot physical;
        EdidInfo edid;
        const std::string modelName = model->model;
        const std::string outputName = model->name;
        physical.persistentKey = "session:" + modelName;
        physical.portKey = (nativeBackend ? nativeBackend->deviceKey() : std::string("virtual"))
                + '/' + outputName;
        if (backend && index < backend->allOutputs().size()) {
            physical.portKey =
                    nativeBackend->deviceKey() + '/' + backend->allOutputs()[index]->portPath();
            edid = parseEdid(backend->allOutputs()[index]->edid());
            physical.edidKey = edid.key;
        }
        const std::string route = backend && index < backend->allOutputs().size()
                ? backend->allOutputs()[index]->portPath()
                : outputName;
        using base::strings::CaseSensitivity;
        const std::vector<std::string> connectorPath = base::strings::split(route, '-');
        physical.baseConnectorKey =
                base::strings::equalsIgnoreAsciiCase(connectorPath.front(), "DP")
                        && connectorPath.size() > 2
                ? connectorPath[0] + '-' + connectorPath[1]
                : route;
        physical.pathTopology = connectorPath;
        physical.connectorName = outputName;
        physical.devicePath = nativeBackend ? nativeBackend->devicePath() : std::string("virtual");
        physical.make = edid.make.empty() ? model->make : edid.make;
        physical.model = edid.model.empty() ? modelName : edid.model;
        physical.physicalSizeMm = model->physicalSizeMm;
        const std::string connector =
                nativeBackend ? backend->allOutputs()[index]->name() : outputName;
        const std::string &driver = nativeBackend ? nativeBackend->driverName() : std::string();
        physical.connectionType =
                (!nativeBackend || driver == "virtio_gpu" || driver == "vmwgfx" || driver == "qxl"
                 || driver == "vkms")
                ? cutefish::display::DisplayConnectionType::Virtual
                : (base::strings::startsWith(connector, "eDP", CaseSensitivity::Insensitive)
                   || base::strings::startsWith(connector, "LVDS", CaseSensitivity::Insensitive)
                   || base::strings::startsWith(connector, "DSI", CaseSensitivity::Insensitive))
                ? cutefish::display::DisplayConnectionType::Internal
                : cutefish::display::DisplayConnectionType::External;
        physical.capabilities = cutefish::display::DisplayCapability::Scale
                | cutefish::display::DisplayCapability::Rotation
                | cutefish::display::DisplayCapability::SoftwareMirror
                | cutefish::display::DisplayCapability::Power;
        if (backend && index < backend->allOutputs().size()) {
            const auto *output = backend->allOutputs()[index];
            if (output->canApplyOutputColor())
                physical.capabilities |= cutefish::display::DisplayCapability::ColorTransform;
            if (output->supportsHdr())
                physical.capabilities |= DisplayCapability::HighDynamicRange;
            physical.color = {output->hdrActive(), output->requestedReferenceWhite()};
        }
        physical.modes = modes;
        physical.currentMode = mode;
        physical.nativeMode = mode;
        for (const auto &candidate : modes) {
            if (candidate.preferred) {
                physical.nativeMode = candidate;
                break;
            }
        }
        physicalDisplays.push_back(std::move(physical));
    }
    identity.assign(physicalDisplays);
    for (auto *model : models) {
        for (const auto &physical : physicalDisplays) {
            if (physical.connectorName == model->name)
                model->displayId = physical.sessionId.value();
        }
    }
    return {instance, "seat0", generation, physicalDisplays};
}

void DisplayRuntime::initialize(DisplayManager &displayManager, backend::DrmBackend *backend,
                                const std::vector<compositor::Output *> &outputModels,
                                const std::string &compositorInstanceId,
                                compositor::Compositor &compositor,
                                input::InputManager &inputManager)
{
    const auto &models = outputModels;
    DisplayIdentity identity;
    identity.rememberPersistentKeys(DisplayPreferences().persistentKeys());
    const auto snapshot = discover(backend, models, compositorInstanceId, 1, identity);
    if (!displayManager.installHardware(snapshot))
        return;

    std::vector<cutefish::display::LogicalDisplay> logicalDisplays;
    std::vector<cutefish::compositor::Compositor::OutputView> views;
    std::vector<base::Rect> topology;
    for (size_t index = 0; index < models.size(); ++index) {
        const auto *model = models[index];
        const cutefish::display::DisplayId id(model->displayId);
        cutefish::display::LogicalDisplay logical;
        logical.id = id;
        logical.destinations = {id};
        logical.waylandName = model->name;
        logical.bounds = base::Rect(model->position, model->logicalSize());
        logical.workArea = logical.bounds;
        logical.scale = model->scale;
        logical.primary = index == 0;
        logicalDisplays.push_back(logical);
        views.push_back({model->displayId, logical.bounds, logical.scale, model->name});
        topology.push_back(logical.bounds);
    }
    cutefish::display::AppliedConfiguration applied;
    applied.compositorInstanceId = compositorInstanceId;
    applied.topologyGeneration = 1;
    applied.revision = displayManager.applied() ? displayManager.applied()->revision + 1 : 1;
    applied.physicalDisplays = displayManager.hardware()->displays;
    applied.logicalDisplays = std::move(logicalDisplays);
    for (size_t index = 1; index < applied.logicalDisplays.size(); ++index)
        applied.placements.push_back({applied.logicalDisplays[index].id,
                                   applied.logicalDisplays[index - 1].id,
                                   cutefish::display::LayoutEdge::Right, 0});
    displayManager.installApplied(std::move(applied));
    compositor.setOutputViews(std::move(views));
    inputManager.setTopology(topology, topology.empty() ? base::Rect() : topology.front());
}

void DisplayRuntime::replaceOutputs(std::vector<compositor::Output *> models)
{
    cursor.setSink(nullptr);
    if (cursorRouter)
        cursorRouter->setTargets({});
    // A connector that is still there keeps its wl_output global; re-announcing
    // an unchanged output is a hotplug that some clients cannot survive.
    std::vector<wl_global *> kept(models.size(), nullptr);
    for (int index = 0; index < outputModels.size() && index < int(outputGlobals.size());
         ++index) {
        auto *global = outputGlobals[index];
        if (!global)
            continue;
        int next = -1;
        for (int candidate = 0; candidate < models.size() && next < 0; ++candidate) {
            if (models.at(candidate)->name == outputModels.at(index)->name && !kept[candidate])
                next = candidate;
        }
        if (next < 0)
            wayland::removeOutputGlobal(global);
        else
            kept[next] = global;
    }
    outputGlobal = nullptr;
    outputGlobals = std::move(kept);
    outputModels = std::move(models);
    bindFrames();
}

backend::DrmOutput *DisplayRuntime::nativeOutput(const DisplayId &id) const
{
    if (!backend)
        return nullptr;
    const auto outputs = backend->allOutputs();
    for (size_t i = 0; i < outputs.size() && i < outputModels.size(); ++i)
        if (outputModels[i]->displayId == id.value())
            return outputs[i];
    return nullptr;
}

std::vector<DisplayId> DisplayRuntime::activeHdrOutputs() const
{
    std::vector<DisplayId> result;
    if (!backend)
        return result;
    const auto outputs = backend->allOutputs();
    for (size_t i = 0; i < outputs.size() && i < outputModels.size(); ++i)
        if (outputs[i]->hdrActive())
            result.emplace_back(outputModels[i]->displayId);
    return result;
}

void DisplayRuntime::rememberHdrReversions(const std::vector<DisplayId> &outputs,
                                            const char *reason)
{
    for (const auto &id : outputs) {
        auto *output = nativeOutput(id);
        if (!output || output->hdrActive())
            continue;
        hdrNotes.insert_or_assign(id, HdrNote {HdrStatus::Reverted, reason});
        output->setOutputColorRequest(outputColorRequest);
    }
}

bool DisplayRuntime::independentColorRoutes(const std::vector<DisplayId> &destinations) const
{
    // Software cloning draws once per native target. Do not infer a color
    // pipeline for a hardware clone, duplicated CRTC, or PRIME scanout path.
    const backend::DrmBackend *device = nullptr;
    std::set<uint32_t> crtcs;
    for (const auto &id : destinations) {
        const auto *out = nativeOutput(id);
        if (!out || !out->backend() || out->backend()->usesForeignRenderer()
            || (device && device != out->backend()) || !crtcs.insert(out->crtcId()).second)
            return false;
        device = out->backend();
    }
    return true;
}

std::string DisplayRuntime::hdrEnableBlocker(const DisplayId &id,
                                               const backend::DrmOutput *output) const
{
    if (!experimentalHdrEnabled)
        return "A renderer with managed color and the Wayland color-management protocol is required";
    const auto &applied = displayManager.applied();
    if (!backend || !output || !applied)
        return "A committed native display configuration is required";
    const auto logical = std::ranges::find_if(applied->logicalDisplays,
            [&](const auto &l) { return l.hasDestination(id); });
    if (logical == applied->logicalDisplays.end())
        return "Enable the selected display before changing its HDR transport";
    if (logical->destinations.size() > 1 && !independentColorRoutes(logical->destinations))
        return "HDR cloning requires independently rendered native outputs on one GPU";
    if (secureScanout || isStartupCoverShowing())
        return "Unlock the desktop and wait for startup to finish before enabling HDR";
    if (!output->isEnabled() || output->isBlanked() || isPoweredOff(id))
        return "Wake the display before enabling HDR";
    if (!render::supportsHdrOutputColor(outputColorRequest))
        return "The current output adjustment has no HDR-safe equivalent";
    return {};
}

bool DisplayRuntime::presentationTopologyCurrent() const
{
    return backend && backend->topologyEpoch() == nativePresentationEpoch;
}

std::optional<SdrIccOutputSnapshot> DisplayRuntime::getSdrIccState(const DisplayId &id) const
{
    // A failed multi-GPU reprobe can replace native outputs before a new
    // model-to-route mapping is published. Do not resolve the stale ID by index.
    if (!displayManager.applied() || !displayManager.hardware()
        || (backend && backend->topologyEpoch() != nativePresentationEpoch)
        || displayManager.applied()->topologyGeneration != displayManager.hardware()->topologyGeneration)
        return std::nullopt;
    const auto *output = nativeOutput(id);
    if (!output)
        return std::nullopt;
    return SdrIccOutputSnapshot{output->sdrIccConfigured(), output->sdrIccActive(),
                       std::string(output->sdrIccStatus()), !secureScanout && output->sdrIccSelectable(),
                       output->sdrIccPreviewing(), output->sdrIccPreviewPresented()};
}

std::shared_ptr<IccPreview> DisplayRuntime::prepareIccPreview(const DisplayId &id, int fd,
                                                               bool clear, std::string &error)
{
    auto *out = displayManager.applied() && !secureScanout && backend
            && backend->topologyEpoch() == nativePresentationEpoch ? nativeOutput(id) : nullptr;
    if (!out) { error = "No eligible physical output"; return {}; }
    return out->prepareIccPreview(fd, clear, error);
}

bool DisplayRuntime::softwareLuminanceRouteEligible(const DisplayId &id) const
{
    const auto &applied = displayManager.applied();
    if (!applied || !displayManager.hardware() || !backend
        || backend->topologyEpoch() != nativePresentationEpoch
        || applied->compositorInstanceId != displayManager.hardware()->compositorInstanceId
        || applied->topologyGeneration != displayManager.hardware()->topologyGeneration
        || secureScanout || isStartupCoverShowing() || isPoweredOff(id))
        return false;
    const auto logical = std::ranges::find_if(applied->logicalDisplays,
            [&](const auto &l) { return l.hasDestination(id); });
    return logical != applied->logicalDisplays.end() && independentColorRoutes(logical->destinations);
}

std::optional<SoftwareLuminanceSnapshot> DisplayRuntime::getSoftwareLuminanceState(const DisplayId &id) const
{
    if (!displayManager.applied() || !displayManager.hardware() || !backend
        || backend->topologyEpoch() != nativePresentationEpoch
        || displayManager.applied()->compositorInstanceId != displayManager.hardware()->compositorInstanceId
        || displayManager.applied()->topologyGeneration != displayManager.hardware()->topologyGeneration)
        return std::nullopt;
    const auto *output = nativeOutput(id);
    if (!output)
        return std::nullopt;
    auto state = output->softwareLuminanceState();
    if (!softwareLuminanceRouteEligible(id)) {
        state.selectable = false;
        state.reason = "Independent active display route required";
    }
    return state;
}

std::shared_ptr<OutputColorPreview> DisplayRuntime::prepareLuminancePreview(
        const DisplayId &id, render::LuminanceGain gain, std::string &error)
{
    if (!getSoftwareLuminanceState(id).value_or(SoftwareLuminanceSnapshot{}).selectable) {
        error = "No eligible independent active physical output";
        return {};
    }
    return nativeOutput(id)->prepareLuminancePreview(gain, error);
}

HdrOutputState DisplayRuntime::getHdrState(const DisplayId &id) const
{
    HdrOutputState state;
    const auto &hardware = displayManager.hardware();
    const auto &applied = displayManager.applied();
    // A native ID can be temporarily stale between a reprobe and
    // publication of the new topology. Never use its index as evidence.
    auto *output = backend && backend->topologyEpoch() == nativePresentationEpoch
            && hardware && applied
            && applied->compositorInstanceId == hardware->compositorInstanceId
            && applied->topologyGeneration == hardware->topologyGeneration
            ? nativeOutput(id) : nullptr;
    if (output) {
        state.presentation = output->presentationState();
        state.supported = state.presentation->configuredHdrTransport.has_value() && output->supportsHdr();
        state.active = state.presentation->route == PresentationRoute::HdrPq;
        state.requested = state.presentation->configuredHdrTransport.value_or(false);
        state.referenceWhite = int(output->hdrReferenceWhite());
        if (state.supported || state.active)
            state.peakLuminance = int(output->hdrPeakLuminance());
        state.scanoutBitsPerChannel = state.active ? 10 : 0;
        if (displayManager.applied())
            for (const auto &snapshot : displayManager.applied()->physicalDisplays)
                if (snapshot.sessionId == id)
                    state.requested |= snapshot.color.hdr;
    }
    if (!output || !state.presentation->configuredHdrTransport.has_value()) {
        state.detail = "No current native presentation route";
    } else if (const auto note = hdrNotes.find(id); note != hdrNotes.end()) {
        state.status = note->second.status;
        state.detail = note->second.detail;
    } else if (state.active) {
        state.status = HdrStatus::Active;
        state.detail = "PQ/BT.2020 signaling and a 10-bit scanout framebuffer committed";
    } else if (state.presentation && state.presentation->configuredHdrTransport.value_or(false)) {
        state.status = HdrStatus::Requested;
        state.detail = state.presentation->crtc == CrtcState::Disabled
                ? "HDR transport retained; CRTC is disabled"
                : "HDR transport configured; presentation has not been confirmed";
    } else if (state.supported) {
        state.status = HdrStatus::Off;
        state.detail = hdrEnableBlocker(id, output);
    } else {
        state.detail = output ? "No verified HDR10 connector, plane, and renderer combination"
                              : "HDR is unavailable on this backend";
    }
    return state;
}

HdrRequestResult DisplayRuntime::setHdrEnabled(const DisplayId &id, bool enabled)
{
    auto state = getHdrState(id);
    auto *output = state.presentation ? nativeOutput(id) : nullptr;
    if (!output || !state.presentation->configuredHdrTransport.has_value())
        return {false, state};
    if (output->hdrActive() == enabled) {
        if (!enabled) {
            suspendedColor.erase(id);
            hdrNotes.erase(id);
            state = getHdrState(id);
        }
        return {true, state};
    }
    if (enabled) {
        if (!state.supported)
            return {false, state};
        const auto blocker = hdrEnableBlocker(id, output);
        if (!blocker.empty()) {
            state.detail = blocker;
            return {false, state};
        }
    }
    return changeHdr(id, *output, enabled);
}

HdrRequestResult DisplayRuntime::changeHdr(const DisplayId &id, backend::DrmOutput &output,
                                             bool enabled)
{
    // The backend tests the new framebuffer format and connector metadata together and only
    // reports the new transport as active after the real commit succeeds.
    backend::DrmCommitStatus status;
    std::string diagnostic;
    if (!backend::DrmOutput::configure(
                {{&output, output.mode(), output.isEnabled(), output.isBlanked(), enabled,
                  output.requestedReferenceWhite()}},
                false, &status, &diagnostic)) {
        const bool uncertain = status == backend::DrmCommitStatus::RollbackFailed;
        const bool reverted = enabled && !output.hdrActive() && !uncertain;
        if (diagnostic.empty())
            diagnostic = "The HDR output mode could not be committed";
        if (uncertain) {
            requireNativeRecovery();
            diagnostic += "; native display recovery was requested";
        } else if (reverted) {
            diagnostic += "; the display stayed in SDR";
        }
        hdrNotes.insert_or_assign(id, HdrNote {reverted ? HdrStatus::Reverted : HdrStatus::Failed,
                                               std::move(diagnostic)});
        return {false, getHdrState(id)};
    }
    hdrNotes.erase(id);
    if (!enabled)
        output.setOutputColorRequest(outputColorRequest);
    updateOutputColorModes();
    updateCursorTargets();
    if (outputColorChanged)
        outputColorChanged();
    return {output.hdrActive() == enabled, getHdrState(id)};
}

std::optional<HardwareSnapshot> DisplayRuntime::reprobe()
{
    if (!backend)
        return std::nullopt;
    cursor.setSink(nullptr);
    if (cursorRouter)
        cursorRouter->setTargets({});
    const auto previous = backend->allOutputs();
    const auto epoch = backend->topologyEpoch();
    const auto hdrBeforeReprobe = activeHdrOutputs();
    if (!backend->reprobe()) {
        // A failure before touching the routes leaves the last layout in use;
        // if some routes did change (e.g. a device disappeared), unpublish it.
        if (previous != backend->allOutputs())
            displayManager.clearApplied(displayManager.hardware()->topologyGeneration);
        return std::nullopt;
    }
    std::vector<std::unique_ptr<compositor::Output>> replacement;
    std::vector<compositor::Output *> models;
    for (const auto &output : backend->allOutputs()) {
        auto model = std::make_unique<compositor::Output>();
        model->name = output->publicName();
        model->model = output->name();
        model->pixelSize = output->size();
        model->physicalSizeMm = output->physicalSizeMm();
        model->subpixel = output->subpixel();
        models.push_back(model.get());
        replacement.push_back(std::move(model));
    }
    const auto hardware = discover(backend, models, displayManager.hardware()->compositorInstanceId,
                                   displayManager.hardware()->topologyGeneration + 1, identity);
    replaceOutputs(models);
    ownedModels = std::move(replacement);
    nativePresentationEpoch = epoch; // Any later invalidation still prevents claiming a route.
    rememberHdrReversions(hdrBeforeReprobe, "HDR was cleared by a display reprobe");
    // A display that went away takes its power state along, or every later
    // input event would try to power it on.
    std::set<DisplayId> present;
    for (const auto &display : hardware.displays)
        present.insert(display.sessionId);
    std::erase_if(powerStates, [&](const auto &entry) { return !present.contains(entry.first); });
    std::erase_if(hdrNotes, [&](const auto &entry) { return !present.contains(entry.first); });
    // Changed connector routes must be tested afresh by normal topology restore.
    suspendedColor.clear();
    std::erase_if(wakeOnInput, [&](const auto &id) { return !present.contains(id); });
    if (wakeOnInput.empty())
        resetWakeRetry();
    return hardware;
}

void DisplayRuntime::setSecureScanout(bool secure)
{
    if (secureScanout == secure)
        return;
    secureScanout = secure;
    if (outputColorChanged)
        outputColorChanged();
    if (!backend)
        return;
    for (const auto &output : backend->allOutputs())
        output->setSecureScanout(secure);
    if (secure) {
        for (const auto &id : activeHdrOutputs()) {
            if (changeHdr(id, *nativeOutput(id), false).accepted) {
                suspendedColor.insert(id);
                hdrNotes.insert_or_assign(id, HdrNote {HdrStatus::Reverted,
                                                       "HDR is suspended while the session is locked"});
            }
        }
    } else {
        restoreSuspendedColor();
    }
}

void DisplayRuntime::restoreSuspendedColor()
{
    if (secureScanout || !backend || !render::supportsHdrOutputColor(outputColorRequest) || !displayManager.applied()
        || isStartupCoverShowing())
        return;
    for (const auto &id : std::vector<DisplayId>(suspendedColor.begin(), suspendedColor.end())) {
        auto *output = nativeOutput(id);
        if (!output || isPoweredOff(id))
            continue;
        suspendedColor.erase(id); // Never spin after a failed link or allocation.
        const auto result = setHdrEnabled(id, true);
        if (!result.accepted)
            hdrNotes.insert_or_assign(id, HdrNote {HdrStatus::Reverted,
                                                   "HDR could not be restored: " + result.state.detail});
    }
}

void DisplayRuntime::withdrawSecurePresentation()
{
    if (!backend)
        return;
    for (const auto &output : backend->allOutputs())
        output->withdrawSecurePresentation();
}

void DisplayRuntime::setOutputColorRequest(const render::OutputColorRequest &request)
{
    if (outputColorRequest == request
        || !render::isSupportedOutputColorRequest(request))
        return;
    const bool wasCompatible = render::supportsHdrOutputColor(outputColorRequest);
    const bool compatible = render::supportsHdrOutputColor(request);
    outputColorRequest = request;
    if (!backend)
        return;
    // Only the explicitly paired linear-light Night Light intent is allowed
    // on PQ. Other SDR-only adjustments retain the existing suspension path.
    if (wasCompatible && !compatible) {
        for (const auto &id : activeHdrOutputs())
            if (changeHdr(id, *nativeOutput(id), false).accepted) {
                suspendedColor.insert(id);
                hdrNotes.insert_or_assign(id, HdrNote {HdrStatus::Reverted,
                                                        "HDR is suspended for an SDR-only output adjustment"});
            }
    }
    for (const auto &output : backend->allOutputs()) {
        if (!output->hdrActive() || compatible)
            output->setOutputColorRequest(request);
    }
    if (!wasCompatible && compatible)
        restoreSuspendedColor();
    if (wasCompatible != compatible && outputColorChanged)
        outputColorChanged();
}

void DisplayRuntime::setScreenTransition(scene::ScreenTransitionNode *transition,
                                         std::vector<scene::Node *> layers)
{
    screenTransition = transition;
    transitionLayers = std::move(layers);
}

std::map<std::string, std::unique_ptr<render::Texture>>
DisplayRuntime::captureOutputs(const std::function<void(render::Renderer &)> &paint)
{
    std::map<std::string, std::unique_ptr<render::Texture>> frames;
    if (!backend)
        return frames;
    const auto outputs = backend->allOutputs();
    for (int index = 0; index < outputModels.size() && index < int(outputs.size()); ++index) {
        auto *model = outputModels.at(index);
        if (model->logicalExtent.isEmpty())
            continue;
        auto context = renderContext(*model, 0);
        context.hasHdrContent = experimentalHdrEnabled
                && scene.hasColorManagedContent(context.logicalViewport);
        auto texture = outputs[index]->renderOffscreen(std::move(context), [&](render::Renderer &renderer) {
            compositor.updateSurfaceTextures(renderer);
            paint(renderer);
        });
        if (texture)
            frames[model->name] = std::move(texture);
    }
    return frames;
}

void DisplayRuntime::captureOutgoingFrames()
{
    if (!screenTransition || !backend)
        return;
    screenTransition->stopAnimating();
    const auto &applied = *displayManager.applied();
    const auto paintOutgoing = [this](render::Renderer &renderer) {
        compositor.updateSurfaceTextures(renderer);
        renderer.clear(scene.background());
        for (auto *layer : transitionLayers)
            layer->render(renderer);
        screenTransition->render(renderer);
    };

    scene::ScreenTransitionNode::Outputs rotated;
    std::vector<base::Rect> outgoing;
    std::vector<base::Rect> covers;
    for (int index = 0; index < outputModels.size() && index < int(backend->allOutputs().size());
         ++index) {
        auto *model = outputModels.at(index);
        // Only a published model has a frame on screen to hold.
        if (model->logicalExtent.isEmpty())
            continue;
        const DisplayId destination(model->displayId);
        const LogicalDisplay *logical = nullptr;
        for (const auto &candidate : applied.logicalDisplays) {
            if (candidate.hasDestination(destination)) {
                logical = &candidate;
                break;
            }
        }
        const int quarterTurns = logical ? int(logical->rotation) - int(model->transform) : 0;
        if (quarterTurns == 0)
            continue;
        const base::Rect outgoingBounds = logicalBounds(*model);
        auto context = renderContext(*model, 0);
        context.hasHdrContent = experimentalHdrEnabled
                && scene.hasColorManagedContent(context.logicalViewport);
        auto texture = backend->allOutputs()[index]->renderOffscreen(std::move(context),
                                                                     paintOutgoing);
        if (!texture)
            continue;
        // Renderer transforms turn logical content by -90 degrees per step.
        static constexpr int kDegrees[] = {0, 90, -180, -90};
        rotated[model->name] = {std::move(texture), kDegrees[(quarterTurns % 4 + 4) % 4]};
        outgoing.push_back(outgoingBounds);
        covers.push_back(logical->bounds);
    }
    if (rotated.empty())
        return;

    struct TrackedSurface {
        uint64_t window;
        uint64_t revision;
    };

    std::vector<TrackedSurface> tracked;
    bool hasDesktop = false;
    for (auto *window : windowManager.windows()) {
        const auto role = window->role();
        if (role != wm::WindowRole::Desktop && role != wm::WindowRole::Panel
            && role != wm::WindowRole::Dock)
            continue;
        const auto *node = window->rootSurface() ? window->rootSurface()->node() : nullptr;
        if (!node || !node->isEffectivelyVisible())
            continue;
        hasDesktop |= role == wm::WindowRole::Desktop;
        if (std::any_of(outgoing.begin(), outgoing.end(), [&](const base::Rect &bounds) {
                return node->absoluteGeometry().intersects(bounds);
            }))
            tracked.push_back({window->id(), node->contentRevision()});
    }
    if (!hasDesktop)
        covers.clear();
    const auto ready = [this, tracked = std::move(tracked), covers = std::move(covers)] {
        if (backgroundReady && !backgroundReady())
            return false;
        for (const auto &surface : tracked) {
            auto *window = windowManager.windowById(surface.window);
            const auto *node =
                    window && window->rootSurface() ? window->rootSurface()->node() : nullptr;
            if (node && node->isEffectivelyVisible() && node->contentRevision() == surface.revision)
                return false;
        }
        for (const base::Rect &bounds : covers) {
            const auto &windows = windowManager.windows();
            if (std::none_of(windows.begin(), windows.end(), [&](const wm::Window *window) {
                    const auto *node =
                            window->rootSurface() ? window->rootSurface()->node() : nullptr;
                    return window->role() == wm::WindowRole::Desktop && node
                            && node->isEffectivelyVisible()
                            && node->absoluteGeometry().contains(bounds);
                }))
                return false;
        }
        return true;
    };
    screenTransition->start(
            std::move(rotated),
            [this](render::Renderer &renderer) {
                renderer.clear(scene.background());
                for (auto *layer : transitionLayers)
                    layer->render(renderer);
            },
            ready, int(kScreenTransitionTimeout.count()));
    transitionDeadline.start(kScreenTransitionTimeout);
}

void DisplayRuntime::setStartupCover(scene::ScreenTransitionNode *cover,
                                     std::vector<scene::Node *> layers,
                                     std::function<bool()> ready)
{
    startupCover = cover;
    startupCoverLayers = std::move(layers);
    startupCoverReady = std::move(ready);
    startupCoverPending = cover != nullptr;
    if (!backend)
        return;
    for (auto *output : backend->allOutputs())
        output->setKeepCarriedFrame(startupCoverPending);
}

bool DisplayRuntime::isStartupCoverShowing() const
{
    return startupCover && backend && (startupCoverPending || startupCover->isActive());
}

void DisplayRuntime::startStartupCover()
{
    const auto &applied = *displayManager.applied();
    // Only the first real layout has carried frames and gets the cover; an
    // empty layout is published before every configure.
    if (!startupCoverPending || !startupCover || !backend || applied.logicalDisplays.empty())
        return;
    startupCoverPending = false;
    const auto outputs = backend->allOutputs();
    scene::ScreenTransitionNode::Outputs carried;
    std::vector<base::Rect> covers;
    for (int index = 0; index < int(outputs.size()); ++index) {
        outputs[index]->setKeepCarriedFrame(false);
        auto frame = outputs[index]->takeCarriedFrame();
        if (!frame || index >= outputModels.size())
            continue;
        const auto *model = outputModels.at(index);
        const DisplayId destination(model->displayId);
        const auto logical = std::find_if(applied.logicalDisplays.begin(),
                                          applied.logicalDisplays.end(), [&](const auto &candidate) {
                                              return candidate.hasDestination(destination);
                                          });
        if (logical == applied.logicalDisplays.end())
            continue;
        // The carried framebuffer is the panel's, unturned.
        static constexpr int kDegrees[] = {0, 90, -180, -90};
        carried[model->name] = {std::move(frame), kDegrees[int(logical->rotation) % 4]};
        covers.push_back(logical->bounds);
    }
    if (carried.empty())
        return;
    auto desktopsCover = [this, covers = std::move(covers)] {
        const auto &windows = windowManager.windows();
        return std::all_of(covers.begin(), covers.end(), [&](const base::Rect &bounds) {
            return std::any_of(windows.begin(), windows.end(), [&](const wm::Window *window) {
                const auto *node = window->rootSurface() ? window->rootSurface()->node() : nullptr;
                return window->role() == wm::WindowRole::Desktop && node
                        && node->isEffectivelyVisible()
                        && node->absoluteGeometry().contains(bounds);
            });
        });
    };
    startupCover->start(
            std::move(carried),
            [this](render::Renderer &renderer) {
                renderer.clear(scene.background());
                for (auto *layer : startupCoverLayers)
                    layer->render(renderer);
            },
            startupCoverReady ? startupCoverReady : std::function<bool()>(std::move(desktopsCover)),
            int(kStartupCoverTimeout.count()));
    startupCoverDeadline.start(kStartupCoverTimeout);
}

void DisplayRuntime::bindFrames()
{
    if (!backend)
        return;
    for (int index = 0; index < int(backend->allOutputs().size()); ++index) {
        auto *output = backend->allOutputs()[index];
        auto *model = outputModels.at(index);
        output->presentationOutput = model->presentation;
        if (auto kept = boundOutputs.find(output); kept != boundOutputs.end()) {
            *kept->second.modelSlot = model;
            continue;
        }
        auto &binding = boundOutputs[output];
        auto slot = binding.modelSlot = std::make_shared<compositor::Output *>(model);
        binding.subscriptions.push_back(output->destroyed.connect([this, output] {
            boundOutputs[output].repaint.reset();
            boundOutputs.erase(output);
        }));
        binding.subscriptions.push_back(output->iccCursorCompositionChanged.connect([this] {
            if (cursorRouter)
                cursorRouter->refresh();
            cursor.onCursorPositionChanged();
        }));
        binding.subscriptions.push_back(output->presentationStateChanged.connect([this] {
            if (outputColorChanged)
                outputColorChanged();
        }));
        binding.subscriptions.push_back(output->sdrIccChanged.connect([this] {
            if (outputColorChanged)
                outputColorChanged();
        }));
        binding.subscriptions.push_back(output->softwareLuminanceChanged.connect([this] {
            if (outputColorChanged)
                outputColorChanged();
        }));
        binding.subscriptions.push_back(output->scanoutFeedbackEligibilityChanged.connect([this] {
            if (outputColorChanged)
                outputColorChanged();
        }));
        binding.subscriptions.push_back(output->hdrRenderFailed.connect([this, output, slot] {
            const DisplayId id((*slot)->displayId);
            if (nativeOutput(id) != output || !output->hdrActive())
                return;
            if (changeHdr(id, *output, false).accepted) {
                hdrNotes.insert_or_assign(id, HdrNote {HdrStatus::Reverted,
                                                       "HDR frame submission failed; restored SDR"});
            } else {
                // Commit recovery is also needed when the last valid HDR frame stayed black
                // and a tested SDR restoration could not be presented.
                backend->invalidateOutputsLater();
            }
        }));
        auto tokens = std::make_shared<std::unordered_map<uint64_t, uint64_t>>();
        output->setDirectScanoutEnabled(true);
        output->setSecureScanout(secureScanout);
        output->setSecureContentCheck([this](double frameTime) {
            return !secureContentSettled || secureContentSettled(frameTime);
        });
        output->setKeepCarriedFrame(startupCoverPending);
        output->setCarryOverWhileSecure(carryOverWhileSecure);
        // Before its first modeset, which carries it.
        output->setOutputColorRequest(outputColorRequest);
        output->setScanoutPlanner([this, slot, output](const base::Size &size, size_t maxOverlays) {
            const auto *model = *slot;
            const auto &applied = displayManager.applied();
            if (output->hdrActive()
                || (experimentalHdrEnabled && scene.hasColorManagedContent(logicalBounds(*model)))
                || !applied || applied->logicalDisplays.size() != 1
                || applied->logicalDisplays.front().destinations.size() != 1
                || (capturePending && capturePending(model->name))
                || !model->position.isOrigin()
                || model->transform != compositor::Output::Transform::Normal
                || !base::fuzzyCompare(model->renderScale, model->scale.value()))
                return scene::OverlayPlan();
            return scene::proposeOverlays(*scene.root(), size, maxOverlays,
                                          model->scale.value());
        });
        output->setBeginFrameCallback([this, slot, output](double frameTime) {
            const auto *model = *slot;
            output->setSoftwareLuminanceAllowed(softwareLuminanceRouteEligible(DisplayId(model->displayId)));
            compositor.frameStarted(frameTime);
            if (startupColorPending && !isStartupCoverShowing()) {
                startupColorPending = false;
                // KMS may replace the current render target: never restore
                // inside its begin-frame callback.
                core::mainLoop()->post([this, guard = std::weak_ptr<bool>(alive)] {
                    if (!guard.expired())
                        restoreSuspendedColor();
                });
            }
            // Real damage, capture and buffer/presentation work still need
            // composition. A frame callback merely gives a client its next
            // rendering opportunity: an unchanged screen does not need a
            // GPU draw or a KMS commit to deliver it at the scheduled slot.
            const base::Rect viewport(model->position, model->logicalSize());
            if (scene.hasDamage(renderContext(*model, 0))
                || (capturePending && capturePending(model->name)))
                return true;
            if (!compositor.awaitsFrame(viewport))
                return false;
            return !compositor.completeCallbackOnlyFrame(
                    viewport, wayland::nowInMilliseconds(), ++nextFrameToken);
        });
        output->setPrepareCallback([this, slot, output, tokens](render::Renderer &renderer,
                                                                uint64_t generation) {
            const auto *model = *slot;
            const auto token = ++nextFrameToken;
            tokens->insert_or_assign(generation, token);
            auto context = renderContext(*model, token);
            // Account for transformed subtrees but leave unrelated SDR views on their fast path.
            context.hasHdrContent = experimentalHdrEnabled && scene.hasColorManagedContent(context.logicalViewport);
            context.presentationLuminance = output->requestedSoftwareLuminance();
            if (output->hdrActive()) {
                context.colorMode = render::OutputColorMode::HdrPq;
                context.peakLuminance = output->hdrPeakLuminance();
                context.referenceWhite = output->hdrReferenceWhite();
                context.hdrNightLightStrength = output->requestedHdrNightLightStrength();
            }
            renderer.setOutputContext(std::move(context));
            compositor.updateTextures(renderer);
            compositor.frameSubmittedForOutput(base::Rect(model->position, model->logicalSize()),
                                               token);
        });
        output->setRenderCallback([this](render::Renderer &renderer, uint64_t) {
            scene.render(renderer);
            compositor.outputRendered(renderer);
        });
        output->setSoftwareLuminanceAllowed(softwareLuminanceRouteEligible(DisplayId((*slot)->displayId)));
        output->presentationSubmitted = [this, slot](const auto &submission) {
            const auto *model = *slot;
            compositor.abandonUnsubmittedPresentation(
                    base::Rect(model->position, model->logicalSize()), submission);
        };
        binding.subscriptions.push_back(output->imagePresented.connect(
                [this, tokens](uint64_t generation, uint64_t timeNs) {
                    if (tokens->contains(generation))
                        compositor.outputPresented(tokens->at(generation), timeNs);
                }));
        // wl_surface.frame completes when the frame is drawn, not presented:
        // paced by flips, a client behind a queued frame draws every other
        // refresh.
        binding.subscriptions.push_back(output->frameDrawn.connect(
                [this, tokens](uint64_t generation, uint64_t aimedNs) {
                    if (!tokens->contains(generation))
                        return;
                    compositor.frameDrawn(wayland::nowInMilliseconds(), tokens->at(generation));
                    compositor.outputDrawn(tokens->at(generation), aimedNs);
                }));
        binding.subscriptions.push_back(output->framePresented.connect(
                [this, tokens, slot, output](uint32_t, uint64_t generation) {
                    const auto *model = *slot;
                    if (!tokens->erase(generation))
                        return;
                    if (securelyPresented && output->lastPresentedFrameWasSecure())
                        securelyPresented(model->displayId);
                }));
        binding.subscriptions.push_back(
                output->frameDiscarded.connect([this, tokens](uint64_t generation) {
                    if (const auto token = tokens->extract(generation))
                        compositor.frameDiscarded(token.mapped());
                }));
        output->setFullRepaintQuery([this, slot] {
            return scene.requiresFullRepaint(logicalBounds(**slot));
        });
        binding.repaint = compositor.repaintNeeded.connect([output](bool decoration) {
            output->scheduleFrame(decoration ? backend::DrmOutput::Reason::Decoration
                                             : backend::DrmOutput::Reason::Surface);
        });
    }
}

ConfigurationResult DisplayRuntime::configure(const DisplayConfiguration &configuration,
                                              NativeDisplayDelegate::ConfigureMode mode)
{
    const auto exact = [&](const DisplayConfiguration &candidate,
                           NativeDisplayDelegate::ConfigureMode phase) {
        auto result = nativeConfigure ? nativeConfigure(candidate, phase)
                                      : configureExact(candidate, phase);
        if (!result.succeeded && result.error.code == DisplayErrorCode::RevertFailed
            && displayManager.applied())
            requireNativeRecovery();
        return result;
    };
    if (!configuration.allowModeFallback || mode != NativeDisplayDelegate::ConfigureMode::TestOnly)
        return exact(configuration, mode);
    if (!displayManager.hardware())
        return {false,
                false,
                {DisplayErrorCode::Unavailable, "No hardware snapshot", {}},
                std::nullopt};
    const auto hardware = *displayManager.hardware();
    const uint64_t revision = displayManager.applied() ? displayManager.applied()->revision : 0;
    auto validated =
            DisplayConfigurationValidator::validateExtended(hardware, revision, configuration);
    if (!validated.succeeded)
        return {false, false, validated.error, std::nullopt};
    // A saved color preference may no longer work on this cable/mode. On
    // automatic recovery only, try the same pixel mode in SDR *before* the
    // existing bandwidth/rescue policy. Never silently lower a user's mode
    // to make HDR work. TEST_ONLY and explicit previews do not save anything.
    const bool requestedHdr = std::ranges::any_of(validated.normalized.displays, [](const auto &d) {
        return d.enabled && d.color && d.color->hdr;
    });
    if (requestedHdr) {
        auto exactRequest = validated.normalized;
        exactRequest.allowModeFallback = false;
        auto probe = exact(exactRequest, NativeDisplayDelegate::ConfigureMode::TestOnly);
        if (probe.succeeded)
            return probe;
        if (probe.error.code != DisplayErrorCode::TestFailed &&
            probe.error.code != DisplayErrorCode::UnsupportedProperty &&
            probe.error.code != DisplayErrorCode::ResourceExhausted)
            return probe;
        const auto reason = probe.error.message;
        for (int round = 0; round < 2; ++round) {
            // With an identified failed group preserve the other GPU/outputs.
            // If the backend cannot localize the error, or a second test fails,
            // use the previous SDR recovery path for the whole topology.
            bool changed = false;
            for (auto &d : exactRequest.displays) {
                if (!d.color || !d.color->hdr)
                    continue;
                if (round == 0 && !probe.error.affectedDisplays.empty() &&
                    std::ranges::find(probe.error.affectedDisplays, d.display) ==
                            probe.error.affectedDisplays.end())
                    continue;
                d.color->hdr = false;
                changed = true;
            }
            if (!changed)
                continue;
            probe = exact(exactRequest, NativeDisplayDelegate::ConfigureMode::TestOnly);
            if (probe.succeeded) {
                probe.selected = exactRequest;
                probe.degraded = true;
                probe.error.message = "Restored layout with SDR fallback: " + reason;
                CF_WARNING(cfCompositor) << probe.error.message;
                return probe;
            }
            if (probe.error.code != DisplayErrorCode::TestFailed &&
                probe.error.code != DisplayErrorCode::UnsupportedProperty &&
                probe.error.code != DisplayErrorCode::ResourceExhausted)
                return probe;
        }
        validated.normalized.displays = std::move(exactRequest.displays);
    }
    std::vector<backend::DrmFallbackHead> heads;
    for (const auto &request : validated.normalized.displays) {
        const auto physical = std::find_if(hardware.displays.begin(), hardware.displays.end(),
                                           [&](const auto &item) {
                                               return item.sessionId == request.display;
                                           });
        backend::DrmFallbackHead head;
        head.connectorName = physical->connectorName;
        head.baseConnectorKey = physical->devicePath + ':' + physical->baseConnectorKey;
        head.internal =
                !request.enabled || physical->connectionType != DisplayConnectionType::External;
        const auto append = [&](const DisplayMode &candidate, bool preferred) {
            head.modes.push_back({candidate.stableKey(), candidate.pixelSize.width(),
                               candidate.pixelSize.height(), candidate.refreshMilliHz,
                               candidate.pixelClockKHz, preferred});
        };
        append(request.mode, true);
        if (!head.internal) {
            for (const auto &candidate : physical->modes) {
                if (candidate.pixelClockKHz > 0
                    && candidate.pixelClockKHz < request.mode.pixelClockKHz
                    && candidate.pixelSize.width() <= request.mode.pixelSize.width()
                    && candidate.pixelSize.height() <= request.mode.pixelSize.height()
                    && candidate.refreshMilliHz <= request.mode.refreshMilliHz)
                    append(candidate, false);
            }
        }
        heads.push_back(head);
    }
    ConfigurationResult last;
    DisplayConfiguration selected;
    const uint64_t epoch = backend ? backend->topologyEpoch() : 0;
    int testRounds = 0;
    std::vector<std::string> diagnostics;
    auto plan = backend::DrmModeFallbackPlanner::choose(
            heads,
            [&](const auto &modes) {
                const auto current = [&] {
                    return displayManager.hardware()
                            && displayManager.hardware()->topologyGeneration
                            == hardware.topologyGeneration
                            && (!backend || backend->topologyEpoch() == epoch);
                };
                if (testRounds >= 7)
                    return backend::DrmFallbackTestResult {false, {}, last.error.message, false};
                if (!current()) {
                    last = {false,
                            false,
                            {DisplayErrorCode::StaleConfiguration,
                             "Hardware invalidated during recovery testing",
                             {}},
                            std::nullopt};
                    return backend::DrmFallbackTestResult {false, {}, last.error.message, false};
                }
                selected = validated.normalized;
                selected.allowModeFallback = false;
                for (size_t i = 0; i < modes.size(); ++i) {
                    auto &request = selected.displays[i];
                    for (const auto &physical : hardware.displays) {
                        if (physical.sessionId != request.display)
                            continue;
                        for (const auto &candidate : physical.modes)
                            if (candidate.stableKey() == modes[i].key)
                                request.mode = candidate;
                    }
                }
                const auto checked = DisplayConfigurationValidator::validateExtended(
                        hardware, revision, selected);
                if (!checked.succeeded) {
                    last = {false, false, checked.error, std::nullopt};
                    return backend::DrmFallbackTestResult {false, {}, last.error.message};
                }
                selected = checked.normalized;
                ++testRounds;
                last = exact(selected, NativeDisplayDelegate::ConfigureMode::TestOnly);
                int resources = 0;
                while (!last.succeeded && last.error.code == DisplayErrorCode::TestFailed
                       && current() && testRounds < 7 && resources < 3 && backend
                       && backend->tryNextConfigurationResources()) {
                    if (!current())
                        break;
                    bindFrames();
                    ++resources;
                    ++testRounds;
                    CF_INFO(cfCompositor)
                            << "Retrying native route/buffer allocation, round" << testRounds;
                    last = exact(selected, NativeDisplayDelegate::ConfigureMode::TestOnly);
                }
                std::vector<std::string> keys;
                for (size_t i = 0; i < modes.size(); ++i)
                    keys.push_back(heads[i].connectorName + '=' + modes[i].key);
                diagnostics.push_back(
                        std::format("round {} [{}]: {}", testRounds, base::strings::join(keys, ","),
                                    last.succeeded ? std::string("passed") : last.error.message));
                CF_INFO(cfCompositor) << "Display recovery" << diagnostics.back();
                if (!current())
                    last = {false,
                            false,
                            {DisplayErrorCode::StaleConfiguration,
                             "Hardware invalidated during recovery testing",
                             {}},
                            std::nullopt};
                std::vector<std::string> failedGroups;
                for (const auto &id : last.error.affectedDisplays) {
                    for (const auto &physical : hardware.displays)
                        if (physical.sessionId == id)
                            failedGroups.push_back(physical.devicePath + ':'
                                                   + physical.baseConnectorKey);
                }
                return backend::DrmFallbackTestResult {
                        last.succeeded, failedGroups, last.error.message,
                        last.error.code == DisplayErrorCode::TestFailed};
            },
            7);
    if (!plan && last.error.code == DisplayErrorCode::TestFailed && testRounds < 8
        && validated.normalized.displays.size() > 1 && displayManager.hardware()
        && displayManager.hardware()->topologyGeneration == hardware.topologyGeneration
        && (!backend || backend->topologyEpoch() == epoch)) {
        selected = validated.normalized;
        selected.allowModeFallback = false;
        DisplayId survivor = selected.primary;
        for (const auto &physical : hardware.displays)
            if (physical.connectionType == DisplayConnectionType::Internal)
                for (const auto &request : selected.displays)
                    if (request.enabled && request.display == physical.sessionId)
                        survivor = physical.sessionId;
        selected.primary = survivor;
        selected.placements.clear();
        selected.mirrorGroups.clear();
        std::vector<std::string> disabled;
        for (auto &request : selected.displays) {
            if (request.display != survivor && request.enabled)
                disabled.push_back(request.display.value());
            request.enabled = request.display == survivor;
        }
        if (!disabled.empty()) {
            const auto checked =
                    DisplayConfigurationValidator::validateExtended(hardware, revision, selected);
            if (checked.succeeded) {
                selected = checked.normalized;
                ++testRounds;
                CF_WARNING(cfCompositor) << "Testing single-output rescue on" << survivor.value();
                last = exact(selected, NativeDisplayDelegate::ConfigureMode::TestOnly);
                if (!displayManager.hardware()
                    || displayManager.hardware()->topologyGeneration != hardware.topologyGeneration
                    || (backend && backend->topologyEpoch() != epoch))
                    last = {false,
                            false,
                            {DisplayErrorCode::StaleConfiguration,
                             "Hardware invalidated during single-output rescue",
                             {}},
                            std::nullopt};
                if (last.succeeded)
                    plan = backend::DrmFallbackPlan {
                            {}, disabled, "Single-output rescue", testRounds};
            }
        }
    }
    if (!plan) {
        last.succeeded = false;
        last.error.message +=
                std::format("; recovery exhausted after {} candidate rounds", testRounds);
        return last;
    }
    last.selected = selected;
    last.degraded = !plan->downgradedConnectors.empty();
    last.error.code = DisplayErrorCode::None;
    last.error.affectedDisplays.clear();
    for (size_t i = 0; i < selected.displays.size(); ++i)
        if (selected.displays[i].mode.stableKey()
                    != validated.normalized.displays[i].mode.stableKey()
            || selected.displays[i].enabled != validated.normalized.displays[i].enabled)
            last.error.affectedDisplays.push_back(selected.displays[i].display);
    if (last.degraded)
        last.error.message = std::format(
                "Recovery selected a degraded configuration for {} after {} test rounds. {}",
                base::strings::join(plan->downgradedConnectors, ","), testRounds,
                base::strings::join(diagnostics, "; "));
    return last;
}

ConfigurationResult DisplayRuntime::configureExact(const DisplayConfiguration &configuration,
                                                   NativeDisplayDelegate::ConfigureMode mode)
{
    const uint64_t revision = displayManager.applied() ? displayManager.applied()->revision : 0;
    const auto result = cutefish::display::DisplayConfigurationValidator::validateExtended(
            *displayManager.hardware(), revision, configuration);
    if (!result.succeeded)
        return cutefish::display::ConfigurationResult {false, false, result.error, std::nullopt};
    if (!backend)
        for (const auto &request : configuration.displays)
            if (request.enabled && request.color && request.color->hdr)
                return {false, false, {DisplayErrorCode::UnsupportedProperty,
                        "A native HDR10 output is required", {request.display}}, std::nullopt};
    if (backend) {
        std::vector<cutefish::backend::DrmOutput::Configuration> changes;
        std::set<DisplayId> deferredHdr;
        bool layoutChanged = false;
        bool changed = false;
        for (size_t index = 0; index < backend->allOutputs().size(); ++index) {
            auto *output = backend->allOutputs()[index];
            const cutefish::display::DisplayId id(outputModels.at(index)->displayId);
            for (const auto &request : configuration.displays) {
                if (request.display != id)
                    continue;
                auto selected = output->mode();
                bool found = !request.enabled;
                for (const auto &native : output->modes()) {
                    if (base::Size(native.hdisplay, native.vdisplay) == request.mode.pixelSize
                        && native.clock == request.mode.pixelClockKHz
                        && native.htotal == request.mode.horizontalTotal
                        && native.vtotal == request.mode.verticalTotal
                        && native.flags == request.mode.flags) {
                        selected = native;
                        found = true;
                        break;
                    }
                }
                if (!found)
                    return cutefish::display::ConfigurationResult {
                            false,
                            false,
                            {cutefish::display::DisplayErrorCode::UnsupportedMode,
                             "The requested native mode is unavailable",
                             {id}},
                            std::nullopt};
                const bool blanked =
                        request.enabled && isPoweredOff(id) && output->requiresSoftwareBlanking();
                const bool enabled = request.enabled && (!isPoweredOff(id) || blanked);
                layoutChanged |= output->isEnabled() != enabled || output->isBlanked() != blanked
                        || output->size() != request.mode.pixelSize
                        || output->mode().clock != selected.clock
                        || output->mode().flags != selected.flags
                        || output->mode().htotal != selected.htotal
                        || output->mode().vtotal != selected.vtotal;
                const auto color = request.color.value_or(OutputColorSettings {
                        output->hdrActive(), output->requestedReferenceWhite()});
                // Retaining a suspended choice on A while previewing B is not
                // a fresh enable on A. Boot recovery holds a confirmed setting
                // until the inherited startup frame is gone.
                const bool starting = isStartupCoverShowing();
                const bool restoringLayout = displayManager.applied() &&
                        displayManager.applied()->logicalDisplays.empty();
                const bool held = color.hdr && (
                        ((suspendedColor.contains(id) || configuration.restoringPreview) && (secureScanout ||
                         !render::supportsHdrOutputColor(outputColorRequest) || starting)) ||
                        (starting && restoringLayout && experimentalHdrEnabled && output->supportsHdr()));
                if (enabled && held)
                    deferredHdr.insert(id);
                const bool hdr = enabled && !blanked && color.hdr && !held;
                if (hdr) {
                    const bool unsafeClone = std::ranges::any_of(configuration.mirrorGroups, [&](const auto &group) {
                        return std::ranges::find(group, id) != group.end() && !independentColorRoutes(group);
                    });
                    const char *blocker = !experimentalHdrEnabled || !output->supportsHdr()
                            ? "HDR10 transport is unavailable for this destination"
                            : unsafeClone ? "A clone cannot drive independent native color pipelines"
                            : starting ? "Wait for desktop startup to finish"
                            : secureScanout ? "Unlock the session before enabling HDR"
                            : !render::supportsHdrOutputColor(outputColorRequest) ? "The current output adjustment has no HDR-safe equivalent"
                            : nullptr;
                    if (blocker)
                        return {false, false, {DisplayErrorCode::UnsupportedProperty, blocker, {id}}, std::nullopt};
                }
                changed |= output->hdrActive() != hdr
                        || output->requestedReferenceWhite() != color.referenceWhite;
                changes.push_back({output, selected, enabled, blanked, hdr, color.referenceWhite});
            }
        }
        backend::DrmCommitStatus status = backend::DrmCommitStatus::Success;
        backend::DrmDeviceApi *failedDevice = nullptr;
        // A color-only preview must not replace buffers or reset planes on an
        // unrelated SDR display. Layout changes still use the coordinated batch.
        if (!layoutChanged)
            std::erase_if(changes, [](const auto &c) {
                return c.output->hdrActive() == c.hdr &&
                       c.output->requestedReferenceWhite() == c.referenceWhite;
            });
        changed |= layoutChanged;
        std::string diagnostic;
        if (changed
            && !cutefish::backend::DrmOutput::configure(
                    changes,
                    mode == cutefish::display::NativeDisplayDelegate::ConfigureMode::TestOnly,
                    &status, &diagnostic, &failedDevice)) {
            std::vector<DisplayId> affected;
            const auto outputs = backend->allOutputs();
            for (size_t i = 0; i < outputs.size(); ++i)
                if (outputs[i]->backend()->device() == failedDevice)
                    affected.push_back(DisplayId(outputModels[i]->displayId));
            if (status == backend::DrmCommitStatus::RollbackFailed)
                requireNativeRecovery();
            return cutefish::display::ConfigurationResult {
                    false,
                    false,
                    {status == backend::DrmCommitStatus::RollbackFailed
                             ? DisplayErrorCode::RevertFailed
                             : status == backend::DrmCommitStatus::TestFailed
                                     || status == backend::DrmCommitStatus::TransferUnavailable
                             ? DisplayErrorCode::TestFailed
                             : status == backend::DrmCommitStatus::Invalidated
                             ? DisplayErrorCode::StaleConfiguration
                             : status == backend::DrmCommitStatus::PreparationFailed
                             ? DisplayErrorCode::ResourceExhausted
                             : DisplayErrorCode::CommitFailed,
                     diagnostic, affected},
                    std::nullopt};
        }
        if (mode != NativeDisplayDelegate::ConfigureMode::TestOnly) {
            for (const auto &request : configuration.displays) {
                hdrNotes.erase(request.display);
                if (!request.enabled || (request.color && !request.color->hdr))
                    suspendedColor.erase(request.display);
            }
            suspendedColor.insert(deferredHdr.begin(), deferredHdr.end());
            if (!deferredHdr.empty() && isStartupCoverShowing())
                startupColorPending = true;
            for (const auto &change : changes)
                if (!change.output->hdrActive())
                    change.output->setOutputColorRequest(outputColorRequest);
        }
    }
    return cutefish::display::ConfigurationResult {true, false, {}, std::nullopt};
}

ConfigurationResult DisplayRuntime::setPower(const std::vector<DisplayId> &displays,
                                             NativeDisplayDelegate::PowerState state)
{
    if (!displayManager.applied())
        return {false,
                false,
                {DisplayErrorCode::Unavailable, "No applied display state", {}},
                std::nullopt};
    auto next = powerStates;
    const auto nextState = [&next](const DisplayId &id) {
        const auto found = next.find(id);
        return found == next.end() ? NativeDisplayDelegate::PowerState::On : found->second;
    };
    for (const auto &id : displays) {
        bool known = false;
        for (const auto &physical : displayManager.applied()->physicalDisplays)
            known |= physical.sessionId == id;
        if (!known)
            return {false,
                    false,
                    {DisplayErrorCode::UnknownOutput, "Unknown power target", {id}},
                    std::nullopt};
    }
    for (const auto &physical : displayManager.applied()->physicalDisplays) {
        if (displays.empty() || std::ranges::find(displays, physical.sessionId) != displays.end())
            next.insert_or_assign(physical.sessionId, state);
    }
    std::set<DisplayId> changedActive;
    bool anyWasOn = false;
    bool anyWillBeOn = false;
    for (const auto &logical : displayManager.applied()->logicalDisplays) {
        for (const auto &id : logical.destinations) {
            const bool wasOn = !isPoweredOff(id);
            const bool willBeOn = nextState(id) == NativeDisplayDelegate::PowerState::On;
            anyWasOn |= wasOn;
            anyWillBeOn |= willBeOn;
            if (wasOn != willBeOn)
                changedActive.insert(id);
        }
    }
    // Install the shield and secure KMS policy before turning off the last lit display.
    if (anyWasOn && !anyWillBeOn && lockRequested)
        lockRequested();
    // Atomic KMS requests leave unspecified routes unchanged. Also preserve
    // HDR, pending flips and buffers on outputs this command doesn't touch.
    if (backend && !changedActive.empty()) {
        const auto hdrBefore = activeHdrOutputs();
        std::vector<backend::DrmOutput::Configuration> changes;
        for (size_t index = 0; index < backend->allOutputs().size(); ++index) {
            const DisplayId id(outputModels.at(index)->displayId);
            if (!changedActive.contains(id))
                continue;
            auto *output = backend->allOutputs()[index];
            auto selected = output->mode();
            for (const auto &physical : displayManager.applied()->physicalDisplays) {
                if (physical.sessionId != id || !physical.currentMode)
                    continue;
                bool found = false;
                for (const auto &native : output->modes()) {
                    const auto &mode = *physical.currentMode;
                    if (base::Size(native.hdisplay, native.vdisplay) == mode.pixelSize
                        && native.clock == mode.pixelClockKHz
                        && native.htotal == mode.horizontalTotal
                        && native.vtotal == mode.verticalTotal && native.flags == mode.flags) {
                        selected = native;
                        found = true;
                        break;
                    }
                }
                if (!found)
                    return {false,
                            false,
                            {DisplayErrorCode::UnsupportedMode,
                             "The applied native mode is unavailable",
                             {id}},
                            std::nullopt};
            }
            const bool off = nextState(id) != NativeDisplayDelegate::PowerState::On;
            // Virtual scanouts need a black framebuffer instead of a detached CRTC.
            const bool blanked = off && output->requiresSoftwareBlanking();
            changes.push_back({output, selected, !off || blanked, blanked, false,
                               output->requestedReferenceWhite()});
        }
        backend::DrmCommitStatus status;
        std::string diagnostic;
        if (!backend::DrmOutput::configure(changes, false, &status, &diagnostic)) {
            if (status == backend::DrmCommitStatus::RollbackFailed)
                requireNativeRecovery();
            return {false,
                    false,
                    {status == backend::DrmCommitStatus::RollbackFailed
                             ? DisplayErrorCode::RevertFailed
                             : DisplayErrorCode::CommitFailed,
                     diagnostic,
                     {}},
                    std::nullopt};
        }
        for (const auto &id : hdrBefore)
            if (changedActive.contains(id) && nextState(id) != NativeDisplayDelegate::PowerState::On)
                suspendedColor.insert(id);
        rememberHdrReversions(hdrBefore, "HDR is suspended while the display is powered down");
        if (!hdrBefore.empty()) {
            updateOutputColorModes();
            updateCursorTargets();
        }
    }
    for (const auto &physical : displayManager.applied()->physicalDisplays) {
        if (!displays.empty() && std::ranges::find(displays, physical.sessionId) == displays.end())
            continue;
        // An explicit per-display request (notably the closed lid) supersedes
        // any pending global idle wake, even when the target is already off.
        if (state == NativeDisplayDelegate::PowerState::On || !displays.empty())
            wakeOnInput.erase(physical.sessionId);
        else if (!isPoweredOff(physical.sessionId))
            wakeOnInput.insert(physical.sessionId);
    }
    if (wakeOnInput.empty())
        resetWakeRetry();
    powerStates = std::move(next);
    if (!changedActive.empty() && outputColorChanged)
        outputColorChanged();
    if (state == NativeDisplayDelegate::PowerState::On)
        restoreSuspendedColor();
    updateLitViews();
    if (changedActive.empty())
        return {true, false, {}, displayManager.applied()};
    // With every display off nothing draws, so closing windows finish now.
    if (!anyWillBeOn)
        scene.retireClosing();
    if (backend && secureScanout && securelyPresented) {
        for (size_t index = 0; index < backend->allOutputs().size(); ++index) {
            if (backend->allOutputs()[index]->lastPresentedFrameWasSecure())
                securelyPresented(outputModels.at(index)->displayId);
        }
    }

    if (cursorRouter) {
        cursorRouter->refresh();
        cursor.onCursorPositionChanged();
    }
    return {true, false, {}, displayManager.applied()};
}

void DisplayRuntime::requireNativeRecovery()
{
    displayManager.clearApplied(displayManager.hardware()->topologyGeneration);
    if (backend)
        backend->invalidateOutputsLater();
}

void DisplayRuntime::updateLitViews()
{
    std::vector<std::string> unlit;
    if (displayManager.applied()) {
        for (const auto &logical : displayManager.applied()->logicalDisplays) {
            if (std::all_of(logical.destinations.begin(), logical.destinations.end(),
                            [this](const auto &id) { return isPoweredOff(id); }))
                unlit.push_back(logical.id.value());
        }
    }
    compositor.setUnlitViews(std::move(unlit));
}

void DisplayRuntime::updateOutputColorModes()
{
    if (!backend)
        return;
    const auto outputs = backend->allOutputs();
    const auto appliedColor = [&](const backend::DrmOutput *out) {
        return out && displayManager.applied() && out->hdrActive()
                ? render::ColorDescription{render::ColorPrimaries::Bt2020, render::ColorTransfer::Pq,
                                           0, 0, uint32_t(out->hdrPeakLuminance()),
                                           uint32_t(out->hdrReferenceWhite())}
                : render::ColorDescription{};
    };
    for (size_t index = 0; index < outputModels.size() && index < outputs.size(); ++index) {
        auto *model = outputModels[index];
        auto color = appliedColor(outputs[index]);
        // There is only one wl_output global for a cloned logical display.
        // Report an encoding common to all its destinations; the actual
        // per-connector KMS/GL transforms and physical D-Bus state stay separate.
        if (displayManager.applied())
            for (const auto &logical : displayManager.applied()->logicalDisplays)
                if (logical.destinations.size() > 1 && logical.destinations.front().value() == model->displayId)
                    for (const auto &id : logical.destinations)
                        color = render::commonOutputEncoding(color, appliedColor(nativeOutput(id)));
        if (model->colorDescription == color)
            continue;
        model->colorDescription = color;
        if (index < outputGlobals.size())
            wayland::updateOutputGlobal(outputGlobals[index], model);
    }
}

void DisplayRuntime::updateCursorTargets()
{
    if (!cursorRouter || !backend || !displayManager.applied())
        return;
    const auto &models = outputModels;
    std::vector<cutefish::cursor::OutputCursorRouter::Target> targets;
    for (int index = 0; index < models.size() && index < int(backend->allOutputs().size());
         ++index) {
        const cutefish::display::DisplayId destination(models.at(index)->displayId);
        const cutefish::display::LogicalDisplay *logical = nullptr;
        for (const auto &candidate : displayManager.applied()->logicalDisplays) {
            if (candidate.hasDestination(destination)) {
                logical = &candidate;
                break;
            }
        }
        if (!logical)
            continue;
        targets.push_back({logical->bounds, backend->allOutputs()[index],
                           displayManager.mappingFor(destination)->transform()});
    }
    cursorRouter->setTargets(std::move(targets));
    const auto *primary = displayManager.primaryDisplay();
    // The router already falls back to drawing the cursor when the sink under
    // its hotspot rejects a plane (as HDR outputs do). Other SDR screens can
    // keep their hardware cursor; mirrored/mixed-scale routes remain software.
    bool uniform = primary != nullptr;
    for (const auto &logical : displayManager.applied()->logicalDisplays) {
        uniform &= primary && logical.scale == primary->scale
                && logical.rotation == cutefish::display::DisplayRotation::Normal
                && logical.destinations.size() == 1;
    }
    cursor.setSink(uniform ? cursorRouter : nullptr);
    if (primary)
        cursor.setScale(primary->scale.value());
    cursor.onCursorPositionChanged();
}

void DisplayRuntime::publish()
{
    updateLitViews();
    updateOutputColorModes();
    if (!displayManager.applied()) {
        // Unpublished, not gone: the wl_output globals stay announced until a
        // reprobe finds them missing.
        outputGlobal = nullptr;
        compositor.setOutputViews({});
        inputManager.setTopology({});
        windowManager.setOutputBounds({});
        scene.setSize({0, 0});
        cursor.setSink(nullptr);
        if (cursorRouter)
            cursorRouter->setTargets({});
        return;
    }
    captureOutgoingFrames();
    startStartupCover();
    updatingOutput = true;
    if (maximumScaleChanged) {
        double scale = 0;
        for (const auto &logical : displayManager.applied()->logicalDisplays)
            scale = std::max(scale, logical.scale.value());
        if (scale > 0)
            maximumScaleChanged(scale);
    }
    const auto &models = outputModels;
    // The empty baseline between a reprobe and its configuration disables no
    // display, so no global is withdrawn.
    const bool baseline = displayManager.applied()->logicalDisplays.empty();
    std::vector<cutefish::compositor::Compositor::OutputView> views;
    std::vector<base::Rect> topology;
    std::set<std::string> logicalViews;
    base::Rect desktop;
    base::Rect rotating;
    base::Rect carried;
    for (int index = 0; index < models.size(); ++index) {
        auto *model = models.at(index);
        const cutefish::display::DisplayId destination(models.at(index)->displayId);
        for (const auto &physical : displayManager.applied()->physicalDisplays) {
            if (physical.sessionId == destination && physical.currentMode) {
                model->pixelSize = physical.currentMode->pixelSize;
                model->refreshMilliHz = physical.currentMode->refreshMilliHz;
                model->preferred = physical.currentMode->preferred;
            }
        }
        const cutefish::display::LogicalDisplay *logical = nullptr;
        for (const auto &candidate : displayManager.applied()->logicalDisplays) {
            if (candidate.hasDestination(destination)) {
                logical = &candidate;
                break;
            }
        }
        const bool published = logical && logical->destinations.front() == destination;
        if (backend && index < int(backend->allOutputs().size()))
            backend->allOutputs()[index]->setDirectScanoutEnabled(
                    published && logical->primary
                    && displayManager.applied()->logicalDisplays.size() == 1
                    && logical->destinations.size() == 1);
        if (!published && !baseline && index < int(outputGlobals.size()) && outputGlobals[index]) {
            if (outputGlobal == outputGlobals[index])
                outputGlobal = nullptr;
            cutefish::wayland::removeOutputGlobal(outputGlobals[index]);
            outputGlobals[index] = nullptr;
        }
        if (!logical)
            continue;
        model->logicalExtent = logical->bounds.size();
        model->position = logical->bounds.topLeft();
        model->scale = logical->scale;
        model->transform = static_cast<cutefish::compositor::Output::Transform>(logical->rotation);
        const auto mapping = displayManager.mappingFor(destination);
        assert(mapping);
        model->renderScale = mapping->renderScale;
        model->nativeContentRect = mapping->nativeContent;
        const base::Rect bounds = logical->bounds;
        if (logicalViews.insert(logical->id.value()).second) {
            views.push_back({logical->id.value(), logical->bounds, logical->scale, model->name});
            topology.push_back(bounds);
        }
        desktop = desktop.united(bounds);
        if (screenTransition && screenTransition->hasFrameFor(model->name))
            rotating = rotating.united(bounds);
        if (startupCover && startupCover->hasFrameFor(model->name))
            carried = carried.united(bounds);
        if (published && index < int(outputGlobals.size()) && !outputGlobals[index])
            outputGlobals[index] = cutefish::wayland::createOutputGlobal(waylandDisplay, model);
        if (published && index < int(outputGlobals.size()))
            cutefish::wayland::updateOutputGlobal(outputGlobals[index], model);
    }
    for (auto *global : outputGlobals) {
        if (global) {
            outputGlobal = global;
            break;
        }
    }
    compositor.setOutputViews(std::move(views));
    base::Rect primary;
    for (const auto &logical : displayManager.applied()->logicalDisplays) {
        if (logical.primary)
            primary = logical.bounds;
    }
    inputManager.setTopology(topology, primary);
    windowManager.setOutputBounds(desktop);
    scene.setSize(desktop.size());
    if (screenTransition)
        screenTransition->setGeometry(rotating.isEmpty() ? desktop : rotating);
    if (startupCover)
        startupCover->setGeometry(carried.isEmpty() ? desktop : carried);
    updateCursorTargets();
    updatingOutput = false;
    for (auto *global : outputGlobals)
        cutefish::wayland::updateOutputMembership(global);
}
} // namespace cutefish::display
