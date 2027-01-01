#include <support/TestAssert.h>

#include <Neoeter/Platform/Base/ShaderSource.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// Shader source loader contract:
// - resolves gl/dof.vert from a different working directory (never the cwd);
// - NEOETER_SHADER_DIR is an authoritative override;
// - exe-relative roots: <exedir>/shaders, <exedir>/../share/neoeter/shaders,
//   <exedir>/../lib/neoeter/shaders, then the dev source tree;
// - a missing file returns false with the tried paths in the error text;
// - on failure *out is empty (no partial output).

static std::string TestTempDir(const char* tag)
{
#if defined(_WIN32)
	(void)tag;
	return std::string();
#else
	char templatePath[] = "/tmp/neoeter_shader_test_XXXXXX";
	char* dir = ::mkdtemp(templatePath);
	TEST_ASSERT_MSG(dir != nullptr, "mkdtemp failed");
	(void)tag;
	return std::string(dir);
#endif
}

static void WriteFile(const std::string& path, const std::string& content)
{
#if !defined(_WIN32)
	std::FILE* file = std::fopen(path.c_str(), "wb");
	TEST_ASSERT_MSG(file != nullptr, "test fixture open failed");
	if (!content.empty())
		TEST_ASSERT(std::fwrite(content.data(), 1, content.size(), file) == content.size());
	std::fclose(file);
#else
	(void)path;
	(void)content;
#endif
}

static void SetEnvOverride(const char* value)
{
#if defined(_WIN32)
	if (value)
		_putenv_s("NEOETER_SHADER_DIR", value);
	else
		_putenv_s("NEOETER_SHADER_DIR", "");
#else
	if (value)
		setenv("NEOETER_SHADER_DIR", value, 1);
	else
		unsetenv("NEOETER_SHADER_DIR");
#endif
}

int main()
{
	std::string source;
	std::string error;

	TEST_SECTION("exe directory is extracted from an explicit executable path");
	TEST_ASSERT(Neoeter::ShaderExecutableDirectory("/opt/neoeter/bin/openmt2") == "/opt/neoeter/bin");
	TEST_ASSERT(Neoeter::ShaderExecutableDirectory("C:\\neoeter\\bin\\openmt2.exe") == "C:\\neoeter\\bin");
	TEST_ASSERT(Neoeter::ShaderExecutableDirectory("openmt2").empty());
	TEST_ASSERT(Neoeter::ShaderExecutableDirectory("").empty());
	TEST_ASSERT(Neoeter::ShaderExecutableDirectory(nullptr).empty());
	TEST_PASS("both separators handled, bare names yield no directory");

	TEST_SECTION("exe-relative candidate order and relocation");
	{
		std::vector<std::string> roots = Neoeter::ShaderSearchRoots("/opt/neoeter/bin/openmt2", nullptr);
		TEST_ASSERT(roots.size() >= 3);
		TEST_ASSERT(roots[0] == "/opt/neoeter/bin/shaders");
		TEST_ASSERT(roots[1] == "/opt/neoeter/share/neoeter/shaders");
		TEST_ASSERT(roots[2] == "/opt/neoeter/lib/neoeter/shaders");
		TEST_ASSERT(roots.size() <= 4);
		if (!roots.empty() && roots.size() == 4)
			TEST_ASSERT(roots[3].find("backends") != std::string::npos);

		std::vector<std::string> relocated = Neoeter::ShaderSearchRoots("/srv/moved/bin/openmt2", nullptr);
		TEST_ASSERT(relocated.size() == roots.size());
		TEST_ASSERT(relocated[0] == "/srv/moved/bin/shaders");
		TEST_ASSERT(relocated[1] == "/srv/moved/share/neoeter/shaders");
		TEST_ASSERT(relocated[2] == "/srv/moved/lib/neoeter/shaders");

		std::vector<std::string> messy =
			Neoeter::ShaderSearchRoots("/opt/./neoeter//bin/./openmt2", "");
		TEST_ASSERT(messy.size() == roots.size());
		TEST_ASSERT(messy[0] == "/opt/neoeter/bin/shaders");
		TEST_ASSERT(messy[1] == "/opt/neoeter/share/neoeter/shaders");
		TEST_ASSERT(messy[2] == "/opt/neoeter/lib/neoeter/shaders");

		std::vector<std::string> noExe = Neoeter::ShaderSearchRoots("openmt2", nullptr);
		TEST_ASSERT(noExe.size() == (roots.size() == 4 ? 1u : 0u));
	}
	TEST_PASS("roots are <exedir>/shaders, ../share/neoeter/shaders, ../lib/neoeter/shaders, source");

	TEST_SECTION("environment override is the only root and is normalized");
	{
		std::vector<std::string> roots = Neoeter::ShaderSearchRoots("/opt/neoeter/bin/openmt2", "/tmp/override/");
		TEST_ASSERT(roots.size() == 1);
		TEST_ASSERT(roots[0] == "/tmp/override");
	}
	TEST_PASS("NEOETER_SHADER_DIR replaces the exe-relative and source roots");

	TEST_SECTION("resolves from the build-time shader dir regardless of cwd");
#if !defined(_WIN32)
	SetEnvOverride(nullptr);
	std::string tempDir = TestTempDir("cwd");
	TEST_ASSERT(::chdir(tempDir.c_str()) == 0);
	TEST_ASSERT(Neoeter::LoadShaderSource("gl/dof.vert", &source, &error));
	TEST_ASSERT(error.empty());
	TEST_ASSERT(source.find("#version 120") == 0);
	TEST_ASSERT(source.find("gl_Position = gl_Vertex;") != std::string::npos);
	TEST_ASSERT(Neoeter::LoadShaderSource("gl/dof.frag", &source, &error));
	TEST_ASSERT(source.find("#version 120") == 0);
	TEST_ASSERT(source.find("uFocus") != std::string::npos);
	TEST_PASS("gl/dof.vert and gl/dof.frag resolved from a temp cwd");
#endif

	TEST_SECTION("NEOETER_SHADER_DIR override wins");
#if !defined(_WIN32)
	std::string overrideDir = TestTempDir("override");
	TEST_ASSERT(::mkdir((overrideDir + "/gl").c_str(), 0700) == 0);
	const std::string marker = "// override marker\n";
	WriteFile(overrideDir + "/gl/dof.vert", marker);
	SetEnvOverride(overrideDir.c_str());
	source = "stale";
	TEST_ASSERT(Neoeter::LoadShaderSource("gl/dof.vert", &source, &error));
	TEST_ASSERT(source == marker);
	TEST_ASSERT(error.empty());
	TEST_PASS("override directory takes precedence over the build-time dir");

	TEST_SECTION("override is authoritative: no fallback for a missing file");
	source = "stale";
	error.clear();
	TEST_ASSERT(!Neoeter::LoadShaderSource("gl/dof.frag", &source, &error));
	TEST_ASSERT(source.empty());
	TEST_ASSERT(error.find("gl/dof.frag") != std::string::npos);
	TEST_ASSERT(error.find(overrideDir) != std::string::npos);
	TEST_ASSERT(error.find("tried:") != std::string::npos);
	TEST_PASS("missing file under the override fails with the tried path");

	TEST_SECTION("missing file fails honestly with tried paths");
	SetEnvOverride(nullptr);
	source = "stale";
	error.clear();
	TEST_ASSERT(!Neoeter::LoadShaderSource("gl/does_not_exist.vert", &source, &error));
	TEST_ASSERT(source.empty());
	TEST_ASSERT(error.find("gl/does_not_exist.vert") != std::string::npos);
	TEST_ASSERT(error.find("/shaders/gl/does_not_exist.vert") != std::string::npos);
	TEST_ASSERT(error.find("/share/neoeter/shaders/gl/does_not_exist.vert") != std::string::npos);
	TEST_ASSERT(error.find("tried:") != std::string::npos);
	TEST_PASS("error names the relative path and every tried root");

	TEST_SECTION("empty file is an error, never an empty source");
	std::string emptyDir = TestTempDir("empty");
	TEST_ASSERT(::mkdir((emptyDir + "/gl").c_str(), 0700) == 0);
	WriteFile(emptyDir + "/gl/empty.vert", "");
	SetEnvOverride(emptyDir.c_str());
	source = "stale";
	TEST_ASSERT(!Neoeter::LoadShaderSource("gl/empty.vert", &source, &error));
	TEST_ASSERT(source.empty());
	TEST_ASSERT(error.find("empty") != std::string::npos);
	SetEnvOverride(nullptr);
	TEST_PASS("empty shader file is rejected");

	TEST_SECTION("invalid requests are rejected");
	source = "stale";
	TEST_ASSERT(!Neoeter::LoadShaderSource("/abs/path.vert", &source, &error));
	TEST_ASSERT(source.empty());
	TEST_ASSERT(error.find("relative") != std::string::npos);
	TEST_ASSERT(!Neoeter::LoadShaderSource("", &source, &error));
	TEST_ASSERT(source.empty());
	TEST_ASSERT(!Neoeter::LoadShaderSource(nullptr, &source, &error));
	TEST_ASSERT(source.empty());
	TEST_PASS("absolute and empty paths are rejected");
#endif

	std::printf("test_shader_source: ALL PASS\n");
	return 0;
}
