using System.ComponentModel;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP tools: batch console execution, quest stage setting, crash log discovery, save listing.
/// Tool names are pinned with explicit Name attributes so the MCP SDK's PascalCase splitter can
/// never change them (the get_nearby_np_cs artifact class).
/// </summary>
[McpServerToolType]
public class AdditionalTools : ToolBase
{
    public AdditionalTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool(Name = "batch_console_commands")]
    [Description("Execute a list of console commands in sequence. Returns per-command results including " +
        "attempted/succeeded/failed counts. Use for bulk operations like applying multiple setstage calls, " +
        "toggling multiple settings, or any sequence of console commands that must run together.")]
    public async Task<object> BatchConsoleCommands(string[] commands)
    {
        if (commands == null || commands.Length == 0)
        {
            return new { attempted = 0, succeeded = 0, failed = 0, results = Array.Empty<object>() };
        }

        var results = new List<object>();
        int succeeded = 0, failed = 0;
        foreach (var cmd in commands)
        {
            try
            {
                var data = await _pipe.SendRequestAsync("execute_command", new JsonObject { ["command"] = cmd });
                results.Add(new { command = cmd, result = DeserializeResponse(data) });
                succeeded++;
            }
            catch (Exception ex)
            {
                results.Add(new { command = cmd, error = ex.Message });
                failed++;
            }
        }

        return new { attempted = commands.Length, succeeded, failed, results };
    }

    [McpServerTool(Name = "set_quest_stage")]
    [Description("Set a quest to a specific stage using the setstage console command. questFormId is the hex " +
        "FormID (e.g. '0004B2D9') or plugin-relative ID. Use GetQuestStages first to see valid stage numbers. " +
        "CAUTION: advancing quest stages bypasses quest logic — use only to fix stuck quests.")]
    public async Task<object> SetQuestStage(string questFormId, int stage)
    {
        // SkyLink upstream BUG-085 (MIT): the console reports no error when the game refuses a stage (often the final stage
        // of a quest whose aliases were never filled), so read the stage back and say whether it applied.
        int? StageOf(JsonNode? n) => n?["currentStage"] is JsonValue v && v.TryGetValue<int>(out var s) ? s : null;
        int? before = null;
        try { before = StageOf(await _pipe.SendRequestAsync("get_quest_stages", new JsonObject { ["formId"] = questFormId })); }
        catch (ModelContextProtocol.McpException) { }
        var command = $"setstage {questFormId} {stage}";
        var data = await _pipe.SendRequestAsync("execute_command", new JsonObject { ["command"] = command });
        await Task.Delay(500);
        int? now = null;
        try { now = StageOf(await _pipe.SendRequestAsync("get_quest_stages", new JsonObject { ["formId"] = questFormId })); }
        catch (ModelContextProtocol.McpException) { }
        // an unread stage (an EditorID the read-back can't resolve, a read error) is UNVERIFIED, not failed; and a
        // quest already at the stage proves nothing about this command.
        bool? applied = now is null ? null : now == stage;
        if (applied == true) await NotifyInGame($"Quest stage set: {questFormId} -> {stage}");
        return new
        {
            success = applied != false, applied, command, stageBefore = before, stageNow = now,
            note = applied is null ? "Could not read the stage back (GetQuestStages takes a hex FormID): unverified, check it by hand."
                : before == stage ? "The quest was already at this stage, so the read-back cannot show whether the command ran."
                : applied == true ? null
                : "The game didn't apply the stage: often the quest isn't really started, so its aliases are empty and the stage's script can't run.",
            result = DeserializeResponse(data),
        };
    }

    // Every folder a save can be in: Documents plus each MO2 profile's local saves (shared by ListSaves and LoadSave).
    internal static List<string> SaveDirectories()
    {
        var myGames = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Personal), "My Games", "Skyrim Special Edition");
        var dirs = new List<string> { Path.Combine(myGames, "Saves") };
        var inis = new List<string> { Path.Combine(myGames, "Skyrim.ini") };
        if (Mo2Root() is string mo2 && Directory.Exists(Path.Combine(mo2, "profiles")))
            foreach (var p in Directory.GetDirectories(Path.Combine(mo2, "profiles")))
            {
                if (Directory.Exists(Path.Combine(p, "saves"))) dirs.Add(Path.Combine(p, "saves"));
                inis.Add(Path.Combine(p, "Skyrim.ini"));
            }
        // the game saves to sLocalSavePath ([General], default Saves\) under My Games; an INI that moves it made
        // LoadSave refuse a save the game could load.
        foreach (var ini in inis.Where(File.Exists))
            foreach (var line in File.ReadLines(ini))
            {
                var t = line.Trim();
                if (!t.StartsWith("sLocalSavePath", StringComparison.OrdinalIgnoreCase) || t.IndexOf('=') is var eq && eq < 0) continue;
                var v = t[(eq + 1)..].Trim().TrimEnd('\\', '/');
                if (v.Length > 0) dirs.Add(Path.IsPathRooted(v) ? v : Path.Combine(myGames, v));
            }
        return dirs.Distinct(StringComparer.OrdinalIgnoreCase).ToList();
    }

    // MO2 instance root derived from SKYRIM_PATH (the game root the file tools already use —
    // e.g. "D:\Lists\MyList\Stock Game" -> "D:\Lists\MyList"). Hardcoded modlist paths made
    // list_saves/check_crash_logs silently miss the active modlist after a migration.
    private static string? Mo2Root()
    {
        var sp = Environment.GetEnvironmentVariable("SKYRIM_PATH");
        if (string.IsNullOrWhiteSpace(sp)) return null;
        // TrimEnd: a trailing slash makes GetDirectoryName return the game root ITSELF (not its
        // parent), which would silently skip the profiles scan. Non-MO2 setups (Steam root) are
        // fine either way — profiles\ won't exist and the caller's Directory.Exists guard skips.
        try { return Path.GetDirectoryName(Path.GetFullPath(sp.TrimEnd('\\', '/'))); } catch { return null; }
    }

    [McpServerTool(Name = "check_crash_logs")]
    [Description("Scan crash log directories and return the most recent crash log files. Checks both the " +
        "CrashLoggerSSE output (crash-*.log) and the Tullius CTD Logger output (under the MO2 instance's " +
        "overwrite, derived from SKYRIM_PATH). Returns file names, paths, sizes, and last-modified " +
        "timestamps sorted newest-first. Use this to quickly see if a recent crash occurred and locate " +
        "the log files to read.")]
    public Task<object> CheckCrashLogs(int count = 5)
    {
        count = Math.Clamp(count, 1, 100);
        var skseDir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Personal),
            "My Games", "Skyrim Special Edition", "SKSE");
        // no SKYRIM_PATH means no MO2 instance to look in: skip the Tullius folder rather than guess a machine path
        var tulliusDir = Mo2Root() is string mo2Root
            ? Path.Combine(mo2Root, "overwrite", "SKSE", "Plugins", "Tullius Ctd Logs")
            : null;

        var logs = new List<object>();
        var scanErrors = new List<string>();

        CollectFiles(skseDir, "crash-*.log", "SKSE dir", logs, scanErrors);
        if (tulliusDir != null) CollectFiles(tulliusDir, "*.log", "Tullius dir", logs, scanErrors);

        if (logs.Count == 0 && scanErrors.Count == 0)
        {
            return Task.FromResult((object)new { error = "No crash log files found" });
        }

        var newest = logs.OrderByDescending(f => ((dynamic)f).lastModified).Take(count).ToArray();
        var response = new Dictionary<string, object>
        {
            ["count"] = newest.Length,
            ["logs"] = newest
        };
        if (scanErrors.Count > 0) response["scanErrors"] = scanErrors.ToArray();
        return Task.FromResult((object)response);
    }

    [McpServerTool(Name = "list_saves")]
    [Description("List Skyrim save files sorted newest-first. Returns save name, full path, size, and " +
        "last-modified time. Skyrim SE save filenames encode the character name and location " +
        "(e.g. Save5_Dragonborn_Whiterun_...). Checks the standard Documents save directory plus every " +
        "MO2 profile's local saves under the active instance (derived from SKYRIM_PATH). Use this to " +
        "find the most recent save, verify autosaves are being created, or locate a save to load.")]
    public Task<object> ListSaves(int count = 20)
    {
        count = Math.Clamp(count, 1, 200);
        var saveDirs = new List<string>
        {
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Personal),
                "My Games", "Skyrim Special Edition", "Saves"),
        };
        // MO2 profile-local saves: every profiles\*\saves under the instance root (a hardcoded
        // profile path would miss the active playthrough).
        if (Mo2Root() is string mo2)
        {
            var profiles = Path.Combine(mo2, "profiles");
            if (Directory.Exists(profiles))
            {
                foreach (var p in Directory.GetDirectories(profiles))
                {
                    var s = Path.Combine(p, "saves");
                    if (Directory.Exists(s)) saveDirs.Add(s);
                }
            }
        }

        var saves = new List<object>();
        var scanErrors = new List<string>();
        foreach (var dir in saveDirs)
        {
            CollectFiles(dir, "*.ess", dir, saves, scanErrors);
        }

        if (saves.Count == 0 && scanErrors.Count == 0)
        {
            return Task.FromResult((object)new { error = "No save files found in: " + string.Join(", ", saveDirs) });
        }

        var newest = saves.OrderByDescending(f => ((dynamic)f).lastModified).Take(count).ToArray();
        var response = new Dictionary<string, object>
        {
            ["count"] = newest.Length,
            ["saves"] = newest
        };
        if (scanErrors.Count > 0) response["scanErrors"] = scanErrors.ToArray();
        return Task.FromResult((object)response);
    }

    /// <summary>
    /// Enumerate files matching a pattern in a directory into an anonymous-object list.
    /// Per-file stat failures are skipped silently; directory-level failures are recorded in scanErrors.
    /// </summary>
    private static void CollectFiles(string dir, string pattern, string errorLabel,
        List<object> results, List<string> scanErrors)
    {
        if (!Directory.Exists(dir)) return;
        try
        {
            foreach (var fi in new DirectoryInfo(dir).GetFiles(pattern))
            {
                try
                {
                    results.Add(new
                    {
                        name = fi.Name,
                        path = fi.FullName,
                        sizeBytes = fi.Length,
                        lastModified = fi.LastWriteTime.ToString("o")
                    });
                }
                catch { /* file vanished mid-scan — skip */ }
            }
        }
        catch (Exception ex)
        {
            scanErrors.Add($"{errorLabel}: {ex.Message}");
        }
    }
}
