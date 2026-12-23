#include "dll_watch.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <winternl.h>

#include <atomic>
#include <cwchar>
#include <iterator>

#include "plugin_helpers.h"

namespace
{
	// LdrRegisterDllNotification is exported by ntdll (Windows Vista+ and Wine) but not declared
	// in the public headers.
	struct DllLoadedData
	{
		ULONG Flags;
		const UNICODE_STRING* FullDllName;
		const UNICODE_STRING* BaseDllName;
		PVOID DllBase;
		ULONG SizeOfImage;
	};
	using DllNotification_t = VOID(CALLBACK*)(ULONG reason, const DllLoadedData* data, PVOID context);
	using LdrRegisterDllNotification_t = NTSTATUS(NTAPI*)(ULONG, DllNotification_t, PVOID, PVOID*);
	using LdrUnregisterDllNotification_t = NTSTATUS(NTAPI*)(PVOID);
	constexpr ULONG kReasonLoaded = 1;

	enum Where : int { Unknown = 0, SystemFolder, GameFolder, ModLoaderFolder, OtherFolder };

	struct Watched
	{
		const wchar_t* name;
		std::atomic<int> pending{ 0 };  // a Where value waiting to be logged, 0 for none
	};

	Watched g_watched[] = {
		{ L"dbghelp.dll" },
		{ L"dbgcore.dll" },
		{ L"symsrv.dll" },
	};

	std::atomic<bool> g_anyPending{ false };
	PVOID g_cookie = nullptr;
	LdrUnregisterDllNotification_t g_unregister = nullptr;

	wchar_t g_systemDir[MAX_PATH] = {};
	wchar_t g_gameDir[MAX_PATH * 2] = {};
	wchar_t g_modLoaderDir[MAX_PATH * 2] = {};

	bool StartsWith(const wchar_t* path, size_t length, const wchar_t* prefix)
	{
		const size_t prefixLength = std::wcslen(prefix);
		return prefixLength > 0 && length > prefixLength && _wcsnicmp(path, prefix, prefixLength) == 0
			&& (path[prefixLength] == L'\\' || path[prefixLength] == L'/');
	}

	// Most specific folder first: the mod loader folder lies inside the game folder.
	Where Classify(const wchar_t* path, size_t length)
	{
		if (StartsWith(path, length, g_modLoaderDir)) return ModLoaderFolder;
		if (StartsWith(path, length, g_gameDir))      return GameFolder;
		if (StartsWith(path, length, g_systemDir))    return SystemFolder;
		return OtherFolder;
	}

	const char* Describe(int where)
	{
		switch (where)
		{
		case SystemFolder:    return "the system folder (under Proton: Wine's built-in copy)";
		case GameFolder:      return "the game folder (a copy bundled with the game)";
		case ModLoaderFolder: return "the mod loader folder (a bundled copy)";
		case OtherFolder:     return "another folder";
		default:              return "an unknown place";
		}
	}

	// Runs under the Windows loader lock: compare strings and record, nothing else.
	VOID CALLBACK OnDllNotification(ULONG reason, const DllLoadedData* data, PVOID /*context*/)
	{
		if (reason != kReasonLoaded || !data || !data->BaseDllName || !data->FullDllName
			|| !data->BaseDllName->Buffer || !data->FullDllName->Buffer)
		{
			return;
		}
		const size_t baseLength = data->BaseDllName->Length / sizeof(wchar_t);
		for (Watched& watched : g_watched)
		{
			if (baseLength == std::wcslen(watched.name)
				&& _wcsnicmp(data->BaseDllName->Buffer, watched.name, baseLength) == 0)
			{
				watched.pending.store(Classify(data->FullDllName->Buffer, data->FullDllName->Length / sizeof(wchar_t)));
				g_anyPending.store(true);
				return;
			}
		}
	}

	void BuildFolders()
	{
		::GetSystemDirectoryW(g_systemDir, static_cast<UINT>(std::size(g_systemDir)));
		::GetModuleFileNameW(nullptr, g_gameDir, static_cast<DWORD>(std::size(g_gameDir)));
		if (wchar_t* slash = std::wcsrchr(g_gameDir, L'\\'))
		{
			*slash = L'\0';
		}
		swprintf_s(g_modLoaderDir, L"%s\\ModLoader", g_gameDir);
	}
}

namespace DllWatch
{
	void Start()
	{
		BuildFolders();

		// Wine identifies itself through an ntdll export; real Windows has no such export.
		HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
		using WineGetVersion_t = const char* (CDECL*)();
		const auto wineGetVersion = ntdll
			? reinterpret_cast<WineGetVersion_t>(::GetProcAddress(ntdll, "wine_get_version"))
			: nullptr;
		if (wineGetVersion)
		{
			LOG_INFO("Running under Wine/Proton (Wine %s)", wineGetVersion());
		}
		else
		{
			LOG_INFO("Running on Windows (no Wine detected)");
		}

		// Already loaded before the plugin started?
		for (Watched& watched : g_watched)
		{
			if (HMODULE module = ::GetModuleHandleW(watched.name))
			{
				wchar_t path[MAX_PATH * 2] = {};
				const DWORD length = ::GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
				LOG_INFO("%ls is already loaded, from %s", watched.name, Describe(Classify(path, length)));
			}
		}

		const auto registerFn = ntdll
			? reinterpret_cast<LdrRegisterDllNotification_t>(::GetProcAddress(ntdll, "LdrRegisterDllNotification"))
			: nullptr;
		g_unregister = ntdll
			? reinterpret_cast<LdrUnregisterDllNotification_t>(::GetProcAddress(ntdll, "LdrUnregisterDllNotification"))
			: nullptr;
		if (!registerFn || !g_unregister || registerFn(0, &OnDllNotification, nullptr, &g_cookie) < 0)
		{
			g_cookie = nullptr;
			LOG_WARN("Could not watch DLL loads; where dbghelp comes from won't be reported");
		}
	}

	void Stop()
	{
		if (g_cookie && g_unregister)
		{
			g_unregister(g_cookie);
		}
		g_cookie = nullptr;
		Flush();
	}

	void Flush()
	{
		if (!g_anyPending.exchange(false))
		{
			return;
		}
		for (Watched& watched : g_watched)
		{
			const int where = watched.pending.exchange(0);
			if (where != 0)
			{
				LOG_INFO("%ls loaded, from %s", watched.name, Describe(where));
			}
		}
	}
}
