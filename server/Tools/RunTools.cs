using System.ComponentModel;
using System.Diagnostics;
using System.Reflection;
using System.Text.Json;
using System.Text.Json.Nodes;
using Microsoft.Extensions.DependencyInjection;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// start the game, and run a whole list of tool calls as one
/// call with one report. Steps go through the same tool methods the host calls, so every check in them still applies.
/// </summary>
[McpServerToolType]
public class RunTools : ToolBase
{
    private readonly IServiceProvider _services;
    private static readonly SemaphoreSlim RunGate = new(1, 1);
    private static readonly SemaphoreSlim LaunchGate = new(1, 1);

    // A message box needs the user's word for that box and that button, so it can never be part of a prepared list.
    private static readonly HashSet<string> NotAsStep = ["runsteps", "answermessagebox", "testcrashprotection"];

    public RunTools(IPipeClient pipe, IServiceProvider services) : base(pipe) => _services = services;

    // ---------------------------------------------------------------- launch

    private static bool Running(string name)
    {
        var all = Process.GetProcessesByName(name);
        foreach (var p in all) p.Dispose();
        return all.Length > 0;
    }

    private static HashSet<int> Ids(string name)
    {
        var ids = new HashSet<int>();
        foreach (var p in Process.GetProcessesByName(name)) { ids.Add(p.Id); p.Dispose(); }
        return ids;
    }

    /// <summary>MO2's instance folder, profile and the title of the executable that runs skse64_loader.exe.</summary>
    internal static (string exe, string profile, string title)? Mo2Launch(out string? error)
    {
        error = null;
        var game = Environment.GetEnvironmentVariable("SKYRIM_PATH");
        var root = string.IsNullOrWhiteSpace(game) ? null : Directory.GetParent(Path.TrimEndingDirectorySeparator(game))?.FullName;
        if (root is null || !File.Exists(Path.Combine(root, "ModOrganizer.exe")))
        {
            error = "ModOrganizer.exe not found beside the game folder in SKYRIM_PATH (" + (game ?? "not set") + ")";
            return null;
        }
        string? profile = null;
        var titles = new Dictionary<string, string>();
        string? loader = null;
        foreach (var line in File.ReadLines(Path.Combine(root, "ModOrganizer.ini")))
        {
            var eq = line.IndexOf('=');
            if (eq < 0) continue;
            var (key, value) = (line[..eq], line[(eq + 1)..]);
            if (key == "selected_profile") profile = value.StartsWith("@ByteArray(") ? value[11..^1] : value;
            else if (key.EndsWith(@"\title")) titles[key[..^6]] = value;
            else if (loader is null && key.EndsWith(@"\binary") && value.EndsWith("skse64_loader.exe", StringComparison.OrdinalIgnoreCase)) loader = key[..^7];
        }
        if (string.IsNullOrEmpty(profile)) error = "no selected_profile in ModOrganizer.ini";
        else if (loader is null || !titles.TryGetValue(loader, out _)) error = "no executable in ModOrganizer.ini runs skse64_loader.exe";
        if (error != null) return null;
        return (Path.Combine(root, "ModOrganizer.exe"), profile!, titles[loader!]);
    }

    private static void StartMo2(string exe, string profile, string title, bool outsideJob)
    {
        var args = $"-p \"{profile}\" \"moshortcut://:{title}\"";
        if (!outsideJob)
        {
            Process.Start(new ProcessStartInfo(exe, args) { WorkingDirectory = Path.GetDirectoryName(exe)!, UseShellExecute = true })?.Dispose();
            return;
        }
        // Started from inside some job objects MO2 may not start the game ("Cannot start skse64_loader.exe", access
        // denied in mo_interface.log). Windows' own WMI service starts it outside this process's job.
        static string Q(string s) => "'" + s.Replace("'", "''") + "'";
        var script = "$r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{ CommandLine = " +
                     Q($"\"{exe}\" {args}") + "; CurrentDirectory = " + Q(Path.GetDirectoryName(exe)!) + " }; exit $r.ReturnValue";
        var psi = new ProcessStartInfo("powershell.exe") { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
        foreach (var a in new[] { "-NoProfile", "-NonInteractive", "-Command", script }) psi.ArgumentList.Add(a);
        using var p = Process.Start(psi);
        p?.WaitForExit(15000);
    }

    /// <summary>Null when SkyrimSE appeared, else why not. MO2's own error box ends the wait at once.</summary>
    private static async Task<string?> GameAppears(HashSet<int> mo2Before, int seconds, CancellationToken ct)
    {
        var end = DateTime.UtcNow.AddSeconds(seconds);
        while (DateTime.UtcNow < end)
        {
            if (Running("SkyrimSE")) return null;
            foreach (var p in Process.GetProcessesByName("ModOrganizer"))
                using (p)
                    if (!mo2Before.Contains(p.Id) && p.MainWindowTitle.Contains("Cannot launch", StringComparison.OrdinalIgnoreCase))
                        return "MO2 could not start skse64_loader.exe";
            await Task.Delay(500, ct);
        }
        return $"SkyrimSE.exe did not appear within {seconds} s";
    }

    private static void CloseOwnMo2(HashSet<int> before)
    {
        foreach (var p in Process.GetProcessesByName("ModOrganizer"))
            using (p)
                if (!before.Contains(p.Id))
                    try { p.Kill(); p.WaitForExit(5000); } catch (Exception e) when (e is InvalidOperationException or System.ComponentModel.Win32Exception) { }
    }

    [McpServerTool]
    [Description("Start the game through MO2 (the selected profile, the executable that runs skse64_loader.exe) and wait until " +
        "Conduit answers at the main menu. Refused when the game already runs, unless relaunch=true: then it quits the running game " +
        "first and UNSAVED PROGRESS IS LOST, so only on the user's word. If MO2 cannot start the game, its error box is closed and " +
        "the start is retried once another way. Only an MO2 window it opened itself is ever closed.")]
    public async Task<object> LaunchGame(bool relaunch = false, int timeoutSeconds = 150, CancellationToken cancellationToken = default)
    {
        timeoutSeconds = Math.Clamp(timeoutSeconds, 30, 600);
        if (!await LaunchGate.WaitAsync(0, cancellationToken)) return new { error = "Another launch is in progress" };
        try
        {
            var clock = Stopwatch.StartNew();
            var mo2 = Mo2Launch(out var why);
            if (mo2 is null) return new { error = why };
            if (Running("SkyrimSE"))
            {
                if (!relaunch) return new { error = "The game is already running. relaunch=true quits it first (unsaved progress is lost)." };
                await _pipe.SendRequestAsync("quit_game", new JsonObject { ["confirm"] = "quit" });
                if (!await GameGone(60, cancellationToken)) return new { error = "The running game did not close within 60 s; nothing was started." };
            }
            // MO2 closes itself a moment after the game it started; one still open now is the user's.
            for (var i = 0; i < 10 && Running("ModOrganizer"); i++) await Task.Delay(500, cancellationToken);
            var before = Ids("ModOrganizer");
            string? failed = null;
            var tries = 0;
            foreach (var outside in new[] { true, false })   // under the Claude app the plain start was refused every time
            {
                tries++;
                StartMo2(mo2.Value.exe, mo2.Value.profile, mo2.Value.title, outside);
                failed = await GameAppears(before, 40, cancellationToken);
                if (failed is null) break;
                CloseOwnMo2(before);
                if (before.Count > 0) break;   // the user's MO2 was asked to do it: do not ask twice
            }
            if (failed != null) return new { error = failed + $" ({tries} tries). See logs\\mo_interface.log in the MO2 folder.", mo2WasOpen = before.Count > 0 };
            while (clock.Elapsed.TotalSeconds < timeoutSeconds)
            {
                if (await _pipe.PingAsync())
                    return new { ready = true, seconds = Math.Round(clock.Elapsed.TotalSeconds, 1), profile = mo2.Value.profile, tries };
                if (PipeClient.AccessRefused) return new { error = PipeClient.ElevationMismatchNote };
                if (!Running("SkyrimSE")) return new { error = "The game closed while starting", seconds = Math.Round(clock.Elapsed.TotalSeconds, 1), newCrashLogs = CrashLogsSince(DateTime.UtcNow - clock.Elapsed) };
                await Task.Delay(1000, cancellationToken);
            }
            return new { error = $"The game runs but Conduit did not answer within {timeoutSeconds} s" };
        }
        finally { LaunchGate.Release(); }
    }

    /// <summary>The running game with its handle held, so its exit code can be read after it is gone.</summary>
    private static Process? OpenGame()
    {
        Process? held = null;
        foreach (var p in Process.GetProcessesByName("SkyrimSE"))
            try { if (held is null && p.SafeHandle is not null) held = p; else p.Dispose(); }
            catch (Exception e) when (e is System.ComponentModel.Win32Exception or InvalidOperationException) { p.Dispose(); }
        return held;
    }

    private static async Task<bool> GameGone(int seconds, CancellationToken ct)
    {
        var end = DateTime.UtcNow.AddSeconds(seconds);
        while (Running("SkyrimSE"))
        {
            if (DateTime.UtcNow > end) return false;
            await Task.Delay(500, ct);
        }
        return true;
    }

    private static string[] CrashLogsSince(DateTime utc)
    {
        var dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Personal), "My Games", "Skyrim Special Edition", "SKSE");
        return Directory.Exists(dir)
            ? new DirectoryInfo(dir).EnumerateFiles("crash-*.log").Where(f => f.LastWriteTimeUtc >= utc)
                // Miin's record is empty unless the launch crashed, and survives when CrashLogger's own log stays empty
                .Concat(new DirectoryInfo(dir).EnumerateFiles("Miin_crash.log").Where(f => f.Length > 0 && f.LastWriteTimeUtc >= utc))
                .Select(f => f.FullName).ToArray()
            : [];
    }

    // ---------------------------------------------------------------- steps

    private static string Key(string name) => name.Replace("_", "").ToLowerInvariant();

    private static readonly Lazy<Dictionary<string, MethodInfo>> Tools = new(() =>
        typeof(RunTools).Assembly.GetTypes()
            .Where(t => t.GetCustomAttribute<McpServerToolTypeAttribute>() != null)
            .SelectMany(t => t.GetMethods(BindingFlags.Public | BindingFlags.Instance | BindingFlags.Static | BindingFlags.DeclaredOnly))
            .Where(m => m.GetCustomAttribute<McpServerToolAttribute>() != null)
            .GroupBy(m => Key(m.GetCustomAttribute<McpServerToolAttribute>()!.Name ?? m.Name))
            .ToDictionary(g => g.Key, g => g.First()));

    private static readonly HashSet<string> StepKeys = ["do", "args", "label", "wait", "timeoutseconds", "expect", "show", "continueonerror", "ifclosed"];
    private static readonly JsonSerializerOptions Loose = new() { PropertyNameCaseInsensitive = true };

    private sealed record Step(string Do, JsonObject Raw);

    /// <summary>Unrolls repeats and checks every step before the first one runs.</summary>
    private static List<Step> Plan(JsonArray steps, List<string> problems, int depth = 0)
    {
        var plan = new List<Step>();
        for (var i = 0; i < steps.Count; i++)
        {
            var at = $"step {i + 1}{(depth > 0 ? " inside a repeat" : "")}";
            if (steps[i] is not JsonObject raw) { problems.Add($"{at}: not an object"); continue; }
            if (raw["repeat"] is JsonNode times)
            {
                if (depth > 2 || raw["steps"] is not JsonArray inner || times.GetValueKind() != JsonValueKind.Number || times.Deserialize<double>() is < 1 or > 2000 || times.Deserialize<double>() % 1 != 0)
                {
                    problems.Add($"{at}: a repeat needs a whole count of 1 to 2000 and \"steps\": [...]");
                    continue;
                }
                var once = Plan(inner, problems, depth + 1);
                for (var n = 0; n < (int)times.Deserialize<double>() && plan.Count <= 2000; n++) plan.AddRange(once);
                continue;
            }
            var name = raw["do"]?.ToString() ?? "";
            var key = Key(name);
            if (key == "setuptest")   // one step that stands for the few it takes
            {
                if (Twice(raw) is string setupTwice) { problems.Add($"{at}: '{setupTwice}' is given twice"); continue; }
                plan.AddRange(Plan(SetupSteps(raw, at, problems), problems, depth));
                continue;
            }
            if (Twice(raw) is string twice) { problems.Add($"{at}: '{twice}' is given twice"); continue; }
            if (key is "launch") key = "launchgame";
            if (key is "quit") key = "quitgame";
            if (key == "sleep")
            {
                if (raw["seconds"] is not JsonNode s || s.GetValueKind() != JsonValueKind.Number) problems.Add($"{at}: sleep needs \"seconds\"");
            }
            else if (NotAsStep.Contains(key)) problems.Add($"{at}: {name} cannot be a step");
            else if (!Tools.Value.TryGetValue(key, out var tool)) problems.Add($"{at}: no tool named '{name}'");
            else
            {
                var known = tool.GetParameters().Where(p => p.ParameterType != typeof(CancellationToken)).ToArray();
                var given = Args(raw);
                foreach (var g in given.Where(g => known.All(p => Key(p.Name!) != g.Key)))
                    problems.Add($"{at}: {name} has no parameter '{g.Key}' (it takes: {string.Join(", ", known.Select(p => p.Name))})");
                foreach (var p in known.Where(p => !p.HasDefaultValue && !given.ContainsKey(Key(p.Name!))))
                    problems.Add($"{at}: {name} needs '{p.Name}'");
                foreach (var p in known.Where(p => given.ContainsKey(Key(p.Name!))))   // a wrong kind of value is found before the first step runs
                    try { Bind(p, given[Key(p.Name!)]); }
                    catch (Exception e) when (e is JsonException or InvalidOperationException or FormatException or NotSupportedException)
                    { problems.Add($"{at}: {name} cannot take {given[Key(p.Name!)]?.ToJsonString() ?? "null"} for '{p.Name}'"); }
            }
            plan.Add(new Step(key, raw));
        }
        return plan;
    }

    /// <summary>A step's tool arguments: everything that is not a step key, plus "args" for a name that collides.</summary>
    private static Dictionary<string, JsonNode?> Args(JsonObject raw)
    {
        var found = new Dictionary<string, JsonNode?>();
        foreach (var (k, v) in raw)
            if (!StepKeys.Contains(Key(k))) found[Key(k)] = v;
        if (raw["args"] is JsonObject more)
            foreach (var (k, v) in more) found[Key(k)] = v;
        return found;
    }

    /// <summary>A key written twice in different spellings (saveName and save_name), or beside and inside "args".</summary>
    private static string? Twice(JsonObject raw) => raw.Select(kv => kv.Key).Where(k => Key(k) != "args")
        .Concat(raw["args"] is JsonObject more ? more.Select(kv => kv.Key).Where(k => !StepKeys.Contains(Key(k))) : [])
        .GroupBy(Key).FirstOrDefault(g => g.Count() > 1)?.Key;

    private static object? Bind(ParameterInfo p, JsonNode? v)
    {
        if (p.ParameterType == typeof(string) && v is not null) return v.GetValueKind() is JsonValueKind.Object or JsonValueKind.Array
            ? throw new FormatException() : v.GetValueKind() == JsonValueKind.String ? (string?)v : v.ToJsonString();
        return v.Deserialize(p.ParameterType, Loose);
    }

    private async Task<JsonNode?> Call(Step step, CancellationToken ct)
    {
        var tool = Tools.Value[step.Do];
        var given = Args(step.Raw);
        var values = tool.GetParameters().Select(p =>
        {
            if (p.ParameterType == typeof(CancellationToken)) return ct;
            if (!given.TryGetValue(Key(p.Name!), out var v)) return p.DefaultValue;
            return Bind(p, v);
        }).ToArray();
        var target = tool.IsStatic ? null : ActivatorUtilities.CreateInstance(_services, tool.DeclaringType!);
        object? result;
        try { result = tool.Invoke(target, values); }
        catch (TargetInvocationException e) when (e.InnerException != null) { throw e.InnerException; }
        if (result is Task task)
        {
            await task;
            result = task.GetType().IsGenericType ? ((dynamic)task).Result : null;
        }
        return JsonSerializer.SerializeToNode(result);
    }

    private static string? Failure(JsonNode? result)
    {
        if (result is not JsonObject o) return null;
        if (o["error"] is JsonNode e && e.ToString() is { Length: > 0 } text) return text;
        return o["success"]?.GetValueKind() == JsonValueKind.False ? "the tool answered success=false" : null;
    }

    /// <summary>Waits for the loading screen a move or load starts to close. Seconds run from the command in game.</summary>
    private async Task<(double? seconds, string? problem)> Loaded(JsonNode? reply, int timeoutSeconds)
    {
        var clock = reply?["_clock"];
        var since = (long?)clock?["seqStart"];
        var from = (long?)(clock?["gameStart"] ?? clock?["recvTick"]);
        var end = DateTime.UtcNow.AddSeconds(timeoutSeconds);
        while (since != null && DateTime.UtcNow < end)
        {
            var slice = (int)Math.Clamp((end - DateTime.UtcNow).TotalMilliseconds, 50, 60000);
            var got = await _pipe.SendRequestAsync("wait_for", new JsonObject
            {
                ["mode"] = "event", ["event"] = "menu", ["sinceSeq"] = since, ["timeoutMs"] = slice,
                ["match"] = new JsonObject { ["menu"] = "Loading Menu", ["opening"] = false }
            }, slice + 5000);
            // a screen that closed before this step began is another one's: just after a launch the main menu's own (seen at
            // -0.16 s,, twice). Keep waiting, from that event on.
            if ((bool?)got?["matched"] == true && from != null && (long?)got["event"]?["tick"] is long early && early < from.Value &&
                (long?)got["event"]?["seq"] is long passed && passed > since)
            {
                since = passed;
                continue;
            }
            if ((bool?)got?["matched"] == true)
                return (from != null && (long?)got["event"]?["tick"] is long tick ? Math.Round((tick - from.Value) / 1000.0, 2) : null, null);
            if ((bool?)got?["ringOverrun"] == true) break;   // the event may be gone: ask for the state instead
        }
        try
        {
            var state = await _pipe.SendRequestAsync("get_session_state");
            if ((bool?)state?["loadingMenuOpen"] == false && (bool?)state["gameLoaded"] == true)
                return (null, since is null ? null : $"no loading screen was seen closing within {timeoutSeconds} s, but the game is loaded now");
        }
        catch (ModelContextProtocol.McpException) { }
        return (null, $"still loading after {timeoutSeconds} s");
    }

    /// <summary>Null when every expectation holds. A path is a.b.0.c; a value may be {"min":..,"max":..} or {"contains":".."}.</summary>
    private static string? Unmet(JsonObject expect, JsonNode? result)
    {
        foreach (var (path, want) in expect)
        {
            var at = result;
            foreach (var part in path.Split('.'))
                at = at is JsonArray a ? (int.TryParse(part, out var i) && i >= 0 && i < a.Count ? a[i] : null) : (at as JsonObject)?[part];
            var seen = at?.ToJsonString() ?? "nothing";
            if (want is JsonObject rule && (rule.ContainsKey("min") || rule.ContainsKey("max") || rule.ContainsKey("contains")))
            {
                if (rule["contains"] is JsonNode c)
                {
                    if (at is null || !at.ToJsonString().Contains(c.ToString(), StringComparison.OrdinalIgnoreCase)) return $"{path}: expected to contain '{c}', got {Clip(seen, 200)}";
                    continue;
                }
                if (at?.GetValueKind() != JsonValueKind.Number) return $"{path}: expected a number, got {Clip(seen, 200)}";
                var v = at.Deserialize<double>();
                if (rule["min"] is JsonNode lo && v < lo.Deserialize<double>()) return $"{path}: {v} is below {lo}";
                if (rule["max"] is JsonNode hi && v > hi.Deserialize<double>()) return $"{path}: {v} is above {hi}";
                continue;
            }
            var same = JsonNode.DeepEquals(at, want) ||
                       (at?.GetValueKind() == JsonValueKind.Number && want?.GetValueKind() == JsonValueKind.Number && at.Deserialize<double>() == want.Deserialize<double>());
            if (!same) return $"{path}: expected {want?.ToJsonString() ?? "null"}, got {Clip(seen, 200)}";
        }
        return null;
    }

    private static string Clip(string s, int n) => s.Length <= n ? s : s[..n] + $"... ({s.Length} chars)";

    /// <summary>launch, save, location and weather are steps of their own; the rest is one set_scene.</summary>
    private static JsonArray SetupSteps(JsonObject p, string at, List<string> problems)
    {
        var by = Args(p).Where(kv => kv.Value is not null).ToDictionary(kv => kv.Key, kv => kv.Value!);
        string[] sceneKeys = ["at", "distance", "angle", "hour", "quest", "stage", "calm", "use", "waitSeconds"];
        foreach (var k in by.Keys.Where(k => k is not ("launch" or "save" or "location" or "weather") && sceneKeys.All(s => Key(s) != k)))
            problems.Add($"{at}: setup_test has no parameter '{k}' (it takes: launch, save, location, weather, {string.Join(", ", sceneKeys)})");
        foreach (var k in new[] { "save", "location", "weather" })
            if (by.TryGetValue(k, out var v) && v.GetValueKind() != JsonValueKind.String) problems.Add($"{at}: '{k}' must be text");
        if (by.TryGetValue("launch", out var l) && l.GetValueKind() is not (JsonValueKind.True or JsonValueKind.False)) problems.Add($"{at}: 'launch' must be true or false");
        var steps = new JsonArray();
        string? Text(string k) => by.TryGetValue(k, out var v) && v.ToString() is { Length: > 0 } s ? s : null;
        if (Text("launch") is "true") steps.Add(new JsonObject { ["do"] = "launch", ["ifClosed"] = true });
        if (Text("save") is string save) steps.Add(new JsonObject { ["do"] = "load_save", ["saveName"] = save });
        if (Text("location") is string where) steps.Add(new JsonObject { ["do"] = "teleport", ["location"] = where });
        if (Text("weather") is string weather) steps.Add(new JsonObject { ["do"] = "set_weather", ["weather"] = weather });
        var scene = new JsonObject { ["do"] = "set_scene", ["show"] = true };
        foreach (var k in sceneKeys)
            if (by.TryGetValue(Key(k), out var v)) scene[k] = v.DeepClone();
        if (!scene.ContainsKey("calm")) scene["calm"] = "on";   // as SetupTest does
        steps.Add(scene);
        // what was asked of the one step is asked of what it became: the answer is the scene's, an error may be any part's
        foreach (var (k, v) in p)
            if (Key(k) is "expect" or "show" or "label") scene[k] = v?.DeepClone();
            else if (Key(k) is "continueonerror" or "timeoutseconds") foreach (var s in steps) s![k] = v?.DeepClone();
        return steps;
    }

    [McpServerTool]
    [Description("Put a test in place in one call and return when it is really ready: starts the game if it is closed, loads save, goes to " +
        "location (as Teleport), sets weather, then SetScene's part: stand at a refId, hour, quest stage, calm. Leave out what you do " +
        "not need. calm is on unless calm=\"off\" or \"\" (leave as it is). In RunSteps the same is one step: {\"do\":\"setup_test\", " +
        "\"launch\":true, \"save\":.., \"location\":.., \"at\":.., \"hour\":12, \"quest\":.., \"stage\":10, \"calm\":\"on\"}.")]
    public async Task<object> SetupTest(string save = "", string location = "", string at = "", double? distance = null, double? angle = null,
        double? hour = null, string weather = "", string quest = "", int? stage = null, string calm = "on", bool use = false,
        CancellationToken cancellationToken = default)
    {
        var p = new JsonObject
        {
            ["do"] = "setup_test", ["launch"] = !Running("SkyrimSE"), ["save"] = save, ["location"] = location, ["at"] = at, ["weather"] = weather,
            ["quest"] = quest, ["calm"] = calm, ["use"] = use
        };
        if (distance != null) p["distance"] = distance;
        if (angle != null) p["angle"] = angle;
        if (hour != null) p["hour"] = hour;
        if (stage != null) p["stage"] = stage;
        return await RunSteps(JsonSerializer.SerializeToElement(new JsonArray(p)), 10, false, cancellationToken);
    }

    [McpServerTool]
    [Description("Run a list of Conduit commands in one call and get one report: per step ok, seconds, load time and a short result. " +
        "steps is a JSON array; each step is {\"do\": \"<any Conduit tool>\", <its parameters>}, e.g. " +
        "[{\"do\":\"launch\"},{\"do\":\"load_save\",\"saveName\":\"Save6\"},{\"repeat\":3,\"steps\":[{\"do\":\"teleport\",\"location\":\"riverwood\"}," +
        "{\"do\":\"take_screenshot\"}]},{\"do\":\"quit\",\"confirm\":true}]. Also {\"do\":\"sleep\",\"seconds\":2}. load_save, " +
        "load_most_recent_save and teleport wait until their loading screen has closed (\"wait\":false: do not). Per step, optional: " +
        "expect ({\"path.to.field\": value}, or {\"min\":..,\"max\":..} / {\"contains\":\"..\"}), show (true = full result, or a list of " +
        "fields), label, timeoutSeconds, continueOnError, args (for a parameter named like one of these). The whole list is checked " +
        "before anything runs (checkOnly=true stops there). The run ends at the first failed step, when the game closes, or after " +
        "maxMinutes. Message boxes cannot be answered from a list. Load times are summarised per label or destination.")]
    public async Task<object> RunSteps(JsonElement steps, int maxMinutes = 10, bool checkOnly = false, CancellationToken cancellationToken = default)
    {
        JsonNode? parsed;
        try { parsed = steps.ValueKind == JsonValueKind.String ? JsonNode.Parse(steps.GetString()!) : JsonNode.Parse(steps.GetRawText()); }
        catch (JsonException e) { return new { error = "steps is not valid JSON: " + e.Message }; }
        if (parsed is not JsonArray list || list.Count == 0) return new { error = "steps must be a JSON array with at least one step" };
        var problems = new List<string>();
        var plan = Plan(list, problems);
        if (plan.Count > 2000) problems.Add("more than 2000 steps after unrolling repeats");
        if (problems.Count > 0) return new { error = "Nothing was run: the list has problems.", problems };
        if (checkOnly) return new { valid = true, steps = plan.Count };
        if (!await RunGate.WaitAsync(0, cancellationToken)) return new { error = "Another run_steps is in progress" };
        try
        {
            maxMinutes = Math.Clamp(maxMinutes, 1, 60);
            var started = DateTime.UtcNow;
            var watch = Stopwatch.StartNew();
            var report = new List<JsonObject>();
            var loads = new Dictionary<string, List<double>>();
            string? stopped = null;
            var gameSeen = false;   // only a game that was there can have closed
            foreach (var step in plan)
            {
                if (cancellationToken.IsCancellationRequested) { stopped = "cancelled"; break; }
                if (watch.Elapsed.TotalMinutes >= maxMinutes) { stopped = $"the {maxMinutes} minutes were up"; break; }
                var row = new JsonObject { ["step"] = report.Count + 1, ["do"] = step.Do == "sleep" ? "sleep" : step.Raw["do"]!.ToString() };
                if (step.Raw["label"] is JsonNode label) row["label"] = label.ToString();
                report.Add(row);
                gameSeen |= Running("SkyrimSE");
                var t = Stopwatch.StartNew();
                var stepBegan = DateTime.UtcNow;
                using var game = step.Do == "quitgame" ? OpenGame() : null;
                JsonNode? result = null;
                string? problem = null;
                try
                {
                    if (step.Do == "sleep") await Task.Delay(TimeSpan.FromSeconds(Math.Clamp(step.Raw["seconds"]!.Deserialize<double>(), 0, 600)), cancellationToken);
                    else if (step.Raw["ifClosed"] is not null && Running("SkyrimSE")) row["note"] = "the game runs already";
                    else
                    {
                        result = await Call(step, cancellationToken);
                        // just after a loading screen the window can still be one flat colour
                        for (var again = 0; again < 5 && step.Do == "takescreenshot" && Failure(result)?.Contains("flat colour") == true; again++)
                        {
                            await Task.Delay(1000, cancellationToken);
                            result = await Call(step, cancellationToken);
                        }
                        problem = Failure(result);
                        if (problem is null && step.Do is "loadsave" or "loadmostrecentsave" or "teleport" && (bool?)step.Raw["wait"] != false)
                        {
                            var (seconds, late) = await Loaded(result, Math.Clamp((int?)step.Raw["timeoutSeconds"] ?? 90, 1, 600));
                            problem = late;
                            if (seconds is double s)
                            {
                                row["loadSeconds"] = s;
                                var name = step.Raw["label"]?.ToString() ?? step.Raw["location"]?.ToString() ?? step.Do;
                                (loads.TryGetValue(name, out var all) ? all : loads[name] = []).Add(s);
                            }
                        }
                        if (problem is null && step.Do == "quitgame")
                        {
                            if (!await GameGone(60, cancellationToken)) problem = "the game did not close within 60 s";
                            else
                            {
                                try { if (game != null) row["exitCode"] = game.ExitCode; } catch (InvalidOperationException) { }
                                if (CrashLogsSince(stepBegan) is { Length: > 0 } atQuit) problem = "the game crashed while quitting: " + string.Join(", ", atQuit.Select(Path.GetFileName));
                                gameSeen = false;
                            }
                        }
                        if (problem is null && step.Raw["expect"] is JsonObject expect) problem = Unmet(expect, result);
                    }
                }
                catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested) { problem = "cancelled"; }
                catch (Exception e) { problem = e.Message; }
                row["ok"] = problem is null;
                row["seconds"] = Math.Round(t.Elapsed.TotalSeconds, 2);
                if (problem != null) row["problem"] = Clip(problem, 600);
                if (result is JsonObject shown)
                {
                    shown.Remove("_clock");
                    if (step.Raw["show"] is JsonArray fields)
                        row["result"] = new JsonObject(fields.Select(f => KeyValuePair.Create(f!.ToString(), shown[f!.ToString()]?.DeepClone())));
                    else if (step.Raw["show"]?.GetValueKind() == JsonValueKind.True) row["result"] = shown.DeepClone();
                    else if (problem is null && step.Do is not ("loadsave" or "loadmostrecentsave" or "teleport" or "quitgame" or "launchgame") &&
                             shown.ToJsonString() is var text && text.Length > 2)
                        row["result"] = text.Length <= 400 ? shown.DeepClone() : Clip(text, 240);
                }
                if (problem is null && !(gameSeen && step.Do is not ("quitgame" or "launchgame") && !Running("SkyrimSE"))) continue;
                if (gameSeen && step.Do is not ("quitgame" or "launchgame") && !Running("SkyrimSE")) { stopped = $"the game closed during step {report.Count}"; break; }
                if ((bool?)step.Raw["continueOnError"] == true) continue;
                stopped = $"step {report.Count} failed";
                break;
            }
            return new
            {
                ok = stopped is null && report.All(r => (bool)r["ok"]!),
                stopped,
                ran = report.Count,
                of = plan.Count,
                minutes = Math.Round(watch.Elapsed.TotalMinutes, 1),
                loadSeconds = loads.Count == 0 ? null : loads.ToDictionary(k => k.Key, k =>
                {
                    var v = k.Value.Order().ToArray();
                    return new { count = v.Length, median = Math.Round((v[(v.Length - 1) / 2] + v[v.Length / 2]) / 2, 2), min = v[0], max = v[^1] };
                }),
                newCrashLogs = CrashLogsSince(started) is { Length: > 0 } crashes ? crashes : null,
                gameRunning = Running("SkyrimSE"),
                // a long repeated run: the summary above plus every failure and the last steps are what matters
                steps = report.Count <= 60 ? report : report.Where((r, i) => !(bool)r["ok"]! || i >= report.Count - 20).ToList()
            };
        }
        finally { RunGate.Release(); }
    }
}
