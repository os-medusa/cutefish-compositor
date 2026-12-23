// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/launchpad/launchpad_navigation.h"

#include <algorithm>
#include <cmath>

#include "ui/icon.h"
#include "ui/keys.h"
#include "ui/label.h"
#include "ui/menu.h"
#include "ui/painter.h"
#include "ui/theme.h"

namespace cutefish::shell {

void registerLaunchpadGlyphs()
{
    // Our navigation must work without any particular system icon theme.
    // These original, single-stroke 24px glyphs are alpha masks: the
    // toolkit chooses their ink at paint time (including inside menus).
    static const bool registered = [] {
        struct Glyph { const char *name, *drawing; };
        constexpr Glyph glyphs[] = {
            {"Favorites", R"(<path d="m12 3 2.7 5.5 6.1.9-4.4 4.3 1 6.1-5.4-2.9-5.4 2.9 1-6.1-4.4-4.3 6.1-.9z"/>)"},
            {"All", R"(<path d="M4 4h6v6H4zM14 4h6v6h-6zM4 14h6v6H4zM14 14h6v6h-6z"/>)"},
            {"AudioVideo", R"(<path d="M9 17V6l10-2v11M9 8l10-2"/><ellipse cx="6.5" cy="17" rx="2.5" ry="2"/><ellipse cx="16.5" cy="15" rx="2.5" ry="2"/>)"},
            {"Development", R"(<path d="m7.5 7-5 5 5 5m9-10 5 5-5 5m-3-13-3 16"/>)"},
            {"Education", R"(<path d="m2 9 10-5 10 5-10 5zM6 11v5q6 5 12 0v-5m3-1v7"/>)"},
            {"Game", R"(<path d="M8 7h8q3 0 4 4l1 5q1 5-3 3l-4-3h-4l-4 3q-4 2-3-3l1-5q1-4 4-4zM6 11.5h4m-2-2v4m7-2h.15m2.5 2h.15"/>)"},
            {"Graphics", R"(<rect x="3" y="4" width="18" height="16" rx="2"/><path d="m4 18 6-7 4 4 2-2 4 4"/><circle cx="16" cy="9" r="1"/>)"},
            {"Network", R"(<circle cx="12" cy="12" r="9"/><ellipse cx="12" cy="12" rx="4" ry="9"/><path d="M3 12h18"/>)"},
            {"Office", R"(<path d="M6 3h8l4 4v14H6zM14 3v5h4M9 12h6m-6 4h6"/>)"},
            {"Science", R"(<path d="M9 3h6m-5 0v6L4.2 18q-1.3 3 1.5 3h12.6q2.8 0 1.5-3L14 9V3M7 15h10"/>)"},
            {"HealthFitness", R"(<path d="M12 20 4 12q-4-5 0-8 4-3 8 2 4-5 8-2 4 3 0 8zM7 11h3l1-2 2 5 1-3h3"/>)"},
            {"Settings", R"(<path d="M4 7h5m5 0h6M4 17h9m5 0h2"/><circle cx="11.5" cy="7" r="2.5"/><circle cx="15.5" cy="17" r="2.5"/>)"},
            {"System", R"(<rect x="3" y="4" width="18" height="13" rx="2"/><path d="M8 21h8m-4-4v4m-7-10h4l2-3 2.5 6 2-3h3.5"/>)"},
            {"Utility", R"(<path d="M20 4a5 5 0 0 1-6.4 6.6l-7.9 8q-2.6 2.5-4.1-.1-1-1.5.8-3.3l8.1-7.4A5 5 0 0 1 17 2.5l-3 3 2.7 2.1z"/>)"},
            {"Other", R"(<rect x="3" y="5" width="18" height="14" rx="3"/><path d="M7.5 12h.2m4.2 0h.2m4.2 0h.2"/>)"},
        };
        for (const auto &g : glyphs) {
            const std::string svg = std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24"><g fill="none" stroke="black" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round">)") + g.drawing + "</g></svg>";
            ui::Icon::registerGlyph(std::string("launchpad-nav-") + g.name, svg);
        }
        return true;
    }();
    (void)registered;
}

LaunchpadCategoryPicker::LaunchpadCategoryPicker()
{
    m_icon = addChild<ui::Icon>(std::string(), 18);
    m_label = addChild<ui::Label>();
    m_label->setElide(ui::Label::Elide::Right);
    m_arrow = addChild<ui::Icon>("chevron-down", 12);
    onClicked = [this] { open(false); };
}

LaunchpadCategoryPicker::~LaunchpadCategoryPicker() = default;

void LaunchpadCategoryPicker::setItems(std::vector<std::string> names, std::vector<std::string> glyphs)
{
    if (m_names == names && m_glyphs == glyphs)
        return;
    closeMenu();
    m_names = std::move(names);
    m_glyphs = std::move(glyphs);
    setCurrentIndex(0);
}

void LaunchpadCategoryPicker::setCurrentIndex(int index)
{
    m_index = m_names.empty() ? -1 : std::clamp(index, 0, int(m_names.size()) - 1);
    m_label->setText(m_index < 0 ? std::string() : m_names[size_t(m_index)]);
    m_icon->setIconName(m_index < 0 ? std::string() : m_glyphs[size_t(m_index)]);
}

bool LaunchpadCategoryPicker::isMenuOpen() const { return m_menu && m_menu->isOpen(); }

void LaunchpadCategoryPicker::closeMenu()
{
    if (isMenuOpen())
        m_menu->close();
}

void LaunchpadCategoryPicker::open(bool keyboard)
{
    if (isMenuOpen()) {
        closeMenu();
        return;
    }
    if (!window() || m_names.empty())
        return;
    m_menu = std::make_unique<ui::Menu>();
    m_menu->setDropDown(true);
    for (size_t i = 0; i < m_names.size(); ++i) {
        const auto row = m_menu->addItem(m_names[i], [this, i] {
            if (onActivated)
                onActivated(int(i));
        });
        m_menu->setItemGlyph(row, m_glyphs[i]);
        m_menu->setItemChecked(row, int(i) == m_index);
    }
    m_menu->setMinimumWidth(geometry().width);
    m_menu->popupFor(this, 3, {}, keyboard);
}

bool LaunchpadCategoryPicker::keyPress(const ui::KeyEvent &e)
{
    if (e.modifiers == ui::NoModifier) {
        switch (e.key) {
        case ui::key::Up: case ui::key::Down: case ui::key::Space:
        case ui::key::Return: case ui::key::KeypadEnter: case ui::key::F4:
            open(true);
            return true;
        default: break;
        }
    }
    return ui::Button::keyPress(e);
}

void LaunchpadCategoryPicker::layout()
{
    const auto r = localRect();
    m_icon->setGeometry({7, std::round((r.height - 18) / 2), 18, 18});
    m_arrow->setGeometry({r.width-19, std::round((r.height - 12) / 2), 12, 12});
    const double h = std::min(r.height, std::ceil(m_label->sizeHint().height));
    m_label->setGeometry({31, std::round((r.height-h) / 2), std::max(0., r.width-53), h});
}

void LaunchpadCategoryPicker::paint(ui::Painter &p)
{
    const auto &theme = ui::Theme::current();
    p.fillRoundedRect(localRect(), 7, theme.text.withAlpha(0.07));
    if (hasFocus())
        p.strokeRoundedRect(localRect().adjusted(0.5, 0.5, -0.5, -0.5), 7, theme.highlight);
}

} // namespace cutefish::shell
