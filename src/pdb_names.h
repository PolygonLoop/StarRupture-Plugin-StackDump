#pragma once

#include <cstddef>

// The file names of the game's own debug symbol file, worked out at startup:
//  - the running executable's name with .pdb (StarRuptureGameSteam-Win64-Shipping.pdb), and
//  - the name recorded inside the executable itself (its CodeView debug record), which is the
//    name the symbol library actually looks for. Usually the two are the same; if a future build
//    renames the file, the second one still matches.
namespace PdbNames
{
	// Works the names out and logs them. Returns false if neither could be found.
	bool Build();

	int Count();
	const wchar_t* Get(int index);

	// True if `name` (a bare file name, `length` characters, not necessarily terminated) is one of
	// the game's symbol file names. Case-insensitive.
	bool Matches(const wchar_t* name, size_t length);
}
