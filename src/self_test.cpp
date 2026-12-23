#include "self_test.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <DbgHelp.h>

#include <cstddef>
#include <cwchar>
#include <iterator>

#include "dll_watch.h"
#include "pdb_block.h"
#include "pdb_names.h"
#include "plugin_helpers.h"

/*
 * The test runs in PluginInit, on the mod loader's init thread while the game's main thread is
 * parked, so nothing else in the game is using dbghelp at that moment.
 *
 * It uses its own dbghelp session: dbghelp keeps one session per process handle *value*, and the
 * game uses GetCurrentProcess(). A duplicated handle to this process is a different value, so the
 * test's session is separate from the game's and SymCleanup at the end touches only the test's.
 * No global dbghelp option (SymSetOptions) is changed.
 *
 * If the block works, dbghelp asks for the symbol file, is refused, and falls back to the exe's
 * exported names: a few tens of milliseconds. If the block fails, dbghelp really loads the PDB
 * and the test takes as long as a freeze would (about 20-35 s, at startup). RunSelfTest = false
 * in the settings turns it off.
 */

namespace
{
	using SymInitializeW_t = BOOL(WINAPI*)(HANDLE, PCWSTR, BOOL);
	using SymCleanup_t = BOOL(WINAPI*)(HANDLE);
	using SymLoadModuleExW_t = DWORD64(WINAPI*)(HANDLE, HANDLE, PCWSTR, PCWSTR, DWORD64, DWORD, PMODLOAD_DATA, DWORD);
	using SymFromAddrW_t = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFOW);
	using SymGetModuleInfoW64_t = BOOL(WINAPI*)(HANDLE, DWORD64, PIMAGEHLP_MODULEW64);

	SelfTest::Result g_last = SelfTest::Result::NotRun;

	const char* SymTypeName(SYM_TYPE type)
	{
		switch (type)
		{
		case SymNone:     return "none";
		case SymCoff:     return "COFF";
		case SymCv:       return "CodeView";
		case SymPdb:      return "PDB";
		case SymExport:   return "exports only";
		case SymDeferred: return "deferred (not loaded)";
		case SymSym:      return "SYM";
		case SymDia:      return "DIA (PDB)";
		case SymVirtual:  return "virtual";
		default:          return "unknown";
		}
	}

	double MillisecondsSince(const LARGE_INTEGER& start)
	{
		LARGE_INTEGER now = {};
		LARGE_INTEGER frequency = {};
		::QueryPerformanceCounter(&now);
		::QueryPerformanceFrequency(&frequency);
		return frequency.QuadPart
			? static_cast<double>(now.QuadPart - start.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart)
			: 0.0;
	}

	SelfTest::Result Finish(SelfTest::Result result)
	{
		g_last = result;
		return result;
	}
}

namespace SelfTest
{
	Result Run()
	{
		// Loaded the way the game loads it, so the test meets the same dbghelp the game will.
		HMODULE dbghelp = ::LoadLibraryW(L"dbghelp.dll");
		DllWatch::Flush(); // reports where that dbghelp came from
		if (!dbghelp)
		{
			LOG_WARN("Self-test ERROR: dbghelp.dll could not be loaded (error %lu)", ::GetLastError());
			return Finish(Result::Error);
		}

		const auto symInitialize = reinterpret_cast<SymInitializeW_t>(::GetProcAddress(dbghelp, "SymInitializeW"));
		const auto symCleanup = reinterpret_cast<SymCleanup_t>(::GetProcAddress(dbghelp, "SymCleanup"));
		const auto symLoadModule = reinterpret_cast<SymLoadModuleExW_t>(::GetProcAddress(dbghelp, "SymLoadModuleExW"));
		const auto symFromAddr = reinterpret_cast<SymFromAddrW_t>(::GetProcAddress(dbghelp, "SymFromAddrW"));
		const auto symModuleInfo = reinterpret_cast<SymGetModuleInfoW64_t>(::GetProcAddress(dbghelp, "SymGetModuleInfoW64"));
		if (!symInitialize || !symCleanup || !symLoadModule || !symFromAddr || !symModuleInfo)
		{
			LOG_WARN("Self-test ERROR: this dbghelp.dll lacks a function the test needs");
			return Finish(Result::Error);
		}

		// The game exe's path and folder. Only file names are logged.
		wchar_t exePath[MAX_PATH * 2] = {};
		const DWORD pathLength = ::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
		if (pathLength == 0 || pathLength >= std::size(exePath))
		{
			LOG_WARN("Self-test ERROR: could not read the game exe's path");
			return Finish(Result::Error);
		}
		wchar_t exeDir[MAX_PATH * 2] = {};
		wcscpy_s(exeDir, exePath);
		if (wchar_t* slash = std::wcsrchr(exeDir, L'\\'))
		{
			*slash = L'\0';
		}

		// Is the symbol file there at all? (A plain attribute query; the hooks only refuse opens.)
		bool pdbPresent = false;
		for (int i = 0; i < PdbNames::Count() && !pdbPresent; ++i)
		{
			wchar_t candidate[MAX_PATH * 3] = {};
			swprintf_s(candidate, L"%s\\%s", exeDir, PdbNames::Get(i));
			pdbPresent = ::GetFileAttributesW(candidate) != INVALID_FILE_ATTRIBUTES;
		}

		const auto* base = reinterpret_cast<const BYTE*>(::GetModuleHandleW(nullptr));
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
			base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
		const DWORD64 moduleBase = reinterpret_cast<DWORD64>(base);

		HANDLE session = nullptr;
		if (!::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentProcess(), ::GetCurrentProcess(), &session,
			0, FALSE, DUPLICATE_SAME_ACCESS))
		{
			LOG_WARN("Self-test ERROR: could not create a private dbghelp session (error %lu)", ::GetLastError());
			return Finish(Result::Error);
		}

		const long blockedBefore = PdbBlock::TotalBlocked();
		LARGE_INTEGER start = {};
		::QueryPerformanceCounter(&start);

		// The exe's folder is the search path, so an unblocked dbghelp would certainly find the PDB.
		if (!symInitialize(session, exeDir, FALSE))
		{
			LOG_WARN("Self-test ERROR: SymInitializeW failed (error %lu)", ::GetLastError());
			::CloseHandle(session);
			return Finish(Result::Error);
		}

		::SetLastError(ERROR_SUCCESS);
		const DWORD64 loaded = symLoadModule(session, nullptr, exePath, nullptr, moduleBase,
			nt->OptionalHeader.SizeOfImage, nullptr, 0);
		if (loaded == 0 && ::GetLastError() != ERROR_SUCCESS)
		{
			LOG_WARN("Self-test ERROR: SymLoadModuleExW failed (error %lu)", ::GetLastError());
			symCleanup(session);
			::CloseHandle(session);
			return Finish(Result::Error);
		}

		// Looking an address up forces symbols to load even if dbghelp defers loading.
		alignas(SYMBOL_INFOW) unsigned char symbolBuffer[sizeof(SYMBOL_INFOW) + 256 * sizeof(wchar_t)] = {};
		auto* symbol = reinterpret_cast<SYMBOL_INFOW*>(symbolBuffer);
		symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
		symbol->MaxNameLen = 256;
		DWORD64 displacement = 0;
		symFromAddr(session, moduleBase + nt->OptionalHeader.AddressOfEntryPoint, &displacement, symbol);

		// Newer dbghelp builds accept the full structure; an older one only the original size.
		IMAGEHLP_MODULEW64 info = {};
		info.SizeOfStruct = sizeof(info);
		BOOL haveInfo = symModuleInfo(session, moduleBase, &info);
		if (!haveInfo)
		{
			info = {};
			info.SizeOfStruct = static_cast<DWORD>(offsetof(IMAGEHLP_MODULEW64, LoadedPdbName));
			haveInfo = symModuleInfo(session, moduleBase, &info);
		}

		const double elapsed = MillisecondsSince(start);
		symCleanup(session);
		::CloseHandle(session);
		// dbghelp stays loaded: the game is about to use it anyway.

		const long blockedDuring = PdbBlock::TotalBlocked() - blockedBefore;
		if (!haveInfo)
		{
			LOG_WARN("Self-test ERROR: dbghelp gave no module information (error %lu, %.0f ms)", ::GetLastError(), elapsed);
			return Finish(Result::Error);
		}

		const char* type = SymTypeName(info.SymType);
		if (info.SymType == SymPdb || info.SymType == SymDia)
		{
			LOG_ERROR("Self-test FAILED: dbghelp loaded the game's PDB (symbols: %s) in %.0f ms, %ld open(s) blocked. "
				"The block did not hold; ensures will still freeze. Please send this log.",
				type, elapsed, blockedDuring);
			return Finish(Result::Failed);
		}
		if (blockedDuring > 0)
		{
			LOG_INFO("Self-test PASSED: dbghelp asked for the game's PDB, was refused %ld time(s), and has no PDB symbols "
				"(symbols: %s) in %.0f ms",
				blockedDuring, type, elapsed);
			return Finish(Result::Passed);
		}
		if (!pdbPresent)
		{
			LOG_WARN("Self-test INCONCLUSIVE: the game's PDB is not next to the exe, so there was nothing to block "
				"(symbols: %s, %.0f ms). Ensures won't freeze while it stays missing.",
				type, elapsed);
			return Finish(Result::Inconclusive);
		}
		LOG_WARN("Self-test INCONCLUSIVE: dbghelp never tried to open the game's PDB although it is there "
			"(symbols: %s, %.0f ms). This test proves nothing either way; watch the log at the next ensure.",
			type, elapsed);
		return Finish(Result::Inconclusive);
	}

	Result Last()
	{
		return g_last;
	}

	const char* Name(Result result)
	{
		switch (result)
		{
		case Result::NotRun:       return "not run";
		case Result::Passed:       return "passed";
		case Result::Failed:       return "FAILED";
		case Result::Inconclusive: return "inconclusive";
		case Result::Error:        return "error";
		default:                   return "?";
		}
	}
}
