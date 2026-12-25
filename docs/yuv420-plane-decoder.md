# 4:2:0 raw-plane decoder component

This component is deliberately independent of EGL DMA-BUF import and of
Wayland global registration. No new video format, matrix or HDR capability
is exposed by including it. Its outputs are reconstructed *electrical* RGB,
not yet display-linear light or a color-managed display signal.

Supported mathematical subset:

- NV12 unsigned 8-bit luma + interleaved CbCr, and P010 unsigned 10-bit samples
  stored in the most significant bits of 16-bit words.
- Full/narrow-range code-value normalization using bit depth.
- BT.601, BT.709 and non-constant-luminance BT.2020 matrix coefficients.
- All six 4:2:0 chroma sample locations in H.273, including edge clamping
  for odd luma dimensions. Chroma is bilinearly reconstructed at individual
  luma texel centers; the RGB EOTF and optical spatial interpolation belong
  to the existing managed renderer after this stage.
- Out-of-range electrical values remain intact rather than being clamped.

The tests exercise an independent CPU reference and actual GLES3 integer
R8UI/RG8UI and R16UI/RG16UI textures with synthetic data, using the exact shader
source. They are not a test of real imported DMA-BUF planes or physical HDR.

For production use, qualify each actual plane-import route and supported
modifier on real hardware. A driver's whole-image external RGB conversion
cannot honor per-surface matrix/range/chroma metadata. An EGL import route may
provide normalized R/RG samples rather than integer textures; implement and
validate an exact normalized-plane alternative or a proven conversion/copy
instead of pretending the tested integer sampler can directly import it.
Preserve all source plane lifetimes, crop and Y inversion, synchronization, and
check plane dimensions, strides and offsets with overflow-safe validation.
Commit the matrix/range/chroma per surface, not per shared buffer. Integrate
with managed layer rendering and capture, test repeated frames and
synchronized surfaces, forbid scanout shortcuts until equivalent hardware
conversion is demonstrated. Finally qualify the complete accepted YUV format
set before announcing color-representation-v1 on that renderer.

Sources: [Wayland color-representation protocol XML](https://gitlab.freedesktop.org/wayland/wayland-protocols/-/blob/main/staging/color-representation/color-representation-v1.xml), [ITU-T H-series Supplement 15, 2017](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.Sup15-201701-I%21%21PDF-E&lang=e&type=items#page=18) (coding/range equations).
