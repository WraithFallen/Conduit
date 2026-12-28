using System.ComponentModel;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP tools for live asset work (texture reload). Meshes reload through Mesh Reload Framework's Papyrus
/// natives (call_papyrus_function "MeshReloadFramework" "MRF_ReloadMesh"); a mesh reload does not re-read textures.
/// </summary>
[McpServerToolType]
public class AssetTools : ToolBase
{
    public AssetTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool(Name = "reload_texture")]
    [Description("Show other textures in the running game, without relaunching. Every shape that uses the path changes from the " +
        "next frame. paths: comma-separated texture paths, e.g. 'textures/armor/iron/cuirass.dds' (the 'textures/' prefix and " +
        "the case are optional). from: PREVIEW a DDS from anywhere on disk, no mod file touched; archive textures work too. " +
        "Either one .dds (with one path), or a folder laid out like a mod (its 'textures' tree is matched to paths; leave " +
        "paths empty to show every .dds in it, 50 at most). revert=true puts the originals back (paths, or empty for all); " +
        "a second preview keeps the first original, so A / B is instant. Previews are gone after a relaunch and end when " +
        "Conduit's logic reloads. Without from: re-reads the game's own file, after you overwrote the WINNING loose one (not " +
        "for archive-only textures or files created after launch). Returns per path: swapped with size, mips and DXGI format " +
        "before / after, or an error; and `previews`, everything now shown from another file.")]
    public async Task<object> ReloadTexture(string paths = "", string from = "", bool revert = false)
    {
        var asked = paths.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
        if (revert)
            return DeserializeResponse(await _pipe.SendRequestAsync("reload_texture",
                new JsonObject { ["revert"] = true, ["paths"] = new JsonArray(asked.Select(p => (JsonNode)p).ToArray()) }));
        if (from.Length > 0)
        {
            var pairs = new JsonArray();
            if (File.Exists(from))
            {
                if (asked.Length != 1) return new { error = "a single file needs exactly one path" };
                pairs.Add(new JsonObject { ["path"] = asked[0], ["from"] = Path.GetFullPath(from) });
            }
            else if (Directory.Exists(from))
            {
                var root = Path.GetFullPath(Directory.Exists(Path.Combine(from, "textures")) ? Path.Combine(from, "textures") : from);
                if (asked.Length == 0)
                {
                    var all = Directory.EnumerateFiles(root, "*.dds", SearchOption.AllDirectories).Take(51).ToList();
                    if (all.Count is 0 or > 50) return new { error = all.Count == 0 ? "no .dds under " + root : "more than 50 .dds under " + root + ": name the paths" };
                    asked = all.Select(f => "textures\\" + Path.GetRelativePath(root, f)).ToArray();
                }
                foreach (var p in asked)
                {
                    var rel = p.Replace('/', '\\');
                    if (rel.StartsWith("textures\\", StringComparison.OrdinalIgnoreCase)) rel = rel[9..];
                    pairs.Add(new JsonObject { ["path"] = "textures\\" + rel, ["from"] = Path.Combine(root, rel) });
                }
            }
            else return new { error = "from is neither a file nor a folder: " + from };
            return DeserializeResponse(await _pipe.SendRequestAsync("reload_texture", new JsonObject { ["paths"] = pairs }));
        }
        var list = new JsonArray();
        foreach (var p in asked)
            list.Add(p);
        var data = await _pipe.SendRequestAsync("reload_texture", new JsonObject { ["paths"] = list });
        return DeserializeResponse(data);
    }

    // MRF swaps a grass model in the model cache, but its own in-place grass rebuild draws nothing
    // new (0.1.0 and 0.1.1: "recreates 0"). The engine's grass build on cell attach does use the new model, so an
    // interior hop and back after the MRF reload shows it (passed both ways at Whiterun Stables).
    [McpServerTool(Name = "reload_script")]
    [Description("Run a changed Papyrus script without a relaunch. Either compile it over the WINNING loose .pex and call this, or pass " +
        "from= a .pex anywhere on disk (no mod file is touched; also for scripts inside a .bsa; script alone puts the original back). " +
        "Scripts already attached keep their variables and property values and run the new functions from their next call; a function " +
        "that is running now (a loop with Wait too) finishes in its old form. OnInit does not run again. Refused when the parent or any " +
        "variable or automatic property was added, removed or changed in type, for scripts with native functions, and for damaged files. " +
        "Returns which functions changed, came or went, and callersMustMatch: ones that are gone or take other arguments. checkOnly=true only says whether it would work. For test games: do not save " +
        "while an old loop may still run.")]
    public async Task<object> ReloadScript(string script, string from = "", bool checkOnly = false) =>
        DeserializeResponse(await _pipe.SendRequestAsync("reload_script",
            new JsonObject { ["script"] = script.Trim(), ["from"] = from.Trim(), ["checkOnly"] = checkOnly }));

    [McpServerTool(Name = "probe_script")]
    [Description("Watch a mod's Papyrus script work, without its source or a relaunch. op=on writes a line to the Papyrus log whenever one of " +
        "its functions starts (arguments, on which object) and ends (what it returns). functions: comma-separated, 'Name' or 'State.Name', " +
        "empty = all. watch: its own variables or automatic properties to show each time. lines=true: also every source line that runs. " +
        "op=read returns the newest lines (find filters them) and how often each function started; op=off puts the original code back (script " +
        "empty = everywhere). No mod file is written. A second op=on replaces the first. Not for scripts with native functions or ones the " +
        "game has not used yet. Name the functions on busy scripts: every line costs script time. For test games: switch it off, and give " +
        "running functions a moment, before saving.")]
    public async Task<object> ProbeScript(string script = "", string op = "on", string functions = "", string watch = "", bool lines = false,
        string find = "", int limit = 60)
    {
        JsonArray List(string s) => new(s.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries).Select(x => (JsonNode)x).ToArray());
        if (op == "read") return ReadProbe(script.Trim(), find, Math.Clamp(limit, 1, 500));
        if (op != "on" && op != "off") return new { error = "op is on, read or off" };
        return DeserializeResponse(await _pipe.SendRequestAsync("probe_script", new JsonObject
            { ["script"] = script.Trim(), ["off"] = op == "off", ["functions"] = List(functions), ["watch"] = List(watch), ["lines"] = lines }));
    }

    private static object ReadProbe(string script, string find, int limit)
    {
        const string mark = "VAHLOKPROBE ";
        var path = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "My Games", "Skyrim Special Edition", "Logs", "Script", "Papyrus.0.log");
        if (!File.Exists(path)) return new { error = "no Papyrus log at " + path + ": bEnableLogging and bEnableTrace must be 1 under [Papyrus]" };
        var kept = new Queue<string>();
        var starts = new Dictionary<string, int>();
        var total = 0;
        using var reader = new StreamReader(new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete));
        while (reader.ReadLine() is { } line)
        {
            var at = line.IndexOf(mark, StringComparison.Ordinal);
            if (at < 0) continue;
            var text = line[(at + mark.Length)..];
            if (script.Length > 0 && !text.StartsWith(script + ".", StringComparison.OrdinalIgnoreCase)) continue;
            var open = text.IndexOf('(');
            var space = text.IndexOf(' ');
            if (open > 0 && (space < 0 || open < space)) starts[text[..open]] = starts.GetValueOrDefault(text[..open]) + 1;
            if (find.Length > 0 && !text.Contains(find, StringComparison.OrdinalIgnoreCase)) continue;
            total++;
            kept.Enqueue((line.StartsWith('[') ? line[..Math.Max(0, line.IndexOf(']') + 1)] + " " : "") + text);
            if (kept.Count > limit) kept.Dequeue();
        }
        return new { lines = kept.ToArray(), matching = total, started = starts.OrderByDescending(x => x.Value).Take(40).ToDictionary(x => x.Key, x => x.Value) };
    }


    [McpServerTool(Name = "reload_grass")]
    [Description("Reload grass models in the running game so a grass mesh fix is seen without relaunching. For each " +
        "path it calls Mesh Reload Framework's MRF_ReloadMesh, then hops the player into an interior and back so the " +
        "game rebuilds the loaded grass from the new models (MRF alone reports success but redraws nothing). paths: " +
        "comma-separated mesh paths under meshes/, e.g. 'landscape/grass/tundragrass01.nif'. Overwrite the WINNING loose " +
        "file first (a file created after launch is not seen). The player must be outdoors and the game safe (no " +
        "combat, dialogue or scene); the player returns to the same spot. hopCell: interior EditorID to hop through " +
        "(default WhiterunBanneredMare). Grass fades in over a few seconds after it returns.")]
    public async Task<object> ReloadGrass(string paths, string? hopCell = null)
    {
        var list = paths.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries)
            .Select(p => p.Replace('\\', '/'))
            .Select(p => p.StartsWith("meshes/", StringComparison.OrdinalIgnoreCase) ? p[7..] : p).ToList();
        if (list.Count == 0) throw new ArgumentException("paths is empty");

        var safety = await _pipe.SendRequestAsync("get_game_safety");
        if (safety?["safe"]?.GetValue<bool>() != true)
            return new { status = "refused", reason = "game not safe for a move", safety = DeserializeResponse(safety) };
        var cell = await _pipe.SendRequestAsync("get_cell_info");
        if (cell?["isInterior"]?.GetValue<bool>() == true)
            return new { status = "refused", reason = "player is indoors; grass reloads are judged outdoors" };

        var reloaded = new List<object>();
        foreach (var p in list)
        {
            var r = await _pipe.SendRequestAsync("call_papyrus_function", new JsonObject
            {
                ["className"] = "MeshReloadFramework",
                ["functionName"] = "MRF_ReloadMesh",
                ["args"] = new JsonArray(p),
            });
            reloaded.Add(new { path = p, result = r?["result"]?.ToString() ?? r?.ToJsonString() });
        }

        var world = new WorldTools(_pipe);
        var hop = await world.Teleport(string.IsNullOrWhiteSpace(hopCell) ? "WhiterunBanneredMare" : hopCell);
        await _pipe.SendRequestAsync("wait_for", new JsonObject { ["mode"] = "safe", ["timeoutMs"] = 30000 }, 35000);
        var back = await world.Teleport("back");
        return new { status = "done", reloaded, hop, back,
            note = "grass rebuilds as the area loads; allow ~10 s before judging it" };
    }
}
