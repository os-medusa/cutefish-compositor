// SPDX-License-Identifier: BSD-3-Clause
#include "backend/drm/drm_output.h"

#include <charconv>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "backend/drm/drm_cursor.h"
#include "base/event_loop.h"
#include "core/scoped_fd.h"
#include "render/egl_renderer.h"
#include "render/icc_profile.h"

namespace cutefish::backend {
namespace {

std::optional<render::LuminanceGain> readGain(const std::string &path, std::string &reason)
{
    ScopedFd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!fd.isValid()) {
        if (errno != ENOENT)
            reason = "Could not read software dimming preference";
        return {};
    }
    struct stat info{};
    char bytes[6]{};
    if (fstat(fd.get(), &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid()
        && info.st_size >= 4 && info.st_size <= 5
        && pread(fd.get(), bytes, sizeof(bytes), 0) == info.st_size
        && bytes[info.st_size-1] == '\n') {
        int value = 0;
        const auto end = bytes + info.st_size - 1;
        const auto parsed = std::from_chars(bytes, end, value);
        if (parsed.ec == std::errc() && parsed.ptr == end) {
            auto gain = render::LuminanceGain::fromPermille(value);
            if (gain && std::to_string(value) == std::string(bytes, end))
                return gain;
        }
    }
    reason = "Invalid software dimming preference; using identity";
    return {};
}

bool saveGain(const std::string &path, render::LuminanceGain gain, std::string &reason)
{
    // Use the existing bounded, atomic owner-checked writer for a separately
    // named tiny preference. The ICC file itself is never touched.
    const auto text = std::to_string(gain.permille()) + '\n';
    const auto data = std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(text.data()), text.size());
    if (!render::persistIccProfile(path, data, reason)) {
        reason = "Could not save software dimming preference";
        return false;
    }
    return true;
}

} // namespace

void DrmOutput::initializeSoftwareLuminance()
{
    // ICC's selection key is already validated from the real device, port
    // and EDID hash (not a session ID or a connector label). Separate file.
    if (!m_iccPath.empty()) {
        m_luminancePath = m_iccPath + ".luminance";
        m_luminanceCapable = m_renderer->supportsManagedColor();
        if (auto selected = readGain(m_luminancePath, m_luminanceReason))
            m_luminanceConfirmed = *selected;
    }
    // First present a healthy identity scene on this incarnation. Restore
    // the saved gain only once after this actual frame; never on bootstrap.
    m_restoreSavedLuminance = m_luminanceCapable && !m_luminanceConfirmed.isIdentity();
}

void DrmOutput::setSoftwareLuminanceAllowed(bool allowed)
{
    if (allowed == m_luminanceAllowed)
        return;
    m_luminanceAllowed = allowed;
    if (!allowed) {
        updateLuminanceTransaction(); // revoke any lease before replacing local intent
        if (!m_luminanceRequested.isIdentity())
            setLuminanceGain({});
        m_restoreSavedLuminance = m_luminanceCapable && !m_luminanceConfirmed.isIdentity();
    } else if (m_restoreSavedLuminance) {
        // The newly admitted scene, not an old startup cover/foreign route,
        // must actually present identity before using saved dimming.
        setLuminanceGain({});
    }
    publishLuminanceState();
}

bool DrmOutput::luminanceRouteUsable() const
{
    const auto route = presentationState().route;
    return m_luminanceCapable && m_luminanceAllowed && m_target
            && !m_secureScanout && !m_needsRecoveryModeset && m_renderCallback
            && (route == display::PresentationRoute::Sdr || route == display::PresentationRoute::HdrPq);
}

bool DrmOutput::luminanceSelectable() const
{
    return luminanceRouteUsable() && !m_luminanceRestoring && m_liveLuminance.expired()
            && !sdrIccPreviewing();
}

bool DrmOutput::luminancePresented() const
{
    return luminanceRouteUsable() && m_scanoutFrame.luminancePresented && m_scanoutFrame.luminanceScene
            && m_scanoutFrame.luminanceEpoch == m_luminanceEpoch
            && m_scanoutFrame.presentationLuminance == m_luminanceRequested
            && m_scanoutFrame.iccEpoch == m_iccEpoch
            && m_scanoutFrame.profiled == (!hdrActive() && bool(m_iccPass));
}

display::SoftwareLuminanceSnapshot DrmOutput::softwareLuminanceState() const
{
    display::SoftwareLuminanceSnapshot state;
    state.selectable = luminanceSelectable() && !m_restoreSavedLuminance;
    state.requested = m_luminanceRequested;
    state.confirmed = m_luminanceConfirmed;
    if (luminanceRouteUsable() && m_scanoutFrame.luminancePresented)
        state.effective = m_scanoutFrame.presentationLuminance;
    state.reason = m_luminanceReason;
    if (state.reason.empty()) {
        if (!m_luminanceCapable)
            state.reason = "Stable display identity or managed renderer unavailable";
        else if (!luminanceRouteUsable())
            state.reason = "Display route unavailable";
        else if (m_restoreSavedLuminance)
            state.reason = "Waiting to restore the saved software dimming choice";
        else if (!luminancePresented() && needsLuminanceComposition())
            state.reason = "Waiting for a newly composited display frame";
        else if (m_luminanceRequested.isIdentity())
            state.reason = "Identity (no software dimming)";
        else
            state.reason = "Software dimming (linear light)";
    }
    return state;
}

void DrmOutput::publishLuminanceState()
{
    notifyScanoutFeedbackEligibility();
    const auto state = softwareLuminanceState();
    if (m_reportedLuminance == state)
        return;
    m_reportedLuminance = state;
    softwareLuminanceChanged();
}

bool DrmOutput::setLuminanceGain(render::LuminanceGain gain)
{
    // A legacy cursor is independent of primary-plane commits. Require a
    // successful hide before staging; keep the cursor object for identity.
    if (!gain.isIdentity() && !m_luminanceCursorBlocked) {
        if (m_cursor && !m_cursor->hideForComposition()) {
            m_luminanceReason = "Could not retire the hardware cursor plane";
            return false;
        }
        m_luminanceCursorBlocked = true;
        if (m_scanout)
            m_scanout->setHardwareCursor(false);
        iccCursorCompositionChanged();
    }
    m_luminanceRequested = gain;
    ++m_luminanceEpoch;
    m_retryFullRepaint = true;
    // Clearing a previously dimmed or direct buffer requires fresh pixels
    // even if the desktop is completely idle.
    if (m_enabled && !m_blanked && !m_retiring && m_sessionActive && m_sessionActive())
        warmUp();
    return true;
}

void DrmOutput::rejectLuminanceAck()
{
    if (auto ack = std::exchange(m_luminanceAck, {}))
        core::mainLoop()->post([ack = std::move(ack)] { ack(false); });
}

void DrmOutput::failLuminanceFrame()
{
    if (auto tx = m_liveLuminance.lock()) {
        // Revoke synchronously. A Keep request arriving before the posted
        // invalidation must fail the native persistence proof.
        m_luminanceRevoked = true;
        rejectLuminanceAck();
        const auto rollback = m_luminanceAllowed ? m_luminancePrevious : render::LuminanceGain{};
        if (m_luminanceRequested != rollback && !setLuminanceGain(rollback))
            setLuminanceGain({});
        if (tx->invalidated)
            core::mainLoop()->post(std::exchange(tx->invalidated, {}));
        return;
    }
    if (m_luminanceRestoring) {
        rejectLuminanceAck();
        if (!m_luminanceRequested.isIdentity()) {
            m_luminanceReason = "Previous dimming frame failed; restored identity locally";
            setLuminanceGain({});
        }
        return;
    }
    if (!m_luminanceRequested.isIdentity()) {
        // A saved choice can fail after a mode/renderer change. Recover
        // identity once, retain the last confirmed preference on disk.
        m_luminanceReason = "Software dimming frame failed; restored identity locally";
        setLuminanceGain({});
        publishLuminanceState();
    }
}

void DrmOutput::updateLuminanceTransaction()
{
    if (!luminanceRouteUsable()) {
        if (auto tx = m_liveLuminance.lock()) {
            m_luminanceRevoked = true;
            rejectLuminanceAck();
            // Roll back local intent even if a previous failure already
            // revoked the lease. Change generation only if the intent differs.
            const auto rollback = m_luminanceAllowed ? m_luminancePrevious : render::LuminanceGain{};
            if (m_luminanceRequested != rollback && !setLuminanceGain(rollback))
                setLuminanceGain({});
            if (tx->invalidated)
                core::mainLoop()->post(std::exchange(tx->invalidated, {}));
        } else {
            rejectLuminanceAck();
        }
        if (!m_luminanceAllowed && !m_scanoutUncertain && !m_secureScanout
            && m_luminanceCursorBlocked && m_luminanceRequested.isIdentity() && m_liveLuminance.expired()
            && m_scanoutFrame.luminancePresented && m_scanoutFrame.luminanceEpoch == m_luminanceEpoch
            && m_scanoutFrame.presentationLuminance.isIdentity()) {
            m_luminanceRestoring = m_luminanceCursorBlocked = false;
            if (m_scanout && !m_iccPass)
                m_scanout->setHardwareCursor(m_cursor != nullptr);
            iccCursorCompositionChanged();
        }
        publishLuminanceState();
        return;
    }
    if (luminancePresented()) {
        const bool hadAck = bool(m_luminanceAck);
        if (m_luminanceRestoring)
            m_luminanceRestoring = false;
        // Only a healthy identity scene can restore a confirmed saved gain.
        if (!hadAck && m_restoreSavedLuminance && !m_luminanceRestorePosted
            && m_luminanceRequested.isIdentity() && luminanceSelectable()) {
            m_luminanceRestorePosted = true;
            const auto epoch = m_luminanceEpoch;
            core::mainLoop()->post([self = weakPtr(), epoch] {
                if (!self)
                    return;
                self->m_luminanceRestorePosted = false;
                // An intervening ICC preview must not consume the pending
                // saved restore. Its completion triggers another update.
                if (!self->m_restoreSavedLuminance || self->m_luminanceEpoch != epoch
                    || !self->luminanceSelectable() || !self->luminancePresented())
                    return;
                self->m_restoreSavedLuminance = false;
                self->setLuminanceGain(self->m_luminanceConfirmed);
                // A refused cursor hide is a single failed attempt, not a spin.
                self->publishLuminanceState();
            });
        }
        // Hold software cursor while a rollback to non-identity is possible.
        // Once identity has been proven AND the lease ended, restore eligibility.
        if (m_luminanceCursorBlocked && m_luminanceRequested.isIdentity() && m_liveLuminance.expired()) {
            m_luminanceCursorBlocked = false;
            if (m_scanout && !m_iccPass)
                m_scanout->setHardwareCursor(m_cursor != nullptr);
            iccCursorCompositionChanged();
            warmUp(); // allow eligible direct scanout on the next frame
        }
        if (auto ack = std::exchange(m_luminanceAck, {})) {
            const auto epoch = m_luminanceEpoch;
            core::mainLoop()->post([self = weakPtr(), epoch, ack = std::move(ack)] {
                ack(self && !self->m_luminanceRevoked && self->m_luminanceEpoch == epoch
                    && self->luminancePresented());
                // A saved post-lock choice may be waiting. Do not let it
                // advance the epoch before the rollback callback validates.
                if (self && self->m_restoreSavedLuminance)
                    self->updateLuminanceTransaction();
            });
        }
    }
    publishLuminanceState();
}

std::shared_ptr<display::OutputColorPreview> DrmOutput::prepareLuminancePreview(
        render::LuminanceGain gain, std::string &why)
{
    if (!luminanceSelectable() || m_restoreSavedLuminance) {
        why = "No eligible independent active display route or saved choice still pending";
        return {};
    }
    auto tx = std::make_shared<display::OutputColorPreview>();
    const auto previous = m_luminanceRequested;
    const auto self = weakPtr();
    auto applied = std::make_shared<uint64_t>(0);
    tx->switchTo = [self, previous, gain, choice = std::weak_ptr(tx), applied](
            bool restore, display::OutputColorPreview::Done done) {
        if (!self || (!restore && (!self->luminanceSelectable() || self->m_restoreSavedLuminance))) {
            done(false); return;
        }
        if (restore && !*applied) { done(true); return; }
        self->rejectLuminanceAck();
        if (!restore)
            self->m_luminancePrevious = previous;
        self->m_luminanceRevoked = false;
        self->m_luminanceRestoring = restore;
        self->m_liveLuminance = restore ? std::weak_ptr<display::OutputColorPreview>() : choice;
        self->m_luminanceReason.clear();
        const auto target = restore ? (self->m_luminanceAllowed ? previous : render::LuminanceGain{}) : gain;
        if (!self->setLuminanceGain(target)) {
            if (auto native = choice.lock())
                native->failure = self->m_luminanceReason;
            self->m_liveLuminance.reset();
            self->m_luminanceRestoring = false;
            self->publishLuminanceState();
            done(false);
            return;
        }
        *applied = self->m_luminanceEpoch;
        if (!self->luminanceRouteUsable()) {
            self->publishLuminanceState();
            done(false); // local rollback only; do not fake presentation
            return;
        }
        self->m_luminanceAck = std::move(done);
        self->publishLuminanceState();
    };
    tx->persist = [self, gain, applied](std::string &error) {
        if (!self || self->m_liveLuminance.expired() || self->m_luminanceRevoked || !*applied
            || *applied != self->m_luminanceEpoch || self->m_luminanceRequested != gain
            || !self->luminancePresented()) {
            error = "Software dimming preview has no matching presented scene";
            return false;
        }
        if (!saveGain(self->m_luminancePath, gain, error))
            return false;
        self->m_luminanceConfirmed = gain;
        self->m_liveLuminance.reset();
        self->updateLuminanceTransaction();
        return true;
    };
    why.clear();
    return tx;
}

} // namespace cutefish::backend
