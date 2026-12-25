// Copyright 2018 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/display/cros_display_config.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/dbus.h"
#include "base/signal.h"
#include "display/display_configuration_controller.h"
#include "display/hdr_state.h"
#include "display/sdr_icc_state.h"
#include "display/software_luminance_state.h"
#include "ipc/display_dbus_types.h"

namespace cutefish::display::ipc {

// org.cutefish.DisplayConfig1 at /org/cutefish/DisplayConfig1.
class DisplayConfigService
{
public:
    using SessionActive = std::function<bool()>;

    DisplayConfigService(DisplayManager* manager, DisplayConfigurationController* controller,
                         base::dbus::Connection* connection,
                         SessionActive sessionActive);
    ~DisplayConfigService();

    DisplayConfigService(const DisplayConfigService&) = delete;
    DisplayConfigService& operator=(const DisplayConfigService&) = delete;

    // Publishes the object, then takes the bus name.
    bool registerService(const std::string& serviceName);

    // Receives SetNightLight's strength, 0 to 1, and how long to take to it.
    using NightLightHandler = std::function<void(double, std::chrono::milliseconds)>;

    void setNightLightHandler(NightLightHandler handler) { m_nightLight = std::move(handler); }

    // Effective color can change without a layout revision (for example at DPMS wake).
    void notifyOutputColorChanged(std::string id = {});

    using ReadSdrIcc = std::function<std::optional<SdrIccOutputSnapshot>(const DisplayId &)>;
    void setSdrIccReader(ReadSdrIcc read) { m_readIcc = std::move(read); }

    using StageIcc = std::function<std::shared_ptr<IccPreview>(const DisplayId &, int, bool, std::string &)>;
    void setSdrIccStager(StageIcc stage) { m_stageIcc = std::move(stage); }
    using ReadLuminance = std::function<std::optional<SoftwareLuminanceSnapshot>(const DisplayId &)>;
    using StageLuminance = std::function<std::shared_ptr<OutputColorPreview>(
            const DisplayId &, render::LuminanceGain, std::string &)>;
    void setSoftwareLuminanceHandlers(ReadLuminance read, StageLuminance stage)
    {
        m_readLuminance = std::move(read);
        m_stageLuminance = std::move(stage);
    }
    using ReadHdr = std::function<HdrOutputState(const DisplayId &)>;
    using WriteHdr = std::function<HdrRequestResult(const DisplayId &, bool)>;

    void setHdrHandlers(ReadHdr read, WriteHdr write)
    {
        m_readHdr = std::move(read);
        m_writeHdr = std::move(write);
    }

private:
    void addMethods();
    // Both reply with the error themselves when they refuse.
    bool authorizeWrite(base::dbus::MethodCall& call);
    // The caller owns this session, whether or not it is on screen.
    bool authorizeCaller(base::dbus::MethodCall& call);
    std::string reject(DisplayErrorCode code, const std::string& message);
    uint64_t topologyGeneration() const;
    uint64_t appliedRevision() const;

    DisplayManager* m_manager = nullptr;
    DisplayConfigurationController* m_controller = nullptr;
    base::dbus::Connection* m_connection = nullptr;
    SessionActive m_sessionActive;
    NightLightHandler m_nightLight;
    ReadSdrIcc m_readIcc;
    StageIcc m_stageIcc;
    ReadLuminance m_readLuminance;
    StageLuminance m_stageLuminance;
    ReadHdr m_readHdr;
    WriteHdr m_writeHdr;
    std::string m_serviceName;
    std::unique_ptr<base::dbus::Object> m_object;
    base::dbus::Match m_ownerChanges;
    std::vector<base::Subscription> m_subscriptions;
};

} // namespace cutefish::display::ipc
