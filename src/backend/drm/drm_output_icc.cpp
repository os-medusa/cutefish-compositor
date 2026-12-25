// SPDX-License-Identifier: BSD-3-Clause
#include "backend/drm/drm_output.h"
#include "backend/drm/drm_cursor.h"
#include "base/event_loop.h"
#include "base/thread_pool.h"
#include "core/scoped_fd.h"
#include <atomic>
#include <fcntl.h>
#include "render/egl_renderer.h"
#include "render/icc_display_pass.h"

namespace cutefish::backend {

bool DrmOutput::sdrIccSelectable() const
{
    return iccRouteUsable() && !m_iccRestoring && m_liveIcc.expired()
            && !m_luminanceRestoring && m_liveLuminance.expired();
}

bool DrmOutput::iccRouteUsable() const
{
    return m_iccCapable && m_target && !m_secureScanout && !m_needsRecoveryModeset
            && presentationState().route == display::PresentationRoute::Sdr;
}

bool DrmOutput::sdrIccPreviewPresented() const
{
    return !m_iccPreparing && !m_iccRevoked && !m_liveIcc.expired() && iccRouteUsable() && m_scanoutFrame.iccEpoch == m_iccEpoch
            && m_scanoutFrame.profiled == bool(m_iccPass);
}

void DrmOutput::rejectIccAck()
{
    if (auto callback = std::exchange(m_iccAck, {}))
        core::mainLoop()->post([callback = std::move(callback)] { callback(false); });
}

void DrmOutput::revokeIccCandidate()
{
    rejectIccAck();
    auto tx = m_liveIcc.lock();
    if (!tx && !m_iccRollbackIntent)
        return;
    // Invalidate the local intent before any callback can resume the CRTC.
    // Restoring the request is synchronous; proving a replacement frame and
    // notifying the owner still happen through the deferred controller.
    m_iccRevoked = true;
    if (auto rollback = std::exchange(m_iccRollbackIntent, {}))
        rollback();
    if (tx && tx->invalidated)
        core::mainLoop()->post(std::exchange(tx->invalidated, {}));
}

void DrmOutput::updateIccTransaction()
{
    // KMS callbacks also run from inside atomic multi-output publication.
    // Restore local intent without invoking the controller or submitting a
    // modeset in that stack. A later owner callback waits for the actual frame.
    if (!iccRouteUsable() || (m_iccRollbackIntent && m_liveIcc.expired())) {
        revokeIccCandidate();
        return;
    }
    if (m_scanoutFrame.iccEpoch == m_iccEpoch && m_scanoutFrame.profiled == bool(m_iccPass))
        m_iccRestoring = false;
    if (!m_iccAck || m_scanoutFrame.iccEpoch != m_iccEpoch
        || m_scanoutFrame.profiled != bool(m_iccPass))
        return;
    const auto epoch = m_iccEpoch;
    core::mainLoop()->post([self = weakPtr(), epoch, done = std::exchange(m_iccAck, {})] {
        done(self && self->iccRouteUsable() && !self->m_iccRevoked
             && self->m_iccEpoch == epoch && self->m_scanoutFrame.iccEpoch == epoch
             && self->m_scanoutFrame.profiled == bool(self->m_iccPass));
    });
}

std::shared_ptr<display::IccPreview> DrmOutput::prepareIccPreview(int fd, bool clear, std::string &why)
{
    if (!sdrIccSelectable()) {
        why = "No available active SDR display route";
        return {};
    }
    struct Choice {
        std::shared_ptr<render::IccDisplayPass> pass;
        bool configured;
        std::string error;
    };
    const Choice previous{m_iccPass, m_iccConfigured, m_iccDiagnostic};
    auto candidate = std::make_shared<Choice>(Choice{{}, !clear, {}});
    auto bytes = std::make_shared<std::vector<uint8_t>>();
    // Never let a source on FUSE, remote storage, or a slow device stop the
    // display thread. Duplicate the message FD now; the worker never reopens a path.
    auto input = std::make_shared<ScopedFd>(clear ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0));
    if (!clear && !input->isValid()) {
        why = "No readable display profile descriptor";
        return {};
    }
    auto tx = std::make_shared<display::IccPreview>();
    auto self = weakPtr();
    auto applied = std::make_shared<uint64_t>(0);
    auto install = [self, previous, candidate, choice = std::weak_ptr(tx), applied]
            (bool restore, display::IccPreview::Done done) {
        if (!self || (!restore && (!self->iccRouteUsable() || self->m_iccRevoked))) { done(false); return; }
        // Revoking an unfinished worker never changes a displayed frame.
        if (restore && !*applied) {
            self->m_iccPreparing = self->m_iccRevoked = false;
            self->m_iccRollbackIntent = {};
            self->m_liveIcc.reset();
            self->notifyIccChange();
            done(true);
            return;
        }
        const auto &selected = restore ? previous : *candidate;
        if (selected.pass && self->m_cursor) {
            if (!self->m_cursor->hideForComposition()) { done(false); return; }
            // Keeping software cursor until reprobe is intentional: a legacy
            // cursor plane must not bypass calibration during an unconfirmed flip.
            self->m_cursor.reset();
            self->m_scanout->setHardwareCursor(false);
            self->iccCursorCompositionChanged();
        }
        // A synchronous cursor-composition observer may have invalidated
        // the route while the cursor was retired.
        if (!self || (!restore && (!self->iccRouteUsable() || self->m_iccRevoked))) {
            done(false);
            return;
        }
        self->m_iccPreparing = self->m_iccRevoked = false;
        self->m_iccRestoring = restore;
        self->m_liveIcc = restore ? std::weak_ptr<display::IccPreview>() : choice;
        self->rejectIccAck();
        if (restore) {
            self->m_iccRollbackIntent = {};
        } else {
            self->m_iccRollbackIntent = [self, previous] {
                if (!self)
                    return;
                self->m_iccPass = previous.pass;
                self->m_iccConfigured = previous.configured;
                self->m_iccDiagnostic = previous.error;
                ++self->m_iccEpoch; // stale pending/retained FBs can never reassert this preview
                self->m_untintedRepaints = 4;
                self->m_retryFullRepaint = true;
                if (self->m_enabled && !self->m_blanked && !self->m_retiring
                    && self->m_sessionActive && self->m_sessionActive())
                    self->warmUp();
            };
        }
        self->m_iccPass = selected.pass;
        self->m_iccConfigured = selected.configured;
        self->m_iccDiagnostic = selected.error;
        *applied = ++self->m_iccEpoch;
        self->m_iccAck = std::move(done);
        self->m_untintedRepaints = 4;
        self->m_retryFullRepaint = true;
        self->notifyIccChange();
        if (self->m_enabled && !self->m_blanked && !self->m_retiring)
            self->warmUp();
    };
    struct Result {
        std::vector<uint8_t> bytes;
        std::optional<render::IccLut> lut;
        std::string why;
    };
    using Deliver = std::function<void(Result, display::IccPreview::Done)>;
    auto deliver = std::make_shared<Deliver>([self, install, candidate, bytes, choice = std::weak_ptr(tx)]
            (Result result, display::IccPreview::Done done) {
        if (!self || !self->iccRouteUsable() || self->m_iccRevoked || !result.lut
            || !(candidate->pass = self->m_renderer->createIccPass(*result.lut, self->size()))) {
            if (auto request = choice.lock())
                request->failure = result.why.empty() ? "GPU or display route unavailable for profile" : std::move(result.why);
            if (self) {
                self->m_iccPreparing = false;
                self->m_liveIcc.reset();
                self->notifyIccChange();
            }
            done(false);
            return;
        }
        *bytes = std::move(result.bytes);
        install(false, std::move(done));
    });
    auto job = std::make_shared<base::Job>();
    tx->switchTo = [clear, self, choice = std::weak_ptr(tx), install, deliver, input, job](bool restore, display::IccPreview::Done done) {
        if (!restore) {
            if (!self || !self->sdrIccSelectable()) { done(false); return; }
            self->m_iccRevoked = false;
        }
        if (restore || clear) {
            job->cancel();
            install(restore, std::move(done));
            return;
        }
        // Cancellation drops late results but cannot interrupt a blocked
        // filesystem. Bound both the number of workers and retained FDs, even
        // across timeout/retry cycles or multiple outputs.
        static std::atomic<bool> busy{false};
        if (busy.exchange(true)) {
            if (auto request = choice.lock()) request->failure = "A previous profile read is still in progress";
            done(false);
            return;
        }
        self->m_iccPreparing = true;
        self->m_liveIcc = choice;
        self->notifyIccChange();
        auto lease = std::shared_ptr<void>(nullptr, [](void *) { busy.store(false); });
        *job = base::ThreadPool::global().run([input, lease] {
            Result result;
            if (auto data = render::snapshotIccFd(input->get(), result.why)) {
                result.lut = render::compileIccProfile(*data, result.why);
                if (result.lut)
                    result.bytes = std::move(*data);
            }
            return result;
        }, [weak = std::weak_ptr(deliver), done = std::move(done)](Result result) mutable {
            // Do not own any GL resources from worker-side callbacks.
            if (auto onLoop = weak.lock())
                (*onLoop)(std::move(result), std::move(done));
        });
    };
    tx->persist = [self, applied, bytes, clear](std::string &error) {
        if (!self || !self->sdrIccPreviewPresented() || !*applied || *applied != self->m_iccEpoch
            || bool(self->m_iccPass) == clear || self->m_scanoutFrame.iccEpoch != *applied
            || self->m_scanoutFrame.profiled == clear) {
            error = "Display preview is not the confirmed physical frame";
            return false;
        }
        if (!render::saveIccSelection(self->m_iccPath, *bytes, clear, error))
            return false;
        self->m_iccSavedConfigured = !clear;
        self->m_iccRollbackIntent = {};
        self->m_liveIcc.reset();
        self->notifyIccChange();
        return true;
    };
    why.clear();
    return tx;
}
} // namespace cutefish::backend
