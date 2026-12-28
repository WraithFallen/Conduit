using System.ComponentModel;
using System.Text;
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>One call instead of a script: do something and see what it changed, hit a target, try outfits.</summary>
[McpServerToolType]
public partial class TestTools : ToolBase
{
    public TestTools(IPipeClient pipe) : base(pipe) { }

    private static string LogDir => Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Personal), "My Games", "Skyrim Special Edition");

    // "mouse2@0:2000, mouse1@500:900" = hold block from 0 ms for 2 s, attack at 0.5 s for 0.9 s; a control's name works as well
    [GeneratedRegex(@"^\s*(?<key>.+?)\s*(@\s*(?<at>\d+))?\s*(:\s*(?<hold>\d+))?\s*$")]
    private static partial Regex KeyForm();

    [GeneratedRegex("^(0[xX])?[0-9A-Fa-f]{1,8}$")]
    private static partial Regex FormId();

    private static JsonArray ParseKeys(string keys)
    {
        var list = new JsonArray();
        foreach (var part in keys.Split(',', StringSplitOptions.RemoveEmptyEntries))
        {
            if (KeyForm().Match(part) is not { Success: true } m || part.Trim().Length == 0) continue;
            var key = m.Groups["key"].Value;
            var o = new JsonObject
            {
                ["at"] = m.Groups["at"].Success ? int.Parse(m.Groups["at"].Value) : 0,
                ["hold"] = m.Groups["hold"].Success ? int.Parse(m.Groups["hold"].Value) : UtilityTools.Tap(key)
            };
            // one word with a capital inside or a space is a control (Ready Weapon, Sprint), the rest a key
            o[char.IsUpper(key[0]) && key.Length > 1 ? "control" : "key"] = key;
            list.Add(o);
        }
        return list;
    }

    private static JsonArray Split(string s) => new(s.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries).Select(x => (JsonNode)x).ToArray());

    private static long Size(string path) => File.Exists(path) ? new FileInfo(path).Length : 0;

    private static List<string> Since(string path, long from)
    {
        try
        {
            if (!File.Exists(path)) return [];
            using var f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            f.Seek(f.Length < from ? 0 : Math.Max(from, f.Length - 4_000_000), SeekOrigin.Begin);
            using var r = new StreamReader(f, Encoding.UTF8);
            return r.ReadToEnd().Split('\n').Select(l => l.TrimEnd('\r')).Where(l => l.Length > 0).ToList();
        }
        catch (IOException) { return []; }
    }

    private static readonly (string name, string path)[] Logs =
    [
        ("Papyrus.0.log", Path.Combine(LogDir, "Logs", "Script", "Papyrus.0.log"))
    ];

    /// <summary>New script errors. Papyrus writes with a delay, so it may lag a second.</summary>
    private static JsonObject? NewLines(long[] sizes)
    {
        var o = new JsonObject();
        for (var i = 0; i < Logs.Length; i++)
        {
            var lines = Since(Logs[i].path, sizes[i]);
            if (Logs[i].name.StartsWith("Papyrus")) lines = lines.Where(l => l.Contains("error:", StringComparison.OrdinalIgnoreCase)).ToList();
            if (lines.Count == 0) continue;
            var shown = lines.Take(8).Select(l => (JsonNode)(l.Length > 260 ? l[..260] + "..." : l)).ToList();
            if (lines.Count > 8) shown.Add($"... {lines.Count - 8} more");
            o[Logs[i].name] = new JsonArray(shown.ToArray());
        }
        return o.Count == 0 ? null : o;
    }

    private async Task<JsonNode?> Watch(JsonObject p, double seconds, int repeat)
    {
        var sizes = Logs.Select(l => Size(l.path)).ToArray();
        p["seconds"] = Math.Clamp(seconds, 0.1, 30);
        p["repeat"] = repeat;
        // the plugin starts no round after 90 s and a round is over within about a minute: never give up before it has cleaned up
        var data = await _pipe.SendRequestAsync("watch_action", p, 170_000);
        if (data is JsonObject o && NewLines(sizes) is { } lines) o["newLogLines"] = lines;
        return data;
    }

    private static object Clean(JsonObject o)
    {
        foreach (var k in o.Where(kv => kv.Value is null).Select(kv => kv.Key).ToArray()) o.Remove(k);
        return DeserializeResponse(o);
    }

    private static uint Id(string? hex) => uint.TryParse((hex ?? "").Trim().Replace("0x", "", StringComparison.OrdinalIgnoreCase), System.Globalization.NumberStyles.HexNumber, null, out var v) ? v : 0;

    /// <summary>What the player has on, by slot. Empty id = nothing there.</summary>
    private async Task<List<(string slot, uint id, string name, string type)>> Worn()
    {
        var r = await _pipe.SendRequestAsync("get_equipped_items");
        return (r?["equipped"] as JsonArray ?? []).Where(e => (string?)e?["formId"] is not null)
            .Select(e => ((string?)e!["slot"] ?? "", Id((string?)e["formId"]), (string?)e["name"] ?? "", (string?)e["type"] ?? "")).ToList();
    }

    private async Task GiveIfMissing(IEnumerable<string> items)
    {
        var bag = await _pipe.SendRequestAsync("get_inventory", new JsonObject());
        var has = (bag?["items"] as JsonArray ?? []).Select(i => Id((string?)i?["formId"])).ToHashSet();
        foreach (var i in items.Where(i => !has.Contains(Id(i))).Distinct()) await Console($"player.additem {i} 1");
    }

    private async Task Console(string command) => await _pipe.SendRequestAsync("execute_command", new JsonObject { ["command"] = command });

    [McpServerTool(Name = "watch_action")]
    [Description("DO something and get back only what it changed, sampled every frame: health, magicka, stamina (from, to, low, each drop with " +
        "its ms), effects gained and lost, effects that were over at once, hits (weapon, power, bash, blocked), combat / ragdoll / death, " +
        "movement, the player's items and gold, and new script errors. All ms count from the action. keys: \"mouse1\", " +
        "\"mouse1:900\" (hold ms), \"mouse2@0:2000, mouse1@500:900\" (start ms : hold ms, held together = a bash), or a control (\"Sprint:800\"). " +
        "command: console command(s) run at 0 ms, separated by ; . Neither: just watch. watch: refIds beside the player, comma-separated. " +
        "variables: animation variables (IsStaggering, staggerDirection, bIsBlocking). values: more actor values (SpeedMult). target: stands " +
        "this refId at distance in front of the player first, healed and dispelled (reset=false: as it is), with the player at side degrees " +
        "of it (0 = in its face, 90 = on its right, 180 = behind). seconds: how long to watch after the last key. repeat: rounds, each staged anew. " +
        "A put-away weapon is drawn first when an attack or block button is used. Use it instead of press_key + polling.")]
    public async Task<object> WatchAction(string keys = "", string command = "", string watch = "", string target = "", double distance = 120,
        double side = 0, bool reset = true, string variables = "", string values = "", double seconds = 1.5, int repeat = 1)
    {
        var p = new JsonObject { ["keys"] = ParseKeys(keys), ["refs"] = Split(watch), ["variables"] = Split(variables), ["values"] = Split(values) };
        if (command.Length > 0) p["command"] = new JsonArray(command.Split(';', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries).Select(c => (JsonNode)c).ToArray());
        if (target.Length > 0) p["stage"] = new JsonObject { ["target"] = target, ["distance"] = distance, ["side"] = side, ["reset"] = reset };
        return DeserializeResponse(await Watch(p, seconds, Math.Clamp(repeat, 1, 50)));
    }

    [McpServerTool(Name = "hit_test")]
    [Description("Hit somebody a number of times and get one short row per try: damage, hit kind, effects it put on them, reaction. with: a weapon " +
        "or spell FormID (added and put in the right hand), empty = what is in hand. action: auto (a swing, or a cast for a spell; for a bow say shoot), " +
        "power, bash, powerbash, cast, shoot (bow; ammo = arrow FormID). target: a refId, or empty: a bandit (or npc = another base FormID) is placed, " +
        "given 90000 health, and removed afterwards. wear: armour FormIDs for the target. perks: perk FormIDs the player gets " +
        "(they stay: use a test game). side: 0 = in its face, 90 = on its right, 180 = behind. variables as in WatchAction. The " +
        "target is healed and dispelled before each try, and the player's magicka and stamina are full (set to 9000; they stay so). Nobody else joins in (calm for the length of the " +
        "call). damage = what fell within about 0.1 s of the player's hits, otherLoss = the rest (bleeding, fire, poison); a try nothing landed in says so. Compare two set-ups with two calls.")]
    public async Task<object> HitTest(string with = "", string action = "auto", int hits = 5, string target = "", string npc = "0003DF08", string wear = "",
        string perks = "", string ammo = "", double distance = 0, double side = 0, string variables = "", int holdMs = 0, bool keep = false)
    {
        foreach (var id in new[] { with, target, npc, ammo }.Concat(wear.Split(',')).Concat(perks.Split(',')).Select(x => x.Trim()).Where(x => x.Length > 0))
            if (!FormId().IsMatch(id)) return new { error = $"Not a FormID: {id}" };
        action = action.ToLowerInvariant();
        string? kind = null, name = null;
        if (with.Length > 0)
        {
            var form = await _pipe.SendRequestAsync("lookup_form", new JsonObject { ["editorId"] = "", ["formId"] = with, ["plugin"] = "", ["localId"] = "" });
            kind = (string?)form?["type"];
            name = (string?)form?["name"];
            if (kind is not ("WEAP" or "SPEL" or "Weapon" or "Spell")) return new { error = $"{with} is not a weapon or spell (type {kind ?? "unknown"})" };
        }
        var spell = kind is "SPEL" or "Spell";
        if (action == "auto") action = spell ? "cast" : "swing";
        string? keys = action switch
        {
            "swing" or "attack" => $"mouse1:{(holdMs > 0 ? holdMs : UtilityTools.AttackTapMs)}",
            "power" => $"mouse1:{(holdMs > 0 ? holdMs : 800)}",
            "bash" => $"mouse2:1300, mouse1@600:{(holdMs > 0 ? holdMs : UtilityTools.AttackTapMs)}",   // 60 ms: 1 of 4 with a sword
            "powerbash" => $"mouse2:2200, mouse1@600:{(holdMs > 0 ? holdMs : 900)}",
            "cast" => $"mouse1:{(holdMs > 0 ? holdMs : 1100)}",
            "shoot" => $"mouse1:{(holdMs > 0 ? holdMs : 1600)}",
            _ => null
        };
        if (keys is null) return new { error = "action must be auto, swing, power, bash, powerbash, cast or shoot" };
        if (distance <= 0) distance = action switch { "cast" => 220, "shoot" => 500, "bash" or "powerbash" => 90, _ => 110 };

        var placed = target.Length == 0;
        if (placed)
        {
            var got = await _pipe.SendRequestAsync("place_at_player", new JsonObject { ["baseId"] = npc, ["count"] = 1, ["level"] = 0 });
            target = (string?)got?["placed"]?[0]?["refId"] ?? "";
            if (target.Length == 0) return new { error = "Nothing was placed for " + npc };
        }
        var removed = false;
        try
        {
            if (placed)
            {
                await Task.Delay(1200);   // its body and outfit come a moment later
                await Console($"{target}.setav health 90000");
            }
            foreach (var w in Split(wear)) { await Console($"{target}.additem {w} 1"); await Console($"{target}.equipitem {w}"); }
            foreach (var q in Split(perks)) await Console($"player.addperk {q}");
            foreach (var av in new[] { "health", "magicka", "stamina" }) await Console($"player.setav {av} 9000");
            if (with.Length > 0)
            {
                if (spell) { await Console($"player.addspell {with}"); await Console($"player.equipspell {with} right"); }
                else
                {
                    await GiveIfMissing([with]);
                    await Console($"player.equipitem {with}");
                }
                await Task.Delay(900);
                if ((await Worn()).All(w => w.slot != "rightHand" || w.id != Id(with))) return new { error = $"The player did not take {name ?? with} in the right hand, so nothing was tested" };
            }
            // after the weapon: drawing another bow picks its own arrows
            if (ammo.Length > 0)
            {
                await Console($"player.additem {ammo} 100");
                await _pipe.SendRequestAsync("equip_items", new JsonObject { ["items"] = new JsonArray(ammo), ["refId"] = "" });
                await Task.Delay(400);
                if ((await Worn()).All(w => w.slot != "ammo" || w.id != Id(ammo))) return new { error = $"The player did not take the ammunition {ammo}, so nothing was tested" };
            }
            var p = new JsonObject
            {
                ["keys"] = ParseKeys(keys), ["refs"] = new JsonArray(target), ["variables"] = Split(variables),
                ["stage"] = new JsonObject { ["target"] = target, ["distance"] = distance, ["side"] = side, ["calm"] = true }
            };
            if (action is "cast" or "shoot") p["waitForHit"] = 3.0;
            var data = await Watch(p, 1.0, Math.Clamp(hits, 1, 30));
            var rounds = data?["rounds"] as JsonArray ?? new JsonArray(data?.DeepClone());
            var rows = new JsonArray();
            var damage = new List<double>();
            var landed = 0;
            foreach (var r in rounds)
            {
                var them = r?["changed"]?.AsObject().FirstOrDefault(kv => kv.Key != "player").Value;
                var drops = them?["values"]?["Health"]?["drops"] as JsonArray;
                var times = (r?["hits"] as JsonArray)?.Where(h => (string?)h!["on"] != "player" && (string?)h["by"] == "player").Select(h => (int)h!["ms"]!).ToArray() ?? [];
                // health falls in the frames around the hit's own event; what falls later is an effect at work
                var own = drops?.Where(d => times.Any(t => (int)d![0]! >= t - 60 && (int)d[0]! <= t + 120)).ToArray() ?? [];
                var lost = own.Sum(d => (double)d![1]!);
                var rest = ((double?)them?["values"]?["Health"]?["lost"] ?? 0) - lost;
                var row = new JsonObject { ["damage"] = Math.Round(lost, 1) };
                var shownDrops = own.Where(d => (double)d![1]! >= 0.5).ToArray();
                if (shownDrops.Length > 1) row["drops"] = new JsonArray(shownDrops.Select(d => (JsonNode)Math.Round((double)d![1]!, 1)).ToArray());
                if (rest >= 0.5) row["otherLoss"] = Math.Round(rest, 1);
                var kinds = (r?["hits"] as JsonArray)?.Where(h => (string?)h!["on"] != "player" && (string?)h["by"] == "player").Select(h => (string?)h!["kind"] ?? "hit").ToArray();
                var others = (r?["hits"] as JsonArray)?.Where(h => (string?)h!["on"] != "player" && (string?)h["by"] != "player").Select(h => (string?)h!["by"] ?? "?").Distinct().ToArray();
                if (others is { Length: > 0 }) row["alsoHitBy"] = string.Join(" ", others) + " (not counted in the median)";
                if (kinds is { Length: > 0 }) row["hits"] = string.Join("; ", kinds);
                // only what the player put on it: a target's own monitors and cloaks are not the hit's doing
                var effects = ((them?["effectsGained"] as JsonArray) ?? []).Concat((r?["effectsApplied"] as JsonArray)?.Where(e => (string?)e!["on"] != "player") ?? [])
                    .Where(e => (string?)e!["by"] == "player")
                    .Select(e => $"{(string?)e!["effect"]} {(string?)e["id"]}").Distinct().ToArray();
                if (effects.Length > 0) row["effects"] = new JsonArray(effects.Select(e => (JsonNode)e).ToArray());
                foreach (var k in new[] { "state", "states", "variables" }) if (them?[k] is JsonNode v) row[k] = v.DeepClone();
                if (r?["keysStopped"] is JsonNode stop) row["keysStopped"] = stop.DeepClone();
                if (r?["leftOut"] is JsonNode cut) row["leftOut"] = cut.DeepClone();
                if (r?["warning"] is JsonNode warn) row["warning"] = warn.DeepClone();
                else if (kinds is not { Length: > 0 }) row["note"] = "no hit landed";
                var whole = r?["keysStopped"] is null && r?["warning"] is null && r?["leftOut"] is null;
                if (!whole) row["counted"] = "no: this try was not complete";
                else if (kinds is { Length: > 0 }) { landed++; if (others is not { Length: > 0 }) damage.Add(lost); }
                rows.Add(row);
            }
            // what every try did is said once, so the rows show only what differs
            JsonArray? always = null;
            var hitRows = rows.Where(r => r!["hits"] is not null).ToArray();
            if (hitRows.Length > 1)
            {
                var sets = hitRows.Select(r => (r!["effects"] as JsonArray)?.Select(e => e!.ToString()).ToHashSet() ?? []).ToArray();
                var common = sets.Aggregate((a, b) => a.Intersect(b).ToHashSet());
                if (common.Count > 0)
                {
                    always = new JsonArray(common.Order().Select(c => (JsonNode)c).ToArray());
                    foreach (var r in hitRows)
                    {
                        var rest = (r!["effects"] as JsonArray)!.Select(e => e!.ToString()).Where(e => !common.Contains(e)).ToArray();
                        if (rest.Length > 0) r["effects"] = new JsonArray(rest.Select(e => (JsonNode)e).ToArray());
                        else r.AsObject().Remove("effects");
                    }
                }
            }
            var ordered = damage.Order().ToArray();
            if (placed && !keep) removed = await Remove(target);
            return Clean(new JsonObject
            {
                ["with"] = name ?? "what was in hand", ["action"] = action, ["target"] = placed && !keep ? removed ? "a placed one, removed" : $"a placed one, {target}: it could not be removed" : target,
                ["landed"] = $"{landed} of {rows.Count}",
                ["medianDamage"] = ordered.Length > 0 ? Math.Round((ordered[(ordered.Length - 1) / 2] + ordered[ordered.Length / 2]) / 2, 1) : null,
                ["effectsEveryLandedTry"] = always, ["rows"] = rows, ["newLogLines"] = data?["newLogLines"]?.DeepClone(), ["stoppedEarly"] = data?["stoppedEarly"]?.DeepClone(), ["calmNote"] = data?["calmNote"]?.DeepClone(), ["calm"] = data?["calm"]?.DeepClone()
            });
        }
        finally
        {
            if (placed && !keep && !removed) await Remove(target);
        }
    }

    private async Task<bool> Remove(string refId)
    {
        try { await _pipe.SendRequestAsync("delete_ref", new JsonObject { ["refId"] = refId }); return true; }
        catch (ModelContextProtocol.McpException) { return false; }
    }

    [McpServerTool(Name = "wear_check")]
    [Description("Try outfits on the player against one spell, effect, dialogue line, perk or quest and get a pass / fail table: which conditions of it hold with " +
        "nothing on, and with each outfit. outfits: item FormIDs separated by commas, spaces inside one outfit (\"000E40DF 000E40DE, " +
        "60000229\"). match: only conditions containing this text (default GetEquipped, WornHasKeyword and WornApparel; * = all). actor: the speaker or who " +
        "the effect lands on (default the player). Missing items are added. Everything is taken off first and at the end: for test games.")]
    public async Task<object> WearCheck(string formId, string outfits, string actor = "player", string match = "")
    {
        var sets = new[] { "" }.Concat(outfits.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries)).ToArray();
        foreach (var id in sets.SelectMany(s => s.Split(' ', StringSplitOptions.RemoveEmptyEntries)))
            if (!FormId().IsMatch(id)) return new { error = $"Not a FormID: {id}" };
        if (sets.Length > 25) return new { error = "At most 24 outfits at once" };
        string[] wanted = match switch { "" => ["GetEquipped", "WornHasKeyword", "WornApparel"], "*" => [""], _ => [match] };
        var rows = new JsonArray();
        var any = false;
        try
        {
            await GiveIfMissing(sets.SelectMany(x => x.Split(' ', StringSplitOptions.RemoveEmptyEntries)));
            foreach (var set in sets)
            {
                var ids = set.Split(' ', StringSplitOptions.RemoveEmptyEntries);
                await Console("player.unequipall");
                if (ids.Length > 0) await _pipe.SendRequestAsync("equip_items", new JsonObject { ["items"] = new JsonArray(ids.Select(x => (JsonNode)x).ToArray()) });
                await Task.Delay(700);
                var before = await Worn();
                var r = await _pipe.SendRequestAsync("explain_conditions", new JsonObject
                    { ["formId"] = formId, ["actor"] = actor, ["target"] = actor == "player" ? "" : "player", ["failedOnly"] = false, ["limit"] = 1000 });
                var after = await Worn();
                var seen = new List<(string text, string pass)>();
                void Walk(JsonNode? n)
                {
                    if (n is JsonArray a) foreach (var x in a) Walk(x);
                    else if (n is JsonObject o)
                    {
                        if (o["condition"] is JsonValue c && o["pass"] is JsonNode pass && wanted.Any(w => c.ToString().Contains(w, StringComparison.OrdinalIgnoreCase)))
                            seen.Add((c.ToString(), pass.ToString()));
                        foreach (var kv in o) Walk(kv.Value);
                    }
                }
                Walk(r);
                any |= seen.Count > 0;
                var row = new JsonObject { ["outfit"] = set.Length == 0 ? "nothing" : set };
                rows.Add(row);
                // the answer counts only for exactly this outfit, worn before and after the question
                static bool Gear((string slot, uint id, string name, string type) w) => w.slot is not ("voice" or "ammo") && w.type != "spell";
                var want = ids.Select(Id).ToHashSet();
                var had = before.Where(Gear).Select(w => w.id).ToHashSet();
                var missing = ids.Where(x => !had.Contains(Id(x))).ToArray();
                var extra = before.Where(Gear).Where(w => !want.Contains(w.id)).Select(w => w.name.Length > 0 ? w.name : w.id.ToString("X8")).Distinct().ToArray();
                if (missing.Length > 0) row["notWorn"] = string.Join(" ", missing);
                if (extra.Length > 0) row["alsoWorn"] = string.Join(", ", extra);
                if (!had.SetEquals(after.Where(Gear).Select(w => w.id))) row["changedMeanwhile"] = true;
                if (missing.Length > 0 || extra.Length > 0 || row["changedMeanwhile"] != null) { row["verdict"] = "not tested: exactly this outfit was not on"; continue; }
                row["hold"] = seen.Count(x => x.pass == "true");
                row["of"] = seen.Count;
                var yes = seen.Where(x => x.pass == "true").Select(x => x.text).Distinct().Take(6).ToArray();
                if (yes.Length > 0) row["holding"] = new JsonArray(yes.Select(y => (JsonNode)y).ToArray());
                foreach (var k in new[] { "applies", "canSay", "conditionsHold" }) if (r?[k] is JsonNode v) row[k] = v.DeepClone();
            }
        }
        finally
        {
            try { await Console("player.unequipall"); } catch (ModelContextProtocol.McpException) { }
        }
        return Clean(new JsonObject
        {
            ["formId"] = formId, ["rows"] = rows,
            ["note"] = any ? null : "No condition contains this text: check match, or use ExplainConditions to see them all"
        });
    }
}
