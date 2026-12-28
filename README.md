# Conduit

Conduit lets an AI assistant (anything that speaks the Model Context Protocol: Claude, Codex, ...) read and drive a
running Skyrim SE/AE game. It is a fork of [jarvann/SkryimMCM](https://github.com/jarvann/SkryimMCM) (SkyLink AI)
that grew into a testing and debugging tool for large modlists: about 175 tools, from inventory and quests to Papyrus
calls, live script diagnostics, an event timeline and record/replay.

```
AI host <--stdio/MCP--> launcher --> C# MCP server <--named pipe \\.\pipe\VahlokConduit--> SKSE plugin (in Skyrim)
```

- `plugin/`: the SKSE plugin (C++23, CommonLibSSE-NG), in two parts: `Vahlok_Conduit.dll` is loaded by SKSE and stays, and
  `Vahlok_ConduitLogic.dll` holds the commands. `reload_logic` swaps the second one while the game runs.
- `server/`: the .NET 9 MCP server, `Conduit.dll`. Bridges the AI host and the plugin.
- `launcher/`: a small stdio front that runs the server from a shadow copy and restarts it when a new build lands,
  so the server can be rebuilt while the host stays open.

This is a snapshot of a personal project, shared as is. It is developed against Skyrim AE 1.6.1170 on one machine;
other runtimes may work through the Address Library but are not tested.

## What it adds over upstream

- **Papyrus calls**: any script function by name, static or on a form (`{"self": "<FormID>"}`), Form arguments
  (`{"form": "<FormID>"}`), latent functions with `noWait`, and argument checks that name the real signature instead
  of crashing.
- **Safety**: save/load, teleport, quest-flow, console and Papyrus-call actions are refused while `get_game_safety`
  reports an unsafe state (a loading screen, saving, a kill move). Durable changes (inventory, stats, perks) are gated
  only after the pipe command `set_safety_policy` turns that on (off by default), and a pipe client can force any gated action with
  `"override_safety": true`; neither is an MCP tool. Most faults inside a game-thread task are caught and reported instead of
  taking the game down.
- **Waiting instead of polling**: `wait_for` blocks until an event (menu, cell, load, combat) or a safe state.
- **Event timeline and record/replay**: every response and event carries one clock, and input plus events can be
  recorded and replayed. The source names the recorder's stages: R1 records, R2 replays the recorded pose and R3
  replays the recorded input. R4 (starting a replay from the recording's entry save) and R5 (comparing several replays
  of one recording) belong to an external test harness: Conduit's own `replay_start` refuses to start away from the
  recorded position and asks the caller to load the save first, and it does not compare runs.
- **Script diagnostics**: running/queued Papyrus stacks, the busiest handlers and the plugins that own them
  (`get_script_stats`, `stack_report`), and `stop_runaway` for a runaway update loop.
- **World tools**: reference state, enable/disable/delete, placing forms, quest snapshots with alias fills, NPC AI
  state, loaded models and the forms that own them, record previews (try a weapon or armor value in memory before
  writing a patch), and a screenshot that works without the game in the foreground.
- **Whole test runs in one call**: `run_steps` runs a checked list of commands with expectations and one report;
  `launch_game` starts the game through Mod Organizer 2; `setup_test` / `set_scene` load a save, travel, set the hour, a quest
  stage and calm people down, and answer when the place has really loaded.
- **Seeing**: `aim_camera` puts the free camera in front of a person or object and says what is in the way;
  `get_nearby_objects`, `look_at` and `inspect_mesh` name what is there, and `check_path` says whether somebody can walk from A
  to B and where the ground breaks.
- **Playing the player's part**: `press_key` presses keys and controls, `read_menu` and `select_menu_item` use inventory, shop,
  crafting, journal and MCM lists, and `dialogue` holds a whole conversation and says what changed in the bag.
- **Answering "why?"**: `explain_conditions` lists the conditions on a spell, dialogue line, package, perk, quest or recipe with
  their live values and pass or fail, for the actor and target you name. Random conditions and those that need a story event are
  marked as unknown, and only the first 500 lines of a list are read. `probe_script` adds log lines to a loaded Papyrus script while
  the game runs, without its source (not to native functions).
- **Tests in one call**: `watch_action` samples values, effects and states every frame while something happens, `hit_test`
  measures hits against a target, `wear_check` tries outfits against a line or spell, and `start_story_quest` starts a quest the
  story manager owns, such as a wilderness encounter.
- **Trying changes live**: move, scale and light placed objects, preview a texture or a record's values (items, weathers, spells,
  people, game settings), join or cut a navmesh seam, swap in a recompiled script with `reload_script`, change ENB settings, and
  put everything back. Previews are taken out before a save is written, with one exception: an effect that is active on somebody
  while its record is previewed keeps the previewed strength and time in the save. Use a test save.
- **`measure_performance`**: frame rate, 1% low, hitches, and whether the graphics card, a processor thread or a frame limiter
  holds the game back.
- **`where_is_item` / `where_is_npc`**: every way to get an item in the current load order, with leveled-list odds.
- **MCM Helper settings** can be backed up before a test and put back after it.
- **Fixes ported from upstream's later releases** (credited in the code with their upstream BUG/FEAT numbers).

[USAGE.md](USAGE.md) is upstream's tool guide; the tool list itself is in `server/Tools/` (every `[McpServerTool]`
carries its description). ROADMAP.md is upstream's early roadmap, kept for history.

## Not in this copy

My own build has three more commands: listing the sounds that play, walking an actor somewhere, and reloading Open Animation
Replacer's configs. The first two call into the game in ways I can't back with a public source, and the third waits for that mod's
author to agree.

Three others differ a little from mine:

- `calm` can only follow the switches it flipped itself, so do not mix it with `tcai` typed in the console.
- `explain_conditions` asks about the actor and target you give. For packages, scenes, perks and vendors the game may ask about
  somebody else, and the tool does not guess whom.
- `read_menu` finds lists by the part names SkyUI's and the game's own menus use. A mod's menu that uses other names may show no
  list; `press_key` still works there.

## Optional integration with unreleased plugins

`plugin/src/Integrations.cpp` / `Integrations.h` (with the shared-memory layout in
`plugin/src/common/miin_guard_telemetry.hpp`) and the `get_fix_counters` tool in `server/Tools/UtilityTools.cs` read
live counters from companion SKSE plugins: the exported statistics of [Miin](https://github.com/WraithFallen/Miin), and the
shared-memory section of crash-guard plugins of mine that are **not released**. Both are looked up by name. Without them `get_fix_counters` reports them as
not loaded; no other tool depends on them.

## Requirements

- Skyrim SE/AE with SKSE64 and the Address Library for your runtime.
- The .NET 9 runtime.
- `bAlwaysActive=1` under `[General]` in `Skyrim.ini`, so the game keeps running while another window has focus.

## Building

Prerequisites: VS 2022 Build Tools (C++ workload), CMake 3.21+, vcpkg (`VCPKG_ROOT`, default `C:\vcpkg`), .NET 9 SDK.

```powershell
git clone --recursive https://github.com/CharmedBaryon/CommonLibSSE-NG plugin\extern\CommonLibSSE-NG
git -C plugin\extern\CommonLibSSE-NG checkout b93280e832f263dbef44e44cbe2936622a02f91a   # the version built against
.\build.ps1                                                                  # plugin: Release + PDB
dotnet publish server\Conduit.csproj -c Release -o dist\server --no-self-contained
dotnet publish launcher\ConduitLauncher.csproj -c Release -o dist\launcher --no-self-contained
```

`build.ps1` installs the plugin's dependencies with vcpkg. Current vcpkg downloads its own PowerShell 7.5+, which
exits with "Your Windows doesn't fully support CET" on some Windows 10 machines, so the configure step fails. On such a
machine, install PowerShell 7.4 LTS (it runs on .NET 8) and tell vcpkg to use it before running `build.ps1`:

```powershell
$env:VCPKG_FORCE_SYSTEM_BINARIES = "1"   # vcpkg then uses the pwsh on PATH instead of downloading one
.\build.ps1
```

This combination (PowerShell 7.4.7, vcpkg 059d760, an empty vcpkg binary cache) was checked with a clean build on
Windows 10 22H2.

Install the plugin as a mod: `plugin\build\Release\Vahlok_Conduit.dll` goes to `SKSE\Plugins\`, and
`Vahlok_ConduitLogic.dll` to the subfolder `SKSE\Plugins\Vahlok_Conduit\` (SKSE must not load it as a plugin of its own).
`plugin\scripts\VahlokProbe.pex` goes to `Scripts\`: `reload_script` and `probe_script` pass the changed script through it, and it must
be there when the game starts. A binary you distribute links CommonLibSSE-NG and must carry its MIT notice (see NOTICE.md).

## Host configuration

Register it with your AI host (Claude Desktop: `%APPDATA%\Claude\claude_desktop_config.json`), then restart the host:

```json
"conduit": {
  "command": "dotnet",
  "args": ["<path to Conduit>\\dist\\launcher\\ConduitLauncher.dll"],
  "env": { "SKYRIM_PATH": "<your Skyrim folder>" }
}
```

Launch Skyrim through SKSE; the plugin answers from the main menu on.

## Credits

- [jarvann/SkryimMCM](https://github.com/jarvann/SkryimMCM) (SkyLink AI) by Jarvann (Cory Loriot): the original
  project (MIT), and the fixes and launcher ported from its later releases (plugin code GPL-3.0-or-later).
- Console command execution adapted from [ConsoleUtilSSE](https://github.com/VersuchDrei/ConsoleUtilSSE) by
  VersuchDrei (now GPL-3.0-or-later; earlier releases MIT).
- The loaded-models tools follow an idea from [Mesh Reload Framework](https://github.com/hakasapl/MeshReloadFramework)
  by hakasapl (GPL-3.0); the code here is an independent implementation.
- [Where Is It](https://www.nexusmods.com/skyrimspecialedition/mods/202945) by uniwars (GPL-3.0): the item index in
  `plugin/src/whereisit/`.
- [CommonLibSSE-NG](https://github.com/CharmedBaryon/CommonLibSSE-NG) by CharmedBaryon.
- SKSE by Ian Patterson, Stephen Abel, Paul Connelly and Brendan Borthwick.

## License

GPL-3.0-or-later, see [LICENSE](LICENSE). Code from the projects above keeps their notices; see [NOTICE.md](NOTICE.md).
