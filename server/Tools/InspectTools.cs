using System.ComponentModel;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>Look into the loaded game, and change people and quests for a test (to #9).</summary>
[McpServerToolType]
public class InspectTools : ToolBase
{
    public InspectTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool(Name = "inspect_mesh")]
    [Description("READ-ONLY. What a loaded reference really shows, after texture sets, swaps and scripts: every shape with its item (on people: " +
        "which worn piece), triangles, shader, textures by slot (under textures\\), transparency, hidden state, body slots (\"52 off\" = that " +
        "part is hidden by other gear; trianglesOff = how many that hides), and the collision bodies (layer, shape, fixed or moving). problems lists textures that did not load, " +
        "show another picture than the shape names, and visible shapes without a shader. find: only shapes whose data holds this text (a shape " +
        "name, an item, part of a texture path). refId or \"player\" (firstPerson=true for the first person model). Use it for purple, " +
        "invisible, wrong-looking or walk-through objects before opening files.")]
    public async Task<object> InspectMesh(string refId, string find = "", int limit = 40, bool collision = true, bool firstPerson = false) =>
        DeserializeResponse(await _pipe.SendRequestAsync("inspect_mesh", new JsonObject
            { ["refId"] = refId, ["find"] = find, ["limit"] = limit, ["collision"] = collision, ["firstPerson"] = firstPerson }));

    [McpServerTool(Name = "check_path")]
    [Description("READ-ONLY. Can somebody walk from A to B? Searches the navmeshes loaded around the player. from / to: a refId, \"player\" " +
        "or \"x,y,z\". Answers canWalk with distance, points, seams between navmeshes (and the plugin that last edited each), jumps and doors on " +
        "the way (locked or not); or, when there is no way, nearestGap: where the ground reachable from A and the ground that leads to B come closest, how far apart " +
        "(0 = they touch, so a link is missing or one-way) and which navmeshes, " +
        "which is where a missing link or hole is. large=true: a big creature. drops=false: without jumping up or down. Both ends must be in the place " +
        "the player is in. It knows the ground only: " +
        "people, moved objects and scripts are not seen.")]
    public async Task<object> CheckPath(string to, string from = "player", bool large = false, bool drops = true) =>
        DeserializeResponse(await _pipe.SendRequestAsync("check_path", new JsonObject { ["from"] = from, ["to"] = to, ["large"] = large, ["drops"] = drops }));

    [McpServerTool(Name = "edit_navmesh_link")]
    [Description("Join or cut two navmesh triangles in the running game, to try a link before it is written into a patch. op=look says what " +
        "lies between two points: both triangles, the edges that face each other, where they lead, the gap. op=join links them (both ways, " +
        "or one way with oneWay=true or when the far side has no open edge); op=cut removes their link; op=revert undoes everything. " +
        "from / to: a refId, \"player\" or \"x,y,z\", one on each side, close to the seam; fromMesh / toMesh: a navmesh FormID, where two " +
        "lie on top of each other. Refused when the edges are more than 64 units apart (force=true overrides). In memory only: gone when " +
        "the area unloads, never in a save. Then ask check_path.")]
    public async Task<object> EditNavmeshLink(string op = "look", string from = "player", string to = "", string fromMesh = "", string toMesh = "",
        bool oneWay = false, bool force = false) =>
        DeserializeResponse(await _pipe.SendRequestAsync("edit_navmesh_link", new JsonObject { ["op"] = op, ["from"] = from, ["to"] = to,
            ["fromMesh"] = fromMesh, ["toMesh"] = toMesh, ["oneWay"] = oneWay, ["force"] = force }));

    [McpServerTool(Name = "change_actor")]
    [Description("Change a person for a test and read it back: what=spell (also abilities and diseases), perk (player only), faction (value = " +
        "rank), relationship (with the player; value -4 archnemesis to 4 lover) or value (form = an actor value such as Health or Sneak; sets the " +
        "base). form: FormID or EditorID. remove=true takes it away. done says whether the game did it; before / after are read from the game. refId empty = the player. Real changes: use a test save.")]
    public async Task<object> ChangeActor(string what, string form = "", string refId = "", double? value = null, bool remove = false)
    {
        var p = new JsonObject { ["what"] = what, ["form"] = form, ["refId"] = refId, ["remove"] = remove };
        if (value != null) p["value"] = value;
        return DeserializeResponse(await _pipe.SendRequestAsync("change_actor", p));
    }

    [McpServerTool(Name = "control_quest")]
    [Description("Start, stop, complete or reset a quest (action; read = only its state), with its state before and after. quest: FormID or " +
        "EditorID. Skips the quest's own story: for a test save, or a quest that is stuck. Stages: set_quest_stage.")]
    public async Task<object> ControlQuest(string quest, string action = "read") =>
        DeserializeResponse(await _pipe.SendRequestAsync("control_quest", new JsonObject { ["quest"] = quest, ["action"] = action }));

    [McpServerTool(Name = "start_story_quest")]
    [Description("Start a quest the story manager owns, now: wilderness encounters (WE01, WERoad02 ...), marriages, radiant jobs. control_quest " +
        "start does not work for these. Sends the script event the quest waits for; the keyword and numbers come from its own node. quest: FormID or " +
        "EditorID. An encounter needs an encounter trigger near the player: the nearest one is used, and go=true (default) travels to one when none is near " +
        "(ref1 = a particular trigger; side = imperial / stormcloak, who holds the hold). Others: ref1 / ref2 / location as that quest expects " +
        "(marriage: ref1 = the person). force=true (default) lets only this quest answer the event, whatever its chance, level or other conditions " +
        "say; force=false asks as the game would. read=true only shows what the quest waits for. Returns whether it runs, everything that started, " +
        "and its filled aliases. For test saves.")]
    public async Task<object> StartStoryQuest(string quest, string ref1 = "", string ref2 = "", string location = "", int? value1 = null,
        int? value2 = null, string side = "imperial", bool force = true, bool go = true, bool read = false)
    {
        JsonObject Ask()
        {
            var p = new JsonObject { ["quest"] = quest, ["ref1"] = ref1, ["ref2"] = ref2, ["location"] = location, ["side"] = side, ["force"] = force, ["read"] = read };
            if (value1 != null) p["value1"] = value1;
            if (value2 != null) p["value2"] = value2;
            return p;
        }
        JsonNode? r;
        var moved = false;
        try { r = await _pipe.SendRequestAsync("start_story_quest", Ask(), 45000); }
        catch (Exception e) when (go && e.Message.Contains("NO_TRIGGER"))
        {
            // a trigger beside the road west of Whiterun
            await _pipe.SendRequestAsync("execute_command", new JsonObject { ["command"] = "player.moveto " + (ref1.Length > 0 ? ref1 : "00045989") });
            moved = true;
            for (var i = 0; ; ++i)
            {
                await Task.Delay(1500);
                try { r = await _pipe.SendRequestAsync("start_story_quest", Ask(), 45000); break; }
                catch (Exception again) when (i < 12 && (again.Message.Contains("NO_TRIGGER") || again.Message.Contains("No game is loaded") || again.Message.Contains("oading"))) { }
            }
        }
        if (r is not JsonObject o || read) return DeserializeResponse(r);
        if (moved) o["travelled"] = true;
        if (o["running"]?.GetValue<bool>() == true && o["quest"]?["id"]?.ToString() is { } id)
        {
            await Task.Delay(1500);   // the aliases fill and the people appear
            var a = await _pipe.SendRequestAsync("get_quest_aliases", new JsonObject { ["formId"] = id });
            var filled = new JsonArray();
            foreach (var x in a?["aliases"]?.AsArray() ?? [])
                if (x?["refId"]?.ToString() is { } rid && rid != "none")
                    filled.Add(new JsonObject { ["alias"] = x["name"]?.ToString(), ["refId"] = rid, ["name"] = x["refName"]?.ToString() });
            o["aliases"] = filled;
        }
        return DeserializeResponse(o);
    }
}
