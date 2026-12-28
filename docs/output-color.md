# Output color

Today the compositor handles **one operation**: per-channel attenuation of
the already-composited SDR output. At Night Light strength 0.5, a pixel with
encoded RGB (0.8, 0.6, 0.4) becomes (0.8, 0.45, 0.2), before display
quantization. This preserves the existing appearance; the numbers are not a
white point in kelvin or a measured change in panel luminance.

## Request, route, and presentation

* `NightLight` owns the animation and issues a domain-tagged gain. Display
  runtime remembers the request so a newly connected output gets the same
  setting. Each DRM output compiles its own plan: two monitors need not have
  the same hardware or use the same route.
* `compileOutputColor` selects exactly one executor: CRTC matrix (CTM),
  per-channel gamma LUT, or the compositor. Unity gains need none. A
  display-linear gain cannot be substituted for an encoded gain. Nontrivial
  linear operations and invalid gains are rejected rather than clipped.
* A hardware plan can apply to the final scanout including its planes. A
  composited plan must apply to the whole image, including the cursor, and
  bypass direct scanout/overlays that would skip the gain. Selecting a plan
  does **not** mean a driver accepted it: the output tracks staged and
  committed KMS state separately. A changed CRTC stage is tested with the
  frame's planes using an atomic TEST_ONLY commit. The real commit can still
  fail. Changing routes must not combine a framebuffer with baked-in gains
  and the same gain on its CRTC.

## What belongs in later stages

1. **Describe the pixels first.** Surface and output descriptions should
   carry primaries, transfer function and reference white before adding
   profile conversion. Do not assume all unmanaged upstream SDR pixels
   have a verified ICC profile. Decode before linear-light mixing or
   white-point adaptation; encode only for the destination. When an ICC
   transform needs a multidimensional LUT, an arbitrary diagonal CTM or
   three independent curves are not an equivalent fallback.
2. **Add HDR as a complete output route.** Keep the ordinary SDR fast path.
   A mixed SDR/HDR scene needs a suitable composition format, tone/gamut
   mapping, output encoding and DRM signaling together. Relative headroom
   is available peak luminance divided by SDR reference white (both in
   nits); it is not a gain to apply after encoding. At that point, Night
   Light on HDR needs its own defined linear-light behavior and visual tests.
3. **Keep panel controls separate.** A future luminance controller can
   coordinate physical panel brightness, SDR white and a digital dimming
   stage. Software attenuation alone neither enables DC dimming nor tells us
   how a panel modulates its backlight or OLED subpixels. Expose a physical
   mode only when a verified panel/driver interface supports it.

There is no HDR mode, ICC loader, 3D LUT, or physical dimming control in
this change. Before enabling a new stage on hardware, test it against its
compositor reference, including cursor/overlays, atomic rejection, hotplug,
and two outputs using different routes.

## Checking a change

With a test-enabled build, run:

```sh
ctest --test-dir build --output-on-failure \
  -R '^(output_color_pipeline|night_light|scanout|drm_output|hardware_cursor)_test$'
```

On a real DRM display, change Night Light from neutral to warm and back on an
idle desktop and during fullscreen playback. Check that the cursor and video
match the desktop, reconnect a second monitor, and repeat after suspend/resume.
Fake KMS can exercise a driver's rejection path, not the monitor's color
accuracy or its physical dimming behavior.
