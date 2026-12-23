# StarStackFreezeDumpFix (StarRupture)

A [StarRupture ModLoader](https://github.com/StarRupture-ModLoader/StarRupture-ModLoader) client
plugin. It stops the freezes, typically 20 to 35 seconds, that happen when the game writes an
`ensure()` stack trace to its log.

| | |
|---|---|
| Game | StarRupture (Steam), any build: the plugin reads no game code |
| Requires | StarRupture ModLoader with plugin interface 75 or newer |
| Platforms | Windows client, native or on Linux through Proton |
| Install on | Only the machines that freeze. Other players and the host don't need it. |
| Save-safe | Yes. Nothing is stored in saves; add or remove it any time. |
| Updates | Through the mod loader's auto-updater, if it is on (see [Updates](#updates)) |

---

## Symptoms
- The game freezes completely (0 fps) for 20-35 seconds, then carries on. In co-op it most often
  happens within a minute of joining a session, while buildings sync, and at most once per game
  launch; later ensures in the same launch cost a couple of seconds each.
- `StarRupture.log` shows a block like this when it comes back:
  ```
  LogOutputDevice: Error: === Handled ensure: ===
  LogOutputDevice: Error: Ensure condition failed: NavSys  [File:...CrMassBuildingRepresentationSubsystem.cpp] [Line: 224]
  LogOutputDevice: Error: [Callstack] 0x... StarRuptureGameSteam-Win64-Shipping.exe!UCr...() [D:\Perforce\...]
  ... (20-40 more [Callstack] lines)
  LogNet: Warning: Took too long to receive packets. Time: 32.28 NetDriverEOS_...
  ```
  The `Took too long` time is the length of the freeze.

Where to find the log:
- Windows: `%LOCALAPPDATA%\StarRupture\Saved\Logs\StarRupture.log`
- Linux (Steam, Proton): `<Steam library>/steamapps/compatdata/1631270/pfx/drive_c/users/steamuser/AppData/Local/StarRupture/Saved/Logs/StarRupture.log`

## Cause
An `ensure()` is the engine's "this shouldn't happen, log it and carry on" check. StarRupture has a
few in its building code that fire in normal co-op play. Each one writes the call stack with
function names and line numbers, and to get those the engine loads the game's debug symbol file,
`StarRuptureGameSteam-Win64-Shipping.pdb`, which ships with the game. Loading that large file
blocks the game thread. The ensure itself is harmless; the freeze is only the symbol lookup.

## What this plugin does
It refuses to open exactly one file, the game's symbol file, with "file not found". The symbol
library then treats the game as having no symbols, which is quick. Stack traces are still written,
as `StarRuptureGameSteam-Win64-Shipping.exe!UnknownFunction []` lines with raw addresses, and the
`Ensure condition failed` line still says what went wrong.

- **The file name** is read from inside the game exe (its debug record, the name the symbol
  library looks for) and from the exe's own name. Both are blocked if they differ.
- **The refusal sits at several layers**, so it holds whichever way the file is opened:
  `kernelbase!CreateFileW` and `kernel32!CreateFileW`, plus `ntdll!NtCreateFile` and
  `ntdll!NtOpenFile`, the lowest user-mode layer that every file open passes through.
- **It checks itself at startup**: it runs the same symbol-loading steps the game does, in a
  private session, and logs `Self-test PASSED` or `FAILED`, so you know before the first ensure.

It has the effect of renaming the `.pdb`, without touching game files. It matches a file name, not
game code, so game updates don't break it.

### Settings
In the mod loader's config page, or `Binaries\Win64\ModLoader\Plugins\config\StarStackFreezeDumpFix.ini`
under `[Settings]`:

| Setting | Default | Effect |
|---|---|---|
| `BlockGameSymbols` | On | Off lets the symbol file load again: readable stack traces for a bug report, and the freezes with them. Applies at once. |
| `HookNtdll` | On | The ntdll backstop layers. Turn off only if the game misbehaves at startup with the plugin on. Restart to apply. |
| `RunSelfTest` | On | The startup check. A few milliseconds when the block works; if it doesn't, startup waits once as long as a freeze would. |
| `VerboseLogging` | Off | Logs every `.pdb` open at every layer, and the hooked functions' first bytes at startup. For troubleshooting. |

Once the symbol file has loaded in a session, turning blocking back on can't unload it; restart the game.

### Trade-offs
- While it's on, game frames in stack traces show `UnknownFunction` instead of names. That covers
  ensure traces in `StarRupture.log` and the mod loader's own crash reports. For a bug report that
  needs readable traces, turn `BlockGameSymbols` off for that session.
- It treats the symptom (slow symbol lookup), not the cause (the failing ensures in the game's
  building code). Report those to the developers; the logs say which file and line.

---

## Install
1. Install the [StarRupture ModLoader](https://github.com/StarRupture-ModLoader/StarRupture-ModLoader)
   (`dwmapi.dll` and the `ModLoader\` folder into `StarRupture\Binaries\Win64\`).
   On Linux, set the Steam launch option `WINEDLLOVERRIDES="dwmapi=n,b" %command%` (keep any
   other options you use on the same line, before `%command%`).
2. Download `StarStackFreezeDumpFix-Client-<version>.zip` from this repository's
   [Releases](../../releases/latest) and extract it into `StarRupture\Binaries\Win64\ModLoader\`.
   It contains `Plugins\StarStackFreezeDumpFix.dll`, `.json` (the update pointer) and `.pdb`.
3. Start the game once and close it. Plugins are off by default: in
   `Binaries\Win64\ModLoader\Plugins\config\StarStackFreezeDumpFix.ini` set `Enabled=1` under
   `[General]`, or switch it on in the mod loader window.

## Updates
The `.json` file next to the DLL points the mod loader's auto-updater at this repository's latest
release. With auto-update on, the loader checks at every game start and replaces the DLL when a
newer release exists. To turn it on, in `Binaries\Win64\ModLoader\modloader.ini`:
```
[AutoUpdate]
Enabled=1
```
That one switch covers the whole auto-updater: it also updates the mod loader itself and refreshes
its mod index. Without it, download new releases by hand.

## Check that it's working
In the mod loader's log (`Binaries\Win64\ModLoader\Logs\modloader.log`) after launch:
1. `Hooks: kernelbase!CreateFileW ok, ...` lists which layers are in place.
2. `Self-test PASSED: dbghelp asked for the game's PDB, was refused ...` proves the block holds.
3. When an ensure fires: `Blocked StarRuptureGameSteam-Win64-Shipping.pdb at ...`, `UnknownFunction`
   in the `[Callstack]` lines of `StarRupture.log`, and the `Took too long to receive packets`
   line is gone or shows a small number.
4. At exit: `Session summary: N blocked (...)`.

`Self-test FAILED` means the block did not hold; please open an issue with that log.

## Compatibility
- Works alongside other plugins; another plugin hooking the same functions is chained by the loader.
- If a host you join turns client plugins off, the loader takes this plugin's hooks out and the
  freezes can return for that session.
- Makes no network connections itself and changes nothing that's synced between players.

## Building
Every push to `main` that changes more than documentation builds on GitHub's Windows machines and
publishes a release (**Actions** > **Build and Release**). The version comes from the `version`
file: the first build of `1.0.4` is released as `v1.0.4`, later builds without a bump as
`v1.0.4.1`, `v1.0.4.2`, and so on. Bump `version` to start a new line. A manual run from the
Actions tab with `dry_run` ticked builds without publishing.

Locally on Windows: Visual Studio 2022 (MSVC v143). Clone the Plugin SDK next to this repository,
then build `Client Release`:
```
git clone --recursive https://github.com/StarRupture-ModLoader/StarRupture-Plugin-SDK.git
msbuild StarStackFreezeDumpFix.sln /p:Configuration="Client Release" /p:Platform=x64
```
The DLL is written to `build\Client Release\Plugins\StarStackFreezeDumpFix.dll`.

Built against Plugin SDK v1.28.0 (plugin interface 75, Game-SDK headers for build 131596).

## License
MIT. See [LICENSE](LICENSE).
