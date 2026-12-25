// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/menubar/brightness.h"

#include <algorithm>

namespace cutefish::shell {

namespace dbus = base::dbus;

Brightness::Brightness(dbus::Connection *bus)
    : m_proxy(bus, "org.cutefish.Services", "/org/cutefish/Services/Brightness", "org.cutefish.Services.Brightness")
{
    m_changed = m_proxy.onSignal("brightnessChanged", [this](const dbus::Message &) { refresh(); });
    if (bus) {
        m_owner = bus->watchName("org.cutefish.Services", [this](const std::string &owner) {
            const auto previous = m_state.percent();
            m_state.ownerChanged(!owner.empty());
            notify(previous);
            if (!owner.empty())
                refresh();
        });
    }
}

void Brightness::refresh()
{
    const auto version = m_state.beginRead();
    if (!version)
        return;
    m_calls.track([this, version](std::function<void()> finished) {
        return m_proxy.getAllAsync([this, version, finished](const dbus::Reply &reply) {
            const auto previous = m_state.percent();
            std::optional<bool> enabled;
            std::optional<int32_t> percent;
            if (const auto properties = reply.value<dbus::VariantMap>()) {
                if (auto it = properties->find("brightnessEnabled"); it != properties->end())
                    enabled = it->second.get<bool>();
                if (auto it = properties->find("brightness"); it != properties->end())
                    percent = it->second.get<int32_t>();
            }
            m_state.completeRead(*version, enabled, percent);
            notify(previous);
            finished();
        });
    });
}

void Brightness::notify(std::optional<int> previous)
{
    const auto current = m_state.percent();
    // Both properties already reflect the same observation inside either signal.
    if (previous.value_or(0) != current.value_or(0))
        valueChanged();
    if (previous.has_value() != current.has_value())
        enabledChanged();
}

void Brightness::setValue(int value)
{
    // Core owns the actual logind backlight or DDC/CI path. Sending a request
    // is not physical readback: wait for Core's next reported percentage.
    if (m_state.canRequest(value))
        m_proxy.send("setValue", int32_t(value));
}

KeyboardBrightness::KeyboardBrightness(dbus::Connection *bus)
    : m_proxy(bus, "org.freedesktop.UPower", "/org/freedesktop/UPower/KbdBacklight",
              "org.freedesktop.UPower.KbdBacklight")
{
    m_changed = m_proxy.onSignal("BrightnessChangedWithSource", [this](const dbus::Message &message) {
        int32_t value = 0;
        std::string source;
        if (message.read(value, source))
            onBrightnessChanged(value, source);
    });
    refresh();
}

void KeyboardBrightness::refresh()
{
    // UPower has no such object without a backlight, so the call fails.
    m_calls.track([&](std::function<void()> finished) {
        return m_proxy.callAsync("GetMaxBrightness", [this, finished](const dbus::Reply &reply) {
            const int32_t maximum = reply.value<int32_t>().value_or(0);
            if (maximum > 0) {
                m_maximum = maximum;
                maximumChanged();
                m_calls.track([&](std::function<void()> brightnessFinished) {
                    return m_proxy.callAsync("GetBrightness", [this, brightnessFinished](const dbus::Reply &brightness) {
                        if (const auto value = brightness.value<int32_t>())
                            onBrightnessChanged(*value, {});
                        brightnessFinished();
                    });
                });
            }
            finished();
        });
    });
}

void KeyboardBrightness::onBrightnessChanged(int value, const std::string &source)
{
    if (m_value != value) {
        m_value = value;
        valueChanged();
    }
    if (source == "internal")
        changedByFirmware();
}

void KeyboardBrightness::setValue(int value)
{
    if (!isAvailable())
        return;
    m_proxy.send("SetBrightness", int32_t(std::clamp(value, 0, m_maximum)));
}

} // namespace cutefish::shell
