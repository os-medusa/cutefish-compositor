# Cutefish Compositor

The Cutefish Wayland compositor, with window management, the desktop shell,
the lock screen and Xwayland in one process. Its Wayland server and window
management are designed after Chromium's Exo and Ash.

<img src="screenshots/desktop.jpg" alt="Cutefish desktop" width="1080">

## Dependencies

cutefish-toolkit, the cutefish-framework clients and libwayland 1.23 or newer.
The Medusa HEIC integration also needs the `medusa/wallpaper/heic_asset.h`
header installed by the matching Medusa core build. To build against an
uninstalled core checkout, set
`-DMEDUSA_WALLPAPER_INCLUDE_DIR=/path/to/core/cutefish-services/appearance/include`.
It does not add a video player or an image codec to the compositor.
Optional LittleCMS2 (version 2.12 or newer) enables [per-display SDR ICC profiles](docs/sdr-display-profiles.md).
At runtime it needs `adwaita-icon-theme` and `xwayland`. Tests also need
`libgtest-dev`.

## Build

```bash
mkdir build
cd build
cmake -DCMAKE_INSTALL_PREFIX:PATH=/usr ..
make
sudo make install
```

The default build enables Xwayland; use `-DCUTEFISH_ENABLE_XWAYLAND=OFF` for
a native Wayland-only build. The compositor checks trusted companion tools by
their absolute executable paths. If those tools are installed in a different
prefix, set `-DCUTEFISH_DEPENDENCY_BINDIR=/path/to/bin` when configuring.

Pass `-DBUILD_TESTING=ON` to build the tests. The test launcher requires
CMake 3.29 or later, Python 3.12 or later, `dbus-run-session` and working
unprivileged Linux user namespaces. Run tests through CTest, not by starting
the binaries in a live desktop session. Check both Xwayland build settings
and stage the install before making a release.

For the real-device GBM release checks, configure the test build with
`-DCUTEFISH_REQUIRE_GBM_TESTS=ON` and run the following on a machine with
an accessible GBM-capable DRM device:

```bash
CUTEFISH_TEST_DRM_DEVICE=/dev/dri/renderD128 ctest --test-dir build -L gbm --no-tests=error --output-on-failure
```

Use the device appropriate for the target GPU. In this mode a skipped GBM
test fails the check instead of being mistaken for hardware coverage.

## HEIC wallpapers

Settings imports the original file; the shell schedules the resulting local
stills. The selected wallpaper remains the registered cover, and the desktop
and session lock share the ordinary image cache. Registration is not attempted
for arbitrary JPEGs. Light/dark changes and local solar-coordinate edits take
effect without reselecting the wallpaper; clock-based schedules recheck civil
time at least once per minute while awake and immediately after resume. Midnight
wrapping and phase selection are defined in the shared core header. A missing
or unreadable phase falls back to the cover. The login greeter is unchanged.

`medusa_heic_wallpaper_test` exercises actual JPEG decoding, the lock and
desktop nodes, time-zone changes on resume, offline location edits, and the
fallback. The three solid-color test images are generated fixtures, not Apple
assets.

## Display managers

For stock greetd, set its default session command to
`cutefish-compositor --greetd`. The compositor stays covered and exits
after greetd confirms the session start. Cutefish's own display manager
continues to use `cutefish-compositor --login` and owns the handoff itself.

## Display configuration CLI

`cutefish-displayctl test request.json` validates a configuration without
changing the displays. Run `cutefish-displayctl apply request.json` from a
terminal to preview it and confirm or revert it in the same invocation.
For noninteractive use, `cutefish-displayctl set request.json` applies and
saves the configuration without a preview. The command exits unsuccessfully
if the requested operation was rejected or could not complete.

## Open-source references

Parts of the compositor were written with an open-source project as their
reference:

- `src/input/pointer_acceleration.cpp`: pointer acceleration curves,
  reimplemented from [IOHIDFamily](https://github.com/apple-oss-distributions/IOHIDFamily)
  (Apple Public Source License 2.0): `IOHIDParametricAcceleration`'s
  parametric curve. Its curve table is the `HIDAccelCurves` table of
  IOHIDFamily's generic HID pointer, converted from 16.16 fixed point, so
  the file is under the APSL 2.0; see [LICENSE.apsl](LICENSE.apsl).

## License

BSD-3-Clause; see [LICENSE](LICENSE). Files that follow Chromium's code keep
its notice in [LICENSE.chromium](LICENSE.chromium), code from sommelier
in [LICENSE.sommelier](LICENSE.sommelier), and
`src/input/pointer_acceleration.cpp` is under the APSL 2.0
([LICENSE.apsl](LICENSE.apsl)).
