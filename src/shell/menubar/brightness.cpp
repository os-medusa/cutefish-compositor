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
    m_displayListChanged = m_proxy.onSignal("displaysChanged", [this](const dbus::Message &) {
        refreshDisplays();
    });
    m_displayValueChanged = m_proxy.onSignal("displayBrightnessChanged", [this](const dbus::Message &message) {
        std::string connector;
        int32_t value = -1;
        if (!message.read(connector, value) || value < 0 || value > 100)
            return;
        if (auto it = m_displayRevisions.find(connector); it != m_displayRevisions.end()) {
            ++it->second;
            updateDisplay(connector, value);
        }
    });
    if (bus)
        m_owner = bus->watchName("org.cutefish.Services", [this](const std::string &owner) {
            ownerChanged(owner);
        });
}

void Brightness::refresh()
{
    const uint64_t generation = m_ownerGeneration;
    m_calls.track([&](std::function<void()> finished) {
        return m_proxy.getAllAsync([this, generation, finished](const dbus::Reply &reply) {
            if (generation != m_ownerGeneration) {
                finished();
                return;
            }
            if (const auto properties = reply.value<dbus::VariantMap>()) {
                const auto find = [&properties](const char *name) {
                    const auto it = properties->find(name);
                    return it == properties->end() ? dbus::Variant() : it->second;
                };
                const int value = find("brightness").value<int32_t>();
                const bool enabled = find("brightnessEnabled").value<bool>();
                if (m_value != value) {
                    m_value = value;
                    valueChanged();
                }
                if (m_enabled != enabled) {
                    m_enabled = enabled;
                    enabledChanged();
                }
            }
            finished();
        });
    });
}

void Brightness::ownerChanged(const std::string &owner)
{
    ++m_ownerGeneration;
    ++m_displayGeneration;
    const bool wasEnabled = m_enabled;
    const int oldValue = m_value;
    m_enabled = false;
    m_value = 0;
    m_perDisplay = false;
    m_displays.clear();
    m_displayRevisions.clear();
    displaysChanged();
    if (wasEnabled)
        enabledChanged();
    if (oldValue != 0)
        valueChanged();
    if (!owner.empty()) {
        refresh();
        refreshDisplays();
    }
}

std::vector<DisplayBrightness> Brightness::displayBrightnesses() const
{
    // Older versions of the service only expose one display.
    if (!m_perDisplay)
        return m_enabled && m_value >= 0 ? std::vector<DisplayBrightness>{{{}, m_value}}
                                        : std::vector<DisplayBrightness>{};
    std::vector<DisplayBrightness> levels;
    for (const auto &display : m_displays) {
        if (display.value >= 0)
            levels.push_back(display);
    }
    return levels;
}

void Brightness::refreshDisplays()
{
    const uint64_t generation = ++m_displayGeneration;
    m_calls.track([&](std::function<void()> finished) {
        return m_proxy.callAsync("displays", [this, generation, finished](const dbus::Reply &reply) {
            if (generation != m_displayGeneration) {
                finished();
                return;
            }
            const auto connectors = reply.value<std::vector<std::string>>();
            if (!connectors) {
                // Unsupported on old services; don't invent a display after
                // a transient failure on a service that supports this API.
                if (m_perDisplay) {
                    m_displays.clear();
                    m_displayRevisions.clear();
                    displaysChanged();
                }
                finished();
                return;
            }
            m_perDisplay = true;
            std::vector<DisplayBrightness> next;
            std::map<std::string, uint64_t> revisions;
            for (const auto &connector : *connectors) {
                if (connector.empty() || revisions.contains(connector))
                    continue;
                const auto previous = std::find_if(m_displays.begin(), m_displays.end(),
                    [&connector](const auto &display) { return display.connector == connector; });
                next.push_back({connector, previous == m_displays.end() ? -1 : previous->value});
                revisions.emplace(connector, 0);
            }
            m_displays = std::move(next);
            m_displayRevisions = std::move(revisions);
            displaysChanged();
            // Copy the identifiers: callAsync can finish synchronously.
            std::vector<std::string> ids;
            for (const auto &display : m_displays)
                ids.push_back(display.connector);
            for (const auto &connector : ids) {
                if (generation != m_displayGeneration)
                    break;
                const auto it = m_displayRevisions.find(connector);
                if (it == m_displayRevisions.end())
                    continue;
                const uint64_t revision = it->second;
                m_calls.track([&](std::function<void()> valueFinished) {
                    return m_proxy.callAsync("displayBrightness",
                        [this, connector, generation, revision, valueFinished](const dbus::Reply &valueReply) {
                            if (generation == m_displayGeneration) {
                                const auto current = m_displayRevisions.find(connector);
                                const auto value = valueReply.value<int32_t>();
                                if (current != m_displayRevisions.end() && current->second == revision) {
                                    const int level = value && *value >= 0 && *value <= 100 ? *value : -1;
                                    updateDisplay(connector, level);
                                }
                            }
                            valueFinished();
                        }, connector);
                });
            }
            finished();
        });
    });
}

void Brightness::updateDisplay(const std::string &connector, int value)
{
    for (auto &display : m_displays) {
        if (display.connector == connector && display.value != value) {
            display.value = value;
            displaysChanged();
            return;
        }
    }
}

void Brightness::setDisplayBrightness(const std::string &connector, int value)
{
    if (connector.empty()) {
        if (!m_perDisplay && m_enabled)
            setValue(value);
        return;
    }
    if (m_perDisplay && m_displayRevisions.contains(connector))
        m_proxy.send("setDisplayBrightness", connector, int32_t(std::clamp(value, 1, 100)));
}

void Brightness::setValue(int value)
{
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
