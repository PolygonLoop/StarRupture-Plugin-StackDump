#include "pdb_block.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <winternl.h>

#include <atomic>
#include <cstdio>
#include <cwchar>

#include "pdb_names.h"
#include "plugin_helpers.h"

/*
 * WHAT THIS FIXES
 * ---------------
 * When game code hits a failed ensure() ("=== Handled ensure: ===" in StarRupture.log), Unreal
 * writes the call stack to the log with function names, file names and line numbers. To get those
 * names it loads the game's debug symbol file, StarRuptureGameSteam-Win64-Shipping.pdb, through
 * dbghelp. That file is large, and loading it blocks the game thread: 20-35 s freezes in the logs
 * this was written from (StarRupture under Proton). The ensures themselves are harmless; the
 * freeze is only the symbol lookup.
 *
 * HOW
 * ---
 * Opening the symbol file is refused with "file not found", for the game's symbol file name only
 * (see pdb_names.cpp). dbghelp then treats the game as having no symbols, which is quick: the
 * stack is still written, as module!UnknownFunction lines with raw addresses. It has the effect of
 * renaming the .pdb, without touching game files, and it keeps working after game updates because
 * it matches a file name, not game code.
 *
 * The refusal is installed at several layers, so it holds whichever way the file is opened:
 *   kernel32!CreateFileW     the documented entry point (on Windows a stub into KernelBase)
 *   kernelbase!CreateFileW   the implementation, which Wine's dbghelp imports directly
 *   ntdll!NtCreateFile       the lowest user-mode layer: every file open ends here, whatever
 *   ntdll!NtOpenFile         library or wrapper it started in
 * The first layer a call reaches refuses it; the layers below never see it. The ntdll layers can
 * be switched off in the settings (HookNtdll) if they ever cause trouble.
 *
 * NOT AFFECTED: every other file, every other module's symbols (the mod loader and plugins keep
 * theirs), and crash handling outside this process.
 * TRADE-OFF: while it is on, game frames in this process's stack traces (ensures, and the mod
 * loader's own crash report) show no function names.
 */

namespace
{
	using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
	using NtCreateFile_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
		PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
	using NtOpenFile_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG);

	constexpr NTSTATUS kStatusObjectNameNotFound = static_cast<NTSTATUS>(0xC0000034L);

	const char* const kLayerNames[PdbBlock::LayerCount] = {
		"kernel32!CreateFileW",
		"kernelbase!CreateFileW",
		"ntdll!NtCreateFile",
		"ntdll!NtOpenFile",
	};

	CreateFileW_t  g_originalKernel32 = nullptr;
	CreateFileW_t  g_originalKernelBase = nullptr;
	NtCreateFile_t g_originalNtCreateFile = nullptr;
	NtOpenFile_t   g_originalNtOpenFile = nullptr;

	HookHandle g_hooks[PdbBlock::LayerCount] = {};

	std::atomic<bool> g_enabled{ true };
	std::atomic<bool> g_verbose{ false };
	std::atomic<bool> g_active{ false };
	std::atomic<long> g_blocked[PdbBlock::LayerCount] = {};
	std::atomic<long> g_totalBlocked{ 0 };
	std::atomic<long> g_otherPdbOpens{ 0 };
	std::atomic<long> g_passedWhileOff{ 0 };

	// Set while this thread is inside the plugin's own handling (logging), so a file open made by
	// the logger is passed straight through instead of being inspected again.
	DWORD g_tlsGuard = TLS_OUT_OF_INDEXES;

	class ReentryGuard
	{
	public:
		ReentryGuard()
		{
			if (g_tlsGuard == TLS_OUT_OF_INDEXES)
			{
				return;
			}
			const DWORD lastError = ::GetLastError();
			m_nested = ::TlsGetValue(g_tlsGuard) != nullptr;
			if (!m_nested)
			{
				::TlsSetValue(g_tlsGuard, reinterpret_cast<void*>(1));
				m_owner = true;
			}
			::SetLastError(lastError);
		}
		~ReentryGuard()
		{
			if (m_owner)
			{
				const DWORD lastError = ::GetLastError();
				::TlsSetValue(g_tlsGuard, nullptr);
				::SetLastError(lastError);
			}
		}
		bool Nested() const { return m_nested; }

	private:
		bool m_nested = false;
		bool m_owner = false;
	};

	bool EndsWithPdb(const wchar_t* name, size_t length)
	{
		return length >= 4 && _wcsnicmp(name + length - 4, L".pdb", 4) == 0;
	}

	// The last path component of a counted string: start and length.
	void LastComponent(const wchar_t* path, size_t length, const wchar_t*& name, size_t& nameLength)
	{
		size_t start = 0;
		for (size_t i = 0; i < length; ++i)
		{
			if (path[i] == L'\\' || path[i] == L'/')
			{
				start = i + 1;
			}
		}
		name = path + start;
		nameLength = length - start;
	}

	// Called for every .pdb open at any layer. Returns true to refuse it.
	bool Decide(const wchar_t* name, size_t length, int layer)
	{
		ReentryGuard guard;
		if (guard.Nested())
		{
			return false;
		}

		// Only the file name is ever logged, never the full path (it can contain the user's name).
		wchar_t shown[MAX_PATH] = {};
		const size_t shownLength = length < MAX_PATH - 1 ? length : MAX_PATH - 1;
		std::wmemcpy(shown, name, shownLength);

		const bool isGameSymbols = PdbNames::Matches(name, length);
		const bool verbose = g_verbose.load(std::memory_order_relaxed);
		const char* where = kLayerNames[layer];

		if (isGameSymbols && g_enabled.load(std::memory_order_relaxed))
		{
			g_blocked[layer].fetch_add(1, std::memory_order_relaxed);
			const long total = g_totalBlocked.fetch_add(1, std::memory_order_relaxed) + 1;
			// dbghelp tries the file a few times per lookup: the first few, then a sample.
			if (verbose || total <= 3 || total % 50 == 0)
			{
				LOG_INFO("Blocked %ls at %s (%ld so far): the stack trace skips the slow symbol lookup",
					shown, where, total);
			}
			return true;
		}

		if (isGameSymbols)
		{
			const long count = g_passedWhileOff.fetch_add(1, std::memory_order_relaxed) + 1;
			if (verbose || count <= 3)
			{
				LOG_INFO("%ls opened at %s: not blocked, BlockGameSymbols is off", shown, where);
			}
			return false;
		}

		const long other = g_otherPdbOpens.fetch_add(1, std::memory_order_relaxed) + 1;
		if (verbose)
		{
			LOG_INFO("[verbose] %s: %ls opened (another module's symbols, passed)", where, shown);
		}
		else if (other <= 5)
		{
			LOG_INFO("Saw %ls being opened at %s (not blocked)", shown, where);
		}
		return false;
	}

	bool ShouldBlockPath(const wchar_t* path, int layer)
	{
		// Hot path: every file open in the process comes through here. One pass over the path and
		// one compare of the extension; nothing more unless it is a .pdb.
		if (!path || !g_active.load(std::memory_order_relaxed))
		{
			return false;
		}
		const wchar_t* name = nullptr;
		size_t length = 0;
		LastComponent(path, std::wcslen(path), name, length);
		return EndsWithPdb(name, length) && Decide(name, length, layer);
	}

	// Reads the name out of OBJECT_ATTRIBUTES. A caller can hand the system call a bad pointer
	// (the kernel would answer with an error); with MSVC that is caught here instead of crashing.
	bool ReadObjectName(POBJECT_ATTRIBUTES attributes, const wchar_t*& buffer, size_t& length)
	{
#ifdef _MSC_VER
		__try
		{
#endif
			if (!attributes || !attributes->ObjectName || !attributes->ObjectName->Buffer)
			{
				return false;
			}
			buffer = attributes->ObjectName->Buffer;
			length = attributes->ObjectName->Length / sizeof(wchar_t);
			return true;
#ifdef _MSC_VER
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
#endif
	}

	bool ShouldBlockObject(POBJECT_ATTRIBUTES attributes, int layer)
	{
		if (!g_active.load(std::memory_order_relaxed))
		{
			return false;
		}
		const wchar_t* buffer = nullptr;
		size_t length = 0;
		if (!ReadObjectName(attributes, buffer, length) || length < 4)
		{
			return false;
		}
		const wchar_t* name = nullptr;
		size_t nameLength = 0;
		LastComponent(buffer, length, name, nameLength);
		return EndsWithPdb(name, nameLength) && Decide(name, nameLength, layer);
	}

	HANDLE WINAPI Kernel32CreateFileW_Detour(LPCWSTR fileName, DWORD access, DWORD share,
		LPSECURITY_ATTRIBUTES security, DWORD disposition, DWORD flags, HANDLE templateFile)
	{
		if (ShouldBlockPath(fileName, PdbBlock::Kernel32CreateFileW))
		{
			::SetLastError(ERROR_FILE_NOT_FOUND);
			return INVALID_HANDLE_VALUE;
		}
		return g_originalKernel32(fileName, access, share, security, disposition, flags, templateFile);
	}

	HANDLE WINAPI KernelBaseCreateFileW_Detour(LPCWSTR fileName, DWORD access, DWORD share,
		LPSECURITY_ATTRIBUTES security, DWORD disposition, DWORD flags, HANDLE templateFile)
	{
		if (ShouldBlockPath(fileName, PdbBlock::KernelBaseCreateFileW))
		{
			::SetLastError(ERROR_FILE_NOT_FOUND);
			return INVALID_HANDLE_VALUE;
		}
		return g_originalKernelBase(fileName, access, share, security, disposition, flags, templateFile);
	}

	NTSTATUS NTAPI NtCreateFile_Detour(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
		PIO_STATUS_BLOCK ioStatus, PLARGE_INTEGER allocationSize, ULONG fileAttributes, ULONG share,
		ULONG disposition, ULONG options, PVOID eaBuffer, ULONG eaLength)
	{
		if (ShouldBlockObject(attributes, PdbBlock::NtdllNtCreateFile))
		{
			return kStatusObjectNameNotFound;
		}
		return g_originalNtCreateFile(handle, access, attributes, ioStatus, allocationSize, fileAttributes,
			share, disposition, options, eaBuffer, eaLength);
	}

	NTSTATUS NTAPI NtOpenFile_Detour(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
		PIO_STATUS_BLOCK ioStatus, ULONG share, ULONG options)
	{
		if (ShouldBlockObject(attributes, PdbBlock::NtdllNtOpenFile))
		{
			return kStatusObjectNameNotFound;
		}
		return g_originalNtOpenFile(handle, access, attributes, ioStatus, share, options);
	}

	// The first bytes of a function, for the verbose log: if a hook ever misbehaves on some
	// Wine or Windows version, this shows what the function looked like before it was patched.
	void LogPrologue(const char* what, FARPROC target)
	{
		const auto* bytes = reinterpret_cast<const unsigned char*>(target);
		char hex[16 * 3 + 1] = {};
		for (int i = 0; i < 16; ++i)
		{
			std::snprintf(hex + i * 3, 4, "%02X ", bytes[i]);
		}
		LOG_INFO("[verbose] %s at %p, first bytes: %s", what, reinterpret_cast<void*>(target), hex);
	}

	bool InstallOne(int layer, FARPROC target, void* detour, void** original)
	{
		IPluginHooks* hooks = GetHooks();
		if (!target || !hooks || !hooks->Hooks)
		{
			return false;
		}
		if (g_verbose.load())
		{
			LogPrologue(kLayerNames[layer], target);
		}
		HookHandle handle = hooks->Hooks->Install(reinterpret_cast<uintptr_t>(target), detour, original);
		if (!handle || !*original)
		{
			*original = nullptr;
			return false;
		}
		g_hooks[layer] = handle;
		return true;
	}
}

namespace PdbBlock
{
	bool Install(bool hookNtdll)
	{
		for (HookHandle hook : g_hooks)
		{
			if (hook)
			{
				return true; // already installed
			}
		}

		IPluginHooks* hooks = GetHooks();
		if (!hooks || !hooks->Hooks)
		{
			LOG_ERROR("The mod loader's hook interface is unavailable; nothing is blocked");
			return false;
		}

		if (g_tlsGuard == TLS_OUT_OF_INDEXES)
		{
			g_tlsGuard = ::TlsAlloc();
		}

		HMODULE kernelBase = ::GetModuleHandleW(L"kernelbase.dll");
		HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
		HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");

		const FARPROC kernelBaseCreate = kernelBase ? ::GetProcAddress(kernelBase, "CreateFileW") : nullptr;
		const FARPROC kernel32Create = kernel32 ? ::GetProcAddress(kernel32, "CreateFileW") : nullptr;

		// Detours go live once they are all in place.
		g_active.store(false);

		char status[LayerCount][48] = {};
		int installed = 0;

		auto record = [&](int layer, bool ok, const char* whyNot)
		{
			std::snprintf(status[layer], sizeof(status[layer]), "%s", ok ? "ok" : whyNot);
			installed += ok ? 1 : 0;
		};

		// Lowest layer first: the most important hooks go in first.
		if (hookNtdll && ntdll)
		{
			record(NtdllNtCreateFile,
				InstallOne(NtdllNtCreateFile, ::GetProcAddress(ntdll, "NtCreateFile"),
					reinterpret_cast<void*>(&NtCreateFile_Detour), reinterpret_cast<void**>(&g_originalNtCreateFile)),
				"FAILED");
			record(NtdllNtOpenFile,
				InstallOne(NtdllNtOpenFile, ::GetProcAddress(ntdll, "NtOpenFile"),
					reinterpret_cast<void*>(&NtOpenFile_Detour), reinterpret_cast<void**>(&g_originalNtOpenFile)),
				"FAILED");
		}
		else
		{
			record(NtdllNtCreateFile, false, hookNtdll ? "ntdll not found" : "off (HookNtdll)");
			record(NtdllNtOpenFile, false, hookNtdll ? "ntdll not found" : "off (HookNtdll)");
		}

		record(KernelBaseCreateFileW,
			kernelBaseCreate
				&& InstallOne(KernelBaseCreateFileW, kernelBaseCreate,
					reinterpret_cast<void*>(&KernelBaseCreateFileW_Detour), reinterpret_cast<void**>(&g_originalKernelBase)),
			kernelBaseCreate ? "FAILED" : "not found");

		// kernel32's CreateFileW can resolve to the very same function as KernelBase's (a forwarded
		// export). One hook covers both then; hooking the same address twice is avoided.
		if (kernel32Create && kernel32Create == kernelBaseCreate)
		{
			record(Kernel32CreateFileW, false, "same function as kernelbase's");
		}
		else
		{
			record(Kernel32CreateFileW,
				kernel32Create
					&& InstallOne(Kernel32CreateFileW, kernel32Create,
						reinterpret_cast<void*>(&Kernel32CreateFileW_Detour), reinterpret_cast<void**>(&g_originalKernel32)),
				kernel32Create ? "FAILED" : "not found");
		}

		LOG_INFO("Hooks: %s %s, %s %s, %s %s, %s %s (%d of %d installed)",
			kLayerNames[KernelBaseCreateFileW], status[KernelBaseCreateFileW],
			kLayerNames[Kernel32CreateFileW], status[Kernel32CreateFileW],
			kLayerNames[NtdllNtCreateFile], status[NtdllNtCreateFile],
			kLayerNames[NtdllNtOpenFile], status[NtdllNtOpenFile],
			installed, static_cast<int>(LayerCount));

		if (installed == 0)
		{
			LOG_ERROR("No hook could be installed; nothing is blocked");
			return false;
		}

		g_active.store(true);
		LOG_INFO("Active: the game's symbol file will not be loaded, so ensure() stack traces no longer freeze the game (%s)",
			g_enabled.load() ? "blocking on" : "blocking off in settings");
		return true;
	}

	void Remove()
	{
		// As the loader does for its own API hooks: turn the detours into plain forwards first,
		// give any thread already inside one a moment to leave, then restore the original bytes.
		g_active.store(false);

		bool any = false;
		for (HookHandle hook : g_hooks)
		{
			any = any || hook != nullptr;
		}
		if (!any)
		{
			return;
		}
		::Sleep(50);

		IPluginHooks* hooks = GetHooks();
		for (HookHandle& hook : g_hooks)
		{
			if (hook && hooks && hooks->Hooks)
			{
				hooks->Hooks->Remove(hook);
			}
			hook = nullptr;
		}
		g_originalKernel32 = nullptr;
		g_originalKernelBase = nullptr;
		g_originalNtCreateFile = nullptr;
		g_originalNtOpenFile = nullptr;
	}

	void SetEnabled(bool enabled)
	{
		if (g_enabled.exchange(enabled) != enabled)
		{
			LOG_INFO(enabled
				? "Blocking on: the game's symbol file will not be loaded (if it already loaded this session, that stays until restart)"
				: "Blocking off: the game's symbol file can load again, giving readable stack traces (and the freezes)");
		}
	}

	bool IsEnabled()
	{
		return g_enabled.load();
	}

	void SetVerbose(bool verbose)
	{
		if (g_verbose.exchange(verbose) != verbose)
		{
			LOG_INFO(verbose ? "Verbose logging on: every .pdb open is logged" : "Verbose logging off");
		}
	}

	long TotalBlocked()
	{
		return g_totalBlocked.load();
	}

	Stats GetStats()
	{
		Stats stats = {};
		for (int i = 0; i < LayerCount; ++i)
		{
			stats.blocked[i] = g_blocked[i].load();
			stats.installed[i] = g_hooks[i] != nullptr;
		}
		stats.totalBlocked = g_totalBlocked.load();
		stats.otherPdbOpens = g_otherPdbOpens.load();
		return stats;
	}

	const char* LayerName(int layer)
	{
		return (layer >= 0 && layer < LayerCount) ? kLayerNames[layer] : "?";
	}
}
