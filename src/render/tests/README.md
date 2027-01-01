# Renderer tests (GL / GLES / VK)

The renderer test suite is the same source for all three backends: configure the
build with `-DNEOETER_RENDERER=GL` (default, reference), `GLES` or `VK`, and run
`ctest`. `render_golden` renders 60 synthetic scenes into a 160x120 target and
compares them against `golden/render/*.png`; it is one CTest per backend. The
other CTest binaries cover the seam, capability honesty, per-frame capacity,
leftover state pins, descriptor/material churn and (VK only) swapchain
presentation and validation:

| CTest | What it pins |
|---|---|
| `render_golden` | 60 golden scenes + per-scene pixel probes (GLES `[EXC]` on `fill_wireframe`/`fill_point`) |
| `render_caps` | `Caps()` honesty (stencil/separate blend, fixed function, polygon fill) |
| `render_capacity` | record-only 10,000-draw frame, uniform/vertex ring growth, no `exhausted` line |
| `render_pins` | stages 2-7 ignored, COLORVERTEX inert, D3DTA aliases, PSIZE skip, pipeline key matrix, full-target Clear, combiner shader path (projective Q, fog, forced link failure), oversize upload `E_FAIL` |
| `render_churn` | 2 frames x 40 draws with a unique sampler key per draw and a texture generation per frame (VK `OPENMT2_VK_DESC_POOL_SETS=32`) |
| `render_golden_validation`, `render_churn_validation` (VK) | the same tests under `VK_LAYER_KHRONOS_validation` |
| `vulkan_present`, `vulkan_present_resize` (VK) | swapchain presentation, offset viewport, same-layout reopen; mid-run resize/reacquire |
| `vulkan_present_validation`, `vulkan_present_resize_validation` (VK) | the presentation tests under validation |

Test hooks (environment variables read by the backends):
- `OPENMT2_GL_COMBINE_FAIL=1` makes the GL combiner program unavailable so
  `render_pins` can prove `DrawPrimitiveUP` returns `E_FAIL` instead of drawing
  with program 0.
- `OPENMT2_VK_DESC_POOL_SETS=<n>` (4..1024) shrinks the VK descriptor pool set
  budget so `render_churn` forces pool recycles in a few frames.

Software drivers only: GL/GLES are pinned to Mesa 22.3.6 llvmpipe
(`LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe`, EGL surfaceless), VK to
lavapipe (`VK_LOADER_DRIVERS_SELECT=lvp_icd*`). See `golden/render/README.md`
for the pinned environment and the golden update log.

## Test environments

| Image | Used for | Contents |
|---|---|---|
| `ghcr.io/open-mt2/devkit:latest` | GL and GLES configure, build, ctest | Debian bookworm, Mesa 22.3.6 llvmpipe (GL 4.5 compat + GLES 3.0), no Vulkan headers |
| `openmt2-devkit-headless:local` | VK ctest, validation, presentation | devkit + Vulkan headers + `VK_LAYER_KHRONOS_validation` + Xvfb + a pinned image recipe |

For headless Vulkan validation and presentation, provision `openmt2-devkit-headless:local`
using `ci/build_headless_image.sh` in the [offline testroom](https://github.com/Okazakee/openmt2-testroom).
A native environment with the same dependencies also works. Without the Khronos validation layer,
`run_validation.sh` prints `SKIP: VK_LAYER_KHRONOS_validation is not installed`
and exits 77; CTest reports the test as **Skipped** (not Failed) because the
`render_golden_validation` and `vulkan_present_validation` tests set
`SKIP_RETURN_CODE 77`. A skipped validation test is not evidence of a clean
validation run: run it in the headless image.

## GL and GLES

```bash
# configure + build (swap in -DNEOETER_RENDERER=GLES for the ES build)
docker run --entrypoint /bin/bash --user "$(id -u):$(id -g)" -e HOME=/tmp \
  -v "$PWD/neoeter":/src:ro -v "$PWD/build-gl":/build \
  ghcr.io/open-mt2/devkit:latest -lc \
  'cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTS=ON \
     -DNEOETER_BUILD_TESTS=ON -DNEOETER_RENDERER=GL && cmake --build /build -j4'

# ctest (the source mount supplies the compile-time golden path)
docker run --entrypoint /bin/bash --user "$(id -u):$(id -g)" -e HOME=/tmp \
  -v "$PWD/neoeter":/src:ro -v "$PWD/build-gl":/build -w /build \
  ghcr.io/open-mt2/devkit:latest -lc \
  'LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe ctest --output-on-failure -j2'
```

## VK

Configure and build in the provisioned headless image, which includes Vulkan headers and `glslc`:

```bash
docker run --entrypoint /bin/bash --user "$(id -u):$(id -g)" -e HOME=/tmp \
  -v "$PWD/neoeter":/src:ro -v "$PWD/build-vk":/build \
  openmt2-devkit-headless:local -lc \
  'cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTS=ON \
     -DNEOETER_BUILD_TESTS=ON -DNEOETER_RENDERER=VK && cmake --build /build -j4'
```

Run the suite in the headless image (validation layer + Xvfb for the
presentation tests; `vulkan_present*` skip without a display):

```bash
docker run --entrypoint /bin/bash --user "$(id -u):$(id -g)" -e HOME=/tmp \
  -v "$PWD/neoeter":/src:ro -v "$PWD/build-vk":/build -w /build \
  openmt2-devkit-headless:local -lc \
  'Xvfb :99 -screen 0 1024x768x24 -nolisten tcp -ac >/tmp/xvfb.log 2>&1 & sleep 1;
   DISPLAY=:99 VK_LOADER_DRIVERS_SELECT="lvp_icd*" LIBGL_ALWAYS_SOFTWARE=1 \
   GALLIUM_DRIVER=llvmpipe ctest --output-on-failure -j2'
```

Validation and presentation only (what CI checks on VK):

```bash
docker run --entrypoint /bin/bash --user "$(id -u):$(id -g)" -e HOME=/tmp \
  -v "$PWD/neoeter":/src:ro -v "$PWD/build-vk":/build -w /build \
  openmt2-devkit-headless:local -lc \
  'Xvfb :99 -screen 0 1024x768x24 -nolisten tcp -ac >/tmp/xvfb.log 2>&1 & sleep 1;
   DISPLAY=:99 VK_LOADER_DRIVERS_SELECT="lvp_icd*" LIBGL_ALWAYS_SOFTWARE=1 \
   GALLIUM_DRIVER=llvmpipe \
   ctest -R "render_golden_validation|vulkan_present" --output-on-failure'
```

`render_golden_validation` runs the complete `render_golden` binary under
`VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation` through `run_validation.sh`,
which fails on any `VUID-`, `Validation Error` or `Validation Warning` line and
passes only when the log is clean.

## Known driver limits in this harness

- lavapipe (software Vulkan) hangs inside `vkQueueWaitIdle` above roughly 126
  draws in one command buffer (measured 125 OK / 127 hang).
  The golden scene `many_draws` therefore draws 100 quads; a 10,000-draw frame
  is covered record-only by `render_capacity` (no submit, no readback).
- The golden baseline is the Mesa 22.3.6 llvmpipe frame. Hardware drivers
  (radeonsi, RADV) differ at exact texel boundaries on the nearest-sampled
  scenes; see `docs/gles-backend.md` and `docs/vulkan-backend.md`.


## Target state, lifetime and presentation tests

| Test | Coverage |
|---|---|
| `render_targets` (GL/GLES/VK) | Target-state split: storage-less no-op succeeds untouched; failed allocation, mip-chain (VK) and colour/depth mismatch targets fail Clear/Draw and leave the other target untouched; D3D failed lazy bind returns E_FAIL and keeps the default target |
| `render_churn_headless` (VK) | 3 frames of Present-only churn with `OPENMT2_VK_DESC_POOL_SETS=32` and `OPENMT2_VK_DESC_POOL_MAX_LIVE=1` (retired pools must be flushed on the BeginFrame idle point) |
| `vulkan_fault_*` (VK, 6 tests) | `--fault` injects drain wait, present wait, OUT_OF_DATE acquire (recreate+retry), acquire failure, post-acquire record failure (semaphore recovery), recreate failure; every hard failure latches and blocks further frames |
| `render_pins` section 8a-8d | independent perspective fog (native Mesa too), fog+projective, projective Q, forced link failure |
| `vulkan_present --resize` | requires the window to report the requested new extent (240x180) and pixels at that size |
| `run_validation.sh` | requires `Insert instance layer "VK_LAYER_KHRONOS_validation"` in addition to the debug utils messenger |

## Alpha test comparison-domain probe

| Test | Coverage |
|---|---|
| `alpha_ref_probe` (GL/GLES/VK) | `test_alpha_ref_probe`: texture alpha 127/128/129 against ARGREF 128 (EQUAL/GREATER/LESS boundaries) and the binary32 drift case (stage ALPHAOP ADD 1 + 2 vs EQUAL 3). GLES asserts the 8-bit alpha-test domain comparison; GL/VK native paths run the shared cases. |
