// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/display/resolution_notification_controller.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "display/display_configuration_controller.h"

#include <algorithm>
#include <chrono>

#include "base/uuid.h"
#include "core/main_loop.h"

namespace cutefish::display {
namespace {

const DisplaySnapshot *snapshotForId(const HardwareSnapshot &hardware, const DisplayId &id)
{
    for (const auto &display : hardware.displays) {
        if (display.sessionId == id)
            return &display;
    }
    return nullptr;
}

// Preserve a per-display color choice when a legacy client changes only layout.
void inheritColor(DisplayConfiguration &request, const AppliedConfiguration &applied)
{
    for (auto &entry : request.displays) {
        if (entry.color)
            continue;
        for (const auto &snapshot : applied.physicalDisplays)
            if (snapshot.sessionId == entry.display) {
                entry.color = snapshot.color;
                break;
            }
    }
}

} // namespace

std::optional<DisplayConfiguration> DisplayConfigurationController::currentRequest() const
{
    if (!m_manager->hardware() || !m_manager->applied())
        return std::nullopt;
    return makeRequest(*m_manager->hardware(), *m_manager->applied());
}

DisplayConfigurationController::DisplayConfigurationController(DisplayManager *manager,
                                                               NativeDisplayDelegate *delegate,
                                                               DisplayPreferences preferences)
    : m_manager(manager)
    , m_delegate(delegate)
    , m_configurator(delegate)
    , m_preferences(std::move(preferences))
    , m_previewTimer(core::mainLoop())
{
    m_previewTimer.setSingleShot(true);
    m_previewTimer.onTimeout = [this] {
        if (m_preview && !m_preview->revertingOutputColor.empty()) {
            const auto preview = m_preview->token, operation = m_preview->revertingOutputColor;
            finishOutputColorRevert(preview, operation, false, false, DisplayErrorCode::RevertFailed, "Display color restoration timed out");
            return;
        }
        startRevert(DisplayErrorCode::Cancelled, "Display preview timed out");
    };
    m_hardwareInvalidated = m_delegate->hardwareInvalidated.connect(
            [this](uint64_t generation) { hardwareInvalidated(generation); });
}

DisplayConfigurationController::~DisplayConfigurationController()
{
    m_outputColorLifetime.reset();
    m_previewTimer.stop();
    if (m_preview && m_preview->outputColor && m_preview->revertingOutputColor.empty()) {
        m_preview->outputColor->invalidated = {};
        m_preview->outputColor->switchTo(true, [](bool) {});
    }
}

void DisplayConfigurationController::setTopologyPending(bool pending)
{
    m_topologyPending = pending;
    if (pending && m_preview && m_preview->outputColor)
        startRevert(DisplayErrorCode::StaleConfiguration, "Display topology is changing");
}

std::string DisplayConfigurationController::nextToken(const char *prefix) const
{
    return std::string(prefix) + '-' + base::Uuid::generate().toString();
}

void DisplayConfigurationController::finish(const std::string &operationToken,
                                            ConfigurationResult result)
{
    m_operationActive = false;
    operationFinished(operationToken, std::move(result));
}

std::string DisplayConfigurationController::test(const DisplayConfiguration &request)
{
    const std::string token = nextToken("test");
    if (m_operationActive || m_preview || m_manager->isPublishing() || m_topologyPending) {
        operationFinished(
                token,
                {false,
                 false,
                 {DisplayErrorCode::Busy, "A display preview is active", {}},
                 std::nullopt});
        return token;
    }
    if (!m_manager->hardware()) {
        finish(token,
               {false,
                false,
                {DisplayErrorCode::Unavailable, "No display hardware state", {}},
                std::nullopt});
        return token;
    }
    m_operationActive = true;
    const uint64_t revision = m_manager->applied() ? m_manager->applied()->revision : 0;
    auto exact = request;
    exact.allowModeFallback = false;
    if (m_manager->applied())
        inheritColor(exact, *m_manager->applied());
    m_configurator.test(*m_manager->hardware(), revision, exact,
                        [this, token](ConfigurationResult result) mutable {
                            finish(token, std::move(result));
                        });
    return token;
}

std::string DisplayConfigurationController::apply(const DisplayConfiguration &request,
                                              const std::string &owner, int timeoutMs)
{
    const std::string operationToken = nextToken("apply");
    if (m_operationActive || m_preview || m_manager->isPublishing()
        || (m_topologyPending && owner != "topology")) {
        operationFinished(
                operationToken,
                {false,
                 false,
                 {DisplayErrorCode::Busy, "A display transaction is active", {}},
                 std::nullopt});
        return operationToken;
    }
    if (!m_manager->hardware() || !m_manager->applied()) {
        finish(operationToken,
               {false,
                false,
                {DisplayErrorCode::Unavailable, "No applied display state", {}},
                std::nullopt});
        return operationToken;
    }
    const auto hardware = *m_manager->hardware();
    const auto previous = *m_manager->applied();
    auto exactRequest = request;
    inheritColor(exactRequest, previous);
    exactRequest.allowModeFallback = owner == "topology" && timeoutMs < 0;
    const auto validated = DisplayConfigurationValidator::validateExtended(
            hardware, previous.revision, exactRequest);
    if (!validated.succeeded) {
        finish(operationToken, {false, false, validated.error, std::nullopt});
        return operationToken;
    }

    m_operationActive = true;
    m_configurator.apply(
            hardware, previous.revision, validated.normalized,
            [this, operationToken, owner, hardware, previous, validated, timeoutMs,
             epoch = m_hardwareEpoch](ConfigurationResult result) mutable {
                if (!result.succeeded) {
                    finish(operationToken, std::move(result));
                    return;
                }
                const auto selected = result.selected
                        ? DisplayConfigurationValidator::validateExtended(
                                  hardware, previous.revision, *result.selected)
                        : validated;
                if (!selected.succeeded) {
                    finish(operationToken, {false, false, selected.error, std::nullopt});
                    return;
                }
                AppliedConfiguration applied = result.selected
                        ? makeApplied(hardware, selected, previous.revision + 1)
                        : result.applied.value_or(
                                  makeApplied(hardware, selected, previous.revision + 1));
                if (applied.revision <= previous.revision)
                    applied.revision = previous.revision + 1;
                if (timeoutMs < 0) {
                    DisplayError error;
                    if (!m_manager->installApplied(applied, &error))
                        finish(operationToken, {false, false, error, std::nullopt});
                    else {
                        result.applied = applied;
                        if (epoch != m_hardwareEpoch) {
                            result.succeeded = false;
                            result.error = {
                                    DisplayErrorCode::StaleConfiguration,
                                    "Hardware changed during recovery publication",
                                    {}};
                        }
                        finish(operationToken, std::move(result));
                    }
                    return;
                }
                Preview preview;
                preview.token = nextToken("preview");
                preview.owner = owner;
                preview.requested = validated.normalized;
                preview.rollbackApplied = previous;
                preview.rollbackRequest = makeRequest(hardware, previous);
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch());
                preview.deadlineMs = now.count() + std::max(1, timeoutMs);
                m_preview = std::move(preview);
                DisplayError error;
                if (!m_manager->installApplied(applied, &error)) {
                    m_operationActive = false;
                    startRevert(error.code, error.message, operationToken);
                    return;
                }
                if (epoch != m_hardwareEpoch) {
                    m_preview.reset();
                    finish(operationToken,
                           {false,
                            false,
                            {DisplayErrorCode::StaleConfiguration,
                             "Hardware changed during publication",
                             {}},
                            applied});
                    return;
                }
                if (timeoutMs == 0) {
                    if (!m_preferences.save(hardware, validated.normalized, &error)) {
                        m_operationActive = false;
                        startRevert(error.code, error.message, operationToken);
                        return;
                    }
                    m_preview.reset();
                    result.applied = applied;
                    finish(operationToken, std::move(result));
                    return;
                }
                m_previewTimer.start(std::chrono::milliseconds(std::max(1, timeoutMs)));
                result.applied = applied;
                m_operationActive = false;
                previewChanged(m_preview->token, m_preview->deadlineMs);
                operationFinished(operationToken, std::move(result));
            });
    return operationToken;
}

std::string DisplayConfigurationController::previewIcc(const DisplayConfigurationBase &base,
        const DisplayId &id, const std::string &owner, PrepareIcc prepare, int timeoutMs)
{
    return previewOutputColor(base, id, owner, std::move(prepare), timeoutMs);
}

std::string DisplayConfigurationController::previewOutputColor(const DisplayConfigurationBase &base,
        const DisplayId &id, const std::string &owner, PrepareOutputColor prepare, int timeoutMs)
{
    const auto operation = nextToken("output-color");
    auto fail = [&](DisplayErrorCode code, std::string message) {
        operationFinished(operation, {false, false, {code, std::move(message), {id}}, std::nullopt});
        return operation;
    };
    if (!canChangeOutputColorMode())
        return fail(DisplayErrorCode::Busy, "A display transaction is active");
    const auto &hw = m_manager->hardware();
    const auto &state = m_manager->applied();
    if (!hw || !state || state->compositorInstanceId != hw->compositorInstanceId
        || state->topologyGeneration != hw->topologyGeneration || base.compositorInstanceId != hw->compositorInstanceId
        || base.topologyGeneration != hw->topologyGeneration || base.appliedRevision != state->revision)
        return fail(DisplayErrorCode::StaleConfiguration, "Display state changed");
    if (!snapshotForId(*hw, id) || owner.empty() || !prepare)
        return fail(DisplayErrorCode::Unavailable, "No eligible physical display");
    std::string error;
    auto native = prepare(error);
    if (!native)
        return fail(DisplayErrorCode::UnsupportedProperty, std::move(error));
    Preview transaction;
    transaction.token = nextToken("output-color-preview");
    transaction.owner = owner;
    transaction.rollbackApplied = *state;
    transaction.outputColor = native;
    transaction.pendingOutputColor = operation;
    const auto token = transaction.token;
    const auto life = std::weak_ptr(m_outputColorLifetime);
    native->invalidated = [this, token, life] {
        if (!life.expired() && m_preview && m_preview->token == token)
            startRevert(DisplayErrorCode::Cancelled, "Display color route invalidated");
    };
    m_preview = std::move(transaction);
    // Bound the wait for first actual presentation as well as the visible preview.
    const auto duration = std::chrono::milliseconds(std::clamp(timeoutMs, 1, 30000));
    m_previewTimer.start(duration);
    native->switchTo(false, [this, operation, token, life, duration](bool presented) {
        if (life.expired() || !m_preview || m_preview->token != token
            || m_preview->pendingOutputColor != operation || !m_preview->revertingOutputColor.empty())
            return;
        if (!presented) {
            const auto &why = m_preview->outputColor->failure;
            startRevert(DisplayErrorCode::CommitFailed, why.empty() ? "Display color change was not presented" : why);
            return;
        }
        m_preview->pendingOutputColor.clear();
        m_preview->deadlineMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch() + duration).count();
        if (!m_manager->advanceColorRevision(m_preview->rollbackApplied.topologyGeneration)) {
            m_preview->pendingOutputColor = operation;
            startRevert(DisplayErrorCode::StaleConfiguration, "Display state changed during color presentation");
            return;
        }
        if (!m_preview || m_preview->token != token || !m_preview->revertingOutputColor.empty())
            return;
        m_previewTimer.start(duration);
        previewChanged(token, m_preview->deadlineMs);
        operationFinished(operation, {true, false, {}, m_manager->applied()});
    });
    return operation;
}

void DisplayConfigurationController::finishOutputColorRevert(const std::string &token,
        const std::string &operation, bool restored, bool failedOpen, DisplayErrorCode reason, std::string message)
{
    if (!m_preview || m_preview->token != token || m_preview->revertingOutputColor != operation)
        return;
    m_previewTimer.stop();
    const auto generation = m_preview->rollbackApplied.topologyGeneration;
    const bool wasPublished = m_preview->pendingOutputColor.empty();
    m_preview.reset();
    if (wasPublished && restored)
        m_manager->advanceColorRevision(generation);
    m_operationActive = false;
    previewChanged({}, 0);
    const auto code = !restored ? DisplayErrorCode::RevertFailed
                                : failedOpen ? reason : DisplayErrorCode::None;
    operationFinished(operation, {restored && !failedOpen, false,
            {code, !restored ? "Previous selection restored locally; presentation unconfirmed"
                             : failedOpen ? std::move(message) : std::string(), {}}, m_manager->applied()});
}

std::string DisplayConfigurationController::confirm(const std::string &token, const std::string &owner)
{
    const std::string operationToken = nextToken("confirm");
    if (!m_preview || m_preview->token != token || m_preview->owner != owner
        || !m_preview->pendingOutputColor.empty()) {
        operationFinished(operationToken,
                               {false,
                                false,
                                {DisplayErrorCode::Cancelled,
                                 "The preview token is not owned by this client",
                                 {}},
                                std::nullopt});
        return operationToken;
    }
    if (m_operationActive) {
        operationFinished(operationToken,
                          {false,
                           false,
                           {DisplayErrorCode::Busy, "The display preview is being reverted", {}},
                           std::nullopt});
        return operationToken;
    }
    DisplayError error;
    if (m_preview->outputColor) {
        const auto &hw = m_manager->hardware();
        if (m_topologyPending || m_manager->isPublishing() || !hw || !m_manager->applied()
            || hw->topologyGeneration != m_preview->rollbackApplied.topologyGeneration) {
            startRevert(DisplayErrorCode::StaleConfiguration, "Display changed before confirmation", operationToken);
            return operationToken;
        }
        std::string message;
        // The display participant revalidates its hardware identity, epoch and
        // displayed buffer. Keep the owner-bound timer/token on disk failure.
        m_operationActive = true;
        if (!m_preview->outputColor->persist(message)) {
            finish(operationToken, {false, false, {DisplayErrorCode::PersistenceFailed, std::move(message), {}}, std::nullopt});
            return operationToken;
        }
        m_previewTimer.stop();
        m_preview.reset();
        previewChanged({}, 0);
        finish(operationToken, {true, false, {}, m_manager->applied()});
        return operationToken;
    }
    if (!m_manager->hardware()
        || !m_preferences.save(*m_manager->hardware(), m_preview->requested, &error)) {
        finish(operationToken, {false, false, error, std::nullopt});
        return operationToken;
    }
    m_previewTimer.stop();
    m_preview.reset();
    previewChanged({}, 0);
    finish(operationToken, {true, false, {}, m_manager->applied()});
    return operationToken;
}

std::string DisplayConfigurationController::revert(const std::string &token,
                                                   const std::string &owner)
{
    if (!m_preview || m_preview->token != token || m_preview->owner != owner
        || m_operationActive) {
        const std::string operationToken = nextToken("revert");
        operationFinished(operationToken,
                          {false,
                           false,
                           m_operationActive
                                   ? DisplayError {DisplayErrorCode::Busy,
                                                   "The display preview is being reverted", {}}
                                   : DisplayError {DisplayErrorCode::Cancelled,
                                                   "The preview token is not owned by this client",
                                                   {}},
                           std::nullopt});
        return operationToken;
    }
    return startRevert(DisplayErrorCode::Cancelled, "Display preview reverted");
}

std::string DisplayConfigurationController::startRevert(DisplayErrorCode reason, std::string message,
                                                 std::string failedOperation)
{
    if (!m_preview || m_operationActive)
        return {};
    m_previewTimer.stop();
    if (m_preview->outputColor) {
        const std::string token = m_preview->token;
        const auto operation = !failedOperation.empty() ? failedOperation
                : !m_preview->pendingOutputColor.empty() ? m_preview->pendingOutputColor : nextToken("output-color-revert");
        const bool failedOpen = !failedOperation.empty() || !m_preview->pendingOutputColor.empty();
        auto native = m_preview->outputColor; // switchTo may complete synchronously.
        native->invalidated = {};
        m_preview->revertingOutputColor = operation;
        m_operationActive = true;
        m_previewTimer.start(std::chrono::milliseconds(3000));
        native->switchTo(true, [this, life = std::weak_ptr(m_outputColorLifetime), token, operation,
                             failedOpen, reason, message = std::move(message)](bool restored) mutable {
            if (!life.expired())
                finishOutputColorRevert(token, operation, restored, failedOpen, reason, std::move(message));
        });
        return operation;
    }
    const std::string operationToken =
            failedOperation.empty() ? nextToken("revert") : failedOperation;
    Preview preview = *m_preview;
    m_operationActive = true;
    const auto hardware = m_manager->hardware();
    if (!hardware || hardware->topologyGeneration != preview.rollbackApplied.topologyGeneration) {
        m_preview.reset();
        previewChanged({}, 0);
        finish(operationToken,
               {false,
                false,
                {DisplayErrorCode::RevertFailed,
                 "Display topology changed during preview",
                 {}},
                std::nullopt});
        return operationToken;
    }
    const uint64_t revision = m_manager->applied() ? m_manager->applied()->revision : 0;
    preview.rollbackRequest.base.appliedRevision = revision;
    preview.rollbackRequest.restoringPreview = true;
    m_configurator.apply(
            *hardware, revision, preview.rollbackRequest,
            [this, operationToken, preview, reason, failedOperation,
             message = std::move(message)](ConfigurationResult result) mutable {
                m_preview.reset();
                previewChanged({}, 0);
                if (!result.succeeded) {
                    result.error.code = DisplayErrorCode::RevertFailed;
                    finish(operationToken, std::move(result));
                    return;
                }
                AppliedConfiguration restored = preview.rollbackApplied;
                restored.revision = m_manager->applied() ? m_manager->applied()->revision + 1
                                                         : restored.revision + 1;
                DisplayError publishError;
                if (!m_manager->installApplied(restored, &publishError)) {
                    finish(operationToken, {false, false, publishError, std::nullopt});
                    return;
                }
                finish(operationToken,
                       {failedOperation.empty(), false, {reason, message, {}}, restored});
            });
    return operationToken;
}

std::string DisplayConfigurationController::setPower(const std::vector<DisplayId> &displays,
                                                 NativeDisplayDelegate::PowerState state)
{
    const std::string token = nextToken("power");
    if (m_operationActive || m_preview || m_manager->isPublishing() || m_topologyPending) {
        operationFinished(
                token,
                {false,
                 false,
                 {DisplayErrorCode::Busy, "A display transaction is active", {}},
                 std::nullopt});
        return token;
    }
    m_operationActive = true;
    m_delegate->setDisplayPower(displays, state, [this, token](ConfigurationResult result) mutable {
        finish(token, std::move(result));
    });
    return token;
}

void DisplayConfigurationController::ownerDisconnected(const std::string &owner)
{
    if (m_preview && m_preview->owner == owner)
        startRevert(DisplayErrorCode::Cancelled, "Display client disconnected");
}

void DisplayConfigurationController::hardwareInvalidated(uint64_t)
{
    ++m_hardwareEpoch;
    if (m_preview && m_preview->outputColor) {
        startRevert(DisplayErrorCode::StaleConfiguration, "Display topology changed during profile preview");
        return;
    }
    m_previewTimer.stop();
    if (m_preview) {
        m_preview.reset();
        previewChanged({}, 0);
    }
}

std::string DisplayConfigurationController::previewToken() const
{
    return m_preview && m_preview->pendingOutputColor.empty() ? m_preview->token : std::string();
}

AppliedConfiguration
DisplayConfigurationController::makeApplied(const HardwareSnapshot &hardware,
                                            const DisplayConfigurationValidator::Result &validated,
                                            uint64_t revision)
{
    AppliedConfiguration applied;
    applied.compositorInstanceId = hardware.compositorInstanceId;
    applied.topologyGeneration = hardware.topologyGeneration;
    applied.revision = revision;
    applied.physicalDisplays = hardware.displays;
    for (auto &physical : applied.physicalDisplays) {
        for (const auto &request : validated.normalized.displays) {
            if (request.display == physical.sessionId) {
                physical.currentMode = request.enabled ? std::optional(request.mode) : std::nullopt;
                if (request.color)
                    physical.color = *request.color;
            }
        }
    }
    applied.placements = validated.normalized.placements;
    for (const auto &request : validated.normalized.displays) {
        if (!request.enabled)
            continue;
        bool destinationOnly = false;
        std::vector<DisplayId> destinations {request.display};
        for (const auto &group : validated.normalized.mirrorGroups) {
            if (group.front() == request.display)
                destinations = group;
            else if (std::find(group.begin() + 1, group.end(), request.display) != group.end())
                destinationOnly = true;
        }
        if (destinationOnly)
            continue;
        const auto found = validated.logicalBounds.find(request.display);
        const base::Rect bounds =
                found == validated.logicalBounds.end() ? base::Rect() : found->second;
        const auto *physical = snapshotForId(hardware, request.display);
        applied.logicalDisplays.push_back(
                {request.display, destinations,
                 physical ? physical->connectorName : request.display.value(), bounds, bounds,
                 request.scale, request.rotation, request.display == validated.normalized.primary});
    }
    return applied;
}

DisplayConfiguration
DisplayConfigurationController::makeRequest(const HardwareSnapshot &hardware,
                                            const AppliedConfiguration &applied)
{
    DisplayConfiguration result;
    result.base = {hardware.compositorInstanceId, hardware.topologyGeneration, applied.revision};
    for (const auto &physical : applied.physicalDisplays) {
        const LogicalDisplay *logical = nullptr;
        for (const auto &candidate : applied.logicalDisplays) {
            if (candidate.hasDestination(physical.sessionId)) {
                logical = &candidate;
                break;
            }
        }
        const auto mode = physical.currentMode ? physical.currentMode : physical.nativeMode;
        if (!mode)
            continue;
        result.displays.push_back({physical.sessionId, logical != nullptr, *mode,
                                   logical ? logical->scale : compositor::OutputScale(),
                                   logical ? logical->rotation : DisplayRotation::Normal, physical.color});
        if (logical && logical->primary)
            result.primary = logical->destinations.front();
    }
    result.placements = applied.placements;
    for (const auto &logical : applied.logicalDisplays) {
        if (logical.destinations.size() > 1)
            result.mirrorGroups.push_back(logical.destinations);
    }
    return result;
}

} // namespace cutefish::display
