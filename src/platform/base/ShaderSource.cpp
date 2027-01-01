#include <Neoeter/Platform/Base/ShaderSource.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <limits.h>
#include <mach-o/dyld.h>
#include <unistd.h>
#else
#include <limits.h>
#include <unistd.h>
#endif

// The dev-build source-tree fallback is compiled out when a test/packaging
// probe defines NEOETER_DISABLE_SOURCE_SHADER_DIR, so a missing packaged
// payload cannot be masked by a source checkout on the build machine.
#if defined(NEOETER_SOURCE_SHADER_DIR) && !defined(NEOETER_DISABLE_SOURCE_SHADER_DIR)
#define NEOETER_HAS_SOURCE_SHADER_DIR 1
#endif

namespace Neoeter
{
	namespace
	{
		// Lexical normalization: collapses repeated separators, "." and ".."
		// without touching the filesystem. Keeps a Windows drive prefix and
		// converts separators to '/'.
		std::string NormalizePath(const std::string& path)
		{
			if (path.empty())
				return path;

			std::string prefix;
			bool absolute = false;
			std::size_t start = 0;
#if defined(_WIN32)
			if (path.size() >= 2 && path[1] == ':' &&
				((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')))
			{
				prefix = path.substr(0, 2);
				start = 2;
			}
			if (start < path.size() && (path[start] == '/' || path[start] == '\\'))
				absolute = true;
#else
			if (path[0] == '/' || path[0] == '\\')
				absolute = true;
#endif

			std::vector<std::string> parts;
			for (std::size_t i = start; i <= path.size();)
			{
				std::size_t j = i;
				while (j < path.size() && path[j] != '/' && path[j] != '\\')
					++j;
				std::string segment = path.substr(i, j - i);
				if (!segment.empty() && segment != ".")
				{
					if (segment == "..")
					{
						if (!parts.empty() && parts.back() != "..")
							parts.pop_back();
						else if (!absolute)
							parts.push_back(segment);
					}
					else
					{
						parts.push_back(segment);
					}
				}
				i = j + 1;
			}

			std::string result = prefix;
			if (absolute)
				result += '/';
			for (std::size_t i = 0; i < parts.size(); ++i)
			{
				if (i > 0)
					result += '/';
				result += parts[i];
			}
			return result.empty() ? std::string(".") : result;
		}

		// Full path of the running executable ("" when unavailable). The working
		// directory and PATH are never consulted.
		std::string ExecutablePath()
		{
#if defined(_WIN32)
			char path[MAX_PATH] = {};
			DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
			if (length == 0 || length >= MAX_PATH)
				return std::string();
			return std::string(path, (std::size_t)length);
#elif defined(__APPLE__)
			uint32_t size = 0;
			_NSGetExecutablePath(nullptr, &size);
			if (size == 0)
				return std::string();
			std::vector<char> buffer((std::size_t)size + 1, '\0');
			if (_NSGetExecutablePath(buffer.data(), &size) != 0)
				return std::string();
			char resolved[PATH_MAX] = {};
			if (::realpath(buffer.data(), resolved) != nullptr)
				return std::string(resolved);
			return std::string(buffer.data());
#else
			char path[PATH_MAX] = {};
			ssize_t length = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
			if (length <= 0)
				return std::string();
			return std::string(path, (std::size_t)length);
#endif
		}

		bool ReadWholeFile(const std::string& path, std::string* out, std::string* error)
		{
			errno = 0;
			std::FILE* file = std::fopen(path.c_str(), "rb");
			if (!file)
			{
				if (error)
					*error = std::string("open failed: ") + std::strerror(errno);
				return false;
			}

			std::string data;
			char buffer[4096];
			std::size_t count = 0;
			while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
				data.append(buffer, count);

			bool readOk = std::ferror(file) == 0;
			int readErrno = errno;
			std::fclose(file);
			if (!readOk)
			{
				if (error)
					*error = std::string("read failed: ") + std::strerror(readErrno);
				return false;
			}
			if (data.empty())
			{
				if (error)
					*error = "file is empty";
				return false;
			}
			*out = data;
			return true;
		}

		bool IsAbsolutePath(const char* path)
		{
#if defined(_WIN32)
			if (path[0] == '\\' || path[0] == '/')
				return true;
			return path[0] != '\0' && path[1] == ':';
#else
			return path[0] == '/';
#endif
		}
	}

	std::string ShaderExecutableDirectory(const char* executablePath)
	{
		if (!executablePath || executablePath[0] == '\0')
			return std::string();
		std::string full(executablePath);
		std::size_t slash = full.find_last_of("/\\");
		if (slash == std::string::npos)
			return std::string();
		if (slash == 0)
			return full.substr(0, 1);
		return full.substr(0, slash);
	}

	std::vector<std::string> ShaderSearchRoots(const char* executablePath, const char* shaderDirEnv)
	{
		std::vector<std::string> roots;
		if (shaderDirEnv && shaderDirEnv[0] != '\0')
		{
			// Explicit override: authoritative, no fallback to the other roots.
			roots.push_back(NormalizePath(shaderDirEnv));
			return roots;
		}

		std::string exeDir = ShaderExecutableDirectory(executablePath);
		if (!exeDir.empty())
		{
			roots.push_back(NormalizePath(exeDir + "/shaders"));
			roots.push_back(NormalizePath(exeDir + "/../share/neoeter/shaders"));
			roots.push_back(NormalizePath(exeDir + "/../lib/neoeter/shaders"));
		}
#ifdef NEOETER_HAS_SOURCE_SHADER_DIR
		roots.push_back(NormalizePath(NEOETER_SOURCE_SHADER_DIR));
#endif
		return roots;
	}

	bool LoadShaderSource(const char* relativePath, std::string* out, std::string* error)
	{
		if (out)
			out->clear();
		if (error)
			error->clear();

		if (!out)
		{
			if (error)
				*error = "shader output buffer is null";
			return false;
		}
		if (!relativePath || relativePath[0] == '\0')
		{
			if (error)
				*error = "shader path is empty";
			return false;
		}
		if (IsAbsolutePath(relativePath))
		{
			if (error)
				*error = std::string("shader path must be relative: ") + relativePath;
			return false;
		}

		std::string executable = ExecutablePath();
		std::vector<std::string> roots = ShaderSearchRoots(
			executable.empty() ? nullptr : executable.c_str(), std::getenv("NEOETER_SHADER_DIR"));
		std::string relative(relativePath);
#ifdef NEOETER_HAS_SOURCE_SHADER_DIR
		const std::string sourceRoot = NormalizePath(NEOETER_SOURCE_SHADER_DIR);
#endif

		if (roots.empty())
		{
			if (error)
				*error = std::string("no shader directory available (executable path unknown, "
					"NEOETER_SOURCE_SHADER_DIR not defined) for ") + relativePath;
			return false;
		}

		std::string tried;
		for (const std::string& root : roots)
		{
			std::string rootPath = root;
			if (!rootPath.empty() && rootPath.back() != '/' && rootPath.back() != '\\')
				rootPath += '/';

			std::vector<std::string> candidates;
			candidates.push_back(rootPath + relative);
#ifdef NEOETER_HAS_SOURCE_SHADER_DIR
			// The source tree keeps each backend's shaders in a "shaders"
			// subdirectory (backends/<backend>/shaders/<file>) while the
			// installed tree namespaces by backend (shaders/<backend>/<file>).
			if (root == sourceRoot)
			{
				std::size_t slash = relative.find('/');
				if (slash != std::string::npos)
					candidates.push_back(rootPath + relative.substr(0, slash) + "/shaders/" +
						relative.substr(slash + 1));
			}
#endif

			for (const std::string& path : candidates)
			{
				std::string text;
				std::string readError;
				if (ReadWholeFile(path, &text, &readError))
				{
					*out = text;
					return true;
				}
				if (!tried.empty())
					tried += " | ";
				tried += path + " (" + readError + ")";
			}
		}

		if (error)
			*error = std::string("shader source not found: ") + relativePath + "; tried: " + tried;
		return false;
	}
}
