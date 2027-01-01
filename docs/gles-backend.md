# OpenGL ES 3 render backend

Experimental backend selected at configure time with `-DNEOETER_RENDERER=GLES`.
The desktop OpenGL backend (`src/platform/base/backends/gl/`) stays the default
and the reference implementation; the `RenderState` snapshot, `DrawCall` and the
D3D9 façade are shared with GL and VK.

## What it is

`src/platform/base/backends/gles/GLESRenderBackend.cpp` implements the
`IRenderBackend` seam. ES 3.0 has no fixed-function pipeline, so the whole
fixed-function stage is emulated by one GLSL ES 3.00 program
(`#version 300 es`, vertex + fragment source embedded in the backend) while the
states ES still has natively are applied directly.

- **Vertex shader**: `uProj * uView * uWorld * position` (D3DCOLOR BGRA swizzle),
  per-stage texture coordinate generation and texture matrices, eye-space
  position and normal, fixed-function lighting (global ambient, material, 8
  directional/point/spot lights with attenuation, cutoff and specular via the
  inverse-transpose modelview normal matrix), eye-space fog distance and
  `gl_PointSize = 1.0`.
- **Fragment shader**: both texture stages with the D3DTOP combine tables,
  D3DTA argument matrix, `D3DRS_TEXTUREFACTOR`, alpha test in the 8-bit alpha
  domain (fragment alpha and `ARGREF` quantised round-to-nearest to 0..255
  before the comparison, then `discard`), linear/exp/exp2 fog.
- **Native ES state**: blend, depth test/write/compare, cull (D3D clockwise
  front face), viewport, scissor, colour write mask, clear, FBO render targets,
  per-stage sampler objects.

The renderer assumes the D3D depth range: the client and the test harness call
`glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE)` through `GL_EXT_clip_control`
when Mesa exposes it (`MSWindow`, `OffscreenGL`); without it the depth range is
the GL default and depth comparisons differ.

## Texture stages, texgen and combines

- **Stages 0-1**, like GL and VK (`kRenderMaxTextureStages` is 8 in the seam; a
  bind at stage >= 2 is ignored and stages 2-7 are not applied).
- **Colour combine**: `CombineColor` implements the D3DTOP table used by the
  client/engine: DISABLE, SELECTARG1/2, MODULATE/2X/4X, ADD, ADDSIGNED,
  ADDSIGNED2X, SUBTRACT, BLENDDIFFUSEALPHA (12), BLENDTEXTUREALPHA,
  BLENDTEXTUREALPHAPM, BLENDFACTORALPHA, BLENDCURRENTALPHA, PREMODULATE, the
  four `*ALPHA_ADDCOLOR`/`*INVALPHA_ADDCOLOR` aliases, MULTIPLYADD, LERP.
- **Alpha combine**: the stage-1 alpha table mirrors GL op-for-op (DISABLE /
  SELECTARG1/2 / ADD / ADDSIGNED / SUBTRACT / default).
- **Arguments**: TEXTURE, DIFFUSE, CURRENT, TFACTOR, SPECULAR (aliased to the
  primary colour), TEMP (current), CONSTANT (texture factor), COMPLEMENT and
  ALPHAREPLICATE; GL's operand rules for DISABLE/SELECTARG2 are reproduced.
- **Texgen**: `StageTexCoord` handles TCI modes 0-4 (passthru, camera-space
  position, camera-space normal, camera-space reflection vector, sphere map)
  plus the stage texture matrices (`D3DTTFF_COUNT2`/`PROJECTED`); a stage with
  no per-vertex UV falls back to the eye-linear position map.
- **Two-pass specular**: `Draw` issues the base draw with stage 1 disabled and
  a second additive pass (`SRCALPHA`/`ONE`, destination alpha masked with
  `glColorMask`, z-write off, `LESSEQUAL`), gated by the texture-factor alpha —
  the same split as GL.

## Textures and samplers

- **Formats**: `A8R8G8B8` (CPU swizzle to RGBA8), `X8R8G8B8` (alpha forced
  255), `R8G8B8`, 16-bit `R5G6B5`/`A1R5G5B5`/`A4R4G4B4` (CPU expand), and
  `DXT1`/`DXT3`/`DXT5` through `GL_EXT_texture_compression_s3tc` when the
  driver exposes it (`Caps().dxt1/dxt5` follow the extension).
- **Mips**: level uploads and `FinalizeTexture` apply the chain; a mip filter
  is only used when the texture has mips, otherwise the min filter is the
  non-mipmap one. Sampler state is per stage through sampler objects
  (`glBindSampler`), so the same texture bound to both units keeps two states,
  and the depth-of-field pass unbinds them.
- **Address modes**: WRAP, CLAMP, MIRROR (`GL_MIRRORED_REPEAT`), MIRRORONCE
  (`GL_MIRROR_CLAMP_TO_EDGE_EXT` when present, else a logged clamp fallback),
  and BORDER through `GL_EXT_texture_border_clamp` with a per-sampler border
  colour when the extension is present; without it the border mode falls back
  to clamp with one logged `[GLES] texture border clamp unsupported` line.
- **Uploads and finalisation** return `bool`; failures propagate to the façade
  (`E_FAIL`).

## Render targets and depth of field

- **Targets**: colour texture FBO (`BindRenderTarget`), depth-only renderbuffer
  (`CreateDepthStencil`, `GL_DEPTH_COMPONENT16`) or a sampleable depth texture
  (`CreateDepthTexture`, `GL_DEPTH_COMPONENT24`); a colour rebind detaches the
  depth attachment like GL, and binding the default target restores framebuffer
  0. A storage-less seam texture is the documented no-op target (Clear/Draw
  succeed untouched); a failed upload/allocation, an incomplete FBO or a
  colour/depth size mismatch leaves the target invalid: Clear/Draw return false
  (façade E_FAIL) and leave other targets untouched. Same contract in GL
  and `RenderBackend.h`.
- **Clear**: `glClear` over the whole bound target; depth write is forced on for
  the clear. D3D9 clear rects are ignored and `D3DCLEAR_STENCIL` is a no-op (no
  stencil storage on ES: depth16 renderbuffer / depth24 texture only).
- **Depth of field**: `PostProcessDepthOfField` is a real ES 3.00 port of the
  GL pass: linearised depth, circle of confusion and the 12-tap disc blur,
  sampling the scene colour and depth textures, restoring the bound textures,
  sampler bindings and viewport afterwards.

## Raster state

- Scissor (`glScissor` with the seam rect, clamped by the driver), colour write
  mask (`glColorMask`, plus the alpha mask of the glow pass), cull and winding
  (flip in render targets), viewport (`glViewport` with the offset viewport
  rect), blend, depth test/write/compare, `D3DRS_RANGEFOGENABLE` (fog distance
  `length(viewPos.xyz)` with vertex fog; table fog ignores it).
- Fill mode: **not supported** — ES has no `glPolygonMode`. `Caps()
  .fillModeNonSolid` is false, the state is logged once
  (`[GLES] D3DFILL_WIREFRAME unsupported (no polygon mode in OpenGL ES);
  drawing solid`) and the golden scenes `fill_wireframe` / `fill_point` print
  `[EXC] api-limit=GLES` and are excluded from the image comparison (their
  probes still assert the documented solid fallback).
- Point primitives write `gl_PointSize = 1.0` (unwritten point size is
  undefined on ES); `D3DFVF_PSIZE` is skipped like everywhere else.
- Readback: `glReadPixels` RGBA, repacked to the seam's ARGB/BGRA contract,
  bottom-up rows like GL.
- **Full-target `Clear`**: the seam promises a whole-target clear, so `Clear`
  saves the scissor test, colour write mask and depth write mask, disables the
  scissor, opens both masks, clears and restores the saved state. A scissored
  or red-only draw before a clear cannot leak its state into the clear, as in
  GL and VK.
- **Error handling**: uploads, finalisation, clear, draws and depth of field
  poll `glGetError` after their GL calls (`DrainGLErrors` first, then
  `CheckGLError`) and return `false` when the call failed, so the façade
  reports `E_FAIL` instead of a silent success. Intentional no-ops (unknown
  render states, ignored stages) do not poll an error.

## Capabilities

`Caps()`: `maxTextureSize` from `GL_MAX_TEXTURE_SIZE`, `dxt1`/`dxt5` from
`GL_EXT_texture_compression_s3tc`, `fixedFunction` false (shader-emulated),
`fillModeNonSolid` false, `twoSidedStencil` false, `separateAlphaBlend` false.

## Documented exceptions and limits

- **Polygon mode** (wireframe/point fill): API limit, see above.
- **`D3DFVF_PSIZE`**: 4 bytes skipped in the vertex layout on every backend.
- **Clear rects** ignored; **`D3DCLEAR_STENCIL`** no-op, no stencil storage and
  no stencil test state in the seam.
- **Texture stages 2-7**: carried by the seam, not applied (same as GL and VK;
  pinned by `render_pins`).
- **Border colour / MIRRORONCE** need `GL_EXT_texture_border_clamp` /
  `GL_MIRROR_CLAMP_TO_EDGE_EXT`; without them the modes fall back to clamp with
  one logged line (the pinned software stack has both).
- **`D3DTA_SPECULAR`** aliases the primary colour, **`D3DTA_TEMP`** aliases
  current, **`D3DRS_COLORVERTEX`** is carried but inert, and
  `D3DRS_BLENDFACTOR`/`D3DBLEND_BLENDFACTOR` do not exist in the compat header
  or the seam (pinned by `render_pins`, `fvf_specular`).
- **Fog**: perspective projections only; table fog ignores `RANGEFOGENABLE`.
- **Hardware drivers**: radeonsi differs from the llvmpipe golden at exact
  texel boundaries on the nearest-sampled scenes (same raw hashes as desktop GL
  on the same driver), so the golden baseline is pinned to Mesa 22.3.6 llvmpipe
  in `src/render/tests/golden/render/README.md`.

## Build and test

```bash
cmake -S . -B build-gles -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTS=ON -DNEOETER_RENDERER=GLES
cmake --build build-gles --parallel
# software (pinned golden environment)
LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe build-gles/src/neoeter/render/tests/test_render_golden
# hardware (Mesa radeonsi, EGL surfaceless)
build-gles/src/neoeter/render/tests/test_render_golden
```

The golden test (`src/render/tests/render_golden.cpp`) is shared with GL and
VK: in a GLES build `OffscreenGL` creates an EGL surfaceless ES 3 context and
the same scenes and goldens run. Images and commands for the suite are in
`src/render/tests/README.md`.

## Recorded software test results

| Check | Result |
|---|---|
| `render_golden` (llvmpipe, 160x120, 60 scenes) | 58 passing, 2 documented `[EXC]` fill-mode fallbacks |
| `render_caps`, `render_capacity`, `render_pins` | pass, hashes equal to GL/VK |
| Offline testroom default suite (software rendering, earlier integration snapshot) | 13/13 per backend |


The hardware golden baseline can differ from software-rendered images. These results do not establish full hardware parity or performance equivalence.

## References

- `m2gles-port` (1500gb/m2gles-port): D3D9→GLES3 fixed-function facade in GLSL
  ES 3.00, used as a technical reference for the shader-based approach.
- Anubis2 APK analysis: native client port with a D3D9 compatibility layer on
  GLES 3 (arm64-v8a + x86_64), resources distributed separately.
