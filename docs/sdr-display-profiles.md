# Physical SDR display profiles

The DRM backend can apply a locally installed RGB **display** profile to a
single physical output. The input is the compositor's resolved SDR sRGB
image; the output is RGB in the display's encoding. This is not a Wayland
client profile protocol, a monitor calibration tool or an HDR output profile.

## Live selection

On a supported, lit and unlocked native SDR output, clients can request a
preview through the session interface `org.cutefish.DisplayConfig1`.
Check `GetOutputColorState` for `iccSelectable` on the **physical** output.
The legacy brightness, HDR and layout method signatures do not change.

* `PreviewOutputIcc(instance, generation, revision, outputId, fd) → operationToken`.
  Pass a readable regular-file Unix FD (D-Bus type `h`), not a pathname. The
  server duplicates the FD, reads and compiles its bounded snapshot on a
  worker, then stages GPU resources on the rendering thread. Callers can close
  their FD after the method reply; subsequent modification after a successful
  preview cannot change the displayed or saved bytes. Only one ICC reader may
  be in flight, including a cancelled reader stuck on a remote filesystem.
  The preview's deadline and the renderer's responsiveness do not imply a
  deadline on the operating system's file I/O. A filesystem read that never
  returns can keep that worker busy, even delaying normal process shutdown
  when the compositor joins its worker pool. Use trusted local files; durable
  confirmation also performs local atomic-write/fsync operations, which may
  block on unhealthy storage. Shutdown under pathological filesystem stalls
  has not been qualified.
* `PreviewClearOutputIcc(instance, generation, revision, outputId) → operationToken`.
  No dummy FD is needed. The saved file remains in place during the preview.
* The operation's successful `OperationFinished` and owner-bound preview token
  become available only after an accepted blocking modeset or a proven flip
  showing the requested generation. A timeout alone is never proof. Use the
  existing `ConfirmConfigurationWithResult` / `RevertConfigurationWithResult`.
  A rejected write keeps the preview token and remaining time: the caller can
  retry or revert; a failure reported before the atomic rename/unlink leaves
  the committed file unchanged. A successful rename is the visibility commit;
  persistence through power loss is not guaranteed if the filesystem cannot
  flush the directory afterwards.

Selection shares the single display transaction with mode changes. The wait
for first presentation and the following confirmation window are each bounded
(default 15 s). Expiry, disconnect, lock, failed presentation or a topology
change restore the previous selection. If a disappearing or dark route cannot
prove the restored frame, the operation reports that instead of claiming a
physical rollback; the previous saved profile remains authoritative on
reprobe. Native route revocation immediately restores the previous local
intent and invalidates the candidate generation, before any deferred
controller callback can relight a retained candidate framebuffer.
Obsolete queued or retained pixels never count as a successful preview. A live handoff can keep the cursor on the composited path until
reprobe to avoid reintroducing an uncalibrated cursor plane mid-flip.

In the diagnostic object, `configured` means **saved** (including manual
configuration), while `active` describes the last proven physical scanout.
During a first unsaved preview, the latter can be true while the former is
false. `previewing` also covers a restoration awaiting its replacement frame;
`previewPresented` means the requested preview itself was actually presented.

Confirmed live choices are associated with the EDID identity and the stable
GPU sysfs device / physical connector route, not the boot-dependent DRM card
number. A clear records an explicit **off** choice: an old manually installed
profile cannot silently reappear at the next login. The setting does not remove
a manual file. A missing stable GPU/port/EDID binding disables live selection;
a damaged selection is reported, not silently replaced by a different profile.

## Manual configuration

If no live selection has been confirmed for this device and port:

1. Run `cutefish-displayctl list` and find the physical display. Use its
   connector name and the 64 lowercase hexadecimal characters after `edid:`
   in its persistent key (omit any `@port` suffix). On a secondary GPU use
   the public output name, including the `cardN-` prefix if present.
2. Copy a trusted profile measured for that display to the following regular
   file (no symlink):
   ```
   ${XDG_CONFIG_HOME:-$HOME/.config}/cutefish/color-profiles/<connector>-<edid-key>.icc
   ```
3. Restart the compositor or reconnect the display so its output is created
   again. Remove the file and repeat that step to restore the normal path.
   The compositor does not watch these files or send a filename over D-Bus.

No valid EDID identity means no association. Each mirrored output is processed
separately. A different connector or a changed monitor identity requires a new
association; two panels with the exact same manufacturer/model/serial
identity on the same connector cannot be distinguished.

## Scope and fallback

The ICC conversion supports a bounded subset of v2/v4 **RGB monitor**
profiles. Matrix/TRC profiles must have XYZ PCS. LUT display profiles may
have XYZ or Lab PCS and must provide an explicit device-output
relative-colorimetric `B2A1` transform:

* conventional 3-input/3-output LUT8 or LUT16 tables (`mft1`, `mft2`);
* v4 `lutBtoA` (`mBA `), including its optional M-curve/matrix stages, and
  matching `lutAtoB` forward tags (`mAB `) if present;
* bounded conventional parametric or sampled curves, fixed matrices with
  coefficients of magnitude at most 16, 8- or 16-bit CLUTs with 2–65 samples
  per input axis, and exactly one 3D CLUT per LUT tag.

All present A2B/B2A numerical transform tags must be structurally valid
supported pipelines. Profiles with only perceptual `B2A0`, incomplete
matrix/TRC data, mismatched channels, overlapping payloads or malformed
nested ranges are rejected rather than falling back to a different
rendering intent. Before calling LittleCMS, the parser validates ranges
and known numerical tags and presents only an allowlisted tag directory
to the library. This does not edit the profile file: confirm persists the
original bounded byte snapshot. The private library context reports errors
without including source paths or parser text, and each floating-point
output sample is checked for finiteness before quantization. Constant output
channels are rejected as an unusable display transform.

LittleCMS performs the relative-colorimetric sRGB-to-display transform,
sampled as a 33×33×33 RGB table. This is gamut and transfer conversion
(including actual cross-channel input/output LUTs), **not** three gains.
The final GLES2 pass performs trilinear grid interpolation. Input copy and
LUT are 8-bit: this path is for ordinary SDR and does not promise 10-bit
calibration, high-order interpolation or measurement accuracy.

Device-link, non-RGB device classes, HDR/CICP, floating multi-process
D2B/B2D and `vcgt` calibration profiles are not applied. In particular,
the compositor cannot guarantee the hardware calibration that a `vcgt`
profile expects; strip no tags to force it through. The numerical parser
is bounded, not a separate process security sandbox. The file-read and
shutdown caveats above still apply.

Missing, unsupported or rejected files, a build without LittleCMS, or GPU
allocation/shader failure leave the unprofiled rendering path available. Profile
files are bounded to 4 MiB; processing an output is bounded by the GL texture
limit and a 64-Mpixel scene-copy limit. Only a selected profile allocates the
table and scene-copy texture. GPU failure produces a path-free diagnostic.
The profile is suspended for HDR output and restored on return to SDR.
This does not control panel brightness, PWM or physical DC dimming.

Capture and screen sharing keep the original viewing-independent SDR scene,
not the display-specific encoding. For the calibrated output the compositor
forces composition, including the cursor, instead of using unprocessed scanout
planes. Software Night Light gains follow the profile conversion; hardware
Night Light remains after composition. A calibrated output repaints its whole
buffer on a requested frame and uses one copy plus one post-pass, trading
bandwidth for correct blending and capture. It does **not** schedule animation
or continuous refresh when the scene is idle. Direct scanout, overlays and
partial repaint remain available on ordinary unprofiled outputs.
