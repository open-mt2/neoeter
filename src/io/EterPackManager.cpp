#include <Neoeter/IO/StdAfx.h>
#include <Neoeter/Platform/Port.h>

#include <fstream>
#include <iterator>
#include <chrono>
#include <cstdio>
#include <cassert>
#include <filesystem>
#include <algorithm>

namespace fs = std::filesystem;

static std::string FindCaseInsensitiveFile(const std::string& path)
{
	if (Neoeter::Platform::FileExists(path.c_str()))
		return path;

	std::error_code ec;
	fs::path p(path);
	fs::path parent = p.parent_path();
	if (parent.empty()) parent = ".";
	std::string filename = p.filename().string();
	std::string lowerFilename = filename;
	std::transform(lowerFilename.begin(), lowerFilename.end(), lowerFilename.begin(), ::tolower);

	if (fs::is_directory(parent, ec))
	{
		for (const auto& entry : fs::directory_iterator(parent, ec))
		{
			std::string entryName = entry.path().filename().string();
			std::string entryLower = entryName;
			std::transform(entryLower.begin(), entryLower.end(), entryLower.begin(), ::tolower);
			if (entryLower == lowerFilename)
			{
				return (parent / entryName).string();
			}
		}
	}
	return "";
}

// Every sibling directory whose name matches `path` ignoring case. Assets
// extracted from Windows packs can end up split across e.g. ETC/ and etc/,
// which Windows treats as one folder.
static std::vector<std::string> FindCaseInsensitiveDirs(const std::string& path)
{
	std::vector<std::string> result;

	std::error_code ec;
	fs::path p(path);
	fs::path parent = p.parent_path();
	if (parent.empty()) parent = ".";
	std::string lowerFilename = p.filename().string();
	std::transform(lowerFilename.begin(), lowerFilename.end(), lowerFilename.begin(), ::tolower);

	if (fs::is_directory(parent, ec))
	{
		for (const auto& entry : fs::directory_iterator(parent, ec))
		{
			if (!entry.is_directory(ec))
				continue;
			std::string entryName = entry.path().filename().string();
			std::string entryLower = entryName;
			std::transform(entryLower.begin(), entryLower.end(), entryLower.begin(), ::tolower);
			if (entryLower == lowerFilename)
				result.push_back((parent / entryName).string());
		}
	}

	// Register the exact-case folder last so its files win on conflicts.
	std::stable_partition(result.begin(), result.end(),
						  [&](const std::string& dir)
						  { return fs::path(dir).filename() != p.filename(); });
	return result;
}

#include <Neoeter/IO/EterPackManager.h>

#if __has_include(<Neoeter/Platform/Base/Debug.h>)
#include <Neoeter/Platform/Base/Debug.h>
#include <Neoeter/Platform/Base/CRC32.h>
#include <Neoeter/Platform/Base/Timer.h>
#ifndef timeGetTime
#define timeGetTime ELTimer_GetMSec
#endif
#else
#define TraceError(...)               \
	do {                              \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n");        \
	} while (0)
#define Tracef(...)                   \
	do {                              \
		fprintf(stdout, __VA_ARGS__); \
	} while (0)
// Platform.h (pulled in by StdAfx.h) already provides timeGetTime().
#endif

#include <Neoeter/IO/Folder.h>
#include <Neoeter/IO/ZIP.h>

static std::string NormalizeSeparators(const std::string& path)
{
	std::string res = path;
	for (char& ch : res)
	{
		if (ch == '\\')
			ch = '/';
	}
	return res;
}

// Names are relative to the pack root. Older data and callers still spell the
// asset root as an absolute Windows path, so that one prefix is dropped here,
// on indexing and on lookup alike.
std::string CEterPackManager::ConvertFileName(std::string fileName)
{
	std::string convertedFileName = fileName;
	stl_lowers(convertedFileName);

	for (size_t i = 0; i < convertedFileName.length(); i++)
	{
		if (convertedFileName[i] == '\\')
			convertedFileName[i] = '/';
	}

	static const std::string legacyRoot = "d:/ymir work/";
	if (convertedFileName.rfind(legacyRoot, 0) == 0)
		convertedFileName.replace(0, legacyRoot.length(), "ymir work/");

	return convertedFileName;
}

bool CEterPackManager::CompareName(const char* c_szDirectoryName, uint32_t /*dwLength*/, const char* c_szFileName)
{
	const char* c_pszSrc = c_szDirectoryName;
	const char* c_pszCmp = c_szFileName;

	while (*c_pszSrc)
	{
		if (*(c_pszSrc++) != *(c_pszCmp++))
			return false;

		if (!*c_pszCmp)
			return false;
	}

	return true;
}

struct TimeChecker
{
		TimeChecker(const char* name) : name(name)
		{
			baseTime = timeGetTime();
		}
		~TimeChecker()
		{
			printf("load %s (%u)\n", name, timeGetTime() - baseTime);
		}

		const char* name;
		uint32_t baseTime;
};

std::string CEterPackManager::ResolveName(const std::string& fileName)
{
	std::string name = ConvertFileName(fileName);
	std::lock_guard<std::mutex> lock(m_redirectMutex);
	for (int hop = 0; hop < 16 && !m_redirects.empty(); ++hop)
	{
		auto it = m_redirects.find(name);
		if (it == m_redirects.end())
			break;
		name = it->second;
	}
	return name;
}

void CEterPackManager::SetRedirect(const std::string& from, const std::string& to)
{
	std::string key = ConvertFileName(from);
	std::string value = ConvertFileName(to);
	std::lock_guard<std::mutex> lock(m_redirectMutex);
	m_redirects[key] = value;
}

bool CEterPackManager::RemoveRedirect(const std::string& from)
{
	std::string key = ConvertFileName(from);
	std::lock_guard<std::mutex> lock(m_redirectMutex);
	return m_redirects.erase(key) != 0;
}

void CEterPackManager::SetOverride(const std::string& fileName, TPackDataPtr data)
{
	std::string key = ConvertFileName(fileName);
	std::lock_guard<std::mutex> lock(m_redirectMutex);
	if (data)
		m_overrides[key] = std::move(data);
	else
		m_overrides.erase(key);
}

bool CEterPackManager::RemoveOverride(const std::string& fileName)
{
	std::string key = ConvertFileName(fileName);
	std::lock_guard<std::mutex> lock(m_redirectMutex);
	return m_overrides.erase(key) != 0;
}

void CEterPackManager::SetResolveHook(TResolveHook hook)
{
	std::lock_guard<std::mutex> lock(m_redirectMutex);
	m_resolveHook = hook ? std::make_shared<TResolveHook>(std::move(hook)) : nullptr;
}

void CEterPackManager::ClearRedirects()
{
	std::lock_guard<std::mutex> lock(m_redirectMutex);
	m_redirects.clear();
	m_overrides.clear();
	m_resolveHook.reset();
}

int CEterPackManager::GetFromRedirectLayer(const std::string& fileName, TPackDataPtr* dataPtr, std::string& resolved)
{
	resolved = ResolveName(fileName);

	std::shared_ptr<TResolveHook> hook;
	{
		std::lock_guard<std::mutex> lock(m_redirectMutex);
		auto it = m_overrides.find(resolved);
		if (it != m_overrides.end())
		{
			if (dataPtr)
				*dataPtr = it->second;
			return 1;
		}
		hook = m_resolveHook;
	}

	// The hook runs unlocked so it may call back into the manager.
	if (hook && (*hook)(resolved, dataPtr))
		return (!dataPtr || *dataPtr) ? 1 : 0;

	return 0;
}

bool CEterPackManager::Get(const std::string& fileName, TPackDataPtr& dataPtr)
{
	std::string resolved;
	if (GetFromRedirectLayer(fileName, &dataPtr, resolved))
		return true;

	// Keep the caller's spelling for loose files unless a redirect applied.
	return GetOriginal(resolved == ConvertFileName(fileName) ? fileName : resolved, dataPtr);
}

bool CEterPackManager::GetOriginal(const std::string& fileName, TPackDataPtr& dataPtr)
{
	if (m_iSearchMode == SEARCH_FILE_FIRST)
	{
		if (GetFromFile(fileName, dataPtr))
			return true;

		return GetFromPack(fileName, dataPtr);
	}

	if (GetFromPack(fileName, dataPtr))
		return true;

	return GetFromFile(fileName, dataPtr);
}

bool CEterPackManager::Get(const std::string& fileName, std::stringstream& dataStream)
{
	CEterPackManager::TPackDataPtr data;
	if (!Get(fileName, data))
		return false;

	// Copy the data from the pack into the file sstream
	dataStream.str("");
	dataStream.clear();
	std::copy(data->begin(), data->end(), std::ostream_iterator<char>(dataStream));

	return true;
}

struct FinderLock
{
		FinderLock(CRITICAL_SECTION& cs) : p_cs(&cs)
		{
			EnterCriticalSection(p_cs);
		}

		~FinderLock()
		{
			LeaveCriticalSection(p_cs);
		}

		CRITICAL_SECTION* p_cs;
};

bool CEterPackManager::GetFromPack(const std::string& fileName, TPackDataPtr& dataPtr)
{
	FinderLock lock(m_csFinder);

	std::string strFileName = ConvertFileName(fileName);

	auto pkFileItem = m_FileMap.find(strFileName);

	if (pkFileItem == m_FileMap.end())
	{
#ifdef _DEBUG
		TraceError("CANNOT_FIND_PACK_FILE [%s]", strFileName.c_str());
#endif

		return false;
	}

	auto data = std::make_shared<std::vector<char>>();
	if (!pkFileItem->second->getFile(strFileName, data))
		return false;

	// Set dataPtr to the retrieved data pointer
	dataPtr = data;

	return true;
}

bool CEterPackManager::GetFromFile(const std::string& fileName, TPackDataPtr& dataPtr)
{
	std::string normalizedPath = NormalizeSeparators(fileName);

	// Try to open the file with exact case first, then normalized lowercase
	std::ifstream file(normalizedPath, std::ios::binary);
	if (!file.is_open())
	{
		std::string lowerPath = ConvertFileName(fileName);
		file.open(lowerPath, std::ios::binary);
		if (!file.is_open())
			return false;
	}

	// Read the file's contents
	dataPtr = std::make_shared<std::vector<char>>(
		std::istreambuf_iterator<char>(file),
		std::istreambuf_iterator<char>());
	return true;
}

bool CEterPackManager::isExistInPack(const char* c_szFileName)
{
	std::string strFileName = ConvertFileName(c_szFileName);

	auto pkFileItem = m_FileMap.find(strFileName);

	if (pkFileItem == m_FileMap.end())
		return false;

	if (!pkFileItem->second)
		return false;

	return pkFileItem->second->fileExists(strFileName.c_str());
}

bool CEterPackManager::isExist(const char* c_szFileName)
{
	std::string resolved;
	if (GetFromRedirectLayer(c_szFileName, nullptr, resolved))
		return true;

	if (resolved != ConvertFileName(c_szFileName))
		return isExistOriginal(resolved.c_str());
	return isExistOriginal(c_szFileName);
}

bool CEterPackManager::isExistOriginal(const char* c_szFileName)
{
	std::string normPath = NormalizeSeparators(c_szFileName);
	std::string lowerPath = ConvertFileName(c_szFileName);

	if (m_iSearchMode == SEARCH_PACK_FIRST)
	{
		if (isExistInPack(c_szFileName))
			return true;

		return (_access(normPath.c_str(), 0) == 0) || (_access(lowerPath.c_str(), 0) == 0);
	}

	if (Neoeter::Platform::FileExists(normPath.c_str()) || Neoeter::Platform::FileExists(lowerPath.c_str()))
		return true;

	return isExistInPack(c_szFileName);
}

bool CEterPackManager::PackExists(const std::string& name, const std::string& container)
{
	std::string normName = NormalizeSeparators(name);
	if (container == "FOLDER")
	{
		std::string realFolder = FindCaseInsensitiveFile(normName);
		return !realFolder.empty();
	}
	else if (container == "ZIP")
	{
		std::string realZip = FindCaseInsensitiveFile(normName + ".zip");
		return !realZip.empty();
	}

	throw std::runtime_error("Unexpected container type: " + container + "!");
}

bool CEterPackManager::RegisterPack(const std::string& name, const std::string& container)
{
	auto it = m_PackMap.find(name);

	if (it != m_PackMap.end())
		return true;

	try
	{
		std::string normName = NormalizeSeparators(name);
		std::shared_ptr<FileProvider> pack;

		// Determine requested container type
		if (container == "FOLDER")
		{
			std::vector<std::string> realFolders = FindCaseInsensitiveDirs(normName);
			if (realFolders.empty()) realFolders.push_back(normName);

			for (auto const& realFolder : realFolders)
			{
				pack = std::make_shared<Folder>(realFolder);
				for (auto const& fileName : pack->listFiles())
					m_FileMap[fileName] = pack;
			}

			m_PackMap.insert({name, pack});
			return true;
		}
		else if (container == "ZIP")
		{
			std::string realZip = FindCaseInsensitiveFile(normName + ".zip");
			if (realZip.empty()) realZip = normName + ".zip";
			pack = std::make_shared<ZIP>(realZip);
		}
		else
			throw std::runtime_error("Unexpected container type: " + container + "!");

		// Load container data
		auto packFiles = pack->listFiles();

		for (auto const& fileName : packFiles)
			m_FileMap[fileName] = pack;

		m_PackMap.insert({name, pack});

		return true;
	}
	catch (std::exception& e)
	{
#ifdef _DEBUG
		Tracef("Unable to load file provider '%s': %s\n", name.c_str(), e.what());
#else
		(void)e;
#endif

		return false;
	}
}

void CEterPackManager::SetSearchMode(bool bPackFirst)
{
	m_iSearchMode = bPackFirst ? SEARCH_PACK_FIRST : SEARCH_FILE_FIRST;
}

int CEterPackManager::GetSearchMode()
{
	return m_iSearchMode;
}

CEterPackManager::CEterPackManager() : m_iSearchMode(SEARCH_FILE_FIRST)
{
	InitializeCriticalSection(&m_csFinder);
}

CEterPackManager::~CEterPackManager()
{
	DeleteCriticalSection(&m_csFinder);
}

const CEterPackManager::TFileMap& CEterPackManager::GetFileMap()
{
	return this->m_FileMap;
}

std::vector<CEterPackManager::SPackInfo> CEterPackManager::GetPackInfos()
{
	FinderLock lock(m_csFinder);

	std::unordered_map<const FileProvider*, std::size_t> fileCounts;
	for (const auto& file : m_FileMap)
		++fileCounts[file.second.get()];

	std::vector<SPackInfo> packInfos;
	packInfos.reserve(m_PackMap.size());

	for (const auto& pack : m_PackMap)
	{
		if (!pack.second)
			continue;

		SPackInfo info;
		info.name = pack.first;
		info.container = pack.second->getContainerType();
		info.fileCount = fileCounts[pack.second.get()];
		packInfos.push_back(info);
	}

	std::sort(packInfos.begin(), packInfos.end(),
			  [](const SPackInfo& left, const SPackInfo& right)
			  { return left.name < right.name; });

	return packInfos;
}

std::vector<CEterPackManager::SFileInfo> CEterPackManager::GetPackFiles(const std::string& packName)
{
	FinderLock lock(m_csFinder);

	auto packIt = m_PackMap.find(packName);
	if (packIt == m_PackMap.end() || !packIt->second)
		return {};

	std::vector<SFileInfo> files;
	for (const std::string& fileName : packIt->second->listFiles())
	{
		SFileInfo info;
		info.name = fileName;
		if (!packIt->second->getFileSize(fileName, info.size))
			info.size = 0;
		files.push_back(info);
	}

	std::sort(files.begin(), files.end(),
			  [](const SFileInfo& left, const SFileInfo& right)
			  { return left.name < right.name; });

	return files;
}
