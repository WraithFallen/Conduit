using System.ComponentModel;
using System.Text.Json;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP Tools for player state queries — info, skills, perks, spells, shouts, appearance, factions
/// </summary>
[McpServerToolType]
public class PlayerTools : ToolBase
{
    public PlayerTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool]
    [Description("Check if Skyrim is running and the SKSE MCP plugin is connected")]
    public async Task<object> CheckConnection()
    {
        bool connected = await _pipe.PingAsync();
        return connected
            ? new { connected = true, message = "Connected to Skyrim via SKSE plugin" }
            : new { connected = false, message = PipeClient.AccessRefused ? PipeClient.ElevationMismatchNote
                : "Cannot connect to Skyrim. Make sure the game is running with SKSE and the Vahlok_Conduit is loaded." };
    }

    // from SkyLink upstream v1.7.0 PlayerTools.cs (MIT, jarvann/SkryimMCM).
    [McpServerTool]
    [Description("Wait until Skyrim is running with Conduit's plugin answering, then report the connection. Use it after a " +
        "relaunch, or when a call fails because the game is still starting, instead of retrying by hand. Checks every 2 seconds " +
        "for up to timeoutSeconds (default 120, max 600; a full list can need several minutes). The plugin answers from the main menu on.")]
    public async Task<object> WaitForSkyrim(int timeoutSeconds = 120)
    {
        timeoutSeconds = Math.Clamp(timeoutSeconds, 1, 600);
        var started = DateTime.UtcNow;
        var deadline = started.AddSeconds(timeoutSeconds);
        var attempts = 0;
        // waitedSeconds is the real elapsed time (a ping can block up to the pipe's read timeout past the
        // deadline), and the sleep is computed from one clock sample so it can never go negative.
        while (true)
        {
            attempts++;
            if (await _pipe.PingAsync())
                return new { connected = true, waitedSeconds = (int)(DateTime.UtcNow - started).TotalSeconds, attempts };
            // Waiting won't fix an elevation mismatch: say so now.
            if (PipeClient.AccessRefused)
                return new { connected = false, waitedSeconds = (int)(DateTime.UtcNow - started).TotalSeconds, attempts, elevationMismatch = true, message = PipeClient.ElevationMismatchNote };
            var left = deadline - DateTime.UtcNow;
            if (left <= TimeSpan.Zero) break;
            await Task.Delay(left < TimeSpan.FromSeconds(2) ? left : TimeSpan.FromSeconds(2));
        }
        return new
        {
            connected = false, waitedSeconds = (int)(DateTime.UtcNow - started).TotalSeconds, attempts,
            message = "Conduit did not answer in time: is the game running through MO2 with Vahlok_Conduit loaded?"
        };
    }

    [McpServerTool]
    [Description("Get player information including name, race, level, health, magicka, stamina, and current location")]
    public async Task<object> GetPlayerInfo()
    {
        var data = await _pipe.SendRequestAsync("get_player_info");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get the player's current gold count")]
    public async Task<object> GetGoldCount()
    {
        var data = await _pipe.SendRequestAsync("get_gold_count");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get all 18 skill levels (current and base values) plus player level.")]
    public async Task<object> GetSkillLevels()
    {
        var data = await _pipe.SendRequestAsync("get_skill_levels");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get all perks the player has acquired, with rank information.")]
    public async Task<object> GetPerks(int page = 1, int pageSize = 50)
    {
        var data = await _pipe.SendRequestAsync("get_perks");
        return PageResponse(data, "perks", page, pageSize);
    }

    [McpServerTool]
    [Description("Get spells the player has learned. Supports paging: page (default 1), pageSize (default 50). " +
        "Set page=0 for summary only (just totalItems count). Returns school, type, magnitude per spell.")]
    public async Task<object> GetKnownSpells(int page = 1, int pageSize = 50)
    {
        var data = await _pipe.SendRequestAsync("get_known_spells");
        return PageResponse(data, "spells", page, pageSize);
    }

    [McpServerTool]
    [Description("Get all shouts the player knows, including per-word unlock status and recovery times.")]
    public async Task<object> GetKnownShouts()
    {
        var data = await _pipe.SendRequestAsync("get_known_shouts");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get the player's appearance data: race, sex, weight, height, all 19 face morph values, " +
        "face presets, and head parts (hair, eyes, etc.). Use this for character recreation or face morphing.")]
    public async Task<object> GetAppearance()
    {
        var data = await _pipe.SendRequestAsync("get_appearance");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get the player's favorited spells and items (the ones assigned to the favorites menu/hotkeys).")]
    public async Task<object> GetFavorites()
    {
        var data = await _pipe.SendRequestAsync("get_favorites");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Export a complete character blueprint as JSON. Includes player info, all 18 skills, perks, " +
        "known spells, known shouts, equipped items, full inventory, gold, and active effects. " +
        "Use this to save a character template that can be re-applied to a new character. " +
        "IMPORTANT: Pass an outputPath to write the blueprint directly to a file on disk — the data is too large " +
        "for the MCP response. Example outputPath: 'D:\\Exports\\blueprint.json'")]
    public async Task<object> GetCharacterBlueprint(string? outputPath = null)
    {
        var data = await _pipe.SendRequestAsync("get_character_blueprint");

        if (!string.IsNullOrEmpty(outputPath) && data != null)
        {
            var containedPath = ResolveContainedPath(outputPath, out var pathError);
            if (containedPath == null)
                return new { error = pathError };
            outputPath = containedPath;

            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(outputPath)!);
                var jsonString = data.ToJsonString(new JsonSerializerOptions { WriteIndented = true });
                await File.WriteAllTextAsync(outputPath, jsonString);
                await NotifyInGame("Blueprint exported");

                // Return summary instead of full data
                var spellCount = data["spells"]?["count"]?.GetValue<int>() ?? 0;
                var perkCount = data["perks"]?["count"]?.GetValue<int>() ?? 0;
                var shoutCount = data["shouts"]?["count"]?.GetValue<int>() ?? 0;
                var itemCount = data["inventory"]?["items"]?.AsArray()?.Count ?? 0;
                var effectCount = data["activeEffects"]?["effects"]?.AsArray()?.Count ?? 0;

                return new
                {
                    success = true,
                    outputPath,
                    message = $"Blueprint saved to {outputPath}",
                    summary = new
                    {
                        spells = spellCount,
                        perks = perkCount,
                        shouts = shoutCount,
                        inventoryItems = itemCount,
                        activeEffects = effectCount
                    }
                };
            }
            catch (Exception ex)
            {
                return new { error = $"Failed to write blueprint: {ex.Message}" };
            }
        }

        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get factions an actor belongs to, with rank for each. " +
        "Defaults to the player if no refId is given. Pass a refId to query any NPC's factions.")]
    public async Task<object> GetFactions(string? refId = null)
    {
        var parms = new JsonObject();
        if (!string.IsNullOrEmpty(refId)) parms["refId"] = refId;
        var data = await _pipe.SendRequestAsync("get_factions", parms);
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get all powers, lesser powers, and abilities — separated by type. " +
        "Powers are daily-use abilities (e.g., racial powers). Lesser powers can be used freely. " +
        "Abilities are passive permanent effects. Includes school and primary effect name.")]
    public async Task<object> GetPowers()
    {
        var data = await _pipe.SendRequestAsync("get_powers");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Check for diseases, vampirism, and lycanthropy. Returns vampire/werewolf status, " +
        "active diseases with names and effects, and the player's current race.")]
    public async Task<object> GetDiseaseStatus()
    {
        var data = await _pipe.SendRequestAsync("get_disease_status");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get detailed info about a specific spell by FormID — school, casting type (fire-and-forget, concentration, constant), " +
        "delivery (self, aimed, target), magicka cost, casting perk, and full effect list with magnitudes/durations. " +
        "Use SearchForms to find spell FormIDs first.")]
    public async Task<object> GetSpellDetails(string formId)
    {
        var data = await _pipe.SendRequestAsync("get_spell_details", new JsonObject { ["formId"] = formId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get enchantment details for an item in the player's inventory by FormID. " +
        "Returns enchantment name, charge level, and full effect list with magnitudes. " +
        "Also returns the item's display name if it was custom-renamed.")]
    public async Task<object> GetEnchantmentInfo(string formId)
    {
        var data = await _pipe.SendRequestAsync("get_enchantment_info", new JsonObject { ["formId"] = formId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get the player's magic resistance values — magic, fire, frost, shock, poison, and disease resistance percentages.")]
    public async Task<object> GetMagicResistances()
    {
        var data = await _pipe.SendRequestAsync("get_magic_resistances");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Take a full game state snapshot — exports character blueprint to a file AND saves the game. " +
        "Pass an outputDir (e.g., 'D:\\Exports') and the snapshot is timestamped automatically. " +
        "Creates both a .json blueprint file and an in-game save with matching names.")]
    public async Task<object> TakeSnapshot(string outputDir)
    {
        var containedDir = ResolveContainedPath(outputDir, out var pathError);
        if (containedDir == null)
            return new { error = pathError };
        outputDir = containedDir;

        try
        {
            Directory.CreateDirectory(outputDir);

            // Get player info for naming
            var playerData = await _pipe.SendRequestAsync("get_player_info");
            var name = playerData?["name"]?.GetValue<string>() ?? "Player";
            var level = playerData?["level"]?.GetValue<int>() ?? 0;
            var cell = playerData?["cellName"]?.GetValue<string>() ?? "Unknown";
            var timestamp = DateTime.Now.ToString("yyyyMMdd-HHmmss");

            var cleanName = string.Join("_", name.Split(Path.GetInvalidFileNameChars()));
            var cleanCell = string.Join("_", cell.Split(Path.GetInvalidFileNameChars()));
            var baseName = $"Snapshot_{cleanName}_Lv{level}_{cleanCell}_{timestamp}";

            // Export blueprint to file
            var blueprintPath = Path.Combine(outputDir, baseName + ".json");
            var blueprintData = await _pipe.SendRequestAsync("get_character_blueprint");
            if (blueprintData != null)
            {
                var jsonString = blueprintData.ToJsonString(new System.Text.Json.JsonSerializerOptions { WriteIndented = true });
                await File.WriteAllTextAsync(blueprintPath, jsonString);
            }

            // Save the game
            await _pipe.SendRequestAsync("save_game", new JsonObject { ["saveName"] = baseName });

            await NotifyInGame("Snapshot saved");

            return new
            {
                success = true,
                snapshotName = baseName,
                blueprintPath,
                saveName = baseName,
                message = $"Snapshot saved: {baseName}"
            };
        }
        catch (Exception ex)
        {
            return new { error = $"Snapshot failed: {ex.Message}" };
        }
    }

    [McpServerTool]
    [Description("Set the player's level. CAUTION: Does not add perks or skill points — just changes the level number.")]
    public async Task<object> SetLevel(int level)
    {
        var data = await _pipe.SendRequestAsync("set_level", new JsonObject { ["level"] = level });
        await NotifyInGame($"Level set to {level}");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Toggle god mode (invincibility) for the player. Uses direct engine API — no console command.")]
    public async Task<object> ToggleGodMode()
    {
        var data = await _pipe.SendRequestAsync("toggle_god_mode");
        var godMode = data?["godMode"]?.GetValue<bool>() ?? false;
        var msg = godMode ? "God Mode On" : "God Mode Off";
        await NotifyInGame(msg);
        return new { success = true, godMode, message = msg };
    }

    [McpServerTool]
    [Description("Toggle immortal mode (TIM) — player takes damage but cannot die. " +
        "Different from god mode: god mode prevents all damage, immortal mode allows damage but prevents death.")]
    public async Task<object> ToggleImmortalMode()
    {
        var data = await _pipe.SendRequestAsync("toggle_immortal_mode");
        // the plugin now drives console `tim` and reports what it printed; a null state means
        // the console said neither enabled nor disabled, so say so instead of defaulting to "Off"
        var node = data?["immortalMode"];
        bool? immortal = node is null ? null : node.GetValue<bool>();
        var msg = immortal is null ? "Immortal Mode: state unknown" : immortal.Value ? "Immortal Mode On" : "Immortal Mode Off";
        await NotifyInGame(msg);
        return new { success = immortal is not null, immortalMode = immortal, message = msg,
                     consoleOutput = data?["consoleOutput"]?.GetValue<string>() };
    }
}
