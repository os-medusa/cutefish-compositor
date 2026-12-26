// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <chrono>
#include <functional>
#include <optional>

#include "base/timer.h"
#include "scene/node.h"
#include "ui/bitmap.h"

namespace cutefish::input {
enum class CursorReaction;
}

namespace cutefish::cursor {

// An optional, input-transparent companion. The actual system/client cursor,
// its hotspot and the hardware cursor plane remain independently owned.
class CatCursor final : public scene::Node
{
public:
    CatCursor();

    bool configure(int cursorSize, int density);
    void setActive(bool active);
    void moveTo(const base::PointF &pointer, const std::optional<base::Rect> &output);
    void react(input::CursorReaction reaction);

    std::function<void()> frameChanged;
    Content content() const override { return Content::Translucent; }
    bool acceptsInput(const base::PointF &) const override { return false; }

protected:
    void paint(render::Renderer &renderer, const base::Rect &geometry) const override;

private:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    enum class Pose {
        Idle, WalkA, WalkB, LeftLift, Left, RightLift, Right, BothLift, Both,
        Roll0, Roll1, Roll2, Roll3, Roll4, Roll5, Dizzy, Sleep
    };
    void advance(Time now);
    void schedule(Time when, Time now);
    void setPose(Pose pose);
    static ui::Bitmap rasterize(Pose pose, int pixels);

    base::Timer m_timer;
    Time m_nextWake {};
    Time m_activity {};
    Time m_motionStart {};
    Time m_motionUntil {};
    Time m_actionStart {};
    Time m_actionUntil {};
    Time m_lastMotion {};
    std::optional<base::PointF> m_pointer;
    Pose m_pose = Pose::Idle;
    std::optional<input::CursorReaction> m_reaction;
    int m_side = 32;
    int m_density = 1;
    bool m_active = false;
};

} // namespace cutefish::cursor
