#pragma once

// Proves the block works at startup, without waiting for an ensure: runs the same dbghelp steps
// the game's stack walker does (initialize, load the game exe's symbols, look one address up) in
// a private dbghelp session, then asks dbghelp what kind of symbols it ended up with.
namespace SelfTest
{
	enum class Result
	{
		NotRun,
		Passed,        // dbghelp tried the symbol file, was refused, and has no PDB symbols
		Failed,        // dbghelp loaded the PDB: the block did not hold
		Inconclusive,  // dbghelp never tried to open the file, so nothing was proven either way
		Error          // the test itself could not run (dbghelp missing, a call failed)
	};

	Result Run();
	Result Last();
	const char* Name(Result result);
}
