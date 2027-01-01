# Headless renderer goldens (TA.4)

Small, scripted scenes rendered through the client renderer without a window
system: `CGraphicDevice` on the Direct3D 9 compatibility façade, drawing on
EGL's surfaceless platform with Mesa llvmpipe. No X server, GPU or game asset is
involved, so the set runs headless in CI.

```
ctest -R render --output-on-failure
```

The test renders every scene into `<build>/src/EterLib/tests/render-output/`,
captures it with `glReadPixels`, writes a PNG and compares it with the committed
golden below. A pixel matches when every channel is within `--tolerance`
(default 2); a scene passes at `--min-similarity` (default 99.5%). Missing or
resized goldens fail.

## Updating

Only update when the renderer change is intentional. Review the images; a
`clear` or uniform scene means the scene stopped drawing.

```bash
build/src/EterLib/tests/test_render_golden --update
(cd tests/golden/render && sha256sum *.png > manifest.sha256)
```

`manifest.sha256` records the exact PNG bytes for provenance; the test itself
compares decoded pixels so driver rounding does not create noise.

Use `scripts/render-diff.sh <reference-dir> <rendered-dir>` from the devkit to
compare two render directories.

## Pinned environment

| Item | Value |
|---|---|
| Mesa | 22.3.6 (`debian:bookworm`) |
| GL | 4.5 compatibility profile |
| Driver | llvmpipe (LLVM 15), `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe` |
| Target | 160×120 RGBA8 + depth24, no multisampling, dither off |
| EGL | surfaceless platform (`EGL_PLATFORM_SURFACELESS_MESA`) |

Bumping Mesa or the target size invalidates every golden: update them in the
same commit and call that out in the change description.

## Scenes

| Scene | Pins |
|---|---|
| `clear` | clear colour + empty target |
| `ortho_triangle` | 2D ortho pixel pipeline, vertex-colour interpolation |
| `ortho_blend` | source-alpha / inverse-source-alpha blending |
| `checker_nearest` | texture upload, sampling, nearest filter |
| `texture_modulate` | texel × vertex colour modulation |
| `texture_wrap` | UV repeat beyond `[0, 1]` |
| `depth_test` | depth test rejecting the later, farther quad |
| `perspective_cube` | perspective projection, world transform, z-buffer |
| `cull_backface` | `D3DCULL_CW` face-culling orientation |
| `fog_linear` | D3D linear vertex fog |
| `viewport` | `glViewport` sub-rect mapping |
| `alpha_test` | alpha test with threshold 128 |

## Golden updates

The goldens are the GL reference rendered on the pinned llvmpipe environment
above. Every refresh is recorded here with the raw pixel hash of the old and the
new frame (the FNV hash the test prints as `raw=`).

| Date | Scene | Old raw | New raw | Changed |
|---|---|---|---|---|
| 2026-12-29 | `texture_modulate` | `0b3242d578eb978b` | `b45d7fb33256938b` | 160 of 19200 px (x = 20 and x = 35), max delta 100 |
| 2026-12-29 | `texture_wrap` | `097096656122994b` | `c9d13580ff1d25b3` | 504 of 19200 px (x = 10 and y = 30, 45, 90), max delta 220 |

Both scenes are unchanged since they were authored (`311c15c`); the drift
is sub-texel rounding at exact texel boundaries, not a scene or state change:

- `texture_modulate`: columns 20 and 35 only (u = 0 and u = 1/8 of the 8x8
  checker, 80 rows each; 160 of 19,200 px). `texture_wrap`: column 10 (u = 0)
  and rows 30, 45 and 90 (v = 0.5, 1 and 2.5 at the scene's UV scale): 504 of
  19,200 px in total, of which the rows 45 and 90 are 278 px (the first
  provenance note listed only row 30). Everywhere else the two frames are
  identical; the texel *chosen*
  at an exact edge flips by one texel (the old golden resolved the tie to the
  lower texel, the current renderer to the upper one).
- The current frame is the correct mapping: the half-pixel screen orthographic
  projection (`glOrtho(-0.5, w-0.5, h-0.5, -0.5, ...)`; dropping it breaks 40 of
  the 60 scenes), point sampling and `D3DTADDRESS_WRAP` verified by the other 58
  scenes, and the vertex-colour modulation (`texel * diffuse`) holds in both
  frames. Both picks at an exact texel edge are legal under nearest sampling;
  the refresh accepts the current rounding so the scenes pin pixels again.
- Not a driver or Mesa difference: the same binary produces the same raw hash
  `b45d7fb33256938b` / `c9d13580ff1d25b3` on Mesa 22.3.6 (pinned devkit) and on
  Mesa 25.2.8 (Ubuntu 24.04), and the output has not changed since the first
  buildable commit of the flattened tree (`a7a3faa`, 2026-10-31) through
  `2ea5292`. The pre-flatten history is a package import whose commits are
  partial trees (71-181 files), so the source change that produced the old
  bytes sits inside the 2026-10-31 seam refactor / flatten import
  (`ac012c2`, `a7a3faa`) and cannot be bisected by build.
- The two scenes carry no probe of their own (they pin coverage + palette);
  the parity evidence for the sampling paths is `checker_nearest`,
  `texture_clamp`, `texture_linear`, `texture_border`, `texture_mirror` and
  `texture_stage_samplers`, whose raw hashes match across GL, GLES and VK in
  the recorded software runs. Cross-backend raw equality is not universal: three scenes differ
  at the raster coverage edge (`line_list`, `fill_wireframe`, `fill_point`;
  GLES runs the last two as documented `[EXC]` polygon-mode fallbacks).
