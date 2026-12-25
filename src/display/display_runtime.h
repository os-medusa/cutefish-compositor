// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include "base/signal.h"
#include "display/display_identity.h"
#include "display/hdr_state.h"
#include "display/sdr_icc_state.h"
#include "display/software_luminance_state.h"
#include "display/icc_preview.h"
#include "base/timer.h"
#include "core/main_loop.h"
#include "display/native_display_delegate.h"
#include "render/output_color_pipeline.h"
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

struct wl_display;
struct wl_global;

namespace cutefish {
namespace backend {
class DrmBackend;
class DrmOutput;
} // namespace backend

namespace compositor {
class Compositor;
struct Output;
} // namespace compositor

namespace input {
class InputManager;
}
namespace render {
class Renderer;
class Texture;
} // namespace render

namespace wm {
class WindowManager;
}

namespace scene {
class Node;
class Scene;
class ScreenTransitionNode;
} // namespace scene

namespace cursor {
class Cursor;
class OutputCursorRouter;
} // namespace cursor

namespace display {
class DisplayManager;

class DisplayRuntime
{
public:
    DisplayRuntime(DisplayManager &manager, backend::DrmBackend *backend,
                   std::vector<compositor::Output *> models, std::vector<wl_global *> &globals,
                   wl_global *&primaryGlobal, wl_display *display,
                   compositor::Compositor &compositor, input::InputManager &input,
                   wm::WindowManager &wm, scene::Scene &scene, cursor::Cursor &cursor,
                   cursor::OutputCursorRouter *router, bool &updating);
    ~DisplayRuntime();
    DisplayRuntime(const DisplayRuntime &) = delete;
    DisplayRuntime &operator=(const DisplayRuntime &) = delete;
    static void initialize(DisplayManager &displayManager, backend::DrmBackend *backend,
                           const std::vector<compositor::Output *> &outputModels,
                           const std::string &compositorInstanceId,
                           compositor::Compositor &compositor,
                           input::InputManager &inputManager);
    std::optional<HardwareSnapshot> reprobe();
    bool secureScanout = false;
    void replaceOutputs(std::vector<compositor::Output *> models);
    ConfigurationResult configure(const DisplayConfiguration &configuration,
                                  NativeDisplayDelegate::ConfigureMode mode);
    ConfigurationResult setPower(const std::vector<DisplayId> &displays,
                                 NativeDisplayDelegate::PowerState state);

    // Set only after verifying the GL working target and Wayland protocol.
    void setExperimentalHdrEnabled(bool enabled) { experimentalHdrEnabled = enabled; }
    std::optional<SdrIccOutputSnapshot> getSdrIccState(const DisplayId &id) const;
    std::shared_ptr<IccPreview> prepareIccPreview(const DisplayId &id, int fd, bool clear,
                                                  std::string &error);
    std::optional<SoftwareLuminanceSnapshot> getSoftwareLuminanceState(const DisplayId &id) const;
    std::shared_ptr<OutputColorPreview> prepareLuminancePreview(const DisplayId &id,
            render::LuminanceGain gain, std::string &error);
    HdrOutputState getHdrState(const DisplayId &id) const;
    HdrRequestResult setHdrEnabled(const DisplayId &id, bool enabled);

    bool isPoweredOff(const DisplayId &id) const
    {
        const auto state = powerStates.find(id);
        return state != powerStates.end() && state->second != NativeDisplayDelegate::PowerState::On;
    }

    std::function<void()> lockRequested;
    // An effective transport or eligibility change without a layout revision.
    std::function<void()> outputColorChanged;
    bool presentationTopologyCurrent() const;
    // A rotation's transition waits for it as for the desktop window.
    std::function<bool()> backgroundReady;
    std::function<bool(const std::string &)> capturePending;
    // Reported before the outputs are re-sent; Xwayland renders at it.
    std::function<void(double)> maximumScaleChanged;
    // A lock is not complete until every output has shown the shield with no
    // application plane beside it.
    std::function<void(const std::string &)> securelyPresented;
    std::function<bool(double)> secureContentSettled;

    // Applies to outputs that appear later too, so a hotplug or DPMS wake
    // mid-lock comes up secure.
    void setSecureScanout(bool secure);
    void withdrawSecurePresentation();

    // For every output and the ones that appear later.
    void setOutputColorRequest(const render::OutputColorRequest &request);

    bool isSecureScanout() const { return secureScanout; }

    // `layers` are what `transition` covers, painted in order.
    void setScreenTransition(scene::ScreenTransitionNode *transition,
                             std::vector<scene::Node *> layers);
    // Keyed by output name.
    std::map<std::string, std::unique_ptr<render::Texture>>
    captureOutputs(const std::function<void(render::Renderer &)> &paint);

    // Called before the first layout is published: each output's starting frame
    // stays in `cover` until `ready` holds, then fades out.
    void setStartupCover(scene::ScreenTransitionNode *cover, std::vector<scene::Node *> layers,
                         std::function<bool()> ready = {});

    // It fades out a still copy, so nothing should move under it meanwhile.
    bool isStartupCoverShowing() const;

    // For the login screen, which has no session of its own on screen.
    bool carryOverWhileSecure = false;

    using NativeConfigure = std::function<ConfigurationResult(
            const DisplayConfiguration &, NativeDisplayDelegate::ConfigureMode)>;

    void setNativeConfigureForTesting(NativeConfigure configure)
    {
        nativeConfigure = std::move(configure);
    }

private:
    ConfigurationResult configureExact(const DisplayConfiguration &configuration,
                                       NativeDisplayDelegate::ConfigureMode mode);
    NativeConfigure nativeConfigure;
    void requireNativeRecovery();
    void publish();
    void captureOutgoingFrames();
    void startStartupCover();
    void updateCursorTargets();
    void updateOutputColorModes();
    void updateLitViews();
    backend::DrmOutput *nativeOutput(const DisplayId &id) const;
    std::vector<DisplayId> activeHdrOutputs() const;
    void rememberHdrReversions(const std::vector<DisplayId> &outputs, const char *reason);
    bool softwareLuminanceRouteEligible(const DisplayId &id) const;
    bool independentColorRoutes(const std::vector<DisplayId> &destinations) const;
    std::string hdrEnableBlocker(const DisplayId &id, const backend::DrmOutput *output) const;
    HdrRequestResult changeHdr(const DisplayId &id, backend::DrmOutput &output, bool enabled);
    void bindFrames();
    static HardwareSnapshot discover(backend::DrmBackend *backend,
                                     const std::vector<compositor::Output *> &models,
                                     const std::string &instance, uint64_t generation,
                                     DisplayIdentity &identity);
    void wakeDisplays();
    void resetWakeRetry();
    void restoreSuspendedColor();
    std::set<DisplayId> suspendedColor;
    bool startupColorPending = false;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    base::Subscription activityConnection;
    base::Timer wakeRetry {core::mainLoop()};
    std::chrono::steady_clock::time_point wakeRetryNotBefore {};
    unsigned wakeFailures = 0;
    bool wakeInProgress = false;
    std::set<DisplayId> wakeOnInput;
    DisplayIdentity identity;
    std::vector<std::unique_ptr<compositor::Output>> ownedModels;
    uint64_t nextFrameToken = 0;
    struct OutputBinding {
        std::shared_ptr<compositor::Output *> modelSlot;
        std::vector<base::Subscription> subscriptions;
        base::Subscription repaint;
    };
    std::map<backend::DrmOutput *, OutputBinding> boundOutputs;
    render::OutputColorRequest outputColorRequest;
    bool experimentalHdrEnabled = false;
    struct HdrNote {
        HdrStatus status;
        std::string detail;
    };
    std::unordered_map<DisplayId, HdrNote> hdrNotes;

    DisplayManager &displayManager;
    backend::DrmBackend *backend;
    // Hardware invalidation precedes publication of new display IDs. Until
    // a successful reprobe, previous native indices/route proof are stale.
    uint64_t nativePresentationEpoch = 0;
    std::vector<compositor::Output *> outputModels;
    std::vector<wl_global *> &outputGlobals;
    wl_global *&outputGlobal;
    wl_display *waylandDisplay;
    compositor::Compositor &compositor;
    input::InputManager &inputManager;
    wm::WindowManager &windowManager;
    scene::Scene &scene;
    cursor::Cursor &cursor;
    cursor::OutputCursorRouter *cursorRouter;
    bool &updatingOutput;
    std::unordered_map<DisplayId, NativeDisplayDelegate::PowerState> powerStates;
    scene::ScreenTransitionNode *screenTransition = nullptr;
    std::vector<scene::Node *> transitionLayers;
    base::Timer transitionDeadline {core::mainLoop()};
    scene::ScreenTransitionNode *startupCover = nullptr;
    std::vector<scene::Node *> startupCoverLayers;
    std::function<bool()> startupCoverReady;
    bool startupCoverPending = false;
    base::Timer startupCoverDeadline {core::mainLoop()};
};
} // namespace display
} // namespace cutefish
