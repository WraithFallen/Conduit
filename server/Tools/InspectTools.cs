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
        "part is hidden by other gear), and the collision bodies (layer, shape, fixed or moving). problems lists textures that did not load, " +
        "show another picture than the shape names, and visible shapes without a shader. find: only shapes whose data holds this text (a shape " +
        "name, an item, part of a texture path). refId or \"player\" (firstPerson=true for the first person model). Use it for purple, " +
        "invisible, wrong-looking or walk-through objects before opening files.")]
    public async Task<object> InspectMesh(string refId, string find = "", int limit = 40, bool collision = true, bool firstPerson = false) =>
        DeserializeResponse(await _pipe.SendRequestAsync("inspect_mesh", new JsonObject
            { ["refId"] = refId, ["find"] = find, ["limit"] = limit, ["collision"] = collision, ["firstPerson"] = firstPerson }));

    [McpServerTool(Name = "check_path")]
    [Description("READ-ONLY. Can somebody walk from A to B? Searches the navmeshes loaded around the player. from / to: a refId, \"player\" " +
        "or \"x,y,z\". Answers canWalk with distance, points, seams between navmeshes (and the plugin that last edited each), jumps and doors on " +
        "the way (locked or not); or, when there is no way, nearestGap: where the two sides come closest, how far apart and which navmeshes, " +
        "which is where a missing link or hole is. large=true: a big creature. drops=false: without one-way drops. It knows the ground only: " +
        "people, moved objects and scripts are not seen.")]
    public async Task<object> CheckPath(string to, string from = "player", bool large = false, bool drops = true) =>
        DeserializeResponse(await _pipe.SendRequestAsync("check_path", new JsonObject { ["from"] = from, ["to"] = to, ["large"] = large, ["drops"] = drops }));

    [McpServerTool(Name = "change_actor")]
    [Description("Change a person for a test and read it back: what=spell (also abilities and diseases), perk (player only), faction (value = " +
        "rank), relationship (with the player; value -4 archnemesis to 4 lover) or value (form = an actor value such as Health or Sneak; sets the " +
        "base). form: FormID or EditorID. remove=true takes it away. refId empty = the player. Real changes: use a test save.")]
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
}
