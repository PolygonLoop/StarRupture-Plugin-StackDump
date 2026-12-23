#pragma once

#include "plugin_interface.h"

// Settings, in Binaries\Win64\ModLoader\Plugins\config\StarStackFreezeDumpFix.ini and on the mod
// loader's config page. [General] Enabled belongs to the mod loader (it switches the whole plugin
// on or off), so it is not declared here.
namespace PluginConfig
{
	inline constexpr const char* Section = "Settings";
	inline constexpr const char* KeyBlockSymbols = "BlockGameSymbols";
	inline constexpr const char* KeyHookNtdll = "HookNtdll";
	inline constexpr const char* KeyRunSelfTest = "RunSelfTest";
	inline constexpr const char* KeyVerbose = "VerboseLogging";

	static const ConfigEntry CONFIG_ENTRIES[] = {
		{
			Section,
			KeyBlockSymbols,
			ConfigValueType::Boolean,
			"true",
			"Keep the game's debug symbol file from loading. That lookup is what freezes the game for "
			"20-35 seconds when it logs an ensure. Turn off to get readable function names in stack "
			"traces again (for a bug report), and the freezes with them. Applies at once; turning it "
			"back on cannot unload symbols that already loaded this session, that needs a restart.",
			0.0f,
			0.0f
		},
		{
			Section,
			KeyHookNtdll,
			ConfigValueType::Boolean,
			"true",
			"Also block at the lowest layer (ntdll's NtCreateFile and NtOpenFile), which every file open "
			"passes through, as a backstop to the CreateFileW hooks. Turn off only if the game misbehaves "
			"at startup with this plugin on. Needs a restart.",
			0.0f,
			0.0f
		},
		{
			Section,
			KeyRunSelfTest,
			ConfigValueType::Boolean,
			"true",
			"At startup, check that the block holds by running the game's own symbol-loading steps in a "
			"private session; the result is in the mod loader's log (Self-test PASSED / FAILED). Takes a "
			"few milliseconds when the block works. If it does not, startup waits as long as a freeze "
			"would, once.",
			0.0f,
			0.0f
		},
		{
			Section,
			KeyVerbose,
			ConfigValueType::Boolean,
			"false",
			"Log every .pdb open attempt at every hook layer, and the hooked functions' first bytes at "
			"startup. For troubleshooting; leave off otherwise. Applies at once (the startup details need "
			"a restart).",
			0.0f,
			0.0f
		}
	};

	static const ConfigSchema SCHEMA = {
		CONFIG_ENTRIES,
		static_cast<int>(sizeof(CONFIG_ENTRIES) / sizeof(ConfigEntry))
	};

	class Config
	{
	public:
		static void Initialize(IPluginSelf* self)
		{
			s_self = self;
			if (s_self && s_self->config)
			{
				s_self->config->InitializeFromSchema(s_self, &SCHEMA);
			}
		}

		static bool BlockGameSymbols() { return Read(KeyBlockSymbols, true); }
		static bool HookNtdll()        { return Read(KeyHookNtdll, true); }
		static bool RunSelfTest()      { return Read(KeyRunSelfTest, true); }
		static bool VerboseLogging()   { return Read(KeyVerbose, false); }

	private:
		static bool Read(const char* key, bool fallback)
		{
			return (s_self && s_self->config) ? s_self->config->ReadBool(s_self, Section, key, fallback) : fallback;
		}

		static IPluginSelf* s_self;
	};
}
