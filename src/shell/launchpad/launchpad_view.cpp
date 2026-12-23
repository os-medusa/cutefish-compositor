// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/launchpad/launchpad_view.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

#include "base/i18n.h"
#include "base/strings.h"
#include "shell/launchpad/launchpad_category.h"
#include "render/renderer.h"
#include "core/main_loop.h"
#include "shell/common/application_badges.h"
#include "shell/common/file_theme_icon.h"
#include "shell/launchpad/launchpad.h"
#include "shell/launchpad/launchpad_cell.h"
#include "shell/launchpad/launchpad_folder_view.h"
#include "shell/launchpad/launchpad_page_indicator.h"
#include "shell/launchpad/launchpad_search_field.h"
#include "shell/launchpad/launchpad_wallpaper.h"
#include "ui/application.h"
#include "ui/button.h"
#include "shell/launchpad/launchpad_navigation.h"
#include "ui/list_view.h"
#include "ui/drag.h"
#include "ui/icon.h"
#include "ui/keys.h"
#include "ui/label.h"
#include "ui/menu.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window.h"

namespace cutefish::shell {

using Clock = std::chrono::steady_clock;
using cutefish::i18n::tr;

static ui::RectF asViewRect(const base::Rect &r)
{
    return {double(r.x()), double(r.y()), double(r.width()), double(r.height())};
}

class CategoryRow final : public ui::Button
{
public:
    std::function<bool(uint32_t)> onNavigate;

    CategoryRow()
    {
        setTracksHover(true);
        m_icon = addChild<ui::Icon>(std::string(), 20);
        m_label = addChild<ui::Label>();
        m_label->setFontSize(13);
        m_label->setElide(ui::Label::Elide::Right);
    }
    void bind(const LaunchpadCategory &category, bool selected)
    {
        setName(std::string("launchpad-category:") + category.id);
        m_icon->setIconName(category.glyph);
        const auto &theme = ui::Theme::current();
        if (selected) {
            // Keep the selected ink distinct without relying on a saturated
            // accent alone for contrast against the highlighted row.
            auto mix = [](int a, int b) { return uint8_t((3*a + 2*b) / 5); };
            m_icon->setColor(ui::Color {mix(theme.text.r, theme.highlight.r), mix(theme.text.g, theme.highlight.g),
                                        mix(theme.text.b, theme.highlight.b), 255});
        } else {
            m_icon->setColor(std::nullopt);
        }
        m_label->setText(tr(category.label));
        m_label->setWeight(selected ? 600 : 400);
        m_selected = selected;
        requestPaint();
    }
protected:
    void layout() override
    {
        const auto r = localRect();
        m_icon->setGeometry({10, (r.height - 20) / 2, 20, 20});
        const double line = std::min(r.height, std::ceil(m_label->sizeHint().height));
        m_label->setGeometry({39, std::round((r.height - line) / 2), std::max(0., r.width - 46), line});
    }
    bool keyPress(const ui::KeyEvent &event) override
    {
        // Scrolling the list may recycle and rebind this row during navigation.
        const auto navigate = onNavigate;
        if (event.modifiers == ui::NoModifier && navigate && navigate(event.key))
            return true;
        return ui::Button::keyPress(event);
    }
    void hoverChanged() override { requestPaint(); }
    void paint(ui::Painter &painter) override
    {
        const auto accent = ui::Theme::current().highlight;
        if (m_selected || hasFocus() || isHovered())
            painter.fillRoundedRect(localRect(), 7, accent.withAlpha(m_selected ? 0.20 : 0.11));
        if (m_selected)
            painter.fillRoundedRect({2, (localRect().height - 14) / 2, 3, 14}, 1.5, accent);
        if (hasFocus())
            painter.strokeRoundedRect(localRect().adjusted(0.5, 0.5, -0.5, -0.5), 7, accent);
    }
private:
    bool m_selected = false;
    ui::Icon *m_icon;
    ui::Label *m_label;
};

class EmptyFavorites final : public ui::View
{
public:
    EmptyFavorites()
    {
        setName("launchpad-favorites-empty");
        m_star = addChild<ui::Icon>(kLaunchpadFavorites.glyph, 28);
        m_star->setOpacity(0.6);
        m_title = addChild<ui::Label>();
        m_title->setWeight(600);
        m_title->setFontSize(16);
        m_hint = addChild<ui::Label>();
        m_hint->setFontSize(13);
        m_hint->setOpacity(0.78);
        m_title->setWrap(true);
        m_hint->setWrap(true);
        m_title->setTextAlignment(ui::Label::TextAlignment::Center);
        m_hint->setTextAlignment(ui::Label::TextAlignment::Center);
        retranslate();
    }

    void retranslate()
    {
        m_title->setText(tr("No favorites yet"));
        m_hint->setText(tr("Right-click an app and choose “Add to Favorites”."));
        requestLayout();
    }
protected:
    void layout() override
    {
        const auto r = localRect();
        const double w = std::min(340.0, std::max(1.0, r.width - 16));
        const double title = std::ceil(m_title->heightForWidth(w));
        const double hint = std::ceil(m_hint->heightForWidth(w));
        const bool star = r.height >= title + hint + 60;
        const double h = (star ? 39 : 0) + title + 5 + hint;
        const double x = std::round((r.width - w) / 2);
        double y = std::max(0., std::round((r.height - h) / 2));
        m_star->setVisible(star);
        m_star->setGeometry({std::round((r.width - 28) / 2), y, 28, 28});
        if (star)
            y += 39;
        m_title->setGeometry({x, y, w, title});
        m_hint->setGeometry({x, y + title + 5, w, hint});
    }
private:
    ui::Icon *m_star;
    ui::Label *m_title, *m_hint;
};

static constexpr std::chrono::milliseconds kSlideDuration {300};
static constexpr std::chrono::milliseconds kSettleDuration {270};
static constexpr double kFlickThreshold = 10;
static constexpr double kFlickVelocity = 400;

static int jsRound(double value)
{
    return int(std::floor(value + 0.5));
}

// A half pixel rounds up and to the left.
static double centred(double start, double extent, double size)
{
    return start + jsRound(extent / 2 - jsRound(size / 2));
}

static int64_t badgeCount(const ApplicationBadges &badges, const LaunchpadModel &model, const std::string &id)
{
    if (!LaunchpadItem::isFolderId(id))
        return badges.count(id);
    int64_t count = 0;
    if (const LaunchpadItem *folder = model.item(id)) {
        for (const LaunchpadItem &child : folder->children)
            count += badges.count(child.id);
    }
    return count;
}

static std::string newFolderName(const LaunchpadModel &model)
{
    std::set<std::string> names;
    for (const LaunchpadItem &item : model.allItems()) {
        if (item.isFolder())
            names.insert(item.name);
    }
    const std::string base = tr("New Folder");
    std::string name = base;
    for (int number = 2; names.count(name); ++number)
        name = base + ' ' + std::to_string(number);
    return name;
}

class LaunchpadView::Page final : public ui::View
{
public:
    Page() { setName("launchpad-page"); }
};

class LaunchpadView::Pages final : public ui::View
{
public:
    explicit Pages(LaunchpadView *view)
        : m_view(view)
    {
        setName("launchpad-pages");
    }

    bool acceptsPointer() const override { return true; }

protected:
    void pointerPress(const ui::PointerEvent &event) override
    {
        if (event.button == ui::MouseButton::Left)
            m_view->backgroundPressed(mapToWindow(event.position));
    }
    void pointerMove(const ui::PointerEvent &event) override
    {
        m_view->backgroundMoved(mapToWindow(event.position));
    }
    void pointerRelease(const ui::PointerEvent &event) override
    {
        if (event.button == ui::MouseButton::Left)
            m_view->backgroundReleased(mapToWindow(event.position));
    }

private:
    LaunchpadView *m_view;
};

LaunchpadView::LaunchpadView(Launchpad &launchpad, LaunchpadWallpaper &wallpaper, ApplicationBadges &badges)
    : m_launchpad(launchpad)
    , m_badges(badges)
    , m_wheelReset(core::mainLoop())
    , m_searchTimer(core::mainLoop())
    , m_reorderTimer(core::mainLoop())
    , m_reorderAnimation(core::mainLoop())
    , m_edgeTimer(core::mainLoop())
    , m_preloadTimer(core::mainLoop())
{
    setName("launchpad");
    registerLaunchpadGlyphs();
    m_pagesView = addChild<Pages>(this);
    setClipsChildren(true);
    setChildClipRadius(LaunchpadMetrics::kPanelRadius);
    m_pagesView->setClipsChildren(true);
    m_favoritesTab = addChild<CategoryRow>();
    m_favoritesTab->onClicked = [this] { selectCategory("Favorites"); };
    m_favoritesTab->onNavigate = [this](uint32_t key) {
        if (key == ui::key::Down && !m_categories.empty()) {
            selectCategory(m_categories.front()->id);
            m_categoriesList->scrollToRow(0);
            if (auto *row = m_categoriesList->itemForRow(0))
                row->setFocus();
            return true;
        }
        if (key == ui::key::Right) {
            selectCategory("Favorites");
            if (m_launchpad.applications().count())
                setSelectedIndex(0);
            return true;
        }
        return false;
    };
    m_categoriesList = addChild<ui::ListView>();
    m_categoriesList->setName("launchpad-categories");
    m_categoriesList->setRowHeight(34);
    m_categoriesList->createItem = [] { return std::make_unique<CategoryRow>(); };
    m_categoriesList->bindItem = [this](ui::View *view, size_t row) {
        auto *button = static_cast<CategoryRow *>(view);
        const auto *group = m_categories.at(row);
        const auto &selected = m_launchpad.applications().category();
        button->bind(*group, isSearching() ? std::string_view(group->id) == "All" : selected == group->id);
        button->onClicked = [this, group] { selectCategory(group->id); };
        button->onNavigate = [this, row](uint32_t key) {
            const size_t last = m_categories.size() - 1;
            size_t next = row;
            switch (key) {
            case ui::key::Up:
                if (row == 0) {
                    selectCategory("Favorites");
                    m_favoritesTab->setFocus();
                    return true;
                }
                next = row - 1;
                break;
            case ui::key::Down: next = std::min(last, row + 1); break;
            case ui::key::Home: next = 0; break;
            case ui::key::End: next = last; break;
            case ui::key::Right:
                setFocus();
                if (m_launchpad.applications().count() > 0)
                    setSelectedIndex(std::max(0, currentPage()) * m_metrics.pageCount);
                return true;
            default: return false;
            }
            selectCategory(m_categories[next]->id);
            m_categoriesList->scrollToRow(next);
            if (auto *button = m_categoriesList->itemForRow(next))
                button->setFocus();
            return true;
        };
    };
    m_categoryPicker = addChild<LaunchpadCategoryPicker>();
    m_categoryPicker->setName("launchpad-category-picker");
    m_categoryPicker->onActivated = [this](int i) {
        if (i == 0)
            selectCategory("Favorites");
        else if (i > 0 && size_t(i - 1) < m_categories.size())
            selectCategory(m_categories[size_t(i - 1)]->id);
    };
    auto title = [this](const char *name, const std::string &text) {
        auto *label = addChild<ui::Label>(text);
        label->setName(name);
        label->setWeight(600);
        label->setFontSize(15);
        label->setElide(ui::Label::Elide::Right);
        return label;
    };
    m_categoriesTitle = title("launchpad-categories-title", tr("Categories"));
    m_gridTitle = title("launchpad-grid-title", tr("My apps"));
    m_search = addChild<LaunchpadSearchField>();
    m_emptyFavorites = addChild<EmptyFavorites>();
    m_emptyFavorites->setVisible(false);
    m_notFound = addChild<ui::Label>(tr("Not found"));
    m_notFound->setVisible(false);
    m_indicator = addChild<LaunchpadPageIndicator>();
    m_indicator->useThemeInk();
    m_indicator->onPick = [this](int page) { goToPage(page); };
    // Above everything else.
    m_folder = addChild<LaunchpadFolderView>(this, m_launchpad.applications(), m_badges, wallpaper);

    m_wheelReset.setSingleShot(true);
    m_wheelReset.setInterval(std::chrono::milliseconds(250));
    m_wheelReset.onTimeout = [this] { m_wheelAccumulated = 0; };
    m_searchTimer.setSingleShot(true);
    m_searchTimer.setInterval(std::chrono::milliseconds(150));
    m_searchTimer.onTimeout = [this] { applySearch(m_search->text()); };
    m_reorderTimer.setSingleShot(true);
    m_reorderTimer.setInterval(std::chrono::milliseconds(450));
    m_reorderTimer.onTimeout = [this] {
        if (m_hoveredId.empty() || !m_reorderPending)
            return;
        if (settling()) {
            m_reorderTimer.start();
            return;
        }
        m_reorderPending = false;
        if (m_folder->isOpen()) {
            if (const LaunchpadCell *hovered = m_folder->cell(m_hoveredId))
                requestMove(hovered->index());
            return;
        }
        const LaunchpadCell *hovered = cell(m_hoveredId);
        if (hovered)
            requestMove(hovered->page() * m_metrics.pageCount + hovered->index());
    };
    m_reorderAnimation.setSingleShot(true);
    m_reorderAnimation.setInterval(std::chrono::milliseconds(400));
    m_edgeTimer.setInterval(std::chrono::milliseconds(600));
    m_edgeTimer.onTimeout = [this] {
        if (m_folder->isOpen())
            m_folder->goToPage(m_folder->currentPage() + m_edge);
        else if (m_edge < 0)
            scrollPreviousPage();
        else if (m_edge > 0)
            scrollNextPage();
    };

    m_preloadTimer.setSingleShot(true);
    m_preloadTimer.setInterval(std::chrono::milliseconds(0));
    m_preloadTimer.onTimeout = [this] { preloadIcons(); };

    m_search->onTextChanged = [this] { searchTextChanged(); };
    m_search->onKey = [this](uint32_t key) { return searchKey(key); };

    LaunchpadModel &model = m_launchpad.applications();
    m_subscriptions.push_back(model.catalogChanged.connect([this] { syncCategories(); }));
    syncCategories();
    const auto changed = [this] { syncCells(); };
    m_subscriptions.push_back(model.rowsInserted.connect([changed](int, int) { changed(); }));
    m_subscriptions.push_back(model.rowsRemoved.connect([changed](int, int) { changed(); }));
    m_subscriptions.push_back(model.rowMoved.connect([changed](int, int) { changed(); }));
    m_subscriptions.push_back(model.dataChanged.connect([changed](int, int) { changed(); }));
    m_subscriptions.push_back(model.modelReset.connect(changed));
    m_subscriptions.push_back(ui::Theme::changed().connect([this] {
        updateBackdrop();
        updateCategorySelection();
        requestPaint();
    }));
    m_subscriptions.push_back(m_badges.changed.connect([this] {
        for (const auto &[id, cell] : m_cells)
            cell->setCount(badgeCount(m_badges, m_launchpad.applications(), id));
        m_folder->sync();
    }));
    m_subscriptions.push_back(ui::Application::instance()->languageChanged.connect([this] { retranslate(); }));
}

LaunchpadView::~LaunchpadView()
{
    *m_alive = false;
    m_subscriptions.clear();
    m_menu.reset();
    m_scroller.reset();
}

LaunchpadMetrics LaunchpadView::computeMetrics() const
{
    return LaunchpadMetrics::compute({int(std::lround(geometry().width)), int(std::lround(geometry().height))});
}

void LaunchpadView::setShown(bool shown)
{
    if (shown == m_shown)
        return;
    m_shown = shown;
    m_search->setAnimated(shown);
    if (shown) {
        preloadIcons();
        setFocus();
        return;
    }
    // Reset while hidden, synchronously: a hidden window renders no frames,
    // so anything deferred would play on the next show.
    if (m_menu)
        m_menu->close();
    m_categoryPicker->closeMenu();
    stopSwipe();
    m_slide.finish();
    m_searchTimer.stop();
    m_search->setText({});
    applySearch({});
    if (m_launchpad.applications().category() != "All")
        selectCategory("All");
    setSelectedIndex(-1);
    m_backgroundPressed = false;
    m_flicking = false;
    endDrag();
    m_folder->close();
    for (const auto &[id, cell] : m_cells)
        cell->finishMove();
    setFocus();
}

bool LaunchpadView::acceptsFocus() const
{
    return !m_search->hasFieldFocus();
}

bool LaunchpadView::isSearching() const
{
    return !base::strings::trimmed(m_search->text()).empty();
}

LaunchpadCell *LaunchpadView::cell(const std::string &id) const
{
    const auto it = m_cells.find(id);
    return it != m_cells.end() ? it->second : nullptr;
}

LaunchpadCell *LaunchpadView::anyCell(const std::string &id) const
{
    if (LaunchpadCell *cell = this->cell(id))
        return cell;
    return m_folder->cell(id);
}

LaunchpadCell *LaunchpadView::cellAt(int row) const
{
    const auto &rows = m_launchpad.applications().rows();
    if (row < 0 || row >= int(rows.size()))
        return nullptr;
    return cell(rows[size_t(row)].id);
}

ui::RectF LaunchpadView::cellRect(int row) const
{
    if (row < 0)
        return {};
    const base::Rect rect = m_metrics.cellRect(row % m_metrics.pageCount);
    const double offset = pageX(row / m_metrics.pageCount) - m_contentX;
    return {rect.x() + offset, double(rect.y()), double(rect.width()), double(rect.height())};
}

ui::Menu *LaunchpadView::menu() const
{
    return m_menu.get();
}

bool LaunchpadView::isMenuOpen() const
{
    return (m_menu && m_menu->isOpen()) || m_categoryPicker->isMenuOpen();
}

std::vector<ui::PointF> LaunchpadView::indicatorDots() const
{
    std::vector<ui::PointF> dots;
    const ui::RectF bounds = m_indicator->geometry();
    for (int i = 0; i < pageTotal(); ++i) {
        const ui::RectF dot = m_indicator->dotRect(i);
        dots.push_back({bounds.x + dot.x + dot.width / 2, bounds.y + dot.y + dot.height / 2});
    }
    return dots;
}

bool LaunchpadView::isNotFoundVisible() const
{
    return m_notFound->isVisible();
}

void LaunchpadView::layout()
{
    const LaunchpadMetrics metrics = computeMetrics();
    const bool changed = !(metrics == m_metrics);
    m_metrics = metrics;
    m_pagesView->setGeometry(asViewRect(metrics.gridArea));
    const auto &side = metrics.sidebar;
    const bool compact = side.width() == 0;
    const auto header = asViewRect(metrics.gridHeader);
    m_categoryPicker->setVisible(compact);
    const double pickerWidth = std::min(190.0, compact && isSearching() ? header.width * 0.47 : header.width);
    m_categoryPicker->setGeometry({header.x, header.y, pickerWidth, header.height});
    m_gridTitle->setVisible(!compact || isSearching());
    m_gridTitle->setGeometry(compact ? header.adjusted(pickerWidth + 8, 0, 0, 0) : header);
    m_favoritesTab->setVisible(!compact);
    m_categoriesTitle->setVisible(!compact);
    m_categoriesList->setVisible(!compact);
    constexpr int tabHeight = 35, separatorSpace = 13;
    const int titleY = side.y() + tabHeight + separatorSpace;
    const int listY = titleY + metrics.gridHeader.height();
    m_favoritesTab->setGeometry({double(side.x()), double(side.y()), double(side.width()), tabHeight});
    m_categoriesTitle->setGeometry({double(side.x() + 4), double(titleY), double(std::max(0, side.width() - 4)),
                                    double(metrics.gridHeader.height())});
    m_categoriesList->setGeometry(asViewRect(side.adjusted(0, listY - side.y(), 0, 0)));
    m_emptyFavorites->setGeometry(asViewRect(metrics.gridArea));

    const base::Rect row = m_metrics.searchRow;
    m_search->setMetrics(m_metrics);
    m_search->setGeometry({centred(row.x(), row.width(), m_metrics.searchFieldWidth),
                           centred(row.y(), row.height(), m_metrics.searchFieldHeight),
                           double(m_metrics.searchFieldWidth), double(m_metrics.searchFieldHeight)});

    m_notFound->setFontSize(m_metrics.notFoundPixelSize);
    const ui::SizeF notFound = m_notFound->sizeHint();
    const base::Rect grid = m_metrics.gridArea;
    m_notFound->setGeometry({centred(grid.x(), grid.width(), notFound.width),
                             centred(grid.y(), grid.height(), notFound.height),
                             notFound.width, notFound.height});

    if (changed)
        syncCells();
    else
        placePages();
    m_folder->setGeometry(localRect());
    m_folder->setMetrics(m_metrics);

    m_indicator->setDotSize(m_metrics.indicatorDotSize);
    const ui::SizeF indicator = m_indicator->implicitSize();
    const base::Rect dots = m_metrics.indicatorRow;
    m_indicator->setGeometry({centred(dots.x(), dots.width(), indicator.width),
                              centred(dots.y(), dots.height(), indicator.height),
                              indicator.width, indicator.height});
}

void LaunchpadView::paint(ui::Painter &painter)
{
    const auto &theme = ui::Theme::current();
    const auto r = localRect();
    const int radius = LaunchpadMetrics::kPanelRadius;
    const bool opaque = render::opaqueBackdrop().has_value();
    painter.fillRoundedRect(r, radius, theme.background.withAlpha(opaque ? 1.0 : 0.95));
    painter.strokeRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), radius, theme.text.withAlpha(0.14));
    if (m_metrics.sidebar.width() > 0) {
        const auto &side = m_metrics.sidebar;
        const double separatorY = m_favoritesTab->geometry().bottom() + 6;
        painter.fillRect({double(side.x() + 5), separatorY, double(std::max(0, side.width() - 10)), 1.},
                         theme.text.withAlpha(0.13));
        painter.fillRect({double(side.right() + 7), double(side.y() + 6), 1., double(std::max(0, side.height() - 6))},
                         theme.text.withAlpha(0.13));
    }
}

void LaunchpadView::updateBackdrop()
{
    const ui::Color backdrop = ui::Theme::current().background;
    for (const auto &[id, cell] : m_cells)
        cell->setBackdrop(backdrop);
}

void LaunchpadView::retranslate()
{
    if (m_menu)
        m_menu->close();
    m_categoriesTitle->setText(tr("Categories"));
    m_emptyFavorites->retranslate();
    syncCategories();
    m_search->retranslate();
    m_notFound->setText(tr("Not found"));
    requestLayout();
}

void LaunchpadView::syncCategories()
{
    const auto &available = m_launchpad.applications().availableCategories();
    std::vector<std::string> names {tr(kLaunchpadFavorites.label)};
    std::vector<std::string> glyphs {kLaunchpadFavorites.glyph};
    m_categories.clear();
    for (const auto &group : kLaunchpadCategories) {
        if (!available.count(group.id))
            continue;
        m_categories.push_back(&group);
        names.push_back(tr(group.label));
        glyphs.emplace_back(group.glyph);
    }
    m_categoryPicker->setItems(std::move(names), std::move(glyphs));
    m_categoriesList->setRowCount(m_categories.size());
    updateCategorySelection();
}

void LaunchpadView::updateCategorySelection()
{
    const auto &selected = m_launchpad.applications().category();
    const std::string displayId = isSearching() ? "All" : selected;
    m_favoritesTab->bind(kLaunchpadFavorites, displayId == "Favorites");
    if (displayId == "Favorites") {
        m_categoryPicker->setCurrentIndex(0);
        m_gridTitle->setText(tr(kLaunchpadFavorites.label));
    }
    for (size_t i = 0; i < m_categories.size(); ++i) {
        const auto &group = *m_categories[i];
        if (displayId != group.id)
            continue;
        m_categoryPicker->setCurrentIndex(int(i) + 1);
        m_gridTitle->setText(isSearching() ? tr("Search results")
                                          : selected == "All" ? tr("My apps") : tr(group.label));
        break;
    }
    m_categoriesList->reload();
    updateEmptyState();
}

void LaunchpadView::updateEmptyState()
{
    const auto &model = m_launchpad.applications();
    const bool none = model.count() == 0;
    m_emptyFavorites->setVisible(none && !isSearching() && model.category() == "Favorites");
    m_notFound->setVisible(none && isSearching());
}

void LaunchpadView::selectCategory(const std::string &id)
{
    auto &model = m_launchpad.applications();
    closeFolder();
    m_searchTimer.stop();
    m_search->setText({});
    if (id != model.category()) {
        if (model.category() == "All")
            m_homePage = std::max(0, currentPage());
        stopSwipe();
        m_slide.finish();
        model.setCategory(id);
        jumpToPage(model.category() == "All" ? m_homePage : 0);
        setSelectedIndex(-1);
    }
    updateCategorySelection();
    setFocus();
}

void LaunchpadView::syncCells()
{
    m_preloadTimer.start();
    if (geometry().width <= 0 || geometry().height <= 0)
        return;
    const LaunchpadModel &model = m_launchpad.applications();
    const auto &rows = model.rows();
    const bool animate = animatesReorder();

    const int total = rows.empty() ? 0 : m_metrics.pagesFor(int(rows.size()));
    while (int(m_pages.size()) < total) {
        Page *page = m_pagesView->addChild<Page>();
        page->setGeometry(localRect());
        m_pages.push_back(page);
    }

    std::set<std::string> present;
    const ui::Color backdrop = ui::Theme::current().background;
    for (size_t row = 0; row < rows.size(); ++row) {
        const LaunchpadItem &item = rows[row];
        present.insert(item.id);
        const int pageIndex = int(row) / m_metrics.pageCount;
        const int index = int(row) % m_metrics.pageCount;
        Page *page = m_pages[size_t(pageIndex)];
        LaunchpadCell *cell = this->cell(item.id);
        bool samePage = false;
        if (!cell) {
            cell = page->addChild<LaunchpadCell>(this, item.id);
            m_cells[item.id] = cell;
        } else if (cell->parent() != page) {
            cell->finishMove();
            std::unique_ptr<ui::View> moved = cell->parent()->takeChild(cell);
            page->addChild(std::move(moved));
        } else {
            samePage = cell->isVisible();
        }
        cell->setVisible(true);
        cell->setItem(item);
        cell->setCount(badgeCount(m_badges, model, item.id));
        cell->setMetrics(m_metrics);
        cell->setBackdrop(backdrop);
        cell->setSlot(pageIndex, index);
        cell->setDragging(item.id == m_draggedId);
        const base::Rect rect = m_metrics.cellRect(index);
        cell->moveTo({double(rect.x()), double(rect.y())}, animate && samePage);
    }

    // Cells of applications gone are destroyed on the next turn: one may be
    // handling the press that removed it.
    std::set<std::string> all;
    for (const LaunchpadItem &item : model.allItems())
        all.insert(item.id);
    for (auto it = m_cells.begin(); it != m_cells.end();) {
        if (present.count(it->first)) {
            ++it;
            continue;
        }
        LaunchpadCell *cell = it->second;
        if (all.count(it->first)) {
            cell->setVisible(false);
            ++it;
            continue;
        }
        retire(cell->parent()->takeChild(cell));
        it = m_cells.erase(it);
    }

    while (int(m_pages.size()) > total) {
        Page *page = m_pages.back();
        m_pages.pop_back();
        for (const auto &[id, cell] : m_cells) {
            if (cell->parent() == page && !m_pages.empty())
                m_pages.front()->addChild(page->takeChild(cell));
        }
        if (m_pages.empty()) {
            for (const auto &[id, cell] : m_cells) {
                if (cell->parent() == page)
                    m_pagesView->addChild(page->takeChild(cell));
            }
        }
        retire(m_pagesView->takeChild(page));
    }
    for (const auto &[id, cell] : m_cells) {
        if (cell->parent() == m_pagesView && !m_pages.empty())
            m_pages.front()->addChild(m_pagesView->takeChild(cell));
    }

    syncPages();
    if (m_selectedIndex >= int(rows.size()))
        setSelectedIndex(int(rows.size()) - 1);
    else
        updateSelection();
    updateEmptyState();
    m_folder->sync();
    requestPaint();
}

bool LaunchpadView::animatesReorder() const
{
    return m_shown && (!m_draggedId.empty() || m_reorderAnimation.isActive());
}

void LaunchpadView::syncPages()
{
    // An explicit -1 marks the index as cleared, so the view never picks
    // page 0 on its own.
    if (pageTotal() > 0 && m_currentPage < 0) {
        m_currentPage = 0;
        setContentX(pageX(0));
    } else {
        clampCurrentPage();
    }
    if (pageTotal() == 0)
        m_currentPage = -1;
    m_indicator->setDotSize(m_metrics.indicatorDotSize);
    m_indicator->setDots(pageTotal(), m_currentPage, m_shown);
    const ui::SizeF size = m_indicator->implicitSize();
    const base::Rect dots = m_metrics.indicatorRow;
    m_indicator->setGeometry({centred(dots.x(), dots.width(), size.width),
                              centred(dots.y(), dots.height(), size.height), size.width,
                              size.height});
    placePages();
}

void LaunchpadView::clampCurrentPage()
{
    if (pageTotal() == 0 || m_currentPage < pageTotal())
        return;
    m_slide.stop();
    m_currentPage = pageTotal() - 1;
    setContentX(pageX(m_currentPage));
}

double LaunchpadView::pageX(int page) const
{
    return page * geometry().width;
}

int LaunchpadView::nearestPage() const
{
    const double width = geometry().width;
    if (width <= 0 || pageTotal() == 0)
        return 0;
    return std::clamp(int(std::lround(m_contentX / width)), 0, pageTotal() - 1);
}

void LaunchpadView::setContentX(double x)
{
    if (x == m_contentX)
        return;
    m_contentX = x;
    placePages();
}

void LaunchpadView::placePages()
{
    const double width = geometry().width;
    for (size_t i = 0; i < m_pages.size(); ++i) {
        Page *page = m_pages[i];
        page->setGeometry({double(-m_metrics.gridArea.x()), double(-m_metrics.gridArea.y()),
                           geometry().width, geometry().height});
        const double offset = std::round((pageX(int(i)) - m_contentX) * 64) / 64;
        page->setVisible(std::abs(offset) < width);
        page->setTransform({{offset, 0}, 1});
    }
}

void LaunchpadView::startSettle(std::chrono::milliseconds duration)
{
    m_settleUntil = Clock::now() + duration;
}

bool LaunchpadView::settling() const
{
    return m_swiping || Clock::now() < m_settleUntil;
}

void LaunchpadView::slideTo(int page)
{
    m_slide.start(m_shown ? window() : nullptr, m_contentX, pageX(page), kSlideDuration, easing::inOutQuad,
                  [this](double x) { setContentX(x); });
}

void LaunchpadView::goToPage(int page)
{
    stopSwipe();
    if (page < 0 || page >= pageTotal() || page == m_currentPage)
        return;
    m_currentPage = page;
    m_indicator->setDots(pageTotal(), m_currentPage, m_shown);
    startSettle(kSlideDuration);
    slideTo(page);
}

void LaunchpadView::scrollNextPage()
{
    goToPage(std::max(0, m_currentPage) + 1);
}

void LaunchpadView::scrollPreviousPage()
{
    goToPage(std::max(0, m_currentPage) - 1);
}

void LaunchpadView::jumpToPage(int page)
{
    stopSwipe();
    if (pageTotal() == 0)
        return;
    m_slide.stop();
    m_currentPage = std::clamp(page, 0, pageTotal() - 1);
    setContentX(pageX(m_currentPage));
    m_indicator->setDots(pageTotal(), m_currentPage, m_shown);
}

void LaunchpadView::stopSwipe()
{
    if (m_scroller)
        m_scroller->cancel(false);
    if (m_swiping)
        settleSwipe(nearestPage());
}

void LaunchpadView::settleSwipe(int page)
{
    m_slide.stop();
    setContentX(pageX(page));
    m_currentPage = pageTotal() > 0 ? page : -1;
    m_swiping = false;
    m_indicator->setDots(pageTotal(), m_currentPage, m_shown);
}

ui::Scroller::Axis LaunchpadView::horizontalAxis() const
{
    const double width = geometry().width;
    return {0, std::max(0, pageTotal() - 1) * width, width, pageTotal() > 0};
}

ui::Scroller::Axis LaunchpadView::verticalAxis() const
{
    return {};
}

ui::PointF LaunchpadView::position() const
{
    return {m_contentX, 0};
}

void LaunchpadView::applyPosition(ui::PointF position)
{
    setContentX(position.x);
}

void LaunchpadView::movingChanged(bool moving)
{
    if (moving) {
        m_slide.stop();
        m_swiping = true;
    } else if (m_swiping) {
        settleSwipe(nearestPage());
    }
}

void LaunchpadView::setSelectedIndex(int index)
{
    if (index == m_selectedIndex)
        return;
    m_selectedIndex = index;
    updateSelection();
}

void LaunchpadView::updateSelection()
{
    const auto &rows = m_launchpad.applications().rows();
    const std::string selected = m_selectedIndex >= 0 && m_selectedIndex < int(rows.size())
            ? rows[size_t(m_selectedIndex)].id
            : std::string();
    for (const auto &[id, cell] : m_cells)
        cell->setSelected(id == selected);
}

void LaunchpadView::moveSelection(LaunchpadDirection direction)
{
    if (m_folder->isOpen()) {
        m_folder->moveSelection(direction);
        return;
    }
    const int total = m_launchpad.applications().count();
    const int next = moveLaunchpadSelection(m_selectedIndex, m_currentPage, total, m_metrics.columns,
                                            m_metrics.pageCount, direction);
    if (next < 0)
        return;
    setSelectedIndex(next);
    goToPage(next / m_metrics.pageCount);
}

void LaunchpadView::launchSelected()
{
    flushSearch();
    if (m_folder->isOpen()) {
        m_folder->launchSelected();
        return;
    }
    LaunchpadModel &model = m_launchpad.applications();
    if (m_selectedIndex >= 0 && m_selectedIndex < model.count()
        && model.rows()[size_t(m_selectedIndex)].isFolder())
        openFolder(model.rows()[size_t(m_selectedIndex)].id);
    else if (m_selectedIndex >= 0)
        model.launchRow(m_selectedIndex);
    else if (isSearching() && model.count() > 0)
        model.launchRow(0);
}

void LaunchpadView::openFolder(const std::string &folder, bool editName)
{
    if (isSearching() || !m_launchpad.applications().item(folder))
        return;
    if (m_menu)
        m_menu->close();
    ui::RectF from;
    const auto &rows = m_launchpad.applications().rows();
    const auto row = std::find_if(rows.begin(), rows.end(),
                                  [&folder](const LaunchpadItem &item) { return item.id == folder; });
    if (const LaunchpadCell *cell = this->cell(folder); cell && row != rows.end()) {
        const ui::RectF slot = cellRect(int(row - rows.begin()));
        const ui::RectF icon = cell->iconRect();
        from = {slot.x + icon.x, slot.y + icon.y, icon.width, icon.height};
    }
    m_folder->open(folder, m_shown, from);
    if (editName)
        m_folder->editName();
    else
        setFocus();
}

void LaunchpadView::closeFolder()
{
    m_folder->close();
}

void LaunchpadView::applySearch(const std::string &input)
{
    const std::string text(base::strings::trimmed(input));
    if (!text.empty())
        closeFolder();
    if (!text.empty() && m_pageBeforeSearch < 0)
        m_pageBeforeSearch = std::max(0, m_currentPage);
    m_launchpad.applications().search(text);
    if (!text.empty()) {
        jumpToPage(0);
    } else if (m_pageBeforeSearch >= 0) {
        jumpToPage(m_pageBeforeSearch);
        m_pageBeforeSearch = -1;
    }
    setSelectedIndex(!text.empty() && m_launchpad.applications().count() > 0 ? 0 : -1);
    updateEmptyState();
}

void LaunchpadView::flushSearch()
{
    if (!m_searchTimer.isActive())
        return;
    m_searchTimer.stop();
    applySearch(m_search->text());
}

void LaunchpadView::searchTextChanged()
{
    updateCategorySelection();
    requestLayout();
    updateEmptyState();
    if (!isSearching()) {
        m_searchTimer.stop();
        applySearch({});
    } else {
        m_searchTimer.start();
    }
}

bool LaunchpadView::searchKey(uint32_t key)
{
    switch (key) {
    case ui::key::Escape:
        if (m_folder->isOpen())
            m_folder->dismiss();
        else
            m_launchpad.hide();
        return true;
    case ui::key::Up:
        flushSearch();
        moveSelection(LaunchpadDirection::Up);
        return true;
    case ui::key::Down:
        flushSearch();
        moveSelection(LaunchpadDirection::Down);
        return true;
    case ui::key::Left:
    case ui::key::Right:
        flushSearch();
        if (m_launchpad.applications().count() == 0)
            return false;
        moveSelection(key == ui::key::Left ? LaunchpadDirection::Left : LaunchpadDirection::Right);
        return true;
    case ui::key::Return:
    case ui::key::KeypadEnter:
        launchSelected();
        return true;
    default:
        return false;
    }
}

bool LaunchpadView::keyPress(const ui::KeyEvent &event)
{
    const uint32_t modifiers = event.modifiers & ~uint32_t(ui::ShiftModifier);
    if (m_folder->isOpen() && event.key == ui::key::Tab && modifiers == 0) {
        if (m_folder->nameField()->hasFocus())
            setFocus();
        else
            m_folder->editName();
        return true;
    }
    switch (event.key) {
    case ui::key::Escape:
        return searchKey(event.key);
    case ui::key::Left:
        moveSelection(LaunchpadDirection::Left);
        return true;
    case ui::key::Right:
        moveSelection(LaunchpadDirection::Right);
        return true;
    case ui::key::Up:
        moveSelection(LaunchpadDirection::Up);
        return true;
    case ui::key::Down:
        moveSelection(LaunchpadDirection::Down);
        return true;
    case ui::key::Return:
    case ui::key::KeypadEnter:
        launchSelected();
        return true;
    default:
        break;
    }
    // Use the text produced by the current layout, not Latin keysyms. A
    // printable UTF-8 sequence may begin with a Cyrillic or CJK character.
    const auto first = event.text.empty() ? 0 : static_cast<unsigned char>(event.text.front());
    if (modifiers == 0 && first >= 0x20 && first != 0x7f) {
        closeFolder();
        m_search->focusField();
        m_search->setText(event.text);
        return true;
    }
    return false;
}

bool LaunchpadView::scroll(const ui::ScrollEvent &event)
{
    if (event.precise || event.stop) {
        if (!m_scroller && window()) {
            m_scroller = std::make_unique<ui::Scroller>(window(), static_cast<ui::Scroller::Target *>(this));
            m_scroller->setPaged(true);
        }
        if (m_scroller && pageTotal() > 0)
            m_scroller->handleScroll(event);
        return true;
    }
    handleWheel(event);
    return true;
}

void LaunchpadView::handleWheel(const ui::ScrollEvent &event)
{
    const double delta = event.value120Y != 0 ? -event.value120Y : -event.value120X;
    if (delta == 0)
        return;
    m_wheelReset.start();
    if (settling()) {
        m_wheelAccumulated = 0;
        return;
    }
    if ((m_wheelAccumulated > 0) != (delta > 0))
        m_wheelAccumulated = 0;
    m_wheelAccumulated += delta;
    if (std::abs(m_wheelAccumulated) < 120)
        return;
    m_wheelAccumulated = 0;
    if (delta > 0)
        scrollPreviousPage();
    else
        scrollNextPage();
}

void LaunchpadView::backgroundPressed(ui::PointF position)
{
    m_backgroundPressed = true;
    m_flicking = false;
    m_pressPosition = position;
    m_pressContentX = m_contentX;
    m_flickSamples.clear();
}

void LaunchpadView::backgroundMoved(ui::PointF position)
{
    if (!m_backgroundPressed || pageTotal() == 0)
        return;
    const double dx = position.x - m_pressPosition.x;
    if (!m_flicking) {
        if (std::abs(dx) < kFlickThreshold)
            return;
        m_flicking = true;
        stopSwipe();
        m_slide.stop();
        m_swiping = true;
        m_pressContentX = m_contentX + dx;
    }
    double x = m_pressContentX - dx;
    const double maximum = pageX(pageTotal() - 1);
    if (x < 0)
        x /= 2;
    else if (x > maximum)
        x = maximum + (x - maximum) / 2;
    setContentX(x);
    const auto now = Clock::now();
    m_flickSamples.push_back({now, position.x});
    while (m_flickSamples.size() > 2 && now - m_flickSamples.front().first > std::chrono::milliseconds(100))
        m_flickSamples.erase(m_flickSamples.begin());
}

void LaunchpadView::backgroundReleased(ui::PointF position)
{
    if (!m_backgroundPressed)
        return;
    m_backgroundPressed = false;
    if (!m_flicking)
        return;
    m_flicking = false;
    double velocity = 0;
    if (m_flickSamples.size() >= 2) {
        const auto &[t0, x0] = m_flickSamples.front();
        const double seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        if (seconds > 0)
            velocity = (position.x - x0) / seconds;
    }
    int page = nearestPage();
    const int from = std::clamp(int(std::lround(m_pressContentX / std::max(1.0, geometry().width))), 0,
                                std::max(0, pageTotal() - 1));
    if (std::abs(velocity) > kFlickVelocity)
        page = std::clamp(velocity < 0 ? from + 1 : from - 1, 0, pageTotal() - 1);
    page = std::clamp(page, from - 1, from + 1);
    m_swiping = false;
    m_currentPage = page;
    m_indicator->setDots(pageTotal(), m_currentPage, m_shown);
    startSettle(kSlideDuration);
    slideTo(page);
}

void LaunchpadView::cellClicked(LaunchpadCell *cell, ui::MouseButton button, ui::PointF windowPosition)
{
    if (button == ui::MouseButton::Left && cell->isFolder())
        openFolder(cell->id());
    else if (button == ui::MouseButton::Left)
        m_launchpad.applications().launch(cell->id());
    else if (button == ui::MouseButton::Right)
        openMenu(cell->id(), windowPosition, cell);
}

void LaunchpadView::openMenu(std::string id, ui::PointF windowPosition, LaunchpadCell *source)
{
    if (m_menu)
        m_menu->close();
    if (LaunchpadCell *previous = anyCell(m_menuId))
        previous->setMenuOpen(false);
    m_menuId = id;
    auto menu = std::make_unique<ui::Menu>();
    Launchpad &launchpad = m_launchpad;
    LaunchpadModel &model = m_launchpad.applications();
    // The menu belongs to the view, so its actions may capture it.
    if (LaunchpadItem::isFolderId(id)) {
        menu->addItem(tr("Open"), [this, id] { openFolder(id); });
        menu->addItem(tr("Rename"), [this, id] { openFolder(id, true); });
        menu->addItem(tr("Ungroup"), [&model, id] { model.ungroupFolder(id); });
    } else {
        menu->addItem(tr("Open"), [&launchpad, id] { launchpad.applications().launch(id); });
        if (!isSearching() && !model.isFiltered()) {
            const std::string current = model.folderOf(id);
            if (current.empty()) {
                menu->addItem(tr("New Folder"), [this, &model, id] {
                    const std::string created = model.createFolder(id, newFolderName(model));
                    if (!created.empty())
                        openFolder(created, true);
                });
            } else {
                menu->addItem(tr("Remove from Folder"), [&model, id] { model.removeFromFolder(id); });
            }
            ui::Menu *moveTo = nullptr;
            for (const LaunchpadItem &item : model.allItems()) {
                if (!item.isFolder() || item.id == current)
                    continue;
                if (!moveTo)
                    moveTo = menu->addSubmenu(tr("Move to Folder"));
                moveTo->addItem(item.name, [this, id, target = item.id] { merge(id, target); });
            }
        }
        menu->addItem(tr("Send to Desktop"), [&launchpad, id] { launchpad.applications().sendToDesktop(id); });
        const size_t sendToDock = menu->addItem(tr("Send to Dock"), [&launchpad, id] { launchpad.sendToDock(id); });
        const size_t removeFromDock =
                menu->addItem(tr("Remove from Dock"), [&launchpad, id] { launchpad.removeFromDock(id); });
        const bool pinned = m_launchpad.isPinnedInDock(id);
        menu->setItemVisible(sendToDock, !pinned);
        menu->setItemVisible(removeFromDock, pinned);
        menu->addSeparator();
        const bool favorite = model.isFavorite(id);
        const auto toggle = menu->addItem(favorite ? tr("Remove from Favorites") : tr("Add to Favorites"),
                                          [&model, id, favorite] { model.setFavorite(id, !favorite); });
        menu->setItemGlyph(toggle, kLaunchpadFavorites.glyph);
    }
    std::weak_ptr<bool> alive = m_alive;
    menu->onClosed = [this, alive, id] {
        if (alive.expired())
            return;
        if (LaunchpadCell *cell = anyCell(id))
            cell->setMenuOpen(false);
        if (m_menuId == id)
            m_menuId.clear();
    };
    if (m_availableGeometry)
        menu->setAvailableGeometry(*m_availableGeometry);
    m_menu = std::move(menu);
    m_menu->popup(window(), windowPosition);
    if (source)
        source->setMenuOpen(m_menu->isOpen());
}

bool LaunchpadView::startCellDrag(LaunchpadCell *cell, ui::View *icon)
{
    if (isSearching() || m_launchpad.applications().isFiltered() || !m_draggedId.empty())
        return false;
    ui::DragSource source;
    source.mimeTypes = {kDesktopIdMimeType};
    source.data = [id = cell->id()](const std::string &) { return id; };
    source.actions = ui::MoveAction;
    const double size = m_metrics.iconSize;
    source.hotSpot = {size / 2, size / 2};
    if (ui::Window *window = this->window()) {
        source.iconScale = window->scale();
        source.icon = cell->dragImage(source.iconScale);
    }
    std::weak_ptr<bool> alive = m_alive;
    source.onFinished = [this, alive](ui::DropAction action) {
        if (alive.expired())
            return;
        // A drop applies its pending move a loop turn later, after this.
        m_launchpad.applications().endReorder(action != ui::NoAction);
        endDrag();
    };
    if (!icon->startDrag(std::move(source)))
        return false;
    m_launchpad.applications().beginReorder();
    m_draggedId = cell->id();
    cell->setDragging(true);
    m_launchpad.setDragging(true);
    return true;
}

void LaunchpadView::endDrag()
{
    m_reorderTimer.stop();
    m_edgeTimer.stop();
    m_edge = 0;
    m_hoveredId.clear();
    m_reorderPending = false;
    setMergeTarget({});
    if (m_folder->isDetached())
        m_folder->close();
    if (m_draggedId.empty())
        return;
    const std::string id = std::exchange(m_draggedId, {});
    if (LaunchpadCell *cell = anyCell(id))
        cell->setDragging(false);
    m_launchpad.setDragging(false);
}

void LaunchpadView::requestMove(int to)
{
    // Captured now: the drag is over by the time a move asked for on drop
    // gets to run.
    m_pendingMoveId = m_draggedId;
    m_pendingMoveTo = to;
    m_pendingMoveFolder = m_folder->isOpen() ? m_folder->folder() : std::string();
    std::weak_ptr<bool> alive = m_alive;
    core::mainLoop()->post([this, alive] {
        if (!alive.expired())
            applyMove();
    });
}

void LaunchpadView::applyMove()
{
    const std::string id = std::exchange(m_pendingMoveId, {});
    const int to = std::exchange(m_pendingMoveTo, -1);
    const std::string folder = std::exchange(m_pendingMoveFolder, {});
    if (id.empty() || to < 0)
        return;
    LaunchpadModel &model = m_launchpad.applications();
    int from = -1;
    if (folder.empty()) {
        from = model.findById(id);
    } else if (const LaunchpadItem *item = model.item(folder)) {
        const auto &children = item->children;
        const auto found = std::find_if(children.begin(), children.end(),
                                        [&id](const LaunchpadItem &child) { return child.id == id; });
        if (found != children.end())
            from = int(found - children.begin());
    }
    if (from < 0 || from == to)
        return;
    startSettle(kSettleDuration);
    m_reorderAnimation.start();
    if (folder.empty())
        model.move(from, to);
    else
        model.moveInFolder(folder, from, to);
}

void LaunchpadView::requestMerge()
{
    const std::string id = m_draggedId;
    const std::string target = m_mergeTargetId;
    std::weak_ptr<bool> alive = m_alive;
    core::mainLoop()->post([this, alive, id, target] {
        if (!alive.expired())
            merge(id, target);
    });
}

void LaunchpadView::merge(const std::string &id, const std::string &target)
{
    LaunchpadModel &model = m_launchpad.applications();
    const LaunchpadItem *item = model.item(target);
    const bool created = item && !item->isFolder();
    const std::string folder = model.merge(id, target, newFolderName(model));
    // The model's signals have made the folder's cell by now.
    LaunchpadCell *cell = this->cell(folder);
    if (cell && m_shown)
        cell->playFolderAnimation(created);
}

bool LaunchpadView::canDrop(const ui::DropOffer &offer) const
{
    return offer.hasMimeType(kDesktopIdMimeType);
}

void LaunchpadView::dragEnter(const ui::DragEvent &event)
{
    updateDragTarget(event.position);
}

uint32_t LaunchpadView::dragUpdate(const ui::DragEvent &event)
{
    updateDragTarget(event.position);
    return ui::MoveAction;
}

void LaunchpadView::dragLeave()
{
    setMergeTarget({});
    m_reorderTimer.stop();
    m_reorderPending = false;
    m_hoveredId.clear();
    m_edgeTimer.stop();
    m_edge = 0;
}

uint32_t LaunchpadView::drop(const ui::DragEvent &event)
{
    updateDragTarget(event.position);
    m_reorderTimer.stop();
    m_edgeTimer.stop();
    m_edge = 0;
    if (!m_mergeTargetId.empty() && !m_draggedId.empty()) {
        requestMerge();
    } else if (m_reorderPending && !m_draggedId.empty()) {
        if (m_folder->isOpen()) {
            if (const LaunchpadCell *hovered = m_folder->cell(m_hoveredId))
                requestMove(hovered->index());
        } else if (const LaunchpadCell *hovered = cell(m_hoveredId)) {
            requestMove(hovered->page() * m_metrics.pageCount + hovered->index());
        }
    }
    setMergeTarget({});
    m_reorderPending = false;
    m_hoveredId.clear();
    return ui::MoveAction;
}

void LaunchpadView::setMergeTarget(const std::string &id)
{
    if (id == m_mergeTargetId)
        return;
    if (LaunchpadCell *previous = cell(m_mergeTargetId))
        previous->setMergeTarget(false);
    m_mergeTargetId = id;
    if (LaunchpadCell *target = cell(id))
        target->setMergeTarget(true);
}

void LaunchpadView::setHovered(const std::string &id)
{
    if (id == m_hoveredId)
        return;
    m_hoveredId = id;
    m_reorderPending = !id.empty();
    if (m_reorderPending)
        m_reorderTimer.start();
    else
        m_reorderTimer.stop();
}

bool LaunchpadView::updateFolderDragTarget(ui::PointF position)
{
    if (!m_folder->isOpen())
        return false;
    LaunchpadModel &model = m_launchpad.applications();
    const std::string folder = m_folder->folder();
    if (m_folder->panelRect().contains(position)) {
        const int edge = m_folder->edgeAt(position);
        if (edge != m_edge) {
            m_edge = edge;
            if (edge)
                m_edgeTimer.start();
            else
                m_edgeTimer.stop();
        }
        if (edge) {
            setHovered({});
            return true;
        }
        std::string hovered;
        const int index = m_folder->indexAt(position);
        const LaunchpadItem *item = model.item(folder);
        if (index >= 0 && item && size_t(index) < item->children.size())
            hovered = item->children[size_t(index)].id;
        setHovered(hovered);
        return true;
    }
    setHovered({});
    if (!m_draggedId.empty() && model.folderOf(m_draggedId) == folder) {
        m_folder->detach();
        model.removeFromFolder(m_draggedId);
    } else {
        m_folder->close();
    }
    return false;
}

void LaunchpadView::updateDragTarget(ui::PointF position)
{
    if (updateFolderDragTarget(position))
        return;

    int edge = 0;
    bool inEdge = false;
    if (m_shown && !m_launchpad.applications().isFiltered() && !isSearching() && pageTotal() > 1) {
        // Inside the grid, just outside the first/last icon column. The
        // category list is not a drop target or a page-switch hot zone.
        const double left = m_metrics.gridArea.x();
        const double right = m_metrics.gridArea.right();
        if (position.x >= left - m_metrics.outerMarginH && position.x < left + 7) {
            inEdge = true;
            edge = m_currentPage > 0 ? -1 : 0;
        } else if (position.x >= right - 7 && position.x <= right + m_metrics.outerMarginH) {
            inEdge = true;
            edge = m_currentPage < pageTotal() - 1 ? 1 : 0;
        }
    }
    if (edge != m_edge) {
        m_edge = edge;
        if (edge)
            m_edgeTimer.start();
        else
            m_edgeTimer.stop();
    }

    std::string hovered;
    std::string mergeTarget;
    if (!inEdge && !m_launchpad.applications().isFiltered() && !isSearching() && m_currentPage >= 0) {
        const base::Rect grid = m_metrics.pageGrid();
        const double x = position.x - (pageX(m_currentPage) - m_contentX);
        if (x >= grid.x() && position.y >= grid.y() && x < grid.x() + grid.width()
            && position.y < grid.y() + grid.height()) {
            const int column = int((x - grid.x()) / m_metrics.cellWidth);
            const int row = int((position.y - grid.y()) / m_metrics.cellHeight);
            const int index = m_currentPage * m_metrics.pageCount + row * m_metrics.columns + column;
            const auto &rows = m_launchpad.applications().rows();
            if (column < m_metrics.columns && row < m_metrics.rows && index < int(rows.size()))
                hovered = rows[size_t(index)].id;
            if (!hovered.empty() && hovered != m_draggedId && !m_draggedId.empty()
                && !LaunchpadItem::isFolderId(m_draggedId)) {
                const base::Rect slot = m_metrics.cellRect(index % m_metrics.pageCount);
                const ui::RectF icon = LaunchpadCell::iconRect(m_metrics);
                if (icon.contains({x - slot.x(), position.y - slot.y()})) {
                    mergeTarget = hovered;
                    hovered.clear();
                }
            }
        }
    }
    setMergeTarget(mergeTarget);
    setHovered(hovered);
}

void LaunchpadView::preloadIcons()
{
    m_preloadTimer.stop();
    ui::Window *window = this->window();
    if (!window || window->size().width <= 0)
        return;
    // Icons rasterise on the pool ahead of time: rasterising while a page
    // slides in stalls the slide.
    const LaunchpadMetrics metrics = LaunchpadMetrics::compute(
            {int(std::lround(window->size().width)), int(std::lround(window->size().height))});
    std::vector<std::string> names;
    for (const LaunchpadItem &item : m_launchpad.applications().allItems()) {
        if (!item.isFolder())
            names.push_back(item.iconName.empty() ? "application-x-desktop" : item.iconName);
        for (const LaunchpadItem &child : item.children)
            names.push_back(child.iconName.empty() ? "application-x-desktop" : child.iconName);
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    const std::string key = ui::Theme::current().iconTheme + "/" + std::to_string(metrics.iconSize) + "@"
            + std::to_string(window->scale());
    if (names.empty() || (names == m_preloadedNames && key == m_preloadedKey))
        return;
    m_preloadedNames = names;
    m_preloadedKey = key;
    std::weak_ptr<bool> alive = m_alive;
    FileThemeIcon::preload(std::move(names), metrics.iconSize, window->scale(), [this, alive] {
        if (!alive.expired())
            requestPaint();
    });
}

void LaunchpadView::retire(std::unique_ptr<ui::View> view)
{
    if (!view)
        return;
    m_retired.push_back(std::move(view));
    std::weak_ptr<bool> alive = m_alive;
    core::mainLoop()->post([this, alive] {
        if (!alive.expired())
            m_retired.clear();
    });
}

} // namespace cutefish::shell
