// Copyright 2015 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/display/resolution_notification_controller.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#pragma once

#include <optional>

#include "base/signal.h"
#include "base/timer.h"

#include "display/display_configurator.h"
#include "display/icc_preview.h"
#include "display/display_manager.h"
#include "display/display_preferences.h"

namespace cutefish::display {

class DisplayConfigurationController
{
public:
    explicit DisplayConfigurationController(DisplayManager *manager,
                                            NativeDisplayDelegate *delegate,
                                            DisplayPreferences preferences = DisplayPreferences());
    ~DisplayConfigurationController();
    DisplayConfigurationController(const DisplayConfigurationController &) = delete;
    DisplayConfigurationController &operator=(const DisplayConfigurationController &) = delete;

    std::string test(const DisplayConfiguration &request);
    // A zero timeout commits and persists immediately, without a preview.
    std::string apply(const DisplayConfiguration &request, const std::string &owner,
                      int timeoutMs = 15000);
    using PrepareOutputColor = std::function<std::shared_ptr<OutputColorPreview>(std::string &)>;
    std::string previewOutputColor(const DisplayConfigurationBase &base, const DisplayId &id,
            const std::string &owner, PrepareOutputColor prepare, int timeoutMs = 15000);
    using PrepareIcc = PrepareOutputColor;
    std::string previewIcc(const DisplayConfigurationBase &base, const DisplayId &id,
                           const std::string &owner, PrepareIcc prepare, int timeoutMs = 15000);
    std::string confirm(const std::string &previewToken, const std::string &owner);
    std::string revert(const std::string &previewToken, const std::string &owner);
    std::string setPower(const std::vector<DisplayId> &displays,
                         NativeDisplayDelegate::PowerState state);
    void ownerDisconnected(const std::string &owner);
    void hardwareInvalidated(uint64_t generation);

    std::optional<AppliedConfiguration> recoveryState() const
    {
        return m_preview && !m_preview->outputColor ? std::optional(m_preview->rollbackApplied) : m_manager->applied();
    }

    void setTopologyPending(bool pending);

    bool busy() const { return m_operationActive; }

    bool canChangeOutputColorMode() const
    {
        return !m_operationActive && !m_preview && !m_topologyPending
                && !m_manager->isPublishing();
    }

    std::optional<DisplayConfiguration> currentRequest() const;
    std::string previewToken() const;

    int64_t previewDeadlineMs() const { return m_preview && m_preview->pendingOutputColor.empty() ? m_preview->deadlineMs : 0; }

    // The operation's token and its result.
    base::Signal<const std::string &, const ConfigurationResult &> operationFinished;
    // Deadline in milliseconds since the epoch; an empty token when no preview
    // is pending.
    base::Signal<const std::string &, int64_t> previewChanged;

private:
    struct Preview {
        std::string token;
        std::string owner;
        DisplayConfiguration requested;
        DisplayConfiguration rollbackRequest;
        AppliedConfiguration rollbackApplied;
        int64_t deadlineMs = 0;
        std::shared_ptr<OutputColorPreview> outputColor;
        std::string pendingOutputColor;
        std::string revertingOutputColor;
    };

    static AppliedConfiguration makeApplied(const HardwareSnapshot &hardware,
                                            const DisplayConfigurationValidator::Result &validated,
                                            uint64_t revision);
    static DisplayConfiguration makeRequest(const HardwareSnapshot &hardware,
                                            const AppliedConfiguration &applied);
    std::string nextToken(const char *prefix) const;
    void finish(const std::string &operationToken, ConfigurationResult result);
    std::string startRevert(DisplayErrorCode reason, std::string message,
                     std::string failedOperation = {});

    void finishOutputColorRevert(const std::string &previewToken, const std::string &operation,
                         bool restored, bool failedOpen, DisplayErrorCode reason, std::string message);
    DisplayManager *m_manager = nullptr;
    NativeDisplayDelegate *m_delegate = nullptr;
    DisplayConfigurator m_configurator;
    DisplayPreferences m_preferences;
    base::Timer m_previewTimer;
    base::Subscription m_hardwareInvalidated;
    std::optional<Preview> m_preview;
    bool m_operationActive = false;
    bool m_topologyPending = false;
    uint64_t m_hardwareEpoch = 0;
    std::shared_ptr<int> m_outputColorLifetime = std::make_shared<int>(0);
};

} // namespace cutefish::display
