#pragma once

#include <string>
#include <vector>

namespace Neoeter
{
	// Directory part of an executable path ("" when the path has no directory
	// separator). Both '/' and '\\' are accepted as separators on every
	// platform; "/usr/bin/app" -> "/usr/bin", "app" -> "".
	std::string ShaderExecutableDirectory(const char* executablePath);

	// Shader roots in resolution order for an explicit executable path and
	// NEOETER_SHADER_DIR value (nullptr/empty = unset):
	//   1. shaderDirEnv when non-empty: authoritative, the only root
	//   2. <exedir>/shaders
	//   3. <exedir>/../share/neoeter/shaders (installed prefix layout)
	//   4. <exedir>/../lib/neoeter/shaders (installed prefix layout)
	//   5. NEOETER_SOURCE_SHADER_DIR (dev builds only; omitted when compiled
	//      with NEOETER_DISABLE_SOURCE_SHADER_DIR)
	// Paths are lexically normalized (repeated separators, "." and "..").
	std::vector<std::string> ShaderSearchRoots(const char* executablePath, const char* shaderDirEnv);

	// Loads a shader source file by a path relative to the shader roots. The
	// process working directory is never searched. Resolution order:
	//   1. NEOETER_SHADER_DIR (environment override, authoritative when set)
	//   2. <directory of the running executable>/shaders
	//   3. <exedir>/../share/neoeter/shaders (installed prefix layout)
	//   4. <exedir>/../lib/neoeter/shaders (installed prefix layout)
	//   5. NEOETER_SOURCE_SHADER_DIR (build-time source tree, dev builds); the
	//      source tree keeps shaders under <backend>/shaders/, so <backend>/<file>
	//      is also tried as <root>/<backend>/shaders/<file>
	// Returns true and stores the exact file bytes in *out on success. On
	// failure returns false, fills *error with the paths that were tried and
	// leaves *out empty (never a partial or silently empty source).
	bool LoadShaderSource(const char* relativePath, std::string* out, std::string* error);
}
