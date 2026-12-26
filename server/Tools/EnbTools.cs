using System.ComponentModel;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// ENB settings, live. The plugin's host half talks to ENB's SDK; this half knows the setting names,
/// which the SDK cannot list, by reading the preset's own INI files.
/// </summary>
[McpServerToolType]
public class EnbTools : ToolBase
{
    public EnbTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool(Name = "enb_settings")]
    [Description("Read and change ENB settings in the running game, the whole look of the picture: brightness, colour, sky, " +
        "fog, bloom, shadows, tone mapping. action: find (settings whose category or name holds every word of `find`, with " +
        "their live values; file narrows it, e.g. enbseries.ini or enbeffect.fx), get, set, changes (all changed this session: " +
        "original, wanted, and `now` when ENB moved it since), revert (settings empty = everything). settings: a JSON array of " +
        "{file, category, key, value}; file defaults to enbseries.ini; value is a number, true / false, or [r,g,b]. A set is " +
        "checked whole before anything changes. Shows from the next frame; nothing is written to disk, so a relaunch or ENB's own " +
        "reload drops it. Most enbseries.ini settings exist per time of day (...Day, ...Night, ...InteriorDay): change the one " +
        "that applies now. WEATHERS: a weather with its own ENB file ignores the same settings in enbseries.ini, so use file " +
        "'weather' (find, get, set, revert), which means the file of the weather in play (enbseries.ini when it has none); a set " +
        "that the current weather hides comes back with hiddenByWeather. Shader settings (enbeffect.fx) apply in every weather.")]
    public async Task<object> EnbSettings(string action = "find", string find = "", string settings = "", string file = "", int limit = 40)
    {
        var root = Environment.GetEnvironmentVariable("SKYRIM_PATH");
        if (string.IsNullOrEmpty(root) || !File.Exists(Path.Combine(root, "enbseries.ini")))
            return new { error = "no enbseries.ini in SKYRIM_PATH (" + root + ")" };
        if (action == "find")
        {
            var weather = file == "weather" ? await CurrentWeather(root) : default;
            if (file == "weather") file = weather.name;
            var words = find.Split(' ', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
            if (words.Length == 0) return new { error = "find needs at least one word" };
            var hits = new JsonArray();
            var matched = 0;
            foreach (var (name, path) in weather.path != null ? new[] { (weather.name, weather.path) } : Files(root))
            {
                if (file.Length > 0 && !name.Equals(file, StringComparison.OrdinalIgnoreCase)) continue;
                foreach (var (category, key) in Keys(path))
                {
                    if (!words.All(w => (category + " " + key).Contains(w, StringComparison.OrdinalIgnoreCase))) continue;
                    if (++matched <= limit) hits.Add(new JsonObject { ["file"] = name, ["category"] = category, ["key"] = key });
                }
            }
            if (hits.Count == 0) return new { matched = 0, message = "no setting name holds all of: " + find };
            var live = await _pipe.SendRequestAsync("enb", new JsonObject { ["op"] = "get", ["items"] = hits });
            return new { matched, shown = hits.Count, weather = weather.why, result = DeserializeResponse(live) };
        }
        if (action is not ("get" or "set" or "changes" or "revert")) return new { error = "action must be find, get, set, changes or revert" };
        JsonArray items;
        try { items = settings.Length == 0 ? new JsonArray() : JsonNode.Parse(settings)!.AsArray(); }
        catch (Exception ex) { return new { error = "settings is not a JSON array: " + ex.Message }; }
        if (action is "get" or "set" && items.Count == 0) return new { error = action + " needs settings" };
        var plain = (JsonNode? i) => (string?)i?["file"] is null or "enbseries.ini";
        (string name, string? path, string? why) now = default;
        if (items.Any(i => (string?)i?["file"] == "weather") || (action == "set" && items.Any(plain))) now = await CurrentWeather(root);
        foreach (var i in items.Where(i => (string?)i?["file"] == "weather")) i!["file"] = now.name;
        var data = await _pipe.SendRequestAsync("enb", new JsonObject { ["op"] = action, ["items"] = items.DeepClone() }, 12000);
        if (action == "set" && now.path != null)
        {
            var own = Keys(now.path).Select(k => (k.category + "|" + k.key).ToLowerInvariant()).ToHashSet();
            foreach (var row in data?["settings"]?.AsArray() ?? new JsonArray())
                if ((string?)row!["file"] == "enbseries.ini" && own.Contains(((string?)row["category"] + "|" + (string?)row["key"]).ToLowerInvariant()))
                    row["hiddenByWeather"] = now.name + " has its own value, so this does not show now: set it with file 'weather'";
        }
        return DeserializeResponse(data);
    }

    // The ENB file of the weather in play: _weatherlist.ini maps weather FormIDs to files; _locationweather.ini can give a
    // location another weather first. ENB's SDK knows a weather by the bare file name.
    private async Task<(string name, string? path, string? why)> CurrentWeather(string root)
    {
        static string Id(string s) => s.Trim().TrimStart('0').ToUpperInvariant();
        var w = await _pipe.SendRequestAsync("get_weather");
        var id = Id((string?)w?["currentFormId"] ?? "");
        var why = "weather " + id;
        var dir = Path.Combine(root, "enbseries");
        if (Id((string?)w?["locationId"] ?? "") is { Length: > 0 } loc && File.Exists(Path.Combine(dir, "_locationweather.ini")))
            foreach (var l in File.ReadLines(Path.Combine(dir, "_locationweather.ini")))
                if (l.Split('=') is [var k, var v] && Id(k) == loc) { id = Id(v); why = $"weather {id}, given to location {loc} by _locationweather.ini"; break; }
        var list = Path.Combine(dir, "_weatherlist.ini");
        string? name = null;
        if (File.Exists(list))
            foreach (var raw in File.ReadLines(list))
            {
                var line = raw.Trim();
                if (line.StartsWith('[')) name = null;
                else if (line.StartsWith("FileName=", StringComparison.OrdinalIgnoreCase)) name = line[9..].Trim();
                else if (name != null && line.StartsWith("WeatherIDs=", StringComparison.OrdinalIgnoreCase) && line[11..].Split(',').Any(x => Id(x) == id))
                {
                    var path = Path.Combine(dir, name.Replace('/', '\\'));
                    if (File.Exists(path)) return (Path.GetFileName(path), path, why + " uses " + name);
                }
            }
        return ("enbseries.ini", null, why + " has no ENB file of its own");
    }

    private static IEnumerable<(string category, string key)> Keys(string path)
    {
        var category = "";
        foreach (var raw in File.ReadLines(path))
        {
            var line = raw.Trim();
            if (line.StartsWith('[') && line.EndsWith(']')) { category = line[1..^1]; continue; }
            var eq = line.IndexOf('=');
            if (eq > 0 && line[0] is not (';' or '/')) yield return (category, line[..eq].Trim());
        }
    }

    // ENB names a shader's settings by the shader file, whose values sit in <shader>.ini
    private static IEnumerable<(string name, string path)> Files(string root)
    {
        yield return ("enbseries.ini", Path.Combine(root, "enbseries.ini"));
        var dir = Path.Combine(root, "enbseries");
        if (!Directory.Exists(dir)) yield break;
        foreach (var f in Directory.EnumerateFiles(dir, "*.fx.ini").Order())
            yield return (Path.GetFileNameWithoutExtension(f), f);
    }
}
