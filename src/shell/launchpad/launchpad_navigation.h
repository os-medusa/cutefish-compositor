// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "ui/button.h"

namespace cutefish::ui {
class Icon;
class Label;
class Menu;
}

namespace cutefish::shell {

void registerLaunchpadGlyphs();

// A native dropdown menu using glyph roles, so the compact and wide
// navigation share the same theme-tinted symbols, even without an icon pack.
class LaunchpadCategoryPicker final : public ui::Button
{
public:
    LaunchpadCategoryPicker();
    ~LaunchpadCategoryPicker() override;
    void setItems(std::vector<std::string> names, std::vector<std::string> glyphs);
    void setCurrentIndex(int index);
    int currentIndex() const { return m_index; }
    const std::vector<std::string> &items() const { return m_names; }
    bool isMenuOpen() const;
    void closeMenu();
    std::function<void(int)> onActivated;
protected:
    void layout() override;
    void paint(ui::Painter &painter) override;
    bool keyPress(const ui::KeyEvent &event) override;
private:
    void open(bool keyboard);
    int m_index = -1;
    std::vector<std::string> m_names, m_glyphs;
    ui::Icon *m_icon, *m_arrow;
    ui::Label *m_label;
    std::unique_ptr<ui::Menu> m_menu;
};

} // namespace cutefish::shell
