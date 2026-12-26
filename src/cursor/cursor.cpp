// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cursor/cursor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <string>
#include <utility>

#include "base/timer.h"
#include "compositor/compositor.h"
#include "cursor/cat_cursor.h"
#include "input/session_gate.h"
#include "input/seat.h"
#include "input/types.h"

namespace cutefish::cursor {

class Cursor::ImageNode final : public scene::Node
{
public:
    explicit ImageNode(int size)
        : scene::Node("system-cursor")
        , m_size(size)
    {
        m_timer.setSingleShot(true);
        m_timer.onTimeout = [this] {
            m_frame = (m_frame + 1) % m_frames.size();
            if (onFrameChanged)
                onFrameChanged();
            else
                notifyChanged();
            startTimer();
        };
    }

    void setDensity(int density)
    {
        if (density == m_density)
            return;
        m_density = density;
        m_timer.stop();
        m_frames.clear();
    }

    int density() const { return m_density; }

    bool setTheme(const std::string &theme, int size)
    {
        if (m_theme == theme && m_size == size)
            return false;
        m_theme = theme;
        m_size = size;
        m_timer.stop();
        m_frames.clear();
        m_loaded.clear();
        return true;
    }

    void setPointerPosition(const base::PointF &position)
    {
        const base::Point integral = position.toPoint();
        const base::PointF remainder = position - base::PointF(integral);
        if (!input::fuzzyEqual(remainder, m_fractionalOffset)) {
            m_fractionalOffset = remainder;
            notifyChanged();
        }
        setPosition(integral - hotspot());
    }

    void setShape(input::CursorShape shape, bool visible)
    {
        if (shape != m_shape || m_frames.empty()) {
            m_timer.stop();
            m_shape = shape;
            m_frames = frames(shape);
            m_frame = 0;
            if (!m_frames.empty())
                setGeometry(base::Rect(
                        position(),
                        (base::SizeF(m_frames.front().image.size()) / m_density).toSize()));
            notifyChanged();
        }
        m_wantsDisplay = visible;
        setVisible(visible && !m_frames.empty());
        if (!isVisible())
            m_timer.stop();
        else if (m_frames.size() > 1 && !m_timer.isActive())
            startTimer();
    }

    base::Point hotspot() const
    {
        return m_frames.empty() ? base::Point()
                                : (base::PointF(m_frames.front().hotspot) / m_density).toPoint();
    }

    const Frame *currentFrame() const
    {
        return m_frame < m_frames.size() ? &m_frames[m_frame] : nullptr;
    }

    std::function<void()> onFrameChanged;

    bool wantsDisplay() const { return m_wantsDisplay && !m_frames.empty(); }

    Content content() const override
    {
        return m_frames.empty() ? Content::None : Content::Translucent;
    }

protected:
    void paint(render::Renderer &renderer, const base::Rect &geometry) const override
    {
        if (m_frames.empty())
            return;
        const std::string key = "cursor:" + m_theme + ":" + resourceName(m_shape) + ":"
                + std::to_string(m_size * m_density);
        const auto &textures = renderer.cachedTextureSet(key, [&] {
            render::Renderer::TextureSet result;
            for (const auto &frame : m_frames) {
                const auto image = frame.image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
                result.push_back(render::labelled(renderer.createTexture(image.size(),
                                                                         image.constBits(), int(image.stride()),
                                                                         render::PixelFormat::Rgba8888),
                                                  "cursor"));
            }
            return result;
        });
        if (m_frame < textures.size() && textures[m_frame])
            renderer.drawTextureF(textures[m_frame].get(),
                                  base::RectF(geometry).translated(m_fractionalOffset));
    }

private:
    void startTimer() { m_timer.start(std::chrono::milliseconds(m_frames[m_frame].delayMs)); }

    std::vector<Frame> frames(input::CursorShape shape)
    {
        const int pixels = m_size * m_density;
        auto &loaded = m_loaded[{shape, pixels}];
        if (loaded.empty())
            loaded = load(shape, pixels, m_theme);
        return loaded;
    }

    int m_size;
    std::string m_theme = "default";
    std::map<std::pair<input::CursorShape, int>, std::vector<Frame>> m_loaded;
    int m_density = 1;
    base::PointF m_fractionalOffset;
    input::CursorShape m_shape = input::CursorShape::Hidden;
    std::vector<Frame> m_frames;
    size_t m_frame = 0;
    bool m_wantsDisplay = false;
    base::Timer m_timer;
};

Cursor::Cursor(input::Seat &seat, scene::Node &container, int size)
    : m_seat(seat)
    , m_container(container)
    , m_node(static_cast<ImageNode *>(container.addChild(std::make_unique<ImageNode>(size))))
    , m_cat(static_cast<CatCursor *>(container.addChild(std::make_unique<CatCursor>())))
{
    m_container.lower(m_cat);
    m_cat->frameChanged = [this] {
        if (captureFrameChanged)
            captureFrameChanged();
    };
    m_seat.addObserver(this);
    m_constraintChanged = m_seat.pointerConstraints()->activeChanged.connect([this] {
        updateCatCursor();
    });
    if (auto *compositor = m_seat.compositor())
        m_outputViewsChanged = compositor->outputViewsChanged.connect([this] {
            updateCatCursor();
        });
    m_node->onFrameChanged = [this] {
        updatePresentation();
        if (m_node->isVisible()) {
            m_node->setPointerPosition(m_seat.cursorPosition());
            m_node->notifyChanged();
        }
        if (captureFrameChanged)
            captureFrameChanged();
    };
    onCursorChanged();
}

Cursor::~Cursor()
{
    m_constraintChanged.reset();
    m_outputViewsChanged.reset();
    m_seat.removeObserver(this);
    m_container.removeChild(m_cat);
    m_container.removeChild(m_node);
}

base::Point Cursor::deviceHotspot() const
{
    const Frame *frame = m_node->currentFrame();
    if (!frame)
        return {};
    const double ratio = m_scale / m_node->density();
    return base::Point(int(std::floor(frame->hotspot.x() * ratio)),
                       int(std::floor(frame->hotspot.y() * ratio)));
}

void Cursor::setHeld(bool held)
{
    if (m_held == held)
        return;
    m_held = held;
    // The sink needs the position before the image, so it shows on the right output first.
    if (!held && m_sink)
        m_sink->moveCursor(m_seat.cursorPosition());
    updatePresentation();
    onCursorPositionChanged();
}

base::RectF Cursor::captureBounds() const
{
    base::RectF bounds;
    if (m_node->wantsDisplay()) {
        const auto *frame = m_node->currentFrame();
        bounds = base::RectF(m_seat.cursorPosition() - base::PointF(frame->hotspot) / m_node->density(),
                             base::SizeF(frame->image.size()) / m_node->density());
    }
    if (m_cat->isVisible())
        bounds = bounds.isEmpty() ? base::RectF(m_cat->absoluteGeometry())
                                  : bounds.united(base::RectF(m_cat->absoluteGeometry()));
    return bounds;
}

void Cursor::paintCompanionForCapture(render::Renderer &renderer) const
{
    m_cat->render(renderer);
}

void Cursor::paintForCapture(render::Renderer &renderer) const
{
    if (!m_node->wantsDisplay())
        return;
    const auto *frame = m_node->currentFrame();
    const auto image = frame->image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
    auto texture = renderer.createTexture(image.size(), image.constBits(),
                                          int(image.stride()), render::PixelFormat::Rgba8888);
    if (texture)
        renderer.drawTextureF(
                texture.get(),
                base::RectF(m_seat.cursorPosition() - base::PointF(frame->hotspot) / m_node->density(),
                            base::SizeF(image.size()) / m_node->density()));
}

void Cursor::setScale(double scale)
{
    if (m_scale == scale)
        return;
    m_scale = scale;
    m_node->setDensity(int(std::ceil(scale)));
    onCursorChanged();
}

void Cursor::setTheme(const std::string &theme, int size)
{
    m_theme = validThemeName(theme) ? theme : "default";
    m_size = std::clamp(size, 16, 64);
    // Preferences reloads on any config write; reprogramming the plane blinks the cursor.
    if (!m_node->setTheme(m_theme, m_size))
        return;
    onCursorChanged();
    if (themeChanged)
        themeChanged();
}

void Cursor::setCatCursorEnabled(bool enabled)
{
    if (m_catEnabled == enabled)
        return;
    m_catEnabled = enabled;
    updateCatCursor();
}

void Cursor::updateCatCursor()
{
    // Keep explicit hide, client-null buffers, pointer lock and secure
    // sessions authoritative. The decoration never substitutes a real cursor.
    if (!m_catEnabled && !m_cat->isVisible())
        return;
    const auto *gate = m_seat.sessionGate();
    const bool active = m_catEnabled && !m_held && !m_seat.wasShutdown()
            && !(gate && gate->restrictsInput()) && !m_seat.cursorHiddenByTouch()
            && !m_seat.pointerConstraints()->isLocked()
            && (m_node->wantsDisplay() || (!m_seat.cursorOverride()
                                          && m_seat.hasMappedClientCursor()));
    const bool wasVisible = m_cat->isVisible();
    const auto oldGeometry = m_cat->geometry();
    const bool reconfigured = m_cat->configure(m_size, m_node->density());
    m_cat->setActive(active);
    if (active) {
        const auto position = m_seat.cursorPosition();
        std::optional<base::Rect> output;
        if (const auto *compositor = m_seat.compositor()) {
            for (const auto &view : compositor->outputViews()) {
                if (view.bounds.contains(position.toFlooredPoint())) {
                    output = view.bounds;
                    break;
                }
            }
        }
        m_cat->moveTo(position, output);
    }
    if (captureFrameChanged && (wasVisible != m_cat->isVisible()
                                || (m_cat->isVisible() && (reconfigured || oldGeometry != m_cat->geometry()))))
        captureFrameChanged();
}

void Cursor::onClientCursorMappingChanged()
{
    updateCatCursor();
}

void Cursor::onCursorReaction(input::CursorReaction reaction)
{
    if (!m_catEnabled)
        return;
    updateCatCursor();
    m_cat->react(reaction);
}

void Cursor::setSink(render::CursorSink *sink)
{
    if (m_sink == sink)
        return;
    if (m_sink && !m_held)
        m_sink->hideCursor();
    m_sink = sink;
    m_hardware = false;
    if (m_sink && !m_held)
        m_sink->moveCursor(m_seat.cursorPosition());
    updatePresentation();
    onCursorPositionChanged();
}

bool Cursor::pushToSink()
{
    const Frame *frame = m_node->currentFrame();
    if (!m_sink || !frame)
        return false;

    // A fractional scale uses the plane too, with the next larger artwork scaled down.
    ui::Bitmap image = frame->image.converted(ui::Bitmap::Format::Argb32Premultiplied);
    const double ratio = m_scale / m_node->density();
    const base::Size deviceSize(int(std::floor(image.width() * ratio)),
                                int(std::floor(image.height() * ratio)));
    if (deviceSize.isEmpty())
        return false;
    if (deviceSize != image.size())
        image = image.scaled(deviceSize);
    render::CursorImage cursorImage;
    cursorImage.pixels = image.constBits();
    cursorImage.size = image.size();
    cursorImage.stride = static_cast<int>(image.stride());
    cursorImage.hotspot = deviceHotspot();
    return m_sink->setCursorImage(cursorImage);
}

void Cursor::updatePresentation()
{
    if (m_held) {
        m_hardware = false;
        m_node->setVisible(false);
        return;
    }
    // A client cursor surface composites through the seat's container, so the
    // plane has to give the cursor back rather than draw a second one.
    const bool wantsHardware = m_sink && m_node->wantsDisplay();
    m_hardware = wantsHardware && pushToSink();

    if (m_sink && (!wantsHardware
                   || (!m_hardware && !m_sink->hardwareCursorActive().has_value())))
        m_sink->hideCursor();
    m_node->setVisible(m_node->wantsDisplay() && !m_hardware);
}

void Cursor::refresh()
{
    // Drop the plane first: pushToSink() is skipped while the image is
    // unchanged, and the point here is to reprogram it regardless.
    if (m_sink && !m_held)
        m_sink->hideCursor();
    m_hardware = false;
    onCursorChanged();
}

void Cursor::onCursorChanged()
{
    const auto override = m_seat.cursorOverride();
    const auto client = m_seat.clientCursorShape();
    const bool touched = m_seat.cursorHiddenByTouch();
    const bool visible = !touched && (override || client || !m_seat.hasClientCursorRequest());
    if (auto *container = m_seat.cursorContainer())
        container->setVisible(!override && !touched);
    m_node->setShape(override.value_or(client.value_or(m_seat.compositorCursorShape())), visible);
    updatePresentation();
    onCursorPositionChanged();
}

void Cursor::onCursorPositionChanged()
{
    const auto position = m_seat.cursorPosition();
    std::optional<bool> routed;
    if (!m_held && m_sink && m_node->wantsDisplay()
        && (m_hardware || m_sink->hardwareCursorActive().has_value())) {
        m_sink->moveCursor(position);
        routed = m_sink->hardwareCursorActive();
        if (routed)
            m_hardware = *routed;
    }
    if (!m_hardware)
        m_node->setPointerPosition(position);
    if (routed)
        m_node->setVisible(!m_hardware);
    updateCatCursor();
}

} // namespace cutefish::cursor
