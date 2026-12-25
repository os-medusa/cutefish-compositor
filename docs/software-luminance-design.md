# Presentation luminance attenuation: renderer stage

This stage implements an independent software reduction of final display
light. It is **not** an exposed brightness control or a hardware DC/PWM
switch. No automatic setting maps Core's hardware brightness percentage
to this gain. The native opt-in preview described below defaults to identity,
with acceptance tied to a newly composed kernel flip. Do not offer a Settings
control where the backend reports no selectable route.

## Rendering contract

`render::LuminanceGain` is a bounded unitless factor in permille. A default
value is exactly 1000 (identity); explicit internal construction accepts only
100–1000. The conservative lower bound prevents a software black-out, not
a promise of minimum visible brightness. The hardware brightness service,
DPMS, Night Light and HDR output target selection remain separate.

The per-output scene is composed in linear BT.2020 working light, with
premultiplied alpha and 100 cd/m² as the reference unit. The existing source
tone-mapping and display gamut mapping are evaluated against the original
output volume. **After** that volume fit, the new gain multiplies the
unassociated linear channels; then sRGB or PQ encoding and alpha association
proceed as before. Multiplying display-encoded RGB or PQ code values by the
same number would not produce the same luminance. An ICC display transform
may subsequently convert encoded nominal SDR into device code values; it
must not apply this gain a second time.

As a presentation operation, the gain must not change the negotiated HDR
transport, EDID-derived renderer target, or the reference white used to
render graphical content. Both the target SDR white and HDR highlight
signals scale by the factor, so the ideal relative highlight headroom
remains the same; the absolute emitted-light target is reduced. For example
a renderer target peak of 1000 cd/m² and a reference white of 200 cd/m²
at 500 permille targets 500 and 100 cd/m² after the software transform.
These numbers describe signal-domain targets only. An SDR output's nominal
100 cd/m² is not a calibrated measurement. An OLED's actual output depends
on factors such as panel drive, picture area, and firmware.

Changing the gain forces managed FP16 composition on an otherwise untagged
SDR output. Its default value alone does not change the chosen render path.
It also resets EGL damage history (including non-identity to non-identity
changes), so a previously presented buffer cannot retain an old gain.
While active this mode can cost extra GPU memory/bandwidth and prevent
direct scanout or an independent hardware cursor; it is not an automatic
power-saving policy. Identity must restore fast-path eligibility.
Retained FP16 working textures are deliberately undimmed; capture and
transition snapshots resolve with identity instead. A managed capture
may still use the existing linear blending and SDR tone-mapping pipeline;
it must not contain the private attenuation.

## Required integration before offering a control

1. **One owner and identity.** Carry a validated requested/pending/effective
   value in the output color controller, keyed by stable display identity,
   never by output index or a user-facing name. Only compositor presentation
   owns this gain. Use `DisplayRuntime::bindFrames` to copy the value into
   the prepared `OutputRenderContext`; the provisional context constructed
   in `DrmOutput::renderAttempt` must also read the *same* effective value.
   Capture-only contexts (`captureOutputs`, rotation/desktop transitions,
   screenshots) stay at identity. Do not store a gain as texture metadata
   or in a Wayland surface color description.
2. **Capability and displays.** Initially restrict to enabled native DRM
   outputs in the active user session that support the existing managed
   FP16 renderer and a complete independent presentation route. A probe
   (`supportsManagedColor`) is necessary, not proof of successful
   allocation/resolve of the requested target size. Reject unsupported
   non-identity requests; retain ordinary SDR. Do not advertise a new
   client protocol or device switch merely because the data type exists.
   Check mirrored/shared CRTC constraints, use a single value per real
   display route, and revalidate on hotplug, mode change and new route
   generation. Omit software dimming in the greeter unless separately
   qualified.
3. **Plane and cursor safety.** In `DrmOutput::renderAttempt`, reject
   primary-direct-scanout and independent overlay promotion while attenuation
   is active. Clear previous promotions and commit old overlay removal
   together with the new composited framebuffer; a failed plane retirement
   cannot be called a successful preview. In `DrmOutput::setCursorImage`,
   reject the independent hardware cursor for an affected output (like HDR),
   refresh `DisplayRuntime::updateCursorTargets`, and include the software
   cursor in the managed scene. Prove the hardware cursor disappears even
   if its position/image has not changed. Re-enable eligible plane and
   cursor paths on identity; never override or bypass independent secure,
   HDR, Night Light, or ICC restrictions. Do not implement this by setting
   the old Night Light encoded RGB gains to the same scalar.
4. **Scheduling and fail-closed activation.** A changed value requires
   a forced compositor frame even on an idle, static scene; it must invalidate
   every stale swap buffer exactly when the presentation contract changes
   (the renderer's EGL repair also checks the value). Do not invalidate on
   every dimmed frame. Commit/presentation feedback from the same route
   generation must precede claiming success. If FP16 target creation,
   resolve, plane retirement, or commit fails, discard the attempted frame,
   rollback to previous valid policy, and schedule a full identity/previous
   frame. Do not silently fill a black framebuffer, spin retries, or report
   the requested value as effective. Reuse the existing failed-presentation
   and display recovery machinery where possible; after repeated failure,
   disable that feature for the affected route until explicit retry or
   independently reproved capabilities. HDR/modeset bootstrap buffers
   may contain black or an exported old CRTC framebuffer
   (`DrmOutput::fillModesetBuffer`); neither proves the new scene transform.
   Disable carry-over of *already* attenuated output pixels (including
   `m_carriedFrame`) or use an undimmed scene snapshot, otherwise the
   gain can be baked in and applied twice. A successful modeset alone does
   not certify the pending software change.
5. **Configuration transaction.** Use the existing layout/ICC owner-bound
   preview lease and a separate validated per-display software luminance
   preference (absence is identity), so legacy layout writers cannot erase
   it. Validate the integer strictly before narrowing. Preserve HDR, SDR
   reference white and ICC assignment when updating this one.
   Add an additive method compatible with the existing
   `PreviewOutputColor` / preview-confirm/cancel flow, carrying instance,
   display-generation and layout revision. Keep legacy method signatures
   and semantics stable. Persist only confirmed values after a qualified
   frame; never promote a stale confirmation or tentative setting across
   a route replacement. On failed desktop startup, ignore the gain until a
   healthy identity frame exists. When exposing state, distinguish previous
   confirmed, requested and effective factors, reason and support. Keep
   signal targets/white/headroom diagnostics as pre-attenuation metadata,
   optionally give different named post-gain signal targets; none is
   measured panel brightness.
6. **Settings and policy.** Present an explicit optional software dimming
   control, not a replacement for the Core hardware slider and not "DC
   dimming". Preserve 100% as off and provide a timed recovery action.
   Leave unavailable/read-only while no verified capability is reported.
   Do not claim power saving, flicker removal or calibration without testing
   those quantities on hardware.

## Added and outstanding verification

The renderer tests include strict/default policy validation, sRGB scalar
calculation, premultiplied-alpha behavior, mixed graphics/video HDR targets,
the real GPU output resolve, capture exclusion, and alternating factors on
a shared GL renderer. An existing repair-context check now includes the
presentation gain; direct scanout/cursor, real two-output DRM commits and
transactional fallback still require the integration work.

Before activation test an idle scene -> gain -> identity (including an
aged EGL buffer), direct-fullscreen -> dimmed composition -> eligible
scanout, a static and moving hardware cursor, independent mixed SDR/PQ
heads, mixed clone routes, ICC + software attenuation, software and KMS
Night Light paths, DPMS, lock/unlock, suspend/resume, hotplug/identity
changes mid-preview, malformed/legacy config, allocation failure and
failed/late commits with rollback to the last confirmed setting. Inspect
screen capture pixels independently of scanout. Measure actual light and
flicker on e.g. the specific ASUS M5406WA panel; the manufacturer's
flicker-free ICC profile for Windows is no evidence of a Linux physical
DC/PWM control.

Use the existing surfaceless test target:

    cmake --build build --target software_luminance_test hdr_color_pipeline_test capture_pixel_test
    ctest --test-dir build -R 'software_luminance_test|hdr_color_pipeline_test|capture_pixel_test' --output-on-failure

## Native opt-in transaction implementation

The additive session-bus method `PreviewOutputSoftwareLuminance(sttsi) -> s`
takes compositor instance, topology generation, applied revision, physical
display ID and integer gain in permille (100–1000). It acquires the same
owner-bound controller lease as ICC/layout previews, and uses the existing
result-bearing Confirm/Revert methods. Initial request or successful KMS
bootstrap is NOT confirmation. The operation succeeds only after the current
native gain epoch is on a newly composited scene with a genuine kernel page
flip; a watchdog/fence-only completion, previous epoch, carried image, failed
ICC resolve/DRM commit, bad cursor retirement, unavailable route or stale
session cannot accept the candidate. Keep revalidates that proof immediately
before persistence. Rollback to the previous request waits for actual
presentation when available; on a lost route it restores local intent and
reports restoration unconfirmed. A failed restoration can fall back to
identity without changing the disk preference.

`GetOutputColorState` optionally includes a `softwareLuminance` object:
`selectable` (boolean), `requestedPermille` (integer), `effectivePermille`
(integer or null if actual front is not known on an eligible route),
`confirmedPermille` (integer) and `reason` (string).
Older clients keep the original fields. This value never overrides the
physical brightness service or advertises a device modulation switch.

The saved value is a strict decimal plus LF, written atomically only on
confirmation. It uses a separate `.selection.luminance` file in the
owner's color-profiles directory, keyed by the existing validated combination
of DRM device identity, port and EDID hash. Missing/malformed state is
identity. The compositor waits for an eligible independently rendered,
unlocked, non-startup-cover identity scene before attempting a saved
non-identity choice. New topology, unavailable/failing routes, power events
or lock revoke an outstanding preview; confirmed preferences are not
overwritten by a safety fallback. The same gain epoch is attached to each
submitted frame, checked in queue/recovery/carry-over paths and kept separate
from the ICC epoch; both must match for a live candidate.

Opt-in attenuation forces composition and requires acknowledgment of cursor
plane retirement before use. Fast-path eligibility is restored after a
confirmed identity frame, subject to the independently existing HDR/ICC,
security and layout restrictions. Capture retains neutral presentation
gain. Actual monitor drive, physical brightness response, energy cost,
DPMS/lock/hotplug on real hardware and flicker all still require separate
qualification.
