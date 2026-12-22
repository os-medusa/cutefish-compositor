// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/components/exo/wayland/serial_tracker.h
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#ifndef CUTEFISH_WAYLAND_SERIAL_TRACKER_H_
#define CUTEFISH_WAYLAND_SERIAL_TRACKER_H_

#include <array>
#include <chrono>
#include <cstdint>

#include "wayland/resource_reference.h"
#include <optional>
#include <string>
#include <vector>

struct wl_display;

namespace cutefish::wayland {

class SerialTracker
{
public:
    enum EventType {
        POINTER_ENTER,
        POINTER_LEAVE,
        POINTER_LEFT_BUTTON_DOWN,
        POINTER_LEFT_BUTTON_UP,
        POINTER_MIDDLE_BUTTON_DOWN,
        POINTER_MIDDLE_BUTTON_UP,
        POINTER_RIGHT_BUTTON_DOWN,
        POINTER_RIGHT_BUTTON_UP,
        POINTER_FORWARD_BUTTON_DOWN,
        POINTER_FORWARD_BUTTON_UP,
        POINTER_BACK_BUTTON_DOWN,
        POINTER_BACK_BUTTON_UP,
        TOUCH_DOWN,
        TOUCH_UP,
        OTHER_EVENT,
    };

    static std::string toString(EventType type);

    explicit SerialTracker(wl_display *display);
    SerialTracker(const SerialTracker &) = delete;
    SerialTracker &operator=(const SerialTracker &) = delete;
    ~SerialTracker();

    // After shutdown, nextSerial() returns 0.
    void shutdown();

    uint32_t nextSerial(EventType type);

    uint32_t maybeNextKeySerial();

    void resetKeySerial();

    // Nullopt if the serial number was never sent or is too old.
    std::optional<EventType> eventType(uint32_t serial) const;

    std::string toString() const;

    void recordActivationSerial(uint32_t serial, wl_resource *recipient);
    bool consumeActivationSerial(uint32_t serial, wl_client *client);

    struct Interaction {
        wl_resource *surface;
        std::optional<int32_t> touchId;
    };
    void recordInteraction(uint32_t serial, wl_resource *device, wl_resource *surface,
                           std::optional<int32_t> touchId = std::nullopt);
    void endTouchInteraction(wl_resource *device, int32_t touchId);
    void clearInteractions(wl_resource *device);
    std::optional<Interaction> interaction(uint32_t serial, wl_client *client,
                                           bool forPopup = false) const;
    void markPopupInteractionUsed(uint32_t serial);

private:
    struct InteractionSerial {
        ResourceReference device;
        ResourceReference surface;
        std::chrono::steady_clock::time_point time;
        std::optional<int32_t> touchId;
        uint32_t serial = 0;
        bool touchEnded = false;
    };
    std::array<InteractionSerial, 256> m_interactions;
    std::chrono::steady_clock::time_point m_lastPopupInteraction;

    struct ActivationSerial {
        ResourceReference recipient;
        uint32_t serial = 0;
        std::chrono::steady_clock::time_point time;
    };

    std::array<ActivationSerial, 1024> m_activationSerials;
    wl_display *m_display;

    // A circular buffer of the most recent events.
    std::vector<EventType> m_events;

    // [m_minEvent, m_maxEvent) is the valid range; serials wrap, so m_maxEvent may be below m_minEvent.
    uint32_t m_minEvent = 1;
    uint32_t m_maxEvent = 1;

    std::optional<uint32_t> m_keySerial;
};

} // namespace cutefish::wayland

#endif // CUTEFISH_WAYLAND_SERIAL_TRACKER_H_
