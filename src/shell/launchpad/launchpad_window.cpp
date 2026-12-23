// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/launchpad/launchpad_window.h"

#include <algorithm>
#include <cmath>

#include "core/main_loop.h"
#include "shell/dock/dock.h"
#include "shell/launchpad/launchpad.h"
#include "shell/launchpad/launchpad_view.h"
#include "shell/launchpad/launchpad_wallpaper.h"
#include "shell/shell_window.h"
#include "ui/embedded_window.h"
#include "wm/window.h"
#include "wm/window_manager.h"

namespace cutefish::shell {

LaunchpadWindow::LaunchpadWindow(Shell *shell, std::unique_ptr<Launchpad> launchpad, Dock *dock,
                                 Wallpaper *wallpaper)
    : m_shell(shell)
    , m_launchpad(std::move(launchpad))
    , m_dock(dock)
    , m_wallpaper(std::make_unique<LaunchpadWallpaper>(wallpaper))
{
    m_window = std::make_unique<ShellWindow>(shell, wm::WindowRole::Launchpad);
    auto view = std::make_unique<LaunchpadView>(*m_launchpad, *m_wallpaper, shell->badges());
    m_view = view.get();
    m_window->setContentView(std::move(view));
    m_window->window()->setBackgroundColor(ui::Color {0, 0, 0, 0});
    m_window->window()->onActiveChanged = [this] { activeChanged(); };
    m_window->onCloseRequested = [this] { m_launchpad->hide(); };

    m_launchpad->showWindow = [this] { showWindow(); };
    m_launchpad->hideWindow = [this] { hideWindow(); };
    LaunchpadModel &model = m_launchpad->applications();
    model.clearNewInstalled(m_launchpad->takeOpenedApplications());
    m_subscriptions.push_back(model.applicationLaunched.connect([this] { m_launchpad->hide(); }));
    m_subscriptions.push_back(m_shell->outputsChanged.connect([this] { updateGeometry(); }));
    m_subscriptions.push_back(m_shell->windowManager()->exclusiveZonesChanged.connect([this] { updateGeometry(); }));
    if (m_dock)
        m_subscriptions.push_back(m_dock->primaryGeometryChanged.connect([this] { updateGeometry(); }));

    updateGeometry();
}

LaunchpadWindow::~LaunchpadWindow()
{
    *m_alive = false;
    m_subscriptions.clear();
    m_launchpad->showWindow = nullptr;
    m_launchpad->hideWindow = nullptr;
    m_window.reset();
    m_wallpaper.reset();
    m_launchpad.reset();
}

void LaunchpadWindow::updateGeometry()
{
    const Shell::Output *output = m_shell->output({});
    if (!output)
        return;
    base::Rect available = m_shell->workArea(*output);
    const base::Rect dock = m_dock && m_dock->primaryGeometry ? m_dock->primaryGeometry() : base::Rect();
    const auto side = m_dock ? m_dock->settings().direction() : DockSettings::Bottom;
    // A floating/autohiding dock may occupy space without an exclusive zone.
    // Trim to its inner edge, not by its size: a reserved zone may already cover it.
    base::Rect room = available;
    if (room.intersects(dock)) {
        switch (side) {
        case DockSettings::Bottom: room.setBottom(dock.top()); break;
        case DockSettings::Left: room.setLeft(dock.right()); break;
        case DockSettings::Right: room.setRight(dock.left()); break;
        }
    }
    if (room.isEmpty())
        room = available;
    const int gap = std::min({12, room.width() / 10, room.height() / 10});
    room = room.adjusted(gap, gap, -gap, -gap);
    const int w = std::max(1, std::min(800, room.width()));
    const int h = std::max(1, std::min(500, room.height()));
    const int x = side == DockSettings::Left ? room.left() : side == DockSettings::Right ? room.right() - w
                                                                                         : room.x() + (room.width() - w) / 2;
    const int y = side == DockSettings::Bottom ? room.bottom() - h : room.y() + (room.height() - h) / 2;
    m_window->setOutput(output->name);
    const bool resized = m_window->size() != base::Size(w, h);
    m_window->setGeometry({x, y, w, h});
    if (resized)
        m_window->setBackgroundBlur({0, 0, w, h}, LaunchpadMetrics::kPanelRadius);
    m_wallpaper->setSurfaceSize({std::max(1, int(std::ceil(w * output->scale))),
                                 std::max(1, int(std::ceil(h * output->scale)))});
    m_view->preloadIcons();
    available.translate(-x, -y);
    m_view->setAvailableGeometry(ui::RectF {double(available.x()), double(available.y()),
                                            double(available.width()), double(available.height())});
}

void LaunchpadWindow::showWindow()
{
    updateGeometry();
    m_view->setShown(true);
    m_window->show();
    m_window->activate();
}

void LaunchpadWindow::hideWindow()
{
    m_view->setShown(false);
    m_window->hide();
    m_shell->releaseFreedMemorySoon();
}

bool LaunchpadWindow::keepsShownWhileInactive() const
{
    if (m_launchpad->isDragging() || m_view->isMenuOpen())
        return true;
    const auto &windows = m_shell->windowManager()->windows();
    return std::any_of(windows.begin(), windows.end(), [](const wm::Window *window) {
        return window->role() == wm::WindowRole::Capture && window->isVisible();
    });
}

void LaunchpadWindow::activeChanged()
{
    ui::Window *window = m_window->window();
    if (!window || window->isActive() || !m_launchpad->isShown() || keepsShownWhileInactive())
        return;
    // A turn later: activation can pass through other windows on its way to
    // one of the launchpad's own.
    std::weak_ptr<bool> alive = m_alive;
    core::mainLoop()->post([this, alive] {
        if (alive.expired())
            return;
        ui::Window *window = m_window->window();
        if (!window || window->isActive() || !m_launchpad->isShown() || keepsShownWhileInactive())
            return;
        m_launchpad->deactivated();
    });
}

} // namespace cutefish::shell
