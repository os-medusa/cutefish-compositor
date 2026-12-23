// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/launchpad/launchpad_metrics.h"

#include <algorithm>
#include <cmath>

namespace cutefish::shell {

// Halves round up.
static int jsRound(double value)
{
    return int(std::floor(value + 0.5));
}

LaunchpadMetrics LaunchpadMetrics::compute(const base::Size &surface)
{
    LaunchpadMetrics m;
    m.width = surface.width();
    m.height = surface.height();
    m.outerMarginH = std::min(18, m.width / 16);
    m.outerMarginV = std::min(14, m.height / 18);
    m.sectionSpacing = 8;
    m.searchPixelSize = 13;
    m.searchIconSize = 16;
    m.indicatorDotSize = 7;
    m.notFoundPixelSize = 16;
    const int left = m.outerMarginH;
    const int top = m.outerMarginV;
    m.content = {left, top, std::max(0, m.width - 2 * left),
                 std::max(0, m.height - 2 * top)};

    const int cw = m.content.width(), ch = m.content.height();
    const int header = std::min(32, ch / 7);
    m.searchFieldWidth = cw;
    m.searchFieldHeight = std::min(38, ch / 5);
    m.searchRow = {left, m.content.bottom() - m.searchFieldHeight, cw, m.searchFieldHeight};
    const int sidebar = cw >= 624 && ch >= 200 ? std::clamp(cw / 4, 155, 190) : 0;
    const int inset = sidebar ? sidebar + 16 : 0;
    m.sidebar = {left, top, sidebar, std::max(0, m.searchRow.y() - top - 12)};
    m.gridHeader = {left + inset, top, cw - inset, header};
    m.indicatorRow = {m.gridHeader.x(), m.searchRow.y() - std::min(24, ch / 9),
                      m.gridHeader.width(), std::min(20, ch / 12)};
    m.gridArea = {m.gridHeader.x(), m.gridHeader.bottom(), m.gridHeader.width(),
                  std::max(0, m.indicatorRow.y() - m.gridHeader.bottom())};

    m.columns = std::clamp(m.gridArea.width() / 88, 1, 6);
    m.rows = std::clamp(m.gridArea.height() / 84, 1, 4);
    m.pageCount = m.columns * m.rows;
    m.cellWidth = std::max(1, m.gridArea.width() / m.columns);
    m.cellHeight = std::max(1, m.gridArea.height() / m.rows);
    m.labelPixelSize = 12;
    m.labelLineHeight = 16;
    m.iconSize = std::max(1, std::min({46, m.cellWidth - 8, m.cellHeight - 28}));
    m.cellSpacing = 5;
    m.cellPaddingV = std::max(0, (m.cellHeight - m.iconSize - m.cellSpacing - 2 * m.labelLineHeight) / 2);
    m.selectionWidth = std::max(1, m.cellWidth - 4);
    m.selectionPadding = 4;
    return m;
}

base::Rect LaunchpadMetrics::pageGrid() const
{
    const int w = cellWidth * columns;
    const int h = cellHeight * rows;
    return base::Rect(jsRound(gridArea.x() + (gridArea.width() - w) / 2.0),
                      jsRound(gridArea.y() + (gridArea.height() - h) / 2.0), w, h);
}

base::Rect LaunchpadMetrics::cellRect(int indexInPage) const
{
    const base::Rect grid = pageGrid();
    return base::Rect(grid.x() + (indexInPage % columns) * cellWidth,
                      grid.y() + (indexInPage / columns) * cellHeight, cellWidth, cellHeight);
}

int moveLaunchpadSelection(int selected, int page, int total, int columns, int pageCount,
                           LaunchpadDirection direction)
{
    if (total <= 0)
        return -1;
    page = std::max(0, page);
    const int pageStart = page * pageCount;
    const auto pageOf = [pageCount](int index) { return index / pageCount; };

    if (selected < 0 || pageOf(selected) != page)
        return std::min(pageStart, total - 1);

    const int i = selected;
    int next = i;
    const int column = (i - pageStart) % columns;
    const int row = (i - pageStart) / columns;

    if (direction == LaunchpadDirection::Left || direction == LaunchpadDirection::Right) {
        const bool forward = direction == LaunchpadDirection::Right;
        const bool atEdge = forward ? column == columns - 1 || i == total - 1 : column == 0;
        if (!atEdge) {
            next = forward ? i + 1 : i - 1;
        } else {
            const int targetPage = forward ? page + 1 : page - 1;
            if (targetPage < 0 || targetPage * pageCount >= total)
                return -1;
            const int targetStart = targetPage * pageCount;
            const int lastRow = (std::min(total, targetStart + pageCount) - 1 - targetStart) / columns;
            next = std::min(total - 1,
                            targetStart + std::min(row, lastRow) * columns + (forward ? 0 : columns - 1));
        }
    } else {
        next = direction == LaunchpadDirection::Up ? i - columns : i + columns;
        if (next < pageStart || next >= pageStart + pageCount)
            return -1;
        const auto rowOf = [pageStart, columns](int n) { return (n - pageStart) / columns; };
        if (next >= total && rowOf(total - 1) > rowOf(i))
            next = total - 1;
    }
    if (next < 0 || next >= total)
        return -1;
    return next;
}

} // namespace cutefish::shell
