# Experimental HDR10 hardware validation

These checks require a native DRM session and a real HDR-capable monitor. A
successful compile, software EGL test, virtual output, or HDR icon in the
monitor's OSD is not a substitute for proving the full display path.

## Before enabling HDR

- Start in a disposable test session on a spare VT or a machine not in use.
  Keep a tested text console or another independent way to end that session.
  Preserve the current display configuration (normally
  `$XDG_CONFIG_HOME/cutefish/display.json` or
  `~/.config/cutefish/display.json`) or use a fresh XDG config directory.
  Keep the previous SDR compositor runnable. Confirm that it can still light
  the display before changing HDR modes.
- Start with the display connected directly, without a dock, KVM, or
  converter. Check that HDR is enabled for that input in the display's own
  settings. Record the GPU and driver, kernel, display model, cable/input,
  resolution and refresh rate. Start with one active connector. Keep an SDR
  display available to plug in for the mixed-output / fallback check.
- Before touching a mode, inspect the advertised capabilities of the chosen
  connector, for example `cutefish-displayctl edid /sys/class/drm/card1-eDP-1/edid --json`
  (substitute the real connector). A saved binary EDID works offline too; no
  running compositor or D-Bus session is needed. Only capability flags and
  optional CTA desired luminances are printed, not serials or raw EDID.
  `advertisesRgbHdr10: true` means the sink advertised PQ with static metadata
  type 1 and BT.2020 RGB; it says nothing about active output, link depth,
  measured panel luminance or KMS support. A null flag means unknown, not SDR-only.
- With no confirmed HDR preference, verify SDR first. Start the test
  native session normally; use the physical ID reported by the display CLI
  and run `cutefish-displayctl hdr preview <physical-id> on 203`. Confirm
  only a usable picture; exercise expiry before keeping the first mode.
  Use CUTEFISH_EXPERIMENTAL_HDR=0 on the compositor itself for an SDR-only
  rescue session. Prepare a second console first.
- Capture before/after state using the display CLI and, where available, a
  read-only DRM property dump. Note the monitor's detected EOTF / input
  format, active scanout format, and actual link bpc or equivalent driver
  diagnostic separately. `max bpc=10` is a limit, not proof that the link
  trained at 10 bpc. A 10-bit client buffer or KMS framebuffer also does not
  prove 10-bit link transmission. If no link diagnostic exists, mark that
  part unverified. See the [Linux KMS property documentation](https://docs.kernel.org/gpu/drm-kms.html).

## Reference signal

On the test compositor's Wayland socket, run the bundled probe from the
source tree:

```sh
tests/hdr-probe/run.sh --self-test
tests/hdr-probe/run.sh --check
tests/hdr-probe/run.sh
```

The default requires 10-bit XRGB2101010 shared-memory buffers. If the
Wayland server only advertises 8-bit shared memory, explicitly use
`tests/hdr-probe/run.sh --allow-8bit` to exercise the PQ metadata and color
conversion path with fewer code levels. That is not a 10-bit client-buffer
test; record output scanout and link bit depths separately. The probe's
first row is 0, 0.1, 1, 10, 80, 203, 400 and 1000 cd/m². It also shows
near-black and broader PQ ramps, BT.2020 color patches, and a separate SDR
reference window. Use `--pq-only` to hide that reference window.

Prefer a purpose-built native Wayland pattern client to a video player for
the first test, to avoid player conversion and metadata ambiguity. Use an
opaque 10-bit RGB surface (e.g. XRGB2101010 if the compositor offers it) and
use the upstream color-management protocol to attach a parametric image
description with BT.2020 primaries and ST 2084 (PQ). Wait for the image
description's ready event before committing its image description and
buffer together. This assumes the client and compositor advertise the
required features and 10-bit format. If absent, record a skipped native
signal test, not a pass. The canonical protocol first shipped in
[wayland-protocols 1.41](https://wayland.freedesktop.org/releases.html);
Debian 13's 1.44 protocol data has it.

For neutral patches, set R, G and B to the same integer in the buffer.
These are **full-range 10-bit RGB** codes from the inverse PQ EOTF in
[ITU-R BT.2100](https://www.itu.int/rec/R-REC-BT.2100/en); don't put
limited-range video codes into the RGB surface.

| Nominal luminance (cd/m²) | 10-bit RGB code |
| ---: | ---: |
| 0 | 0 |
| 0.01 | 22 |
| 0.1 | 64 |
| 1 | 153 |
| 10 | 307 |
| 80 | 497 |
| 100 | 520 |
| 203 | 594 |
| 400 | 668 |
| 1000 | 769 |

Use small identical patches on a dark background; full-screen white can
trigger the panel's automatic brightness limiter. Keep patches below the
panel's measured or advertised peak when judging luminance. Highlight
roll-off near or above that peak, display black level, HDR picture settings
and panel calibration affect absolute results. On a capable set, black
should not turn gray, midtones should not become washed out, and 400 cd/m²
should be visibly brighter than the 80 or 100 cd/m² reference. Use a meter for an absolute
luminance claim. Include a smooth ramp with adjacent 10-bit increments for
visual banding checks, but do not use the ramp alone as proof of link bpc.

An ordinary, untagged SDR app beside the PQ pattern is the reference for SDR
UI. Do not reuse the raw PQ codes in an SDR window as a brightness
reference. Under HDR, compare the app white with the PQ patch corresponding
to the compositor's configured SDR white level, if known. Shell text, icons
and gradients should stay legible and neutral, without excessively bright
whites or visibly lifted blacks.

## Hardware checklist

| Step | Expected result |
| --- | --- |
| Start with no saved preference, then start with the diagnostic disable switch | Prior SDR behavior; no spurious HDR signal or status. Legacy clients work. |
| Enable HDR on one capable output at a conservative mode | Compositor reports it active only after successful commit. Record the actual bit depth and monitor input mode independently. Display the neutral PQ patches and ramp. |
| Try a link/mode known to allow only 8 bpc, then return to a workable 10 bpc mode | An 8-bit framebuffer must not be accepted for HDR. If an independently verified link remains at 8 bpc even though the compositor committed PQ signaling and a 10-bit framebuffer, physical HDR10 acceptance fails; the commit does not prove link depth. Verify a known-good mode separately. |
| Put SDR UI and the PQ window side by side, then connect an SDR monitor | On the HDR display, ordinary SDR UI stays legible. If HDR is limited to a single active output, entering a mixed topology must safely fall back to SDR or refuse HDR activation there with a clear reason. The SDR monitor must never enter HDR. If simultaneous HDR/SDR is supported, drag the PQ window between outputs and check color conversion on both, including when it straddles the boundary. |
| Change resolution or refresh while HDR is active; test an unsupported transition | Successful transitions show consistent mode and color status. Failed ones must preserve or restore the prior usable picture, metadata, bit depth and applied configuration. Exercise preview expiry, explicit revert and preview-owner disconnect if supported. |
| Turn the HDR output off and on through DPMS, then unplug/replug | No stuck black frame or stale HDR metadata. Recheck effective HDR status and test patches after the display wakes/reappears. |
| Confirm SDR, then restart the normal session | The SDR signal, previous UI and valid layout return. Check that the confirmed off setting stays off and a confirmed on setting is only retried after capability validation. |
| Try screenshot and screen recording on both outputs | Where only SDR capture is supported, normal SDR files must be watchable in a normal viewer, without PQ values incorrectly labeled as SDR; if HDR-output capture is unsupported, expect a clear failure/no frame rather than a corrupted image. Test the mixed-output case and cursor capture where applicable. |
| Try mirrored outputs or VRR if offered | Confirm only advertised combinations; test explicit refusal or safe SDR fallback where those combinations are unsupported. Do not count a disabled feature as verified. |

For recovery, do not confirm a preview with a blank, unstable, or incorrectly
identified picture. If the display does not return by the preview deadline,
use the verified separate console to end the test compositor, then restart
the known-good SDR session with CUTEFISH_EXPERIMENTAL_HDR=0. Restore the
saved test configuration if necessary. A software rollback cannot guarantee
recovery from a kernel/driver hang or a disconnected monitor. Record the
failing operation, applied versus requested state and recovery used, along
with whether the panel and driver independently reported actual HDR/10 bpc.

## Simultaneous Night Light and HDR
- After confirming a working HDR mode, enable Night Light and vary its strength.
  On the same output the compositor must retain the active RGB10/PQ route and
  metadata, without a modeset per animation step. Move and animate the cursor:
  it must receive the same output attenuation. Disable Night Light to recover
  the unchanged neutral transfer/white.
- Check SDR graphics, gray PQ steps and tagged wide-gamut content. The intended
  warm endpoint is nominal CIE xy=(.437,.404) in BT.2020; it is not a promise
  of physical CCT or calibrated panel white. The brightest red component
  remains unchanged; other neutral components decrease monotonically in
  linear light. HDR highlight/gamut mapping remains enabled. Capture the same
  source at zero and maximum strength: its independent SDR rendering must
  remain untinted.
- With Night Light active, switch back to SDR, verify that the latest SDR
  strength is used, and return to HDR. Repeat with two independently driven
  outputs and a lock/DPMS cycle. A failed atomic HDR operation must retain
  the previous usable image, not expose PQ bytes to the SDR CTM/LUT.

## Presentation evidence during recovery

Record both the configured transport and the confirmed CRTC/presentation
state from `cutefish-displayctl hdr --json`. A missing page flip without a
signaled CRTC fence can leave `crtcState=enabled` and
`presentationRoute=unknown`. A confirmed park before a fresh lock frame may
leave `configuredHdrTransport=true` alongside
`crtcState=disabled,presentationRoute=none`. A refused re-enable must not
change those latter confirmed-dark states. Verify that a new confirmed
modeset/flip restores the appropriate route, and that unsupported or stale
native topology yields unknown rather than invented SDR. These are kernel
transaction/route diagnostics, not instrumented physical measurements.
