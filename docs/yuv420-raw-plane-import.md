# Raw NV12/P010 import and managed rendering (internal, unadvertised)

This phase adds the production zero-copy route for a deliberately narrow
subset of two-plane YUV DMA-BUFs. It does **not** enable Wayland YUV
capabilities on any device.

## Qualified code path, not a hardware certification

- Input must be explicitly LINEAR NV12 or P010, two descriptors, non-inverted,
  with positive luma dimensions. Chroma is ceil(width/2) by ceil(height/2).
  Pitch/offset alignment, signed EGL attributes, padded-row bounds, actual fd
  lengths, and overlapping ranges of the same storage are checked. There is
  no inference of implicit modifiers, compressed/tiled layouts or inversion.
- The importer retains the driver's reported non-external-only format/modifier
  set separately; this is a preliminary requirement, not proof that sampling
  is correct. NV12 views are R8/GR88, P010 R16/GR1616, each independently
  imported via EGL_EXT_image_dma_buf_import into GL_TEXTURE_2D. An imported
  image must expose exact GL normalized component depth/count and dimensions;
  an external converted image, substituted internal format or failed query
  is rejected. GLES 3.1 component introspection and highp fragment precision
  of at least 23 bits are required. EGLImage and GL texture lifetimes are
  owned and cleaned up on success/failure.
- A legacy whole-image texture is still imported through the old path; raw
  import is lazy and cached only if a committed internal representation needs
  it. Two surfaces sharing an immutable buffer may choose different matrix,
  range and chroma siting. The raw texture stores layout and plane objects, not
  color metadata. The raw node retains the whole buffer for storage/fences,
  has no scanout buffer, and is a managed-color scene tag.
- The normalized GLES shader reconstructs full 8-/16-bit raw words first and
  unpacks P010's high 10 bits, reconstructs electrical RGB for BT.601,
  BT.709 or BT.2020-NCL. It applies existing per-surface colorimetry and EOTF at
  each source luma texel **before** interpolation in optical light. Opaque
  YUV participates in existing SDR/HDR composition and managed captures.
  There is no alternative generic RGB sampler for a raw plane. Raw metadata
  on an unavailable import fails the internal view rather than falling back
  to a driver's unspecified YUV conversion. Direct crossfades of raw views
  fail closed; the caller must capture managed optical snapshots first. Two
  surfaces may need different representation metadata, so a shared source
  uniform or a luma plane bound as RGB is not an equivalent fallback.
- Nothing changes the currently accepted legacy linux-dmabuf buffer set.
  The RGB-only color-representation global remains strictly gated as before.
  No client can currently request this internal YUV path through that global.

## Before exposing YUV on a real session

Qualify the actual DMA-BUF plane views on the target GPU/driver. The normalized
shader operates on exact GL R/RG storage; synthetic GL textures and EGLImages
prove sampling and ownership mechanics, not successful real DMA-BUF export or
memory/modifier layout. A non-external-only flag or image creation alone is not
evidence of correct numeric interpretation. Verify true NV12/P010 source
exports with known pixel patterns, black/near-black code values, all siting
positions, odd dimensions, shared and distinct fds, and acquire/release fences.
Then define an explicit immutable accepted-format/modifier policy that
preserves legacy clients while making every advertised color-representation
request fulfillable. Wire matrix/range/siting to surface commit validation
(including queued/synchronized attachments, destroyed buffer/resources and
unsupported combinations) before any YUV advertisement. Y-inverted storage and
other modifier/format families remain unqualified rather than guessed.
Prove mode transitions, capture, cursor/software composition, mixed SDR/HDR,
and equivalent KMS plane behavior before considering direct scanout.

No hardware path was certified by this change.
