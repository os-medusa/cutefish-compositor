# Windowed application launcher

Open the application menu from the dock or with the existing launcher shortcut.
The launcher is a floating card, not a desktop overlay. It opens just inside
the primary monitor’s work area, above a bottom dock or beside a side dock.
Its maximum size is 800 × 500 logical pixels. It follows changes to the dock,
output scale, resolution, and reserved desktop edges.

- **Alphabetical** lists installed applications in the session locale’s
  alphabetical order, including applications inside folders. The list scrolls
  separately and uses the same launch and context-menu actions as the grid.
- **My apps** retains the user's page order, folders, badges and drag-and-drop.
  On small screens the index disappears so the grid and search remain usable.
- Start typing to search, including in non-Latin layouts. Arrow keys select a
  result and Enter launches it. Escape backs out of a folder or dismisses the
  launcher. Clicking or tapping outside dismisses it without activating the
  object underneath. Right-click an app to see its existing actions.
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
