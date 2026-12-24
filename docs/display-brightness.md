# Per-monitor brightness

The Control Center's Display tile keeps the usual quick brightness slider.
When the session service reports more than one adjustable display, the
tile's title/chevron opens a scrollable Display page with independent
sliders. EDID model names are shown where they can be associated with
the exact DRM connector; the connector ID is also shown to distinguish
identical monitors.

The compositor does not talk to I²C or manipulate gamma ramps. It uses
the existing cutefish-services session API:

- `displays() -> as`
- `displayBrightness(s) -> i` (percent, -1 when unavailable)
- `setDisplayBrightness(s, i)`
- `displaysChanged` and `displayBrightnessChanged(si)`

The legacy single-display API remains available for older services and
keyboard brightness actions. Each detail slider sends its own connector,
not the selected output index. Monitors without hardware brightness
control are not shown as adjustable. The user-space service in
cutefish-core owns backlight and DDC/CI I/O and its existing access policy.

## Physical validation (requires compatible monitors)

In a running Cutefish user session, enumerate the service's adjustable
connectors:

```sh
busctl --user call org.cutefish.Services /org/cutefish/Services/Brightness \
  org.cutefish.Services.Brightness displays
```

Connect a DDC/CI-compatible monitor through a capable HDMI/DP path and
enable DDC/CI in its hardware menu if needed. The monitor must be
reported by cutefish-services before the shell can control it. If only
an eDP connector is reported, check the existing DDC worker logs and
distribution's i2c-dev module/udev access configuration; do not make all
I²C devices world-writable.

Open Control Center → Display title/chevron. Set each slider in turn and
verify with the monitor's hardware menu or the `displayBrightness` call
that the other displays remain unchanged. Hot-unplug one display and
ensure only its slider disappears; connect another and verify its
independent values. Repeat with two identical displays, both panel
styles, and fractional scale. Confirm a keyboard brightness action
still adjusts the pre-existing default display.

A real monitor and DDC/CI bus are required to prove physical brightness
change. The mock D-Bus and control-center tests exercise enumeration,
routing, updates, hotplug and legacy fallback without physical hardware.
