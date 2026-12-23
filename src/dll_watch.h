#pragma once

// Reports which symbol library the game uses: logs when dbghelp.dll (or its helpers dbgcore.dll
// and symsrv.dll) loads, and from where (the system folder, which under Proton is Wine's built-in
// copy, or a copy bundled in the game or mod loader folder). Only folder kinds are logged, never
// full paths.
namespace DllWatch
{
	// Reports the ones already loaded and starts watching for new loads.
	void Start();

	// Stops watching. Safe to call when not started.
	void Stop();

	// Writes out any loads seen since the last call. The load notification itself runs while the
	// Windows loader holds its lock, where logging is not safe, so it only records; this logs.
	// Called from the engine tick and after the self-test.
	void Flush();
}
