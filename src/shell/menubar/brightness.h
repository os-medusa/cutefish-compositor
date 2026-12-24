// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CUTEFISH_SHELL_MENUBAR_BRIGHTNESS_H_
#define CUTEFISH_SHELL_MENUBAR_BRIGHTNESS_H_

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "base/dbus.h"
#include "base/signal.h"
#include "shell/common/display_brightness.h"
#include "shell/common/pending_calls.h"

namespace cutefish::shell {

class Brightness
{
public:
    explicit Brightness(base::dbus::Connection *bus = base::dbus::Connection::session());

    int value() const { return m_value; }
    bool isEnabled() const { return m_enabled; }
    void setValue(int value);
    std::vector<DisplayBrightness> displayBrightnesses() const;
    void setDisplayBrightness(const std::string &connector, int value);

    base::Signal<> displaysChanged;
    base::Signal<> valueChanged;
    base::Signal<> enabledChanged;

private:
    void refresh();
    void refreshDisplays();
    void ownerChanged(const std::string &owner);
    void updateDisplay(const std::string &connector, int value);

    base::dbus::Proxy m_proxy;
    base::dbus::Match m_changed;
    base::dbus::Match m_displayListChanged;
    base::dbus::Match m_displayValueChanged;
    base::dbus::NameWatch m_owner;
    PendingCalls m_calls;
    int m_value = 0;
    bool m_enabled = false;
    bool m_perDisplay = false;
    uint64_t m_ownerGeneration = 0;
    uint64_t m_displayGeneration = 0;
    std::vector<DisplayBrightness> m_displays;
    std::map<std::string, uint64_t> m_displayRevisions;
};

class KeyboardBrightness
{
public:
    explicit KeyboardBrightness(base::dbus::Connection *bus = base::dbus::Connection::system());

    int value() const { return m_value; }
    int maximum() const { return m_maximum; }
    bool isAvailable() const { return m_maximum > 0; }
    void setValue(int value);

    base::Signal<> valueChanged;
    base::Signal<> maximumChanged;
    // The firmware's own hotkey changed it ("internal" source).
    base::Signal<> changedByFirmware;

private:
    void refresh();
    void onBrightnessChanged(int value, const std::string &source);

    base::dbus::Proxy m_proxy;
    base::dbus::Match m_changed;
    PendingCalls m_calls;
    int m_value = 0;
    int m_maximum = 0;
};

} // namespace cutefish::shell

#endif // CUTEFISH_SHELL_MENUBAR_BRIGHTNESS_H_
