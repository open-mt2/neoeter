# Vulkan render backend (experimental)

Selected at configure time with `-DNEOETER_RENDERER=VK`. The desktop OpenGL
backend stays the default and the reference implementation; `RenderState`,
`DrawCall` and the façade above them are shared with GL and GLES.

## What it is

`src/platform/base/backends/vk/VulkanRenderBackend.cpp` implements the
`IRenderBackend` seam the D3D9 compatibility façade talks to. The facade and
everything above it are unchanged; the backend translates the `RenderState`
snapshot into Vulkan pipeline state and one GLSL 450 shader pair
(`backends/vk/shaders/fixed_function.{vert,frag}`) compiled to SPIR-V at build
time with `glslc` and embedded in the binary. Instance API version is 1.1;
device extensions are enabled only when the physical device offers them
(`VK_EXT_custom_border_color`, `VK_KHR_sampler_mirror_clamp_to_edge`) and
`fillModeNonSolid` is queried from `VkPhysicalDeviceFeatures`.

## Pipeline state and the pipeline key

One pipeline per distinct key (`struct PipelineKey`), cached in a map:

- blend: enable, src, dst (D3DBLEND values);
- depth: enable, write, compare func;
- raster: cull mode, fill mode (solid / wireframe / point), primitive topology;
- vertex layout: `hasColor`, `hasTexCoord`, `hasTexCoord1`, `hasNormal`,
  `posRHW`, and the baked `stride` plus `colorOffset`, `texOffset`,
  `texOffset1`, `normalOffset` (Vulkan bakes the attribute binding into the
  pipeline, so the offsets are part of the key);
- target: `targetFormat` (0 offscreen colour format, 1 swapchain), the colour
  attachment `VkFormat`, `hasDepth` (render pass carries a depth attachment),
  `flipWinding` (clip-Y mirror for render targets);
- write state: `colorWriteMask` (D3DRS_COLORWRITEENABLE bits) and `alphaWrite`
  (0 for the glow pass of the two-pass specular split).

The fixed-function stage (texture combines, alpha test, fog, lighting) is
uniform-driven in the shader, so it does not multiply pipelines. `render_pins`
(CTest) varies one key field at a time and asserts that each variation changes
the frame and that re-drawing the baseline returns the baseline hash.

## Uniforms and shaders

- **FrameData**: one 1568-byte std140 block per draw in a dynamic uniform
  buffer (`static_assert(sizeof(FrameData) == 1568)`): matrices, texture/alpha/
  fog state, the fixed-function lighting state (light flags, global ambient,
  material, 8 lights with eye-space position/direction, diffuse/ambient/
  specular, attenuation, spot cutoff/exponent), the inverse-transpose normal
  matrix and both texture stages (ops, arguments, TCI mode, texture matrix,
  sampler state).
- **Vertex input**: loc0 position (`vec3`), loc1 colour (`R8G8B8A8_UNORM`),
  loc2/loc4 texcoords (`vec2`, stage 0 and stage 1), loc3 normal (`vec3`).
  Attributes the FVF does not carry point at offset 0 and are ignored through
  the state flags.
- **Texture stages**: stages 0 and 1 only (`kRenderMaxTextureStages` is 8 in
  the seam; the backend applies 0-1). The fragment shader implements the full
  D3DTOP colour table used by the client/engine: DISABLE, SELECTARG1/2,
  MODULATE/2X/4X, ADD, ADDSIGNED/ADDSIGNED2X, SUBTRACT, BLENDDIFFUSEALPHA (12),
  BLENDTEXTUREALPHA, BLENDTEXTUREALPHAPM, BLENDFACTORALPHA, BLENDCURRENTALPHA,
  PREMODULATE, the four `*ALPHA_ADDCOLOR`/`*INVALPHA_ADDCOLOR` aliases,
  MULTIPLYADD, LERP; and the stage-1 alpha table mirrors GL for ops 1-10. The
  argument matrix covers TEXTURE, DIFFUSE, CURRENT, TFACTOR, SPECULAR (aliased
  to the primary colour), TEMP (current), CONSTANT (texture factor), COMPLEMENT
  and ALPHAREPLICATE.
- **Texgen**: TCI modes 0-4 (passthru, camera-space position, camera-space
  normal, camera-space reflection vector, sphere map) plus the stage texture
  matrices (`D3DTTFF_COUNT2`/`PROJECTED`); a stage with no per-vertex UV falls
  back to the eye-linear position map, like GL.
- **Two-pass specular**: when stage 1 is `MODULATEALPHA_ADDCOLOR` with a live
  stage-1 texture, `Draw` submits the base draw with stage 1 disabled and a
  second additive pass (`SRCALPHA`/`ONE`, alpha write off, z-write off,
  `LESSEQUAL`), gated by the texture-factor alpha. This mirrors the GL split.
  It is a shared approximation, not the exact D3D9 `MODULATEALPHA_ADDCOLOR`
  formula (which also uses the destination alpha): the common client cases
  match, arbitrary destination-alpha modulation does not.
- **Lighting**: emissive, material and global ambient, 8 directional/point/
  spot lights with attenuation, spot cutoff/exponent and Blinn-Phong specular,
  in eye space with the inverse-transpose normal matrix.
- **Fog**: vertex fog linear/exp/exp2 on perspective projections; eye-space
  distance is `|z|` or `length(viewPos.xyz)` with `D3DRS_RANGEFOGENABLE`
  (table fog ignores it, as in D3D9).
- **Alpha test**: fragment `discard`, same boundary rule as GL.

## Textures and samplers

- **Formats**: `A8R8G8B8` (BGRA swizzle on upload), `X8R8G8B8` (alpha forced
  255), `R8G8B8`, 16-bit `R5G6B5`/`A1R5G5B5`/`A4R4G4B4` (CPU expand) and
  `DXT1`/`DXT3`/`DXT5` (CPU BC1/BC2/BC3 decode with the Mesa fixed-weight
  rounding and BC1 punch-through). `Caps().dxt1/dxt5` are true.
- **Uploads**: `UploadTextureLevel`/`FinalizeTexture` stage level data through a
  blocking one-time submit; a same-size `FinalizeTexture` re-uploads every
  level and a mid-frame update snapshots to a fresh image/view so already
  recorded draws keep their contents. Both return `bool`; failures propagate to
  the façade (`E_FAIL`) and keep the texture dirty for a retry.
- **Sampler cache**: the key carries `hasMips`, both address modes (WRAP,
  MIRROR, CLAMP, BORDER, MIRRORONCE), min/mag/mip filters and the border
  colour. `maxLod = VK_LOD_CLAMP_NONE` when the texture has a chain; the
  mipmap mode follows the D3D mip filter and a single-level texture uses a
  non-mipmap min filter. Samplers are per stage.
- **Border**: `VK_EXT_custom_border_color` with the per-sampler border colour
  when the device offers it, otherwise a clamp with a logged fallback.
- **MIRRORONCE**: `VK_KHR_sampler_mirror_clamp_to_edge` when offered, otherwise
  logged fallback to clamp.
- **Descriptor staleness**: descriptor sets are keyed by `(slot, generation,
  viewEpoch, sampler key)`; `viewEpoch` is bumped by `FinalizeTexture` so a
  re-finalized texture never reuses a set pointing at a destroyed view.

## Render targets and depth of field

- **Targets** (`BindRenderTarget`/`BindDepthStencil`/`BindDepthTexture`): a
  colour texture (recreated with `COLOR_ATTACHMENT` usage on its first
  render-target bind, cached descriptors dropped), optionally paired with a
  depth-only surface (`CreateDepthStencil`) or a sampleable depth texture
  (`CreateDepthTexture`). Render passes and framebuffers are cached by
  attachment view/format/extent; images are transitioned from tracked layouts
  (colour and depth enter as attachments, colour ends in
  `SHADER_READ_ONLY_OPTIMAL`), colour rebind detaches depth, and the default
  target is the backend-owned offscreen image (`R8G8B8A8_UNORM` + `D32_SFLOAT`)
  or the swapchain while presenting. A storage-less seam texture (never
  uploaded) is a documented no-op target: Clear/Draw succeed untouched. A
  recognised texture whose upload/allocation failed, a mip-chained colour
  target, a colour/depth size mismatch or a failed lazy bind leaves the target
  invalid: Clear/Draw return false (façade E_FAIL) and no other target is
  modified. Destroyed handles restore the default target.
- **Clear**: begins the render pass if it is not active, then
  `vkCmdClearAttachments` over the whole target. `D3DCLEAR_TARGET` and
  `D3DCLEAR_ZBUFFER` (only when a depth attachment exists) are honoured;
  `D3DCLEAR_STENCIL` is a no-op (D32 has no stencil aspect) and the D3D9 clear
  rects are ignored. A clear issued before any target exists (the D3D9 device
  clears the back buffer during creation) is an expected silent no-op.
- **Depth of field**: `PostProcessDepthOfField` is a real GLSL 450 pass
  (`shaders/dof.{vert,frag}`): linearised depth, circle of confusion and the
  12-tap disc blur, sampling the scene colour and depth textures with cached
  descriptors and 28-byte push constants, restoring the viewport and scissor.

## Swapchain and presentation

The window layer creates the SDL Vulkan surface and hands it to the backend
(`GetNativeInstance`/`AttachSurface`); the backend owns the swapchain (format
fallback R8G8B8A8 -> B8G8R8A8 -> SRGB, FIFO, per-image views/framebuffers,
acquire/present semaphores), presents in `Present()` and recreates the
swapchain when the surface extent changes. The presented path uses a
negative-height viewport with the winding adjusted, and converts the viewport
and scissor rows; `test_vulkan_present` covers hidden presentation, resize and
the validation layer.

## Per-frame buffers, lifetime and failure results

- One command buffer per frame; dynamic uniform ring starts at 8192 slots and
  the vertex/index ring at 64 MiB. Both grow by doubling when a frame exceeds
  them (`[VK] uniform ring grown: 8192 -> 16384 slots`, `[VK] vertex ring grown:
  ... bytes`); the replaced buffers are held in `pendingBuffers` until the
  queue is idle and cached set-0 descriptors are dropped. A draw that still
  cannot fit fails the result instead of being dropped.
- `Clear`, `Draw`, `BeginFrame`, `Present` and the texture uploads return
  `bool`; the façade surfaces `E_FAIL` (the client's `UnlockRect` keeps the
  texture dirty for a retry). `render_capacity` (CTest) records 10,000 draws in
  one frame and asserts all succeed, the growth log line is present and no
  `exhausted` line appears.
- Resources released mid-frame go to `pendingDestroy` and are destroyed after
  the queue is idle. Synchronisation is one submit plus `vkQueueWaitIdle` (no
  fences, no double-buffering): correct, with blocking texture uploads — an
  accepted limit, not a parity gap.
- **Descriptor pools**: 1,024 sets per pool (1,024 dynamic uniform buffers,
  2,048 image descriptors). When the budget is reached — or the driver rejects
  an allocation — the pool is retired, the set caches are dropped and a fresh
  pool is created; retired pools die with the frame's pending resources.
  Lavapipe does not enforce descriptor pool limits (2,200 over-budget sets
  succeed), so the budget accounting is what bounds this backend on the test
  driver. `render_churn` and `render_churn_validation` drive 80 draws against a
  32-set budget (`OPENMT2_VK_DESC_POOL_SETS`); `render_churn --headless`
  (CTest `render_churn_headless`) presents without Readback and exercises the
  same bound through the BeginFrame idle flush (`OPENMT2_VK_DESC_POOL_MAX_LIVE=1`
  faults an unflushed retired pool).
- **Validation messenger**: the instance enables `VK_EXT_debug_utils` when
  offered and installs a debug utils messenger, so the validation layer
  reports through it; `run_validation.sh` fails on any `VUID-`/`SYNC-`/
  `Validation Error`/`Validation Warning` line and skips (77) when no messenger
  was installed. It also requires the loader's `Insert instance layer
  "VK_LAYER_KHRONOS_validation"` line (`VK_LOADER_DEBUG=layer`), proving the
  layer actually loaded. `vulkan_present_validation` and
  `vulkan_present_resize_validation` cover the same-layout reopen and the
  resize/reacquire path.
- **Frame errors**: the drain at the start of `BeginFrame`, the frame
  submit and the final `Present` wait propagate their `VkResult`. A failed
  drain, acquire (non-OUT_OF_DATE), record, recreate or present latches
  `frameFailed`: every later BeginFrame/Clear/Draw/Readback/Present returns
  false until teardown, and pending resources are destroyed only after a
  successful queue wait. A wait that does not prove completion (other than
  `VK_ERROR_DEVICE_LOST`, which is completion-equivalent) latches
  `completionUnproven`; uploads, mip finalisation and one-time submissions are
  then rejected before touching staging storage or the queue. A failed upload
  or mip-finalise destination stays owned in the pending-destroy quarantine
  until a proven wait retires it. An unproven teardown retires nothing: the
  destructor transfers the backend owner (device, children and quarantine) to
  the process-lifetime retained-quarantine registry instead of deleting it, so
  `Platform_ResetRenderBackend()` and a new backend instance do not lose it.
  The transfer links the already-live owner into an intrusive singly linked
  list with a zero-initialized static head: no allocation, no throw, no
  capacity limit, so a host-allocation failure at teardown cannot turn the
  unproven path into `std::terminate` and the owner stays drainable.
  `DrainRetainedQuarantine()` retries `vkDeviceWaitIdle` on each retained
  device; on success or `VK_ERROR_DEVICE_LOST` it destroys the quarantined
  view/image/memory and the rest of the owner and removes it from the
  registry, while a still-unproven wait leaves the owner intact. An owner that
  never sees a proven wait stays in the registry until process exit (retained,
  not unreachable). An out-of-date acquire recreates the swapchain
  and retries; a post-acquire recording failure consumes `imageAvailable` with
  an empty submit, waits, marks the swapchain dirty and recovers;
  `RecreateSwapchain` checks `vkDeviceWaitIdle`. The fault hooks
  `OPENMT2_VK_FAULT` (`drain_wait`, `present_wait`, `acquire_out_of_date`,
  `acquire_fail`, `record_fail`, `recreate_fail`, `onetime_wait`,
  `upload_wait`, `finalize_wait`, `destroy_idle_fail`, `destroy_idle_lost`)
  pin each path via `vulkan_fault_*` CTests; `upload_wait` is bounded to the
  upload/finalise submission so a later successful wait drains the quarantine.
  The `vulkan_fault_upload_wait_unproven` witness also denies host allocation
  across the registry handoff and the failed drain retry.
- **Texture-target readback**: texture images carry
  `VK_IMAGE_USAGE_TRANSFER_SRC_BIT`, so `Readback` while a texture render
  target is bound copies from a valid usage; a failed upload bumps the view
  epoch so a cached descriptor set never points at a dropped view.

## Capabilities

`Caps()`: `maxTextureSize` from `VkPhysicalDeviceLimits`, `dxt1`/`dxt5` true,
`fixedFunction` false (shader-based), `twoSidedStencil` false,
`separateAlphaBlend` false, `fillModeNonSolid` from the device feature
(true on lavapipe; the golden scene draws real wireframe edges).

## Documented exceptions and limits

- **Texture stages 2-7**: the façade and `RenderState` carry 8 stages, the
  backend applies stages 0-1. No client or engine call ever sets a stage state
  above 1; GL (stages 0-1), GLES (stages 0-1) and VK all ignore stages 2-7, so
  this is declared unsupported parity and pinned by `render_pins` (a texture
  bound at stages 2-7 must not change the frame).
- **`D3DFVF_PSIZE`**: the 4 bytes are skipped in the vertex layout on every
  backend; the seam has no point-size state (`gl_PointSize = 1.0`).
- **Clear rects**: ignored (full-target clear), as in GL/GLES.
- **Mip-chained textures as colour targets**: rejected as an invalid target
  (the sampled view covers every level; an attachment view must have
  `levelCount` 1) and the draw/clear fails honestly. GL/GLES accept the same
  binding; no client target uses a mip chain.
- **Projective texture boundary**: VK divides the projective texture
  coordinate per vertex and interpolates the result; GL/GLES divide per
  fragment. Sample points away from the boundary match exactly (`render_pins`
  projective pins); pixels exactly on the u/q = 0.5 seam can differ by one
  texel. Documented exception, not a parity bug.
- **`D3DCLEAR_STENCIL`**: no-op; no depth format carries a stencil aspect
  (D32_SFLOAT; depth16 on GL/GLES) and there is no stencil test state in the
  seam (`twoSidedStencil` false).
- **Stages/arguments outside the client set**: `D3DTA_SPECULAR` aliases the
  primary colour, `D3DTA_TEMP` aliases current, `D3DRS_COLORVERTEX` is carried
  but inert (the D3D material-source render states are not in the seam), and
  `D3DRS_BLENDFACTOR` / `D3DBLEND_BLENDFACTOR` do not exist in the compat
  header or the seam at all. Pinned by `render_pins` and `fvf_specular`.
- **Fog**: perspective projections only; table fog ignores `RANGEFOGENABLE`.
- **lavapipe limit**: the software Vulkan ICD used by the test harness hangs in
  `vkQueueWaitIdle` above roughly 126 draws in a single command buffer (125 OK
  / 127 hang, measured also before the ring growth). The golden scene
  `many_draws` therefore draws 100 quads; a 10,000-draw frame is covered
  record-only by `render_capacity` (no submit).
- **Hardware drivers**: RADV differs from the llvmpipe/lavapipe golden at exact
  texel boundaries on the nearest-sampled scenes; the goldens are pinned to the
  Mesa 22.3.6 software environment documented in
  `src/render/tests/golden/render/README.md`.

## Build and test

```bash
cmake -S . -B build-vk -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTS=ON -DNEOETER_RENDERER=VK
cmake --build build-vk --parallel
# software Vulkan (lavapipe, pinned golden environment)
VK_LOADER_DRIVERS_SELECT='lvp_icd*' build-vk/src/neoeter/render/tests/test_render_golden
# hardware Vulkan (RADV)
build-vk/src/neoeter/render/tests/test_render_golden
```

The Vulkan build requires Vulkan headers and a GLSL-to-SPIR-V compiler.
Validation and presentation tests additionally require the Khronos validation
layer and a display (Xvfb for headless tests). See
[renderer test instructions](../src/render/tests/README.md).

## Recorded software test results

60 synthetic golden scenes, 160x120, GL/VK/GLES raw pixel hashes equal on 57
scenes on the pinned software stack; the 3 coverage-edge exceptions are
`line_list` (line rasterisation, 99.99%, max_delta 208, mae 0.011, not
raw-equal GL/VK), `fill_wireframe` (99.90%, max_delta 216, mae 0.098 on
GL/VK) and `fill_point` (GLES polygon-mode `[EXC]`, see
`docs/gles-backend.md`):

| Check | Result |
|---|---|
| `render_golden` (lavapipe) | 60/60 |
| `render_golden_validation` (Khronos validation, headless image) | 0 `VUID` / validation lines |
| `vulkan_present`, `vulkan_present_validation`, `vulkan_present_resize` | pass (Xvfb, headless image) |
| `render_caps`, `render_capacity`, `render_pins` | pass |
| Offline testroom default suite (earlier integration snapshot) | 13/13 per backend |

Real-game smoke runs also completed on the VM. Frames captured at different
wall-clock times are not deterministic visual comparisons; no matched-workload
performance conclusion follows from those runs. Hardware-driver differences
must be investigated separately.

## Shared with the GLES backend

- The `RenderState` snapshot and the D3D9 façade above the seam.
- The fixed-function combine / texgen / alpha-test / fog / lighting logic (the
  same tables in the GLSL ES 3.00 and GLSL 450 shaders; only the language
  version and uniform plumbing differ).
- The golden test harness: same scenes, same goldens, same pixel comparison.
