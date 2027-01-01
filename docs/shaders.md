# Shader sources

Backend shader sources live as files under
`src/platform/base/backends/<backend>/shaders/`. The Vulkan backend compiles
its GLSL to SPIR-V at build time and embeds the result; the GL and GLES
backends load GLSL source text at runtime through `Neoeter::LoadShaderSource`.

## Loader API

`include/Neoeter/Platform/Base/ShaderSource.h`:

```cpp
bool Neoeter::LoadShaderSource(const char* relativePath, std::string* out, std::string* error);

// Testable resolution pieces (explicit executable path, no process state):
std::string Neoeter::ShaderExecutableDirectory(const char* executablePath);
std::vector<std::string> Neoeter::ShaderSearchRoots(const char* executablePath, const char* shaderDirEnv);
```

- `relativePath` is relative to a shader root, e.g. `gl/dof.vert`. Absolute
  paths are rejected.
- The process working directory is never searched.
- Resolution order (each root is lexically normalized, so
  `<exedir>/../share/...` resolves to `<prefix>/share/...`):
  1. `NEOETER_SHADER_DIR` environment variable (absolute directory): tests and
     overrides. When set it is authoritative: the only root tried, a missing
     file fails instead of falling through.
  2. `<directory of the running executable>/shaders`
  3. `<exedir>/../share/neoeter/shaders` (installed prefix layout, binary in
     `<prefix>/bin`)
  4. `<exedir>/../lib/neoeter/shaders` (installed prefix layout, binary in
     `<prefix>/bin`)
  5. `NEOETER_SOURCE_SHADER_DIR` compile-time definition:
     `${CMAKE_CURRENT_SOURCE_DIR}/backends` of the `platform/base` package
     (`src/platform/base/backends` in this repository). Dev builds only; it is
     compiled out when the translation unit is built with
     `NEOETER_DISABLE_SOURCE_SHADER_DIR` (installed-build probe). The source
     tree keeps each backend's shaders in a `shaders` subdirectory, so
     `<backend>/<file>` is also tried as `<root>/<backend>/shaders/<file>`
     (e.g. `gl/dof.vert` -> `backends/gl/shaders/dof.vert`).
- On success `*out` holds the exact file bytes. On failure the function
  returns `false`, `*error` names the relative path and every path tried with
  its failure reason, and `*out` is left empty. An empty file is an error, never
  a silently empty source.

Consumers treat a `false` return as an honest failure of the shader program
(diagnostic on stderr, program creation fails) - they never compile a fallback.

## Platform notes

- Executable path: readlink `/proc/self/exe` on Linux, `GetModuleFileNameA` on
  Windows, `_NSGetExecutablePath` (+ `realpath`) on macOS (`__APPLE__`). Each
  branch is compiled only on its platform; other POSIX systems use the
  `/proc/self/exe` branch and return no exe directory if it is unavailable
  (then only the env override and the dev source root remain).

## Install rule and install tree

`cmake/NeoeterInstall.cmake` installs the GL and GLES shader files as component
`shaders`:

```
<prefix>/share/neoeter/shaders/gl/dof.vert
<prefix>/share/neoeter/shaders/gl/dof.frag
<prefix>/share/neoeter/shaders/gl/combine.frag
<prefix>/share/neoeter/shaders/gles/dof.vert
<prefix>/share/neoeter/shaders/gles/dof.frag
<prefix>/share/neoeter/shaders/gles/fixed_function.vert
<prefix>/share/neoeter/shaders/gles/fixed_function.frag
```

`cmake --install <build> --prefix <dir>` installs them with everything else;
`cmake --install <build> --prefix <dir> --component shaders` installs only the
payload. An installed binary in `<prefix>/bin` resolves
`<exedir>/../share/neoeter/shaders`, so the prefix is relocatable: moving or
renaming `<prefix>` keeps resolution working, and the working directory is
irrelevant.

Dev vs installed behaviour:

- In the build tree the binary finds nothing next to itself and falls through
  to `NEOETER_SOURCE_SHADER_DIR`, so a dev build runs without an install step.
- An installed/relocated build with no env override and no source checkout
  resolves step 3 (or 2 if `shaders/` sits next to the binary). If the payload
  was not installed and the build carries the dev fallback, the fallback can
  mask the gap on the build machine; `NEOETER_DISABLE_SOURCE_SHADER_DIR` (test
  probe) proves the packaged path is complete.
- Downstream packaging (devkit `dist/`): the devkit `scripts/build.sh` and
  `scripts/build-windows.sh` stage the `shaders` install component into
  `dist/share/neoeter/shaders/{gl,gles}` and mirror it to
  `dist/shaders/{gl,gles}`. The mirror is needed for the flat package layout
  (`dist/openmt2`): from `<exedir>/../share/...` the installed-prefix root would
  resolve outside the package, while `dist/shaders` is the first executable-relative root
  (`<exedir>/shaders`). From-source builds install the component from the
  build tree; `--neoeter-prefix <prefix>` builds copy
  `<prefix>/share/neoeter/shaders` instead (the prefix is produced by
  `cmake --install <build> --prefix <prefix> --component shaders`). A missing
  payload is an error, not a skip. The Windows script carries the same logic
  but is not covered by the automated checks. Note: a client linked against an
  installed prefix currently needs an explicit `-L<prefix>/lib` because the
  installed `NeoeterConfig.cmake` does not export the `neoeter_script` link
  name yet, and switching between prebuilt and from-source mode needs a clean
  build tree (the prebuilt flag is cached).

## Migrated shaders

| Backend | File | Symbol before |
|---|---|---|
| GL | `gl/shaders/dof.vert` | `s_vertexSource` in `backends/gl/GLRenderBackend.cpp` |
| GL | `gl/shaders/dof.frag` | `s_fragmentSource` in `backends/gl/GLRenderBackend.cpp` |
| GL | `gl/shaders/combine.frag` | `kCombineFragmentShader` in `backends/gl/GLRenderBackend.cpp` |
| GLES | `gles/shaders/fixed_function.vert` | `kVertexShader` in `backends/gles/GLESRenderBackend.cpp` |
| GLES | `gles/shaders/fixed_function.frag` | `kFragmentShader` in `backends/gles/GLESRenderBackend.cpp` |
| GLES | `gles/shaders/dof.vert` | `s_vertexSource` in `backends/gles/GLESRenderBackend.cpp` |
| GLES | `gles/shaders/dof.frag` | `s_fragmentSource` in `backends/gles/GLESRenderBackend.cpp` |

The extraction initially preserved the exact GLSL bytes of the former raw string
literals (sha256 verified against the removed literals); subsequent shader fixes
are maintained in the files. No inline GLSL source remains in the
GL or GLES backend C++; the Vulkan backend stays on build-time SPIR-V files.

## Tests

- `src/platform/base/tests/test_shader_source.cpp` (CTest `test_shader_source`)
  covers cwd independence, the env override, the authoritative override, missing
  files with tried paths, empty files, invalid paths, and the exe-relative
  candidate order (explicit exe path, relocation, normalization, override).
- `test_shader_source_installed` (CMake script
  `src/platform/base/tests/run_shader_installed_test.cmake`) builds the probe
  with `NEOETER_DISABLE_SOURCE_SHADER_DIR`, runs
  `cmake --install <build> --prefix <tmp> --component shaders`, renames the
  prefix, runs the probe from `<tmp>/bin` in an unrelated cwd with
  `NEOETER_SHADER_DIR` cleared, loads every GL/GLES shader through
  `<exedir>/../share/neoeter/shaders`, then deletes one file and requires the
  tried-paths failure (a missing payload is never masked).
