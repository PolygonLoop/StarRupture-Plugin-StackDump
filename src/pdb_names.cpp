#include "pdb_names.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstring>
#include <cwchar>
#include <iterator>

#include "plugin_helpers.h"

namespace
{
	constexpr int kMaxNames = 2;

	wchar_t g_names[kMaxNames][MAX_PATH] = {};
	size_t  g_lengths[kMaxNames] = {};
	int     g_count = 0;

	const wchar_t* AfterLastSlash(const wchar_t* path)
	{
		const wchar_t* name = path;
		for (const wchar_t* p = path; *p; ++p)
		{
			if (*p == L'\\' || *p == L'/')
			{
				name = p + 1;
			}
		}
		return name;
	}

	void Add(const wchar_t* name)
	{
		const size_t length = std::wcslen(name);
		if (length < 5 || length >= MAX_PATH || g_count >= kMaxNames)
		{
			return;
		}
		for (int i = 0; i < g_count; ++i)
		{
			if (_wcsicmp(g_names[i], name) == 0)
			{
				return; // already listed
			}
		}
		wcscpy_s(g_names[g_count], MAX_PATH, name);
		g_lengths[g_count] = length;
		++g_count;
	}

	// "<exe stem>.pdb" from the running executable's file name.
	bool NameFromExecutable(wchar_t (&out)[MAX_PATH])
	{
		wchar_t exePath[MAX_PATH * 2] = {};
		const DWORD length = ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
		if (length == 0 || length >= std::size(exePath))
		{
			return false;
		}
		const wchar_t* exeName = AfterLastSlash(exePath);
		const wchar_t* dot = std::wcsrchr(exeName, L'.');
		const size_t stem = dot ? static_cast<size_t>(dot - exeName) : std::wcslen(exeName);
		if (stem == 0 || stem + 5 > MAX_PATH)
		{
			return false;
		}
		std::wmemcpy(out, exeName, stem);
		wcscpy_s(out + stem, MAX_PATH - stem, L".pdb");
		return true;
	}

	// The PDB file name from the executable's CodeView (RSDS) debug record, read from the image
	// already in memory. Only the file name part is kept; the record's full path is the
	// developers' build path and is never logged.
	bool NameFromCodeView(wchar_t (&out)[MAX_PATH])
	{
		const auto* base = reinterpret_cast<const BYTE*>(::GetModuleHandleW(nullptr));
		if (!base)
		{
			return false;
		}
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		{
			return false;
		}
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE)
		{
			return false;
		}
		const DWORD imageSize = nt->OptionalHeader.SizeOfImage;
		const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
		if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_DEBUG_DIRECTORY)
			|| static_cast<ULONGLONG>(dir.VirtualAddress) + dir.Size > imageSize)
		{
			return false;
		}

		const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + dir.VirtualAddress);
		const size_t count = dir.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
		for (size_t i = 0; i < count; ++i)
		{
			const IMAGE_DEBUG_DIRECTORY& entry = entries[i];
			// RSDS layout: 'RSDS', 16-byte GUID, 4-byte age, then the path (UTF-8, terminated).
			if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || entry.AddressOfRawData == 0 || entry.SizeOfData <= 24
				|| static_cast<ULONGLONG>(entry.AddressOfRawData) + entry.SizeOfData > imageSize)
			{
				continue;
			}
			const BYTE* record = base + entry.AddressOfRawData;
			if (std::memcmp(record, "RSDS", 4) != 0)
			{
				continue;
			}
			const char* path = reinterpret_cast<const char*>(record + 24);
			const size_t pathLength = strnlen(path, entry.SizeOfData - 24);
			const char* name = path;
			for (size_t c = 0; c < pathLength; ++c)
			{
				if (path[c] == '\\' || path[c] == '/')
				{
					name = path + c + 1;
				}
			}
			const int nameLength = static_cast<int>(pathLength - static_cast<size_t>(name - path));
			if (nameLength <= 0 || nameLength >= MAX_PATH)
			{
				continue;
			}
			const int written = ::MultiByteToWideChar(CP_UTF8, 0, name, nameLength, out, MAX_PATH - 1);
			if (written <= 0)
			{
				continue;
			}
			out[written] = L'\0';
			return true;
		}
		return false;
	}
}

namespace PdbNames
{
	bool Build()
	{
		g_count = 0;

		wchar_t fromCodeView[MAX_PATH] = {};
		wchar_t fromExe[MAX_PATH] = {};
		const bool haveCodeView = NameFromCodeView(fromCodeView);
		const bool haveExe = NameFromExecutable(fromExe);

		// The CodeView name first: it is the one dbghelp searches for.
		if (haveCodeView)
		{
			Add(fromCodeView);
		}
		if (haveExe)
		{
			Add(fromExe);
		}

		if (g_count == 0)
		{
			LOG_ERROR("Could not work out the game's symbol file name (no debug record, no exe name)");
			return false;
		}

		if (haveCodeView && haveExe && g_count == 2)
		{
			LOG_INFO("Symbol file names: %ls (from the exe's debug record) and %ls (from the exe's name); both are blocked",
				g_names[0], g_names[1]);
		}
		else if (haveCodeView)
		{
			LOG_INFO("Symbol file name: %ls (the exe's debug record and its name agree)", g_names[0]);
		}
		else
		{
			LOG_INFO("Symbol file name: %ls (from the exe's name; the exe has no readable debug record)", g_names[0]);
		}
		return true;
	}

	int Count()
	{
		return g_count;
	}

	const wchar_t* Get(int index)
	{
		return (index >= 0 && index < g_count) ? g_names[index] : L"";
	}

	bool Matches(const wchar_t* name, size_t length)
	{
		for (int i = 0; i < g_count; ++i)
		{
			if (length == g_lengths[i] && _wcsnicmp(name, g_names[i], length) == 0)
			{
				return true;
			}
		}
		return false;
	}
}
