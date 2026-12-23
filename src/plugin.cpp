#include "plugin.h"

#include <atomic>
#include <cstring>

#include "dll_watch.h"
#include "pdb_block.h"
#include "pdb_names.h"
#include "plugin_config.h"
#include "plugin_helpers.h"
#include "self_test.h"

static IPluginSelf* g_self = nullptr;

IPluginSelf* GetSelf() { return g_self; }

#ifndef MODLOADER_BUILD_TAG
#define MODLOADER_BUILD_TAG "dev"
#endif

// PLUGIN_MAP_MIGRATED: this plugin reads nothing from game code or game classes (it hooks Windows
// file functions and matches a file name), so it is safe on any game build, not only the one its
// headers came from. The loader needs this flag to run it after a game update.
static PluginInfo s_pluginInfo = {
	"StarStackFreezeDumpFix",
	MODLOADER_BUILD_TAG,
	"UnbittenStash",
	"Stops the 20-35 s freezes when the game logs an ensure() stack trace, by keeping the game's "
	"debug symbol file from loading. Client-side; other players and the host don't need it.",
	PLUGIN_DECLARED_INTERFACE,
	PLUGIN_TARGET_CLIENT,
	PLUGIN_GAME_BUILT_CL,
	PLUGIN_MAP_MIGRATED
};

static bool g_tickRegistered = false;
static bool g_shutdownRegistered = false;
static bool g_configCallbackRegistered = false;
static std::atomic<bool> g_summaryWritten{ false };

static void WriteSummary()
{
	if (g_summaryWritten.exchange(true))
	{
		return;
	}
	DllWatch::Flush();
	const PdbBlock::Stats stats = PdbBlock::GetStats();
	LOG_INFO("Session summary: %ld blocked (%s %ld, %s %ld, %s %ld, %s %ld), %ld other .pdb open(s) seen, self-test %s",
		stats.totalBlocked,
		PdbBlock::LayerName(PdbBlock::KernelBaseCreateFileW), stats.blocked[PdbBlock::KernelBaseCreateFileW],
		PdbBlock::LayerName(PdbBlock::Kernel32CreateFileW), stats.blocked[PdbBlock::Kernel32CreateFileW],
		PdbBlock::LayerName(PdbBlock::NtdllNtCreateFile), stats.blocked[PdbBlock::NtdllNtCreateFile],
		PdbBlock::LayerName(PdbBlock::NtdllNtOpenFile), stats.blocked[PdbBlock::NtdllNtOpenFile],
		stats.otherPdbOpens, SelfTest::Name(SelfTest::Last()));
}

static void OnEngineTick(float /*deltaSeconds*/)
{
	DllWatch::Flush(); // one atomic read when there is nothing to report
}

static void OnEngineShutdown()
{
	WriteSummary();
}

static void OnConfigChanged(const char* section, const char* key, const char* /*newValue*/)
{
	if (!section || !key || std::strcmp(section, PluginConfig::Section) != 0)
	{
		return;
	}
	if (std::strcmp(key, PluginConfig::KeyBlockSymbols) == 0)
	{
		PdbBlock::SetEnabled(PluginConfig::Config::BlockGameSymbols());
	}
	else if (std::strcmp(key, PluginConfig::KeyVerbose) == 0)
	{
		PdbBlock::SetVerbose(PluginConfig::Config::VerboseLogging());
	}
	else if (std::strcmp(key, PluginConfig::KeyHookNtdll) == 0)
	{
		LOG_INFO("HookNtdll changed: takes effect at the next game start");
	}
}

extern "C" {

	__declspec(dllexport) PluginInfo* GetPluginInfo()
	{
		return &s_pluginInfo;
	}

	__declspec(dllexport) bool PluginInit(IPluginSelf* self)
	{
		g_self = self;
		g_summaryWritten.store(false);

		// The loader runs a plugin built against another game build's SDK (as after a game update)
		// only if PluginInit takes the Game-SDK globals from the loader instead of its own headers.
		// This plugin uses no game data at all, so it only asks and ignores the answer; without the
		// call the loader refuses it with "does not take the Game-SDK globals from the loader".
		if (self->hooks && self->hooks->Engine && self->hooks->Engine->GetSdkGlobals)
		{
			(void)self->hooks->Engine->GetSdkGlobals();
		}

		PluginConfig::Config::Initialize(self);
		const bool hookNtdll = PluginConfig::Config::HookNtdll();
		const bool runSelfTest = PluginConfig::Config::RunSelfTest();
		PdbBlock::SetVerbose(PluginConfig::Config::VerboseLogging());
		PdbBlock::SetEnabled(PluginConfig::Config::BlockGameSymbols());

		LOG_INFO("%s %s starting (BlockGameSymbols=%d HookNtdll=%d RunSelfTest=%d VerboseLogging=%d)",
			s_pluginInfo.name, s_pluginInfo.version, PdbBlock::IsEnabled() ? 1 : 0, hookNtdll ? 1 : 0,
			runSelfTest ? 1 : 0, PluginConfig::Config::VerboseLogging() ? 1 : 0);

		DllWatch::Start();

		const bool installed = PdbNames::Build() && PdbBlock::Install(hookNtdll);
		if (installed)
		{
			if (!PdbBlock::IsEnabled())
			{
				LOG_INFO("Self-test skipped: BlockGameSymbols is off");
			}
			else if (runSelfTest)
			{
				SelfTest::Run();
			}
			else
			{
				LOG_INFO("Self-test skipped: RunSelfTest is off");
			}
		}
		// If nothing could be installed it is already logged. The plugin stays loaded and harmless:
		// the game runs as without it.

		if (self->hooks && self->hooks->Engine)
		{
			if (self->hooks->Engine->RegisterOnTick)
			{
				self->hooks->Engine->RegisterOnTick(&OnEngineTick);
				g_tickRegistered = true;
			}
			if (self->hooks->Engine->RegisterOnShutdown)
			{
				self->hooks->Engine->RegisterOnShutdown(&OnEngineShutdown);
				g_shutdownRegistered = true;
			}
		}
		if (self->hooks && self->hooks->UI && self->hooks->UI->RegisterOnConfigChanged)
		{
			self->hooks->UI->RegisterOnConfigChanged(self, &OnConfigChanged);
			g_configCallbackRegistered = true;
		}
		return true;
	}

	__declspec(dllexport) void PluginShutdown()
	{
		if (!g_self)
		{
			return;
		}
		WriteSummary();

		IPluginHooks* hooks = g_self->hooks;
		if (g_configCallbackRegistered && hooks && hooks->UI)
		{
			hooks->UI->UnregisterOnConfigChanged(g_self, &OnConfigChanged);
		}
		if (g_tickRegistered && hooks && hooks->Engine)
		{
			hooks->Engine->UnregisterOnTick(&OnEngineTick);
		}
		if (g_shutdownRegistered && hooks && hooks->Engine)
		{
			hooks->Engine->UnregisterOnShutdown(&OnEngineShutdown);
		}
		g_configCallbackRegistered = g_tickRegistered = g_shutdownRegistered = false;

		DllWatch::Stop();
		PdbBlock::Remove();
		g_self = nullptr;
	}

} // extern "C"
