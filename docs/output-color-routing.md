# Per-output SDR adjustment and HDR transport

On SDR, Night Light supplies a diagonal gain on **output-encoded SDR values**. This is
not display-linear exposure, a panel backlight, a profile or an HDR mode. A
non-identity display-linear request is unsupported rather than reinterpreted.
Each native output chooses a single executor: CRTC CTM, then gamma LUT, then
compositor. Identity requires no shader pass and clears any previous CRTC gain.
Hardware and software approximations can differ in quantization; the physical
result needs validation on the target display and driver.

The request, staged CRTC blobs and last successfully committed CRTC state are
separate. When a new non-neutral hardware stage is rejected, retry the same
planes with the previously accepted state before attributing the failure to
color. Only a successful retry disables that route for this output. If the old
state is rejected too, keep the existing color and do not label a failing
plane configuration a color failure. Blob allocation failure does not
permanently disable a route. A hardware fallback causes a corrective redraw
even on an idle desktop.

If a driver refuses to bypass an already active SDR stage, try a real identity
matrix or gamma ramp. If that also fails but the old stage still accepts the
same planes, keep its last accepted gains and keep presenting unbaked frames.
A frame containing software gains must be discarded and recomposed first.
The adjustment request is then unfulfilled, not silently classified as
neutral; a new request or a successful HDR bypass can re-evaluate it.

A software-tinted primary buffer cannot be copied across a modeset as a
neutral desktop. The compositor tracks the gains baked into submitted
buffers, discards stale queued work, and restores the matching hardware state
before repainting a retained buffer on resume. Overlay/direct-scanout planes
cannot bypass the software tint. Ordinary captures do not receive the output
Night Light adjustment.

HDR10 keeps its own FP16/PQ renderer and atomic connector negotiation.
Entering HDR explicitly neutralizes SDR CRTC stages; a pending SDR adjustment
is not applied to normal HDR flips. Ordinary Night Light has an explicit
paired HDR intent: it attenuates the BT.2020 linearly emitted primaries of the
already tone/gamut-mapped scene, before ST 2084 encoding. Strength 0 is exact
D65, strength 1 moves a neutral white to nominal CIE 1931 xy=(.437,.404).
The matrix derived from [ITU-R BT.2020-2, Table 3](https://www.itu.int/rec/R-REC-BT.2020-2-201510-I/en)
RGB primaries and D65 determines the warm-white endpoint;
normalizing to its largest primary and interpolating from unity avoids
amplification, excess peak or negative output. The post-gamut diagonal
attenuation needs no further gamut/peak mapping. This is a user comfort
effect, not an ICC profile, calibrated CCT, or physical backlight control.
Only Night Light's validated paired intent has this route; arbitrary encoded
gains retain the SDR-only safety policy. HDR reference-white/headroom values
describe the configured *untinted* target, not measured output brightness.

The complete HDR surface/cursor remains composited. Changing Night Light
strength invalidates appropriate output damage but does not allocate changing
SDR blobs or renegotiate connector metadata. The SDR executor is prepared
from the latest request on return to SDR. Capture uses its independent
untinted SDR resolve; it must not be warmed by the physical output's effect. Rejection of an HDR modeset is not retried
with the same pixels labeled as SDR. Returning to SDR applies the current
SDR request. See [native HDR validation](hdr-hardware-validation.md) for
hardware testing; mock DRM transactions are not evidence about a physical
monitor.

## Where the boundaries are

1. **Wayland input:** `color-management-v1` describes a surface's pixels. The
   client may use the parameterized power transfer or named extended-linear
   transfer when advertised. Their values are decoded in the working space;
   selecting a client encoding does not set the monitor's mode or load a
   physical monitor profile.
2. **Composition and captures:** the managed route composites in linear light.
   Resolve the scene to the target encoding. Capture gets its own SDR image,
   not the display profile or the Night Light adjustment.
3. **Physical SDR output:** an optional [per-display RGB ICC
   transform](sdr-display-profiles.md) acts on the resolved SDR image. Apply
   Night Light once, *after* that transform. A profiled output uses software
   composition for the cursor and all application planes.
4. **Physical HDR output:** the existing HDR10 route bypasses both the SDR ICC
   pass and SDR Night Light stages (the separate HDR Night Light intent runs
   on fit BT.2020 linear output, before PQ). Connector metadata and the framebuffer are
   committed together; EDID data describes capability, not actual scanout or
   measured luminance.
5. **Panel controls:** [physical brightness and HDR headroom](experimental-hdr-controls.md)
   are separate from the color pipeline. The compositor does not infer panel
   PWM/DC mode from a backlight percentage or a shader gain.

Settings should use confirmed per-output state, not treat a request or render
as presentation. A lost kernel flip event without a signaled CRTC out-fence
does not certify a display profile or a secure frame. The compositor can
recover frame pacing without inventing presentation feedback.

A timed-out flip without latch evidence retains both possible primary
buffers. The next replacement uses a blocking atomic flip; a double-buffered
GBM target can instead synchronously reassert its already-held FB when it
cannot render into a free slot. This recovery is deliberately not the normal
low-latency path. A separate multi-output layout change can still fail as a
whole when a driver refuses its color properties; it does not publish the
rejected layout as applied.
