// Test-only probe for the installed/relocated shader layout. Built without
// NEOETER_SOURCE_SHADER_DIR (NEOETER_DISABLE_SOURCE_SHADER_DIR) so the dev
// compile-time fallback cannot mask a missing packaged payload. It clears
// NEOETER_SHADER_DIR itself so every run is override-free.
//
// Usage:
//   shader_installed_probe expect-ok <relative shader path>
//   shader_installed_probe expect-fail <relative shader path>

#include <Neoeter/Platform/Base/ShaderSource.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#if defined(_WIN32)
#include <stdlib.h>
static void ClearShaderEnv()
{
	_putenv_s("NEOETER_SHADER_DIR", "");
}
#else
static void ClearShaderEnv()
{
	::unsetenv("NEOETER_SHADER_DIR");
}
#endif

int main(int argc, char** argv)
{
	ClearShaderEnv();
	if (argc != 3)
	{
		std::fprintf(stderr, "usage: shader_installed_probe expect-ok|expect-fail <relative path>\n");
		return 2;
	}
	const std::string mode = argv[1];
	const std::string relative = argv[2];

	std::string source;
	std::string error;
	const bool loaded = Neoeter::LoadShaderSource(relative.c_str(), &source, &error);

	if (mode == "expect-ok")
	{
		if (!loaded)
		{
			std::fprintf(stderr, "FAIL %s: %s\n", relative.c_str(), error.c_str());
			return 1;
		}
		if (!error.empty() || source.find("#version") == std::string::npos)
		{
			std::fprintf(stderr, "FAIL %s: unexpected load result\n", relative.c_str());
			return 1;
		}
		std::printf("OK %s\n", relative.c_str());
		return 0;
	}
	if (mode == "expect-fail")
	{
		if (loaded)
		{
			std::fprintf(stderr, "FAIL %s: unexpectedly loaded without payload\n", relative.c_str());
			return 1;
		}
		if (!source.empty())
		{
			std::fprintf(stderr, "FAIL %s: output not empty on failure\n", relative.c_str());
			return 1;
		}
		if (error.find("tried:") == std::string::npos ||
			error.find(relative) == std::string::npos)
		{
			std::fprintf(stderr, "FAIL %s: error missing tried paths: %s\n", relative.c_str(), error.c_str());
			return 1;
		}
		std::printf("ERR %s\n", error.c_str());
		return 0;
	}
	std::fprintf(stderr, "unknown mode: %s\n", mode.c_str());
	return 2;
}
