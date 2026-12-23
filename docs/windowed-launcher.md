# Windowed application launcher

Open the application menu from the dock or with the existing launcher shortcut.
The launcher is a floating card, not a desktop overlay. It opens just inside
the primary monitor’s work area, above a bottom dock or beside a side dock.
Its maximum size is 800 × 500 logical pixels. It follows changes to the dock,
output scale, resolution, and reserved desktop edges.

- **Favorites** sits above the categories and starts empty. Right-click an
  application in the grid, a folder, or search results and choose **Add to
  Favorites**; **Remove from Favorites** undoes it. Apps are stored by desktop
  ID in the order you add them, independently of pins in the dock. Unavailable
  or hidden apps are not shown; reinstalling the same desktop ID restores its
  place. The compact dropdown gives access to the same tab.
- **All applications** is selected when the menu opens. Its grid keeps
  your saved order, folders, badges, and drag-and-drop.
- The sidebar lists the nonempty [XDG application categories](https://specifications.freedesktop.org/menu/latest/category-registry.html)
  reported by installed `.desktop` entries. Choose one to see its apps
  alphabetically, including those inside folders. Applications tagged with
  several main categories appear once in each relevant group. Audio and
  Video share **Multimedia**; unrecognised or missing tags go to **Other**.
  There is no separate editable ordering in a filtered category.
- On narrow screens a dropdown above the grid replaces the sidebar. The
  category filters are the same in both layouts. Navigation symbols use bundled
  monochrome glyphs tinted by the current theme; app tiles keep their own icons.
- Type to search across **all** apps, including in non-Latin layouts.
  Clear the query to return to the previous category or Favorites or choose a category to
  end the search. Arrow keys select a result and Enter launches it. Escape
  backs out of a folder or dismisses the launcher. Clicking or tapping
  outside dismisses it without activating the object underneath. Right-click
  an app for actions such as opening it or pinning it to the dock.
- The card uses the system light/dark palette and existing Cutefish icons.
  There is no new service, favourite-list migration, or usage tracking.

The [DDE 7.0 windowed launcher](https://www.deepin.org/en/deepin-25-dde/)
inspired the split list/grid and bottom search row. The implementation and
assets are native to Cutefish.

## Check without starting a desktop session

Build the compositor and its launcher tests with `BUILD_TESTING=ON`, then run:

```sh
ctest --test-dir build --output-on-failure -R '^launchpad(_window)?_test$'
```

The window test uses a fake output and synthetic desktop entries. To save a
preview in a directory visible to the test sandbox:

```sh
CUTEFISH_LAUNCHPAD_PREVIEW="$PWD/build/windowed-launcher-preview.png" \
  ctest --test-dir build --output-on-failure -R '^launchpad_window_test$'
```
