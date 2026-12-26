// SPDX-License-Identifier: BSD-3-Clause
#include "cursor/cat_cursor.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "input/seat_observer.h"
#include "ui/bitmap_painter.h"

namespace cutefish::cursor {
using namespace std::chrono_literals;

CatCursor::CatCursor() : scene::Node("cat-cursor")
{
    setEventTargetingBlocked(true);
    setVisible(false);
    m_timer.setSingleShot(true);
    m_timer.onTimeout = [this] {
        if (m_active)
            advance(Clock::now());
    };
}

bool CatCursor::configure(int cursorSize, int density)
{
    const int side = std::clamp(cursorSize * 3 / 2, 24, 72);
    density = std::clamp(density, 1, 4);
    if (m_side == side && m_density == density)
        return false;
    m_side = side;
    m_density = density;
    if (m_active)
        notifyChanged();
    return true;
}

void CatCursor::setActive(bool active)
{
    if (m_active == active)
        return;
    m_active = active;
    m_timer.stop();
    m_pointer.reset();
    m_reaction.reset();
    m_motionUntil = m_actionUntil = m_lastMotion = {};
    if (!active) {
        setVisible(false);
        return;
    }
    m_activity = Clock::now();
    m_pose = Pose::Idle;
    // moveTo establishes the geometry before showing a newly enabled node.
    advance(m_activity);
}

void CatCursor::moveTo(const base::PointF &pointer, const std::optional<base::Rect> &output)
{
    if (!m_active)
        return;
    const auto now = Clock::now();
    const auto point = pointer.toFlooredPoint();
    const int gap = std::max(6, m_side / 4);
    int x = point.x() + gap;
    int y = point.y() + gap;
    if (output && !output->isEmpty()) {
        // Flip beside the hotspot at the edge of the active logical output.
        if (x + m_side > output->right())
            x = point.x() - m_side - gap;
        if (y + m_side > output->bottom())
            y = point.y() - m_side - gap;
        x = std::clamp(x, output->x(), std::max(output->x(), output->right() - m_side));
        y = std::clamp(y, output->y(), std::max(output->y(), output->bottom() - m_side));
    }
    setGeometry(base::Rect(base::Point(x, y), base::Size(m_side, m_side)));
    if (!isVisible())
        setVisible(true);
    if (!m_pointer) {
        m_pointer = pointer;
        m_lastMotion = now;
        return;
    }
    const auto delta = pointer - *m_pointer;
    const double distance = std::hypot(delta.x(), delta.y());
    if (distance < 0.5)
        return;
    m_pointer = pointer;
    m_activity = now;
    const auto interval = now - m_lastMotion;
    m_lastMotion = now;
    if (now >= m_motionUntil)
        m_motionStart = now;
    m_motionUntil = now + 170ms;
    // Ignore slow positioning and large warps. Rapid local motion gets a
    // finite dizzy pose, not an unbounded animation or an input side effect.
    if (interval >= 8ms && interval <= 120ms && distance > 18 && distance < 180
        && distance / std::chrono::duration<double>(interval).count() > 1800
        && now >= m_actionUntil) {
        m_reaction = input::CursorReaction::RapidMotion;
        m_actionStart = now;
        m_actionUntil = now + 480ms;
    }
    advance(now);
}

void CatCursor::react(input::CursorReaction reaction)
{
    if (!m_active)
        return;
    const auto now = Clock::now();
    m_activity = now;
    if (reaction != input::CursorReaction::Scroll || m_reaction != reaction || now >= m_actionUntil)
        m_actionStart = now;
    m_reaction = reaction;
    m_actionUntil = now + (reaction == input::CursorReaction::Scroll ? 420ms : 280ms);
    advance(now);
}

void CatCursor::setPose(Pose pose)
{
    if (m_pose == pose)
        return;
    m_pose = pose;
    notifyChanged();
    if (frameChanged)
        frameChanged();
}

void CatCursor::schedule(Time when, Time now)
{
    // Moving the pointer at 1000 Hz must not continuously restart a timer
    // that is already due before the next requested transition.
    if (m_timer.isActive() && m_nextWake <= when)
        return;
    m_nextWake = when;
    m_timer.start(std::max(1ms, std::chrono::ceil<std::chrono::milliseconds>(when - now)));
}

void CatCursor::advance(Time now)
{
    if (!m_active)
        return;
    if (m_reaction && now < m_actionUntil) {
        switch (*m_reaction) {
        case input::CursorReaction::LeftPress:
        case input::CursorReaction::RightPress:
        case input::CursorReaction::MiddlePress: {
            const bool lifted = now >= m_actionStart + 70ms && now < m_actionUntil - 70ms;
            if (*m_reaction == input::CursorReaction::LeftPress)
                setPose(lifted ? Pose::Left : Pose::LeftLift);
            else if (*m_reaction == input::CursorReaction::RightPress)
                setPose(lifted ? Pose::Right : Pose::RightLift);
            else
                setPose(lifted ? Pose::Both : Pose::BothLift);
            const Time next = now < m_actionStart + 70ms ? m_actionStart + 70ms
                    : lifted ? m_actionUntil - 70ms : m_actionUntil;
            schedule(next, now);
            return;
        }
        case input::CursorReaction::RapidMotion: setPose(Pose::Dizzy); break;
        case input::CursorReaction::Scroll: {
            const auto tick = (now - m_actionStart) / 70ms;
            setPose(static_cast<Pose>(static_cast<int>(Pose::Roll0) + static_cast<int>(tick % 6)));
            schedule(std::min(m_actionUntil, m_actionStart + (tick + 1) * 70ms), now);
            return;
        }
        }
        schedule(m_actionUntil, now);
        return;
    }
    m_reaction.reset();
    if (now < m_motionUntil) {
        const auto tick = (now - m_motionStart) / 90ms;
        setPose(tick % 2 == 0 ? Pose::WalkA : Pose::WalkB);
        schedule(std::min(m_motionUntil, m_motionStart + (tick + 1) * 90ms), now);
        return;
    }
    if (now < m_activity + 3s) {
        setPose(Pose::Idle);
        schedule(m_activity + 3s, now);
        return;
    }
    setPose(Pose::Sleep);
    // A stationary sleeping cat doesn't need periodic rendering or wakeups.
    m_timer.stop();
}

ui::Bitmap CatCursor::rasterize(Pose pose, int pixels)
{
    ui::Bitmap image(pixels, pixels, ui::Bitmap::Format::Argb32Premultiplied);
    if (image.isNull())
        return image;

    // Original vector artwork: a small apricot tabby, not assets from the
    // commercial Cat Cursor demo. Rasterize once per pose and scale.
    {
        ui::BitmapPainter p(image);
        p.setAntialiasing(true);
        p.scale(pixels / 40.0, pixels / 40.0);
        const auto ink = ui::Color::rgb(0x553c36);
        const auto fur = ui::Color::rgb(0xf3ba76);
        const auto cream = ui::Color::rgb(0xffe6ba);
        const auto pink = ui::Color::rgb(0xeaa49f);
        const auto stripe = ui::Color::rgb(0xc98349);
        const bool sleep = pose == Pose::Sleep;
        const bool dizzy = pose == Pose::Dizzy;
        const bool walkA = pose == Pose::WalkA;
        const bool walkB = pose == Pose::WalkB;
        const bool left = pose == Pose::Left || pose == Pose::Both
                || pose == Pose::LeftLift || pose == Pose::BothLift;
        const bool right = pose == Pose::Right || pose == Pose::Both
                || pose == Pose::RightLift || pose == Pose::BothLift;
        const bool lifting = pose == Pose::LeftLift || pose == Pose::RightLift || pose == Pose::BothLift;

        if (pose >= Pose::Roll0 && pose <= Pose::Roll5) {
            p.translate(20, 20);
            p.scale(0.78, 0.78);
            p.rotate((static_cast<int>(pose) - static_cast<int>(Pose::Roll0)) * 60);
            p.translate(-20, -20);
        }
        if (sleep)
            p.translate(0, 3);
        if (walkB)
            p.translate(0, -1);

        // Tail, body, and back legs. A curved outline stays readable on either
        // dark or light window content.
        ui::Path tail;
        tail.moveTo(29, 27);
        tail.cubicTo(38, 27, 37, 18, 33, 19);
        tail.cubicTo(30, 20, 33, 23, 34, 21);
        p.strokePath(tail, ink, 4.8, ui::LineCap::Round, ui::LineJoin::Round);
        p.strokePath(tail, fur, 2.8, ui::LineCap::Round, ui::LineJoin::Round);
        p.fillEllipse({9, 17, 24, sleep ? 15.0 : 19.0}, ink);
        p.fillEllipse({10, 18, 22, sleep ? 13.0 : 17.0}, fur);
        p.fillEllipse({14, 23, 15, sleep ? 8.0 : 10.0}, cream);
        if (!sleep) {
            p.fillEllipse({walkA ? 10.0 : 12.0, 30, 9, 7}, ink);
            p.fillEllipse({walkA ? 11.0 : 13.0, 31, 7, 5}, cream);
            p.fillEllipse({walkB ? 25.0 : 23.0, 30, 9, 7}, ink);
            p.fillEllipse({walkB ? 26.0 : 24.0, 31, 7, 5}, cream);
        }

        const double headY = sleep ? 7 : 0;
        p.translate(0, headY);
        p.drawPolygon({{7, 13}, {7, 3}, {16, 8}}, fur, ink, 1.5);
        p.drawPolygon({{23, 8}, {32, 3}, {32, 14}}, fur, ink, 1.5);
        p.drawPolygon({{9, 10}, {9, 6}, {13, 9}}, pink);
        p.drawPolygon({{26, 9}, {30, 6}, {30, 10}}, pink);
        p.fillEllipse({5, 7, 29, 23}, ink);
        p.fillEllipse({6.3, 8.3, 26.4, 20.4}, fur);
        p.fillEllipse({11, 18, 17, 9}, cream);
        p.drawLine({19, 9}, {19, 13}, stripe, 1.5, ui::LineCap::Round);
        p.drawLine({14, 10}, {15.5, 12.5}, stripe, 1.4, ui::LineCap::Round);
        p.drawLine({24, 10}, {22.5, 12.5}, stripe, 1.4, ui::LineCap::Round);

        if (sleep) {
            ui::Path eyelids;
            eyelids.moveTo(11, 17); eyelids.quadTo(14, 20, 17, 17);
            eyelids.moveTo(22, 17); eyelids.quadTo(25, 20, 28, 17);
            p.strokePath(eyelids, ink, 1.5, ui::LineCap::Round);
        } else if (dizzy) {
            for (double x : {11., 23.}) {
                p.drawLine({x, 16}, {x + 4, 20}, ink, 1.2, ui::LineCap::Round);
                p.drawLine({x + 4, 16}, {x, 20}, ink, 1.2, ui::LineCap::Round);
            }
        } else {
            p.fillEllipse({12, 15, 4, 5}, ink);
            p.fillEllipse({23, 15, 4, 5}, ink);
            p.fillEllipse({13.1, 15.6, 1.3, 1.3}, cream);
            p.fillEllipse({24.1, 15.6, 1.3, 1.3}, cream);
        }
        p.drawPolygon({{17.5, 20.5}, {21.5, 20.5}, {19.5, 22.6}}, pink);
        ui::Path mouth;
        mouth.moveTo(19.5, 22.6); mouth.quadTo(17, 25, 15.8, 23.8);
        mouth.moveTo(19.5, 22.6); mouth.quadTo(22, 25, 23.2, 23.8);
        p.strokePath(mouth, ink, 0.95, ui::LineCap::Round);
        p.drawLine({7, 20}, {2, 19}, ink, 0.8, ui::LineCap::Round);
        p.drawLine({7, 23}, {2, 24}, ink, 0.8, ui::LineCap::Round);
        p.drawLine({32, 20}, {37, 19}, ink, 0.8, ui::LineCap::Round);
        p.drawLine({32, 23}, {37, 24}, ink, 0.8, ui::LineCap::Round);

        if (left || right) {
            const auto paw = [&](double x) {
                p.save();
                if (lifting)
                    p.translate(0, 7);
                p.fillEllipse({x, 10, 9, 12}, ink);
                p.fillEllipse({x + 1, 11, 7, 10}, cream);
                p.fillEllipse({x + 2, 14, 5, 4}, pink);
                for (double toe : {x + 2, x + 4, x + 6})
                    p.fillEllipse({toe, 12, 1.3, 1.6}, pink);
                p.restore();
            };
            if (left) paw(1);
            if (right) paw(30);
        }
    }
    return image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
}

void CatCursor::paint(render::Renderer &renderer, const base::Rect &geometry) const
{
    const int pixels = m_side * m_density;
    const std::string key = "cat-cursor:1:" + std::to_string(pixels) + ":" +
            std::to_string(static_cast<int>(m_pose));
    const auto &textures = renderer.cachedTextureSet(key, [&] {
        render::Renderer::TextureSet made;
        const auto image = rasterize(m_pose, pixels);
        if (!image.isNull())
            made.push_back(render::labelled(renderer.createTexture(image.size(), image.constBits(),
                                                   int(image.stride()), render::PixelFormat::Rgba8888),
                                           "cat-cursor"));
        return made;
    });
    if (!textures.empty() && textures.front())
        renderer.drawTextureF(textures.front().get(), base::RectF(geometry));
}

} // namespace cutefish::cursor
