// Copyright 2018 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ash/display/cros_display_config.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "ipc/display_config_service.h"

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <tuple>

#include "base/uuid.h"
#include "base/json.h"
#include "display/recommended_scale.h"

namespace cutefish::display::ipc {

namespace dbus = base::dbus;

static constexpr const char* kPath = "/org/cutefish/DisplayConfig1";
static constexpr const char* kInterface = "org.cutefish.DisplayConfig1";
static constexpr const char* kUnauthorized = "org.cutefish.DisplayConfig1.Error.Unauthorized";

static HdrState hdrToWire(const DisplayId &id, const HdrOutputState &state)
{
    const char *status = "unsupported";
    switch (state.status) {
    case HdrStatus::Unsupported:
        break;
    case HdrStatus::Off:
        status = "off";
        break;
    case HdrStatus::Requested:
        status = "requested";
        break;
    case HdrStatus::Active:
        status = "active";
        break;
    case HdrStatus::Reverted:
        status = "reverted";
        break;
    case HdrStatus::Failed:
        status = "failed";
        break;
    }
    return {id.value(), state.supported, state.requested, state.active, status, state.detail};
}

static HdrOutputState hdrUnavailable()
{
    HdrOutputState state;
    state.detail = "HDR is unavailable on this backend";
    return state;
}

DisplayConfigService::DisplayConfigService(DisplayManager* manager,
                                           DisplayConfigurationController* controller,
                                           dbus::Connection* connection,
                                           SessionActive sessionActive)
    : m_manager(manager)
    , m_controller(controller)
    , m_connection(connection)
    , m_sessionActive(std::move(sessionActive))
{
    if (m_connection) {
        m_object = std::make_unique<dbus::Object>(m_connection, kPath, kInterface);
        addMethods();
    }
    m_subscriptions.push_back(m_manager->displaysChanged.connect(
            [this](uint64_t generation, uint64_t revision) {
                if (m_object)
                    m_object->emitSignal("StateChanged", generation, revision);
            }));
    m_subscriptions.push_back(m_manager->colorRevisionChanged.connect([this](uint64_t gen, uint64_t rev) {
        if (m_object)
            m_object->emitSignal("StateChanged", gen, rev);
    }));
    m_subscriptions.push_back(m_controller->previewChanged.connect(
            [this](const std::string& token, int64_t deadline) {
                if (m_object)
                    m_object->emitSignal("PreviewChanged", token, uint64_t(deadline),
                                         topologyGeneration(), appliedRevision());
            }));
    m_subscriptions.push_back(m_controller->operationFinished.connect(
            [this](const std::string& token, const ConfigurationResult& result) {
                std::vector<std::string> affected;
                for (const auto& id : result.error.affectedDisplays)
                    affected.push_back(id.value());
                if (m_object)
                    m_object->emitSignal("OperationFinished", token, result.succeeded,
                                         result.degraded, uint32_t(result.error.code),
                                         result.error.message, affected, topologyGeneration(),
                                         appliedRevision());
            }));
    if (m_connection) {
        dbus::MatchRule rule;
        rule.sender = "org.freedesktop.DBus";
        rule.path = "/org/freedesktop/DBus";
        rule.interface = "org.freedesktop.DBus";
        rule.member = "NameOwnerChanged";
        m_ownerChanges = m_connection->subscribe(rule, [this](const dbus::Message& message) {
            std::string name;
            std::string oldOwner;
            std::string newOwner;
            if (message.read(name, oldOwner, newOwner) && !oldOwner.empty() && newOwner.empty())
                m_controller->ownerDisconnected(name);
        });
    }
}

DisplayConfigService::~DisplayConfigService()
{
    if (m_connection && !m_serviceName.empty())
        m_connection->releaseName(m_serviceName);
}

bool DisplayConfigService::registerService(const std::string& serviceName)
{
    if (!m_connection || !m_object || serviceName.empty())
        return false;
    m_serviceName = serviceName;
    return m_object->publish() && m_connection->requestName(serviceName);
}

uint64_t DisplayConfigService::topologyGeneration() const
{
    return m_manager->hardware() ? m_manager->hardware()->topologyGeneration : 0;
}

uint64_t DisplayConfigService::appliedRevision() const
{
    return m_manager->applied() ? m_manager->applied()->revision : 0;
}

void DisplayConfigService::notifyOutputColorChanged(std::string id)
{
    if (m_object)
        m_object->emitSignal("OutputColorChanged", id);
}

void DisplayConfigService::addMethods()
{
    m_object->addMethod("GetState", [this] {
        const auto hardware = m_manager->hardware();
        const auto applied = m_manager->applied();
        const auto& physical = applied ? applied->physicalDisplays
                                       : (hardware ? hardware->displays
                                                   : std::vector<display::DisplaySnapshot>());
        return std::tuple(
                hardware ? hardware->compositorInstanceId : std::string(),
                hardware ? hardware->seatId : std::string(), topologyGeneration(),
                appliedRevision(), toWire(physical),
                toWire(applied ? applied->logicalDisplays : std::vector<display::LogicalDisplay>()),
                toWire(applied ? applied->placements : std::vector<display::DisplayPlacement>()),
                m_controller->previewToken(), uint64_t(m_controller->previewDeadlineMs()));
    }, dbus::ArgumentNames {{},
                            {"instanceId", "seatId", "topologyGeneration", "appliedRevision",
                             "physicalDisplays", "logicalDisplays", "placements", "previewToken",
                             "previewDeadlineMs"}});

    using Configuration = std::tuple<std::string, uint64_t, uint64_t, std::vector<DisplayRequest>,
                                     std::string, std::vector<Placement>, MirrorGroups>;
    const std::string configurationIn = dbus::Type<Configuration>::signature();
    // Without the parentheses of the struct: the arguments are separate.
    const std::string configurationArguments =
            configurationIn.substr(1, configurationIn.size() - 2);
    const auto readConfiguration = [](dbus::MethodCall& call) -> std::optional<DisplayConfiguration> {
        std::string instanceId;
        uint64_t generation = 0;
        uint64_t revision = 0;
        std::vector<DisplayRequest> displays;
        std::string primary;
        std::vector<Placement> placements;
        MirrorGroups mirrorGroups;
        if (!call.read(instanceId, generation, revision, displays, primary, placements,
                       mirrorGroups)) {
            call.replyError("org.freedesktop.DBus.Error.InvalidArgs", "Unexpected arguments");
            return std::nullopt;
        }
        return fromWire(instanceId, generation, revision, displays, primary, placements,
                        mirrorGroups);
    };

    const dbus::ArgumentNames configurationNames {
            {"instanceId", "topologyGeneration", "appliedRevision", "displays", "primary",
             "placements", "mirrorGroups"},
            {"operationToken"}};
    m_object->addMethod("TestConfiguration", configurationArguments, "s",
                        [this, readConfiguration](dbus::MethodCall& call) {
                            if (!authorizeWrite(call))
                                return;
                            if (const auto request = readConfiguration(call))
                                call.reply(m_controller->test(*request));
                        }, configurationNames);
    m_object->addMethod("ApplyConfiguration", configurationArguments, "s",
                        [this, readConfiguration](dbus::MethodCall& call) {
                            if (!authorizeWrite(call))
                                return;
                            if (const auto request = readConfiguration(call))
                                call.reply(m_controller->apply(*request,
                                                               call.message().sender()));
                        }, configurationNames);
    m_object->addMethod("SetConfiguration", configurationArguments, "s",
                        [this, readConfiguration](dbus::MethodCall& call) {
                            if (!authorizeWrite(call))
                                return;
                            if (const auto request = readConfiguration(call))
                                call.reply(m_controller->apply(*request, call.message().sender(),
                                                               0));
                        }, configurationNames);

    for (const bool confirm : {true, false}) {
        for (const bool returnToken : {false, true}) {
            std::string name = confirm ? "ConfirmConfiguration" : "RevertConfiguration";
            if (returnToken)
                name += "WithResult";
            m_object->addMethod(name, "s", returnToken ? "s" : "",
                                [this, confirm, returnToken](dbus::MethodCall& call) {
                                    std::string token;
                                    call.read(token);
                                    if (!authorizeWrite(call))
                                        return;
                                    const std::string owner = call.message().sender();
                                    const std::string operation = confirm
                                            ? m_controller->confirm(token, owner)
                                            : m_controller->revert(token, owner);
                                    if (returnToken)
                                        call.reply(operation);
                                    else
                                        call.reply();
                                }, dbus::ArgumentNames {
                                    {"previewToken"},
                                    returnToken ? std::vector<std::string> {"operationToken"}
                                                : std::vector<std::string> {},
                                });
        }
    }

    m_object->addMethod("SetDisplayPower", "asu", "s", [this](dbus::MethodCall& call) {
        std::vector<std::string> displayIds;
        uint32_t state = 0;
        call.read(displayIds, state);
        if (!authorizeWrite(call))
            return;
        if (state > uint32_t(NativeDisplayDelegate::PowerState::Suspend)) {
            call.reply(reject(DisplayErrorCode::UnsupportedProperty,
                              "The display power state is invalid"));
            return;
        }
        std::vector<DisplayId> ids;
        for (const auto& value : displayIds)
            ids.push_back(DisplayId(value));
        call.reply(m_controller->setPower(ids, NativeDisplayDelegate::PowerState(state)));
    }, dbus::ArgumentNames {{"displayIds", "state"}, {"operationToken"}});

    m_object->addMethod("SetDockedLidClosed", "b", "s", [this](dbus::MethodCall& call) {
        bool closed = false;
        call.read(closed);
        if (!authorizeWrite(call))
            return;
        if (!m_manager->hardware()) {
            call.reply(reject(DisplayErrorCode::Unavailable, "Display hardware is unavailable"));
            return;
        }
        // Between a hotplug and its new layout nothing is applied, which is not
        // "no external display".
        if (closed && !m_manager->applied()) {
            call.reply(reject(DisplayErrorCode::Busy, "A display change is in progress"));
            return;
        }
        bool usableExternal = false;
        std::vector<DisplayId> internal;
        for (const auto& physical : m_manager->hardware()->displays) {
            if (physical.connectionType == DisplayConnectionType::Internal)
                internal.push_back(physical.sessionId);
            else if (closed && m_manager->applied()) {
                for (const auto& logical : m_manager->applied()->logicalDisplays)
                    usableExternal |= logical.hasDestination(physical.sessionId);
            }
        }
        // An empty target list means every display to SetDisplayPower.
        if (internal.empty()) {
            call.reply(reject(DisplayErrorCode::UnsupportedProperty,
                              "No internal display is available for docked mode"));
            return;
        }
        if (closed && !usableExternal) {
            call.reply(reject(DisplayErrorCode::NoEnabledOutput,
                              "No active external display is available for docked mode"));
            return;
        }
        call.reply(m_controller->setPower(internal, closed ? NativeDisplayDelegate::PowerState::Off
                                                           : NativeDisplayDelegate::PowerState::On));
    }, dbus::ArgumentNames {{"closed"}, {"operationToken"}});

    m_object->addMethod(
        "SetNightLight", "du", "",
        [this](dbus::MethodCall &call) {
            double strength = 0;
            uint32_t durationMs = 0;
            call.read(strength, durationMs);
            // A tint, not a configuration: a session that is not on screen keeps it
            // for when it is back.
            if (!authorizeCaller(call))
                return;
            if (!std::isfinite(strength)) {
                call.replyError(
                    "org.freedesktop.DBus.Error.InvalidArgs", "The strength is not a number");
                return;
            }
            if (m_nightLight)
                m_nightLight(std::clamp(strength, 0.0, 1.0), std::chrono::milliseconds(durationMs));
            call.reply();
        },
        dbus::ArgumentNames { { "strength", "durationMs" }, {} });

    // Additive API: the legacy GetState/GetHdrState tuple signatures stay unchanged.
    m_object->addMethod(
        "GetOutputColorState",
        [this] {
            using base::json::Value;
            Value outputs = Value::Array();
            const auto &hardware = m_manager->hardware();
            if (hardware) {
                const auto requested = m_controller->currentRequest();
                for (const auto &output : hardware->displays) {
                    const auto state = m_readHdr ? m_readHdr(output.sessionId) : hdrUnavailable();
                    const auto legacy = hdrToWire(output.sessionId, state);
                    auto color = output.color;
                    if (requested) {
                        const auto it = std::ranges::find(
                            requested->displays, output.sessionId, &display::DisplayRequest::display);
                        if (it != requested->displays.end() && it->color)
                            color = *it->color;
                    }
                    const auto headroom = state.targetHeadroom();
                    const auto presentation = state.presentation.value_or(display::OutputPresentationState{});
                    const char *encoding = "Unknown";
                    switch (presentation.route) {
                    case display::PresentationRoute::Sdr: encoding = "SDR"; break;
                    case display::PresentationRoute::HdrPq: encoding = "BT.2020 RGB / ST 2084 (PQ)"; break;
                    case display::PresentationRoute::Blanked: encoding = "Blanked (CRTC enabled)"; break;
                    case display::PresentationRoute::None: encoding = "No presentation (CRTC disabled)"; break;
                    default: break;
                    }
                    auto item = Value::object({ { "id", output.sessionId.value() },
                        { "connector", output.connectorName }, { "supported", state.supported },
                        { "requested", state.requested || color.hdr }, { "active", state.active },
                        { "status", legacy.status }, { "reason", state.detail },
                        { "referenceWhite", color.referenceWhite },
                        { "effectiveReferenceWhite",
                            state.active ? Value(state.referenceWhite) : Value() },
                        { "scanoutBitsPerChannel",
                            state.scanoutBitsPerChannel ? Value(state.scanoutBitsPerChannel) : Value() },
                        { "linkBitsPerChannel", Value() },
                        { "targetHeadroom", headroom ? Value(*headroom) : Value() },
                        { "targetPeakLuminance",
                            state.peakLuminance ? Value(state.peakLuminance) : Value() },
                        { "outputEncoding", encoding },
                        { "configuredHdrTransport", presentation.configuredHdrTransport
                            ? Value(*presentation.configuredHdrTransport) : Value() },
                        { "crtcState", display::crtcStateName(presentation.crtc) },
                        { "presentationRoute", display::presentationRouteName(presentation.route) },
                        });
                    bool selectable = false;
                    if (m_readIcc) {
                        if (auto icc = m_readIcc(output.sessionId)) {
                            selectable = bool(m_stageIcc) && icc->selectable && m_sessionActive()
                                    && m_controller->canChangeOutputColorMode();
                            item.insert("sdrIcc", Value::object({{ "configured", icc->configured },
                                { "active", icc->active }, { "status", std::move(icc->status) },
                                { "previewing", icc->previewing }, { "previewPresented", icc->previewPresented }}));
                        }
                    }
                    item.insert("iccSelectable", selectable);
                    if (m_readLuminance && m_stageLuminance) {
                        if (const auto gain = m_readLuminance(output.sessionId)) {
                            item.insert("softwareLuminance", Value::object({
                                {"selectable", gain->selectable && m_sessionActive()
                                         && m_controller->canChangeOutputColorMode()},
                                {"requestedPermille", gain->requested.permille()},
                                {"effectivePermille", gain->effective
                                         ? Value(gain->effective->permille()) : Value()},
                                {"confirmedPermille", gain->confirmed.permille()},
                                {"reason", gain->reason}
                            }));
                        }
                    }
                    outputs.append(std::move(item));
                }
            }
            return Value::object(
                { { "version", 1 }, { "instance", hardware ? hardware->compositorInstanceId : "" },
                    { "generation", std::to_string(topologyGeneration()) },
                    { "revision", std::to_string(appliedRevision()) },
                    { "outputs", std::move(outputs) } })
                .serialize();
        },
        dbus::ArgumentNames { {}, { "json" } });
    for (const bool clear : {false, true}) {
        std::vector<std::string> inputs{"instance", "generation", "revision", "id"};
        if (!clear)
            inputs.push_back("profile");
        m_object->addMethod(clear ? "PreviewClearOutputIcc" : "PreviewOutputIcc",
                clear ? "stts" : "sttsh", "s", [this, clear](dbus::MethodCall &call) {
            if (!authorizeWrite(call))
                return;
            std::string instance, id;
            uint64_t generation = 0, revision = 0;
            dbus::UnixFd descriptor;
            const bool read = clear ? call.read(instance, generation, revision, id)
                                    : call.read(instance, generation, revision, id, descriptor);
            if (!read || id.empty() || (!clear && descriptor.fd() < 0)) {
                call.replyError("org.freedesktop.DBus.Error.InvalidArgs", "Specify a display and a regular ICC file");
                return;
            }
            const DisplayId display(id);
            call.reply(m_controller->previewIcc({instance,generation,revision}, display,
                    call.message().sender(), [this, display, clear, fd = descriptor.fd()](std::string &reason) {
                if (!m_stageIcc) { reason = "Profile selection unavailable"; return std::shared_ptr<IccPreview>{}; }
                // Native preparation duplicates the message FD before returning.
                return m_stageIcc(display, fd, clear, reason);
            }));
        }, dbus::ArgumentNames{std::move(inputs), {"operationToken"}});
    }
    m_object->addMethod("PreviewOutputSoftwareLuminance", "sttsi", "s",
        [this](dbus::MethodCall &call) {
            if (!authorizeWrite(call))
                return;
            std::string instance, id;
            uint64_t generation = 0, revision = 0;
            int32_t permille = 0;
            if (!call.read(instance, generation, revision, id, permille) || id.empty()
                || !render::LuminanceGain::fromPermille(permille)) {
                call.replyError("org.freedesktop.DBus.Error.InvalidArgs", "Specify an output and software gain of 100–1000 permille");
                return;
            }
            const DisplayId display(id);
            const auto gain = *render::LuminanceGain::fromPermille(permille);
            call.reply(m_controller->previewOutputColor({instance, generation, revision}, display,
                call.message().sender(), [this, display, gain](std::string &reason) {
                    if (!m_stageLuminance) {
                        reason = "Software dimming unavailable";
                        return std::shared_ptr<OutputColorPreview>{};
                    }
                    return m_stageLuminance(display, gain, reason);
                }));
        }, dbus::ArgumentNames{{"instance", "generation", "revision", "id", "gainPermille"}, {"operationToken"}});

    m_object->addMethod(
        "PreviewOutputColor", "sttsbi", "s",
        [this](dbus::MethodCall &call) {
            if (!authorizeWrite(call))
                return;
            std::string instance, value;
            uint64_t generation = 0, revision = 0;
            bool hdr = false;
            int32_t white = 0;
            if (!call.read(instance, generation, revision, value, hdr, white) || value.empty()
                || white < 80 || white > 400) {
                call.replyError("org.freedesktop.DBus.Error.InvalidArgs",
                    "Specify an output and reference white of 80–400 cd/m²");
                return;
            }
            auto request = m_controller->currentRequest();
            if (!request || request->base.compositorInstanceId != instance
                || request->base.topologyGeneration != generation
                || request->base.appliedRevision != revision) {
                call.replyError("org.cutefish.DisplayConfig1.Error.StaleConfiguration",
                    "Display configuration changed; refresh before applying");
                return;
            }
            const auto it = std::ranges::find(
                request->displays, DisplayId(value), &display::DisplayRequest::display);
            if (it == request->displays.end()) {
                call.replyError("org.freedesktop.DBus.Error.InvalidArgs", "No such physical output");
                return;
            }
            it->color = OutputColorSettings { hdr, int(white) };
            call.reply(m_controller->apply(*request, call.message().sender()));
        },
        dbus::ArgumentNames {
            { "instance", "generation", "revision", "id", "enabled", "referenceWhite" },
            { "operationToken" } });

    m_object->addMethod(
        "GetHdrState",
        [this] {
            std::vector<HdrState> rows;
            if (const auto &hardware = m_manager->hardware()) {
                for (const auto &output : hardware->displays) {
                    rows.push_back(hdrToWire(
                        output.sessionId, m_readHdr ? m_readHdr(output.sessionId) : hdrUnavailable()));
                }
            }
            return rows;
        },
        dbus::ArgumentNames { {}, { "outputs" } });

    m_object->addMethod("SetHdrEnabled", "sb", "b(sbbbss)", [this](dbus::MethodCall &call) {
        if (!authorizeWrite(call))
            return;
        std::string value;
        bool enabled = false;
        if (!call.read(value, enabled) || value.empty()) {
            call.replyError("org.freedesktop.DBus.Error.InvalidArgs",
                            "Specify one physical display ID");
            return;
        }
        const DisplayId id(value);
        const auto &hardware = m_manager->hardware();
        if (!hardware || std::ranges::none_of(hardware->displays, [&](const auto &output) {
                return output.sessionId == id;
            })) {
            call.replyError("org.freedesktop.DBus.Error.InvalidArgs",
                            "The physical display ID is not present");
            return;
        }
        if (!m_controller->canChangeOutputColorMode()) {
            auto state = m_readHdr ? m_readHdr(id) : hdrUnavailable();
            state.detail = "A display configuration, preview, or topology change is in progress";
            call.reply(false, hdrToWire(id, state));
            return;
        }
        const auto result = m_writeHdr ? m_writeHdr(id, enabled)
                                       : HdrRequestResult {false, hdrUnavailable()};
        if (result.accepted)
            m_manager->recordHdrPreference(id, enabled);
        call.reply(result.accepted, hdrToWire(id, result.state));
        if (result.accepted)
            notifyOutputColorChanged(id.value());
    }, dbus::ArgumentNames {{"physicalDisplayId", "enabled"}, {"accepted", "output"}});

    m_object->addSignal("OutputColorChanged", "s", {"id"});
    m_object->addSignal("StateChanged", "tt", {"topologyGeneration", "appliedRevision"});
    m_object->addSignal("OperationFinished", "sbbusastt",
                        {"operationToken", "succeeded", "degraded", "errorCode", "errorMessage",
                         "affectedDisplayIds", "topologyGeneration", "appliedRevision"});
    m_object->addSignal("PreviewChanged", "sttt",
                        {"previewToken", "deadlineMs", "topologyGeneration", "appliedRevision"});
}

bool DisplayConfigService::authorizeWrite(dbus::MethodCall& call)
{
    if (!m_sessionActive()) {
        call.replyError(kUnauthorized, "The graphical session is inactive");
        return false;
    }
    return authorizeCaller(call);
}

bool DisplayConfigService::authorizeCaller(dbus::MethodCall& call)
{
    dbus::Message query = m_connection->newMethodCall("org.freedesktop.DBus",
                                                      "/org/freedesktop/DBus",
                                                      "org.freedesktop.DBus",
                                                      "GetConnectionUnixUser");
    query.append(call.message().sender());
    uint32_t uid = 0;
    if (!m_connection->call(query).read(uid) || uid != uint32_t(getuid())) {
        call.replyError(kUnauthorized, "The caller does not own this user session");
        return false;
    }
    return true;
}

std::string DisplayConfigService::reject(DisplayErrorCode code, const std::string& message)
{
    const std::string token = "rejected-" + base::Uuid::generate().toString();
    if (m_object)
        m_object->emitSignal("OperationFinished", token, false, false, uint32_t(code), message,
                             std::vector<std::string>(), topologyGeneration(), appliedRevision());
    return token;
}

} // namespace cutefish::display::ipc
