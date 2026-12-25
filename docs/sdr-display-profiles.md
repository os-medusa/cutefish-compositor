# Physical SDR display profiles

The DRM backend can apply a locally installed RGB **display** profile to a
single physical output. The input is the compositor's resolved SDR sRGB
image; the output is RGB in the display's encoding. This is not a Wayland
client profile protocol, a monitor calibration tool or an HDR output profile.

## Enable or remove a profile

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
   The compositor does not watch files, switch profiles during a frame,
   select a file from an application, or send a filename over D-Bus.

No valid EDID identity means no association. Each mirrored output is processed
separately. A different connector or a changed monitor identity requires a new
association; two panels with the exact same manufacturer/model/serial
identity on the same connector cannot be distinguished.

## Scope and fallback

Only ICC v2/v4 RGB monitor matrix/TRC profiles with XYZ PCS are supported.
Black/white or gamut/transfer conversion uses LittleCMS's relative-colorimetric
sRGB-to-display transform, sampled as a 33×33×33 RGB table. This is a gamut
and transfer conversion, **not** three gains. The final GLES2 pass performs
trilinear grid interpolation. Input copy and LUT are 8-bit: this path is for
ordinary SDR and does not promise 10-bit calibration or measurement accuracy.
Device-link, CLUT, HDR/CICP and `vcgt` calibration profiles are not applied.
In particular, the compositor cannot guarantee the hardware calibration that
a `vcgt` profile expects; strip no tags to force it through.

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
