using System.ComponentModel;
using System.Text.RegularExpressions;
using System.Text.Json;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP Tools for utility operations — console commands, notifications, search, load order, save, events, shouts
/// </summary>
[McpServerToolType]
public class UtilityTools : ToolBase
{
    public UtilityTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool]
    [Description("Check if the game is in a safe state for executing commands. " +
        "Returns safety flags: isLoading, isPaused, isInCombat, isInKillMove, isInDialogue, isSaving. " +
        "If safe=false, the warning field explains why commands should be avoided. " +
        "Call this before risky operations like spawning NPCs, teleporting, or quest manipulation.")]
    public async Task<object> GetGameSafety()
    {
        var data = await _pipe.SendRequestAsync("get_game_safety");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Check which menus are currently open and whether the game is paused. " +
        "Shows open menus like InventoryMenu, MapMenu, DialogueMenu, Console, etc.")]
    public async Task<object> GetMenuState()
    {
        var data = await _pipe.SendRequestAsync("get_menu_state");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("FALLBACK ONLY — Execute a raw Skyrim console command when NO dedicated tool exists. " +
        "ALWAYS check dedicated tools first: " +
        "Player: GetPlayerInfo, GetSkillLevels, GetPerks, GetKnownSpells, GetKnownShouts, GetAppearance, GetFavorites, GetFactions. " +
        "Items: GetInventory, GetEquippedItems, AddItem, RemoveItem, BulkAddItems. " +
        "Quests: GetQuestInfo, GetQuestStages, GetQuestAliases, GetQuestItems, SetQuestStage. " +
        "NPCs: GetNearbyNPCs, GetNPCDetailedInfo, GetNPCInventory, GetFollowers, GetDetectionLevel, GetCrosshairRef, KillActor. " +
        "World: Teleport, GetWeather, SetWeather, GetCellInfo, GetNearbyObjects, UnlockDoor, LockDoor, GetContainerInventory. " +
        "Actions: ToggleGodMode, ToggleCollision, SetHealth, SetMagicka, SetStamina, SaveGame, SearchForms, ShowNotification. " +
        "Only use this tool if none of the above cover your need. " +
        "TARGETING: Use dot-notation with refId (e.g., 'FE124B0E.kill'), NOT prid — prid does not persist between calls. " +
        "Player commands: use 'player.' prefix (e.g., 'player.additem 0000000F 100'). " +
        "CAUTION: Invalid FormIDs crash the game. Avoid during loading screens or scripted events. " +
        "Console output may be captured if the command produces text output.")]
    public async Task<object> ExecuteConsoleCommand(string command)
    {
        // coc / cow answer after their loading screen
        var moves = Regex.IsMatch(command, @"^\s*(coc|cow|centeroncell|centeronworld)\b", RegexOptions.IgnoreCase);
        var data = await _pipe.SendRequestAsync("execute_command", new JsonObject
        {
            ["command"] = command
        }, moves ? 95000 : 10000);
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Show a notification message on the player's HUD (the same style as quest updates and skill increases). " +
        "Use this to inform the player about actions you're taking or important information. " +
        "Keep messages short and natural — they appear briefly in the top-left corner of the screen.")]
    public async Task<object> ShowNotification(string message)
    {
        await _pipe.SendRequestAsync("show_notification", new JsonObject
        {
            ["message"] = message
        });
        return new { success = true, message };
    }

    [McpServerTool]
    [Description("Search for forms (items, NPCs, quests, spells, etc.) by name or editor ID. " +
        "This is the equivalent of the 'help' console command but safe and returns structured data. " +
        "Use this to find FormIDs for items, NPCs, quests, or any game record from any mod in the load order. " +
        "Optionally filter by type: weapon, armor, potion, book, misc, spell, perk, quest, npc, enchantment, shout, key, ammo, ingredient, soulgem, scroll, location. " +
        "Returns up to maxResults matches (default 25).")]
    public async Task<object> SearchForms(string query, string type = "all", int maxResults = 25)
    {
        var data = await _pipe.SendRequestAsync("search_forms", new JsonObject
        {
            ["query"] = query,
            ["type"] = type,
            ["maxResults"] = maxResults
        });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get the full load order of all active plugins (ESP, ESM, ESL) with their FormID prefixes. " +
        "Use this to determine the correct FormID prefix for items from a specific mod.")]
    public async Task<object> GetLoadOrder()
    {
        var data = await _pipe.SendRequestAsync("get_load_order");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Look up the FormID prefix for a specific mod/plugin by filename (e.g., 'HLIORemi.esp'). " +
        "Returns the hex prefix needed to construct valid FormIDs for that mod's records. " +
        "For regular plugins, the prefix is 2 hex digits (e.g., '3A'). " +
        "For light plugins (ESL/ESPFE), the prefix is 'FE' followed by 3 hex digits (e.g., 'FE01A').")]
    public async Task<object> GetModFormIdPrefix(string modName)
    {
        // a merged / ported plugin no longer loads under its own name; ask for the one that does
        var into = MergeMap.MergedInto(modName);
        var data = await _pipe.SendRequestAsync("get_mod_formid_prefix", new JsonObject
        {
            ["modName"] = into ?? modName
        });
        if (into is null) return DeserializeResponse(data);
        return new
        {
            merged_from = modName,
            merged_into = into,
            note = "This plugin was merged or ported by Vahlok; the prefix is the loaded plugin's. A PORT may have " +
                   "renumbered records: use resolve_merged_form for an exact id.",
            result = DeserializeResponse(data)
        };
    }

    [McpServerTool(Name = "resolve_merged_form")]
    [Description("Translate an ORIGINAL plugin + local FormID into what loads now, after Vahlok merges and record " +
        "ports: e.g. plugin='War\\'s Folly.esp', localId='00000C' -> 'My Merge Port P001.esp' " +
        "000801. Reads each merge / port folder's VAHLOK_MERGE.tsv and VAHLOK_IDMAP.tsv in the MO2 mods folder " +
        "(from SKYRIM_PATH). With no arguments, reports how many plugins are merged. Also gives the runtime FormID " +
        "when the game is running (via get_mod_formid_prefix).")]
    public async Task<object> ResolveMergedForm(string? plugin = null, string? localId = null)
    {
        if (string.IsNullOrWhiteSpace(plugin))
            return new { merged_plugins = MergeMap.Count, mods_dir = MergeMap.ModsDir() };
        uint id = 0;
        if (!string.IsNullOrWhiteSpace(localId) &&
            !uint.TryParse(localId.Trim().Replace("0x", "", StringComparison.OrdinalIgnoreCase),
                System.Globalization.NumberStyles.HexNumber, null, out id))
            return new { error = $"localId '{localId}' is not hex" };
        var t = MergeMap.Translate(plugin, id);
        if (t is null) return new { plugin, merged = false, note = "not merged or ported: it loads under its own name" };
        object? prefix = null;
        try { prefix = DeserializeResponse(await _pipe.SendRequestAsync("get_mod_formid_prefix", new JsonObject { ["modName"] = t.Value.plugin })); }
        catch { /* game not running: the translation alone still stands */ }
        return new
        {
            plugin, local_id = $"{id:X6}", merged = true,
            now_plugin = t.Value.plugin, now_local_id = $"{t.Value.id:X6}", renumbered = t.Value.renumbered,
            prefix
        };
    }

    [McpServerTool]
    [Description("List all installed SKSE plugins with integration potential. " +
        "Identifies plugins like ConsoleUtilSSE, HDT-SMP, PapyrusUtil, RaceMenu, TrueHUD, etc. " +
        "and notes which ones have APIs that could extend MCP capabilities.")]
    public async Task<object> GetLoadedSKSEPlugins(int page = 1, int pageSize = 40)
    {
        // one unpaged response can exceed an MCP host's output cap; page it here
        var data = await _pipe.SendRequestAsync("get_loaded_skse_plugins");
        if (data is JsonObject obj && obj["plugins"] is JsonArray all && pageSize > 0)
        {
            var total = all.Count;
            var items = new JsonArray(all.Skip(Math.Max(0, page - 1) * pageSize).Take(pageSize)
                .Select(n => n?.DeepClone()).ToArray());
            obj["plugins"] = items;
            obj["page"] = page;
            obj["pageSize"] = pageSize;
            obj["totalItems"] = total;
            obj["hasMore"] = page * pageSize < total;
        }
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Save the game. Automatically generates a descriptive save name from player name, level, and location. " +
        "Creates both .ess and .skse co-save files. You can provide a custom save name or leave it blank for auto-naming. " +
        "CAUTION: Always save before performing risky operations like quest stage manipulation or teleporting.")]
    public async Task<object> SaveGame(string? saveName = null)
    {
        // If no name provided, build one from player info
        if (string.IsNullOrWhiteSpace(saveName))
        {
            try
            {
                var playerData = await _pipe.SendRequestAsync("get_player_info");
                var name = playerData?["name"]?.GetValue<string>() ?? "Player";
                var level = playerData?["level"]?.GetValue<int>() ?? 0;
                var cell = playerData?["cellName"]?.GetValue<string>() ?? "Unknown";
                var timestamp = DateTime.Now.ToString("yyyyMMdd-HHmmss");

                // Clean invalid filename characters
                name = string.Join("_", name.Split(Path.GetInvalidFileNameChars()));
                cell = string.Join("_", cell.Split(Path.GetInvalidFileNameChars()));

                saveName = $"MCP_{name}_Lv{level}_{cell}_{timestamp}";
            }
            catch
            {
                saveName = $"MCP_Save_{DateTime.Now:yyyyMMdd-HHmmss}";
            }
        }

        await _pipe.SendRequestAsync("save_game", new JsonObject
        {
            ["saveName"] = saveName
        });

        // Notification is handled by the plugin after save completes
        return new { success = true, message = $"Game saved as: {saveName}" };
    }

    [McpServerTool]
    [Description("Vahlok Recorder: start recording the player's pose/camera every intervalMs (10..1000, default 50), " +
        "every input event and every game event, to a vahlok-recording-1 JSONL file (default: SKSE log folder\\Vahlok_Recordings). " +
        "Read-only. Needs a loaded save. Stops itself after maxMinutes (1..120, default 30).")]
    public async Task<object> RecordStart(string? path = null, int intervalMs = 50, int maxMinutes = 30, string? entrySave = null)
    {
        var parms = new JsonObject { ["intervalMs"] = intervalMs, ["maxMinutes"] = maxMinutes };
        if (!string.IsNullOrEmpty(path)) parms["path"] = path;
        if (!string.IsNullOrEmpty(entrySave)) parms["entrySave"] = entrySave;   // the save a replay restores first
        return DeserializeResponse(await _pipe.SendRequestAsync("record_start", parms));
    }

    [McpServerTool]
    [Description("Vahlok Recorder: stop recording; returns the file path and counts (samples, inputs, events, bytes).")]
    public async Task<object> RecordStop()
        => DeserializeResponse(await _pipe.SendRequestAsync("record_stop", new JsonObject()));

    [McpServerTool]
    [Description("Vahlok Recorder: is a recording running, where, and how much it has captured so far.")]
    public async Task<object> RecordStatus()
        => DeserializeResponse(await _pipe.SendRequestAsync("record_status", new JsonObject()));

    [McpServerTool]
    [Description("Vahlok Recorder R2: POSE-ONLY replay of a vahlok-recording-1 file. MOVES THE PLAYER: drives position, " +
        "rotation and first/third person from the samples (interpolated, on the recording clock; holds while paused), with " +
        "movement and looking controls disabled until it stops. Replays one segment (up to the first worldspace/interior " +
        "change). Refuses a different game version or load order unless force, and a start away from the first pose. " +
        "speed 0.25..4. Writes <recording>.replay-<ms>.jsonl with the wanted vs held pose per step. " +
        "mode=\"input\" (R3) instead snaps to the first pose once and RE-SENDS the recorded keyboard/mouse/gamepad events " +
        "into the game on the recording clock (controls NOT disabled: keep hands off); each row logs the divergence from " +
        "the original run.")]
    public async Task<object> ReplayStart(string path, double speed = 1.0, bool force = false, string mode = "pose")
        => DeserializeResponse(await _pipe.SendRequestAsync("replay_start",
            new JsonObject { ["path"] = path, ["speed"] = speed, ["force"] = force, ["mode"] = mode }));

    [McpServerTool]
    [Description("Vahlok Recorder R2: stop a replay; gives controls back and returns the per-step error summary.")]
    public async Task<object> ReplayStop()
        => DeserializeResponse(await _pipe.SendRequestAsync("replay_stop", new JsonObject()));

    [McpServerTool]
    [Description("Vahlok Recorder R2: is a replay running, how far along, and its largest wanted-vs-held error so far.")]
    public async Task<object> ReplayStatus()
        => DeserializeResponse(await _pipe.SendRequestAsync("replay_status", new JsonObject()));

    [McpServerTool]
    [Description("Block until something happens in game instead of sleeping and polling. " +
        "mode='event' (default): wait for an event of type 'eventType' whose data fields equal 'match' (a JSON object, " +
        "e.g. {\"menu\":\"Loading Menu\",\"opening\":false}); pass sinceSeq = the _clock.seqStart of the command that should " +
        "cause it, so an event that fired just before this call is still found. Sees muted events (cell_loaded, " +
        "object_loaded, menu, load_game, ...). mode='safe': wait until game safety reports safe (load finished, not " +
        "saving, no kill move). timeoutMs 50..60000 (default 10000). A timeout is not an error: matched=false.")]
    public async Task<object> WaitFor(string? eventType = null, string? match = null, long? sinceSeq = null,
        int timeoutMs = 10000, string mode = "event")
    {
        var parms = new JsonObject { ["mode"] = mode, ["timeoutMs"] = timeoutMs };
        if (!string.IsNullOrEmpty(eventType)) parms["event"] = eventType;
        if (!string.IsNullOrEmpty(match))
        {
            var m = JsonNode.Parse(match);
            if (m is not JsonObject) throw new ArgumentException("match must be a JSON object of event data fields");
            parms["match"] = m;
        }
        if (sinceSeq is long s)
        {
            if (s < 0) throw new ArgumentException("sinceSeq must be >= 0 (omit it to wait only for new events)");
            parms["sinceSeq"] = s;
        }
        var clamped = Math.Clamp(timeoutMs, 50, 60000);
        var data = await _pipe.SendRequestAsync("wait_for", parms, clamped + 5000);   // pipe waits a little longer
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Poll for recent game events. Returns all events since last poll. " +
        "Events: combat, death, quest_stage, quest_start_stop, location_change, cell_loaded, " +
        "inventory_change, equip, hit, spell_cast, activate, open_close, sleep_ended, wait_ended, " +
        "fast_travel, lock_changed, stat_change, load_game, menu, race_switch. " +
        "Every event carries seq, tick (GetTickCount64), wall (epoch ms) and tid; 'dropped' counts events lost to the " +
        "500-event queue cap since the last poll. object_loaded, cell_attach, magic_effect_apply, form_delete and reset " +
        "are muted (counted only) but WaitFor can still wait on them. " +
        "Framework quest noise is auto-muted (not dropped). Response includes 'muted' summary showing " +
        "suppressed event counts — check mutedTotal to know if framework quests are cycling. " +
        "For focused polling, pass eventTypes (comma-separated types to include) " +
        "or excludeTypes (comma-separated types to exclude).")]
    public async Task<object> PollEvents(string? eventTypes = null, string? excludeTypes = null)
    {
        var parms = new JsonObject();
        if (!string.IsNullOrEmpty(eventTypes))
        {
            var types = new JsonArray();
            foreach (var t in eventTypes.Split(',', StringSplitOptions.TrimEntries))
                types.Add(t);
            parms["eventTypes"] = types;
        }
        if (!string.IsNullOrEmpty(excludeTypes))
        {
            var types = new JsonArray();
            foreach (var t in excludeTypes.Split(',', StringSplitOptions.TrimEntries))
                types.Add(t);
            parms["excludeTypes"] = types;
        }
        var data = await _pipe.SendRequestAsync("poll_events", parms);
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Unlock a shout or word of power by FormID. If given a shout FormID, unlocks all three words. " +
        "If given an individual word FormID, unlocks just that word. Uses teachword + unlockword console commands.")]
    public async Task<object> UnlockShout(string formId)
    {
        var data = await _pipe.SendRequestAsync("unlock_shout", new JsonObject { ["formId"] = formId });
        await NotifyInGame("Shout unlocked");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Play a music track by FormID via native API. Use SearchForms with type='music' to find tracks. " +
        "Example: search for 'combat' or 'explore' to find music type FormIDs.")]
    public async Task<object> PlayMusic(string formId)
    {
        var data = await _pipe.SendRequestAsync("play_music", new JsonObject
        {
            ["formId"] = formId
        });
        await NotifyInGame("Music playing");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Stop the currently playing music via native API. Returns what was playing.")]
    public async Task<object> StopMusic()
    {
        var data = await _pipe.SendRequestAsync("stop_music");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Set the master volume. Value from 0.0 (mute) to 1.0 (full). " +
        "Affects all game audio including music, effects, and voice.")]
    public async Task<object> SetVolume(float volume)
    {
        // Use console command to set master volume via game setting
        var data = await _pipe.SendRequestAsync("execute_command", new JsonObject
        {
            ["command"] = $"setgs fAudioMasterVolume {volume:F2}"
        });
        await NotifyInGame($"Volume: {volume:P0}");
        return new { success = true, volume, message = $"Volume set to {volume:P0}" };
    }

    [McpServerTool]
    [Description("Keep MCM settings safe in tests. MCM Helper pages write a change to Data/MCM/Settings at once, saved game or not. Make a " +
        "backup before a test that changes some. action: status (what changed since), restore (put the files " +
        "back; what is replaced is kept beside the backup; the running game keeps the changed values until restarted), keep (the " +
        "changes stay), backup (copy now). older=true: a backup an earlier launch left open. Settings other mods keep in their own " +
        "files or in the save are not covered.")]
    public async Task<object> McmSettings(string action = "status", bool older = false)
        => DeserializeResponse(await _pipe.SendRequestAsync("mcm_settings", new JsonObject { ["action"] = action, ["older"] = older }));

    [McpServerTool]
    [Description("Take a screenshot of the game window. Works WITHOUT Skyrim in the foreground: captures the newest " +
        "SkyrimSE process's window through DWM (PrintWindow, full content) into ConduitShot_<time>.png in the Skyrim root " +
        "and returns its path. Needs bAlwaysActive=1 so the game keeps rendering unfocused, and the window must not be " +
        "minimized. Best effort: it returns what the window shows, and cannot prove that is the newest frame. No key is " +
        "ever sent to any window.")]
    public async Task<object> TakeScreenshot()
    {
        var root = Environment.GetEnvironmentVariable("SKYRIM_PATH")
            ?? @"C:\Steam\steamapps\common\Skyrim Special Edition";
        if (!Directory.Exists(root))
            return new { success = false, error = "Screenshot folder not found: " + root };
        // One capture at a time, the whole capture inside the gate (two overlapping calls once claimed one file).
        if (!ScreenshotGate.Wait(0))
            return new { success = false, error = "Another take_screenshot is in progress" };
        try
        {
            // PrintWindow can block on a hung window; give up after 10 s instead of holding the caller. The gate stays
            // held until the stuck capture returns, so a backlog of stuck captures cannot build up.
            var work = Task.Run(() => (shot: WindowCapture.TryCapture(root, out var err), err));
            var done = await Task.WhenAny(work, Task.Delay(10_000));
            if (done != work)
            {
                _ = work.ContinueWith(_ => ScreenshotGate.Release());
                return new { success = false, error = "Window capture did not finish within 10 s (the game window may be hung)" };
            }
            var (shot, error) = work.Result;
            ScreenshotGate.Release();
            return shot is null
                ? new { success = false, error = "Window capture failed: " + error }
                : (object)new { success = true, path = shot.Value.path, width = shot.Value.w, height = shot.Value.h,
                                method = "window_capture" };
        }
        catch (Exception ex)
        {
            ScreenshotGate.Release();
            return new { success = false, error = "Window capture failed: " + ex.Message };
        }
    }

    private static readonly SemaphoreSlim ScreenshotGate = new(1, 1);

    [McpServerTool]
    [Description("Load a save game by name. Immediately begins loading — current game state is lost. " +
        "CAUTION: Any unsaved progress will be lost. Use SaveGame first if needed.")]
    public async Task<object> LoadSave(string saveName)
    {
        // SkyLink upstream round C (MIT): a name that doesn't exist answered {"loading":true} and the game stayed put.
        var bare = saveName.EndsWith(".ess", StringComparison.OrdinalIgnoreCase) ? saveName[..^4] : saveName;
        var dirs = AdditionalTools.SaveDirectories().Where(Directory.Exists).ToList();
        if (dirs.Count > 0 && !dirs.Any(d => File.Exists(Path.Combine(d, bare + ".ess"))))
        {
            var words = bare.Split(new[] { '_', ' ', '-' }, StringSplitOptions.RemoveEmptyEntries).Where(w => w.Length >= 4).ToArray();
            var close = dirs.SelectMany(d => new DirectoryInfo(d).EnumerateFiles("*.ess"))
                .Select(f => (name: Path.GetFileNameWithoutExtension(f.Name), hits: words.Count(w => f.Name.Contains(w, StringComparison.OrdinalIgnoreCase)), f.LastWriteTimeUtc))
                .Where(x => x.hits > 0).OrderByDescending(x => x.hits).ThenByDescending(x => x.LastWriteTimeUtc).Take(5).Select(x => x.name).ToArray();
            return new { error = $"No save named \"{bare}\" in {string.Join(" or ", dirs)}. Nothing was loaded.", closeMatches = close.Length > 0 ? close : null, hint = "ListSaves finds recent saves." };
        }
        var data = await _pipe.SendRequestAsync("load_save", new JsonObject { ["saveName"] = saveName });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Load the most recent save game. Useful for quick recovery after a CTD or mistake.")]
    public async Task<object> LoadMostRecentSave()
    {
        var data = await _pipe.SendRequestAsync("load_most_recent_save");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Read a plugin config file (JSON or INI) from Data/SKSE/Plugins/. " +
        "Pass the filename relative to the plugins directory (e.g., 'SmoothCam.json', 'po3_Tweaks.ini'). " +
        "Returns the file contents parsed as JSON. Use this to inspect mod settings. " +
        "For SmoothCam: 'SmoothCam.json' (active config), 'SmoothCamPreset0.json' through 'SmoothCamPreset5.json' (presets).")]
    public async Task<object> ReadPluginConfig(string filename)
    {
        try
        {
            // Security: confine to the SKSE/Plugins directory — no path traversal.
            // (Mirrors the guard WritePluginConfig already has.)
            if (string.IsNullOrEmpty(filename) ||
                filename.Contains("..") || filename.Contains("/") || filename.Contains("\\"))
                return new { error = "Invalid filename — no path separators or .. allowed" };

            // read through the PLUGIN, which runs under MO2's VFS; from this process the
            // real Game Root\Data has no mod files ("File not found: Example.ini")
            var res = await _pipe.SendRequestAsync("read_plugin_config", new JsonObject { ["filename"] = filename });
            var content = res?["content"]?.GetValue<string>() ?? "";

            // Try parsing as JSON
            if (filename.EndsWith(".json", StringComparison.OrdinalIgnoreCase))
            {
                try
                {
                    var json = JsonNode.Parse(content);
                    return new { filename, format = "json", data = JsonSerializer.Deserialize<JsonElement>(content) };
                }
                catch { }
            }

            // Return as raw text for INI and other formats
            return new { filename, format = "text", content };
        }
        catch (Exception ex)
        {
            return new { error = $"Failed to read config: {ex.Message}" };
        }
    }

    [McpServerTool]
    [Description("Write a plugin config file (JSON) to Data/SKSE/Plugins/. " +
        "Pass the filename and the JSON content to write. " +
        "CAUTION: This overwrites the file. Back up first if needed. " +
        "Changes take effect on next MCM reload or game restart depending on the plugin. " +
        "For SmoothCam: write to 'SmoothCam.json' to change active config, or preset files to modify presets.")]
    public async Task<object> WritePluginConfig(string filename, string content)
    {
        try
        {
            // Security: only allow writing to SKSE/Plugins directory, no path traversal
            if (filename.Contains("..") || filename.Contains("/") || filename.Contains("\\"))
                return new { error = "Invalid filename — no path separators or .. allowed" };

            if (!filename.EndsWith(".json", StringComparison.OrdinalIgnoreCase) &&
                !filename.EndsWith(".ini", StringComparison.OrdinalIgnoreCase) &&
                !filename.EndsWith(".txt", StringComparison.OrdinalIgnoreCase))
                return new { error = "Only .json, .ini, and .txt files can be written" };

            var skyrimPath = Environment.GetEnvironmentVariable("SKYRIM_PATH")
                ?? @"C:\Steam\steamapps\common\Skyrim Special Edition";
            var filePath = Path.Combine(skyrimPath, "Data", "SKSE", "Plugins", filename);

            await File.WriteAllTextAsync(filePath, content);
            await NotifyInGame($"Config saved: {filename}");

            return new { success = true, filename, message = $"Written to {filePath}" };
        }
        catch (Exception ex)
        {
            return new { error = $"Failed to write config: {ex.Message}" };
        }
    }

    [McpServerTool]
    [Description("List all config files for a plugin in Data/SKSE/Plugins/. " +
        "Pass a search pattern like 'SmoothCam' to find all SmoothCam files, or '*' for everything. " +
        "Returns filenames, sizes, and last modified dates.")]
    public async Task<object> ListPluginConfigs(string pattern = "*")
    {
        try
        {
            // list through the PLUGIN (MO2 VFS); see ReadPluginConfig
            return DeserializeResponse(await _pipe.SendRequestAsync("list_plugin_configs",
                new JsonObject { ["pattern"] = pattern }));
#pragma warning disable CS0162
            var pluginsDir = "";

            var files = Directory.GetFiles(pluginsDir, $"*{pattern}*")
                .Where(f => f.EndsWith(".json") || f.EndsWith(".ini") || f.EndsWith(".txt") || f.EndsWith(".toml"))
                .Select(f => new FileInfo(f))
                .Select(fi => new
                {
                    filename = fi.Name,
                    sizeBytes = fi.Length,
                    lastModified = fi.LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss")
                })
                .OrderBy(f => f.filename)
                .ToArray();

            return new { files, count = files.Length, pattern };
        }
        catch (Exception ex)
        {
            return new { error = $"Failed to list configs: {ex.Message}" };
        }
    }

    // ---- groups 2-4, from SkyLink upstream v1.7.0 UtilityTools.cs (MIT, jarvann/SkryimMCM) ----

    // our own plugins' live counters, read in process through each plugin's own interface (bridge-less)
    [McpServerTool]
    [Description("READ-ONLY. Live counters from optional companion SKSE plugins since this launch: Miin's own statistics " +
        "and the guard plugins' fire counts from the shared guard telemetry section. Use it for an evidence pack's " +
        "'caught #N' proof instead of reading the log. Answers during loading screens too. A counter shows the plugin's " +
        "own branch ran, not what the engine would have done without it.")]
    public async Task<object> GetFixCounters()
    {
        var data = await _pipe.SendRequestAsync("get_fix_counters");
        return DeserializeResponse(data);
    }

    // the plugin is a permanent host DLL plus a swappable logic DLL (every handler)
    [McpServerTool]
    [Description("READ-ONLY. State of Conduit's swappable logic DLL: loaded, generation, the shadow copy in use, whether " +
        "the deployed Vahlok_ConduitLogic.dll changed since it was loaded (sourceChanged), copies left loaded because they " +
        "did not drain (leakedCopies), and what still points into it (busy). Answers even when the logic DLL failed to load.")]
    public async Task<object> LogicStatus()
        => DeserializeResponse(await _pipe.SendRequestAsync("logic_status"));

    [McpServerTool]
    [Description("Swap in a rebuilt Conduit logic DLL WITHOUT restarting the game: first overwrite " +
        "<Conduit mod>\\SKSE\\Plugins\\Vahlok_Conduit\\Vahlok_ConduitLogic.dll (+ .pdb). It loads the new copy, holds new " +
        "calls, stops the old copy's threads, unloads it once nothing points into it (else leaves it loaded: safe), and " +
        "starts the new one. Refused during a loading screen. Lifts StopRunaway blocks and ends Conduit walks (the new copy " +
        "starts clean). Only handler code reloads; the pipe, events, recorder and replayer live in the host DLL and " +
        "need a game restart to change.")]
    public async Task<object> ReloadLogic()
        => DeserializeResponse(await _pipe.SendRequestAsync("reload_logic", null, 30000));   // the drain can wait 10 s

    // SkyPatcher: the fields as the game holds them, to compare with houseCARL's post-SkyPatcher state
    [McpServerTool]
    [Description("READ-ONLY. Weapon and armor fields as the running game holds them, after plugins AND SkyPatcher's runtime " +
        "edits: weapons -> damage, value, weight, speed, reach, critDamage, attack / attackFail / equip / unequip sounds, " +
        "impactDataSet, model, keywords; armor -> armorRating, value, weight, keywords. formIds: a JSON array of FormIDs, " +
        "or '@C:\\...\\file' with one FormID per line (at most 2000). Compare with housecarl_records source={\"overlay\": " +
        "\"skypatcher\", \"state\": \"post\"} to see whether SkyPatcher applied what its INIs say.")]
    public async Task<object> ReadRecordFields(string formIds)
    {
        JsonArray list;
        try
        {
            var text = formIds.Trim();
            if (text.StartsWith('@'))
            {
                var lines = File.ReadAllLines(text[1..]).Select((l, i) => (line: l.Trim(), n: i + 1)).Where(x => x.line.Length > 0).ToList();
                var bad = lines.FirstOrDefault(x => !System.Text.RegularExpressions.Regex.IsMatch(x.line, "^(0[xX])?[0-9A-Fa-f]{1,8}$"));
                if (bad.line != null) return new { error = $"Line {bad.n} of the file is not a FormID: \"{bad.line}\" (one FormID per line)" };
                text = "[" + string.Join(",", lines.Select(x => JsonValue.Create(x.line)!.ToJsonString())) + "]";
            }
            list = JsonNode.Parse(text)?.AsArray() ?? throw new FormatException("expected a JSON array");
        }
        catch (Exception ex) { return new { error = $"Could not read formIds: {ex.Message}" }; }
        var data = await _pipe.SendRequestAsync("read_record_fields", new JsonObject { ["formIds"] = list }, 30000);
        return DeserializeResponse(data);
    }

    // judge a patch in game before writing it to a plugin
    [McpServerTool]
    [Description("TESTING AID, session only. Sets a weapon's, armor's or LIGHT's fields in memory so a patch can be " +
        "judged in game before it is written to a plugin. Never a fix: nothing is saved, and a relaunch restores the " +
        "plugin values. formId: the record. fields: a JSON object; weapons -> damage (whole), weight, speed, reach, " +
        "critDamage (whole); armor -> armorRating (as the Creation Kit shows it, up to 2 decimals), weight; lights -> red, green, blue (0-255), " +
        "radius, fade (brightness), flicker / pulse (0 or 1), flickerIntensity, flickerMovement: every loaded light of that " +
        "base changes at once, and `patchOps` goes straight into housecarl_apply (one placed light: edit_ref). Gold value " +
        "is not offered: the engine can save it. Every field is checked before any is written. Returns before / now / " +
        "original (each field's value before its first preview). Undo with RevertRecordPreview, which restores only " +
        "the previewed fields. Worn or carried gear may need re-equipping to show the change.")]
    public async Task<object> PreviewRecordFields(string formId, string fields)
    {
        JsonNode? parsed;
        try { parsed = JsonNode.Parse(fields); }
        catch (Exception ex) { return new { error = $"fields is not JSON: {ex.Message}" }; }
        if (parsed is not JsonObject) return new { error = "fields must be a JSON object, e.g. {\"damage\": 20}" };
        var data = await _pipe.SendRequestAsync("preview_record_fields", new JsonObject { ["formId"] = formId, ["fields"] = parsed });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Puts back the plugin values of a record changed by PreviewRecordFields. formId: the record, or \"all\" " +
        "(default) for every previewed record this session. Only the previewed fields are written back; a record that " +
        "cannot be found, or whose ID now names another record type, is listed in notReverted and kept for a retry.")]
    public async Task<object> RevertRecordPreview(string formId = "all")
    {
        var data = await _pipe.SendRequestAsync("revert_record_preview", new JsonObject { ["formId"] = formId });
        return DeserializeResponse(data);
    }

    // verify a distributor's work against an offline prediction, by reading the records themselves
    [McpServerTool]
    [Description("READ-ONLY. Did these NPCs actually receive this form? value: the distributed form's FormID (a spell, " +
        "levelled spell, shout, perk, keyword, faction, outfit, or an item for inventory). npcs: a JSON array of NPC BASE " +
        "FormIDs, e.g. the set houseCARL predicts for a SPID line (housecarl_records where=[\"spid reaches <line>\"]), or a " +
        "path '@C:\\...\\file' with one FormID per line. Reads each NPC base record in memory. SPID 7 distributes when " +
        "each ACTOR LOADS, so check only " +
        "NPCs that have loaded this session; for an unloaded NPC 'missing' proves nothing. Returns has / missing counts " +
        "and the missing FormIDs. KID: pass a KEYWORD as value and item records " +
        "(weapons, armor, potions, books, ...) in npcs, e.g. houseCARL's set for a KID line (where=[\"kid reaches <line>\"]): " +
        "each record is checked for the keyword in memory, after KID ran.")]
    public async Task<object> CheckDistribution(string value, string npcs)
    {
        JsonArray list;
        try
        {
            var text = npcs.Trim();
            if (text.StartsWith('@'))
            {
                // one FormID per line, strictly (optional 0x, up to 8 hex digits); a comment, CSV row or stray
                // quote is refused by line number instead of being sent as a string that is later "not found".
                var lines = File.ReadAllLines(text[1..]).Select((l, i) => (line: l.Trim(), n: i + 1)).Where(x => x.line.Length > 0).ToList();
                var bad = lines.FirstOrDefault(x => !System.Text.RegularExpressions.Regex.IsMatch(x.line, "^(0[xX])?[0-9A-Fa-f]{1,8}$"));
                if (bad.line != null) return new { error = $"Line {bad.n} of the file is not a FormID: \"{bad.line}\" (one FormID per line)" };
                text = "[" + string.Join(",", lines.Select(x => JsonValue.Create(x.line)!.ToJsonString())) + "]";
            }
            list = JsonNode.Parse(text)?.AsArray() ?? throw new FormatException("expected a JSON array");
        }
        catch (Exception ex) { return new { error = $"Could not read npcs: {ex.Message}" }; }
        var data = await _pipe.SendRequestAsync("check_distribution", new JsonObject { ["value"] = value, ["npcs"] = list }, 30000);
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("The message box on screen: its text, its buttons (numbered from 0), the cancel button and a boxId. " +
        "A box left open stalls a scripted run or a walk test. Tell the user what it says before answering it with AnswerMessageBox. " +
        "Read-only. Returns open=false when no box is up; readable=false when a mod draws its own box.")]
    public async Task<object> ReadMessageBox()
    {
        var data = await _pipe.SendRequestAsync("get_message_box");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Press a button of the message box on screen. Only with the user's go-ahead for this box and this button: " +
        "buttons can start quests, spend things or lock choices in. boxId: from ReadMessageBox (refused if another box is " +
        "showing by then, so an answer never lands on a box that was not read). button: its number, from 0. The answer goes to " +
        "the queued box even when another menu covers it (ReadMessageBox reports coveredBy).")]
    public async Task<object> AnswerMessageBox(string boxId, int button)
    {
        var data = await _pipe.SendRequestAsync("answer_message_box", new JsonObject { ["boxId"] = boxId, ["button"] = button });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Where the session is: mainMenuOpen, gameLoaded (a player in a cell), loadingMenuOpen. Read-only. " +
        "Use it before LoadSave or after a relaunch to know what is allowed.")]
    public async Task<object> GetSessionState()
    {
        var data = await _pipe.SendRequestAsync("get_session_state");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Quit to desktop the way the menu's Quit does (a clean shutdown, not qqq's hard exit). Unsaved progress is lost: " +
        "save first with SaveGame. Only when the user has asked, e.g. to relaunch through MO2 before a new game (a new game in a " +
        "process that already ran a save breaks script binds). confirm must be true. Relaunch through MO2, then WaitForSkyrim.")]
    public async Task<object> QuitGame(bool confirm = false)
    {
        if (!confirm) return new { error = "This closes the game. Ask the user, save if needed, then pass confirm=true." };
        var data = await _pipe.SendRequestAsync("quit_game", new JsonObject { ["confirm"] = "quit" });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Developer test of Conduit's game-thread fault guard: runs a game-thread task that faults on purpose (mode " +
        "null_read or divide_by_zero) and reports whether the guard caught it (caught, guardMessage, fault counts). The fault is " +
        "in Conduit's own code with nothing held in the engine, so the game keeps running. Blocked unless the game is in a safe " +
        "state. Only when the user has asked for it and has saved. confirm must be true.")]
    public async Task<object> TestCrashProtection(string mode = "null_read", bool confirm = false)
    {
        if (!confirm) return new { error = "This faults on purpose inside the game. Ask the user, have them save, then pass confirm=true." };
        var data = await _pipe.SendRequestAsync("crash_test", new JsonObject { ["mode"] = mode, ["confirm"] = "crash-test" });
        return DeserializeResponse(data);
    }
}
