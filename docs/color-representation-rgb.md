# Experimental RGB color representation

This is an RGB-only implementation of Wayland's staging
[color-representation-v1](https://gitlab.freedesktop.org/wayland/wayland-protocols/-/blob/main/staging/color-representation/color-representation-v1.xml).
It complements color-management; it is not an HDR mode or an ICC profile
selector.

## Qualified scope

Alongside the existing managed renderer, all three alpha encodings are
interpreted per committed surface: premultiplied electrical, premultiplied
optical, and straight. For electrical mode, unassociate alpha before the
transfer function. For optical mode, decode first and then unassociate alpha
before gamut, scene/output luminance mapping and optical blending. Straight mode
simply decodes the unassociated channels. Textures without alpha are opaque
regardless of the mode. State follows the same synchronized-subsurface and
acquire-fence queues as the rest of surface metadata. Non-default alpha modes
participate in the existing managed-scene and DMA-BUF feedback checks, so
scanout/overlay candidates cannot bypass necessary interpretation. Client-owned
cursor surfaces follow the same scene path; the theme cursor plane is separate.

In the wire capability list, the only advertised matrix/range pair is
identity/full RGB. A chroma sample location is allowed in pending state with no
buffer, but not on committing a nonempty RGB buffer (including an already
submitted synchronized child buffer). Destroying the representation object
unsets metadata on the next commit.

The optional global is registered only when the managed-color renderer was
successfully initialized **and every advertised importable DMA-BUF format is a
known RGB layout**. SHM accepts only RGB layouts already. The same
format qualification is enforced inside the global factory. Unknown or any
YCbCr layout, including NV12/P010, withholds the global entirely. This is
intentional: protocol v1 has no chroma-location capability advertisement, and
the existing external EGL image sampler does not let the compositor prove the
requested chroma reconstruction for arbitrary YUV buffers. The global must not
be enabled on the typical YUV-capable renderer as though those requests worked.

## Before qualifying YCbCr input

1. Reserve an immutable, validated plane layout per imported YUV buffer and
   keep the original DMA-BUF handles/fences. Represent starting NV12 and P010
   as independently sampleable luma and interleaved chroma planes on tested
   drivers/modifiers. P010 stores ten significant bits in the upper part of a
   16-bit word; prefer exact integer sampling where feasible.
2. Commit representation metadata independently of buffer identity. Two
   surfaces may share a DMA-BUF but choose different matrix, range and chroma
   location. Do not consume or replace a mutable whole-image EGL conversion
   based only on the buffer, or silently use EGL's default YUV conversion.
3. Implement electrical RGB reconstruction before the color-management EOTF:
   normalize full/limited code values for the specific depth, upsample 4:2:0
   chroma at the six H.273 locations, and convert the qualified matrix to RGB
   (start with BT.709 and BT.2020-NCL; do not alias constant-luminance/ICtCp to
   those formulas). Qualify visible edges, odd image sizes, crop, transform,
   and sampling/filtering after association. Color-management still supplies
   primaries/transfer independently.
4. Couple the protocol capability table to the actual accepted importer
   formats and modifiers. Reject incompatible matrix/range pairs and chroma on
   commit. Until every accepted YUV path obeys the representation contract, do
   not advertise a global on that renderer. A hardware plane may bypass
   composition only when its color encoding/range/siting/alpha behavior and
   output path exactly match committed source metadata; otherwise composite.
5. Test RGB reconstruction and EOTF separately and together against independent
   reference vectors (including limited range and 10-bit code boundaries,
   saturated chroma, all locations and shared buffers), actual imported buffers
   on target drivers, mixed SDR/HDR destinations, screenshot/capture,
   synchronized children and fallback scanout. A 10-bit framebuffer, an HDR
   flag, or driver conversion resulting in a plausible image is not evidence of
   correct source color or physical display qualification.
