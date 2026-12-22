# Cutefish HDR probe

Build and run from a terminal inside the Cutefish Wayland session. This probe
does not change display settings or request privileged capture.

```sh
tests/hdr-probe/run.sh --self-test
tests/hdr-probe/run.sh --check
tests/hdr-probe/run.sh
# Only if XR30 SHM is unavailable:
tests/hdr-probe/run.sh --allow-8bit
```

The build needs a Linux C and C++20 compiler, `pkg-config`, Wayland client
development files, `wayland-scanner`, and the official xdg-shell and
color-management-v1 XML from `wayland-protocols`. It does not use EGL, GBM,
Skia, or the Cutefish toolkit. The script builds in a temporary directory and
removes its own outputs when it exits. Set `WAYLAND_PROTOCOLS_DIR` if the
protocol XML is installed somewhere other than the pkg-config path. The same
script honors `CC`, `CXX` and `WAYLAND_SCANNER`.

`--check` prints the compositor's reported capabilities and verifies that
it makes the requested BT.2020/PQ and sRGB image descriptions ready. It
opens no windows. Missing capabilities or rejected descriptions are errors,
never silent untagged fallback. Normal rendering also requires XRGB2101010
(XR30) SHM support unless you explicitly pass `--allow-8bit`. The latter
is a color-path smoke test, not a test of a 10-bit source or the monitor link.
Use `--pq-only` to omit the SDR reference layer. Close the window or stop
the probe with Ctrl+C in the terminal.

## What the window shows

From top to bottom (768 logical pixels wide):

1. Eight PQ-encoded neutral rectangles: 0, 0.1, 1, 10, 80, 203, 400 and
   1000 cd/m² signal values, left to right.
2. A near-black ramp, linear in PQ code, ending at 10 cd/m².
3. A wider ramp, linear in PQ code, ending at 1000 cd/m².
4. BT.2020 red, green, blue, yellow, cyan, magenta, white and black.
   The active RGB channels use the PQ code for 203 cd/m²; this is not the
   measured luminance of each color patch.
5. An independently tagged sRGB reference subsurface: eight equal code-value
   greys with sRGB primaries and secondaries below them.

The nits are the encoded source values, not measured light from the screen.
Tone mapping and clamping at the monitor's peak are expected. A Wayland
“ready” event only verifies input negotiation; it does not certify physical
HDR, bit depth, display calibration, or direct scanout. Check the monitor's
signal information and DRM state for physical HDR. This SHM test is designed
for the composited path, not for validating direct scanout.

## Before calling the experiment usable

- Start in SDR. Save your known-good startup configuration and keep a way to
  restart the session in SDR. Observe the monitor's signal status in SDR,
  after enabling experimental HDR, and immediately after disabling it again.
  HDR metadata and color signaling must clear on return to SDR, not just
  after a reboot.
- Move the probe between an HDR and an SDR display, then across their shared
  boundary. SDR should remain readable and should not switch its sink into
  HDR. Test unplug/replug, mirror changes, suspend/resume and a rejected mode
  without leaving a blank display or reporting a mode that did not commit.
- Lock while the probe is visible. The lock view must cover every output
  before lock is acknowledged; no desktop frame may flash during lock,
  display changes while locked, or resume. Unlock and check recovery.
- Compare a desktop screenshot or authorized recording with what you see.
  They should either remain correctly tone-mapped to SDR or explicitly
  report that HDR-output capture is unsupported. The capture must never
  return raw PQ pixels labeled like an ordinary SDR image.
- Test fullscreen direct scanout separately with a suitable dmabuf client.
  An untagged SDR client must not bypass conversion into an HDR signal,
  and a tagged PQ client must not bypass SDR conversion on an SDR output.
  An experiment that disables direct scanout for these cases is acceptable.
