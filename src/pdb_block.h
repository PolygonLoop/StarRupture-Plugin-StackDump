#pragma once

// Keeps the game's own debug symbol file from being opened, so the engine's stack walker cannot
// load it. See pdb_block.cpp for why that stops the ensure freezes.
namespace PdbBlock
{
	// Where a block can happen, from the highest layer to the lowest.
	enum Layer : int
	{
		Kernel32CreateFileW = 0,
		KernelBaseCreateFileW,
		NtdllNtCreateFile,
		NtdllNtOpenFile,
		LayerCount
	};

	struct Stats
	{
		long blocked[LayerCount];  // blocked opens, per layer that blocked them
		long totalBlocked;
		long otherPdbOpens;        // other .pdb files seen (counted at every layer they pass)
		bool installed[LayerCount];
	};

	// Hooks every layer it can (the ntdll ones only if `hookNtdll`). Logs a report line. Returns
	// false only if no layer at all could be hooked.
	bool Install(bool hookNtdll);

	// Removes every hook. Safe to call when nothing was installed.
	void Remove();

	// Blocking on or off, without removing the hooks (from the settings page).
	void SetEnabled(bool enabled);
	bool IsEnabled();

	// Verbose: log every .pdb open attempt at every layer, not just the first few blocks.
	void SetVerbose(bool verbose);

	long TotalBlocked();
	Stats GetStats();
	const char* LayerName(int layer);
}
