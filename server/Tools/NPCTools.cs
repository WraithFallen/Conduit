using System.ComponentModel;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP Tools for NPC operations — nearby NPCs, detailed info, inventory, followers, detection, crosshair, kill
/// </summary>
[McpServerToolType]
public class NPCTools : ToolBase
{
    public NPCTools(IPipeClient pipe) : base(pipe) { }

    // Explicit Name: the MCP SDK's PascalCase splitter derives "get_nearby_np_cs" from GetNearbyNPCs.
    [McpServerTool(Name = "get_nearby_npcs")]
    [Description("Get nearby NPCs within a given radius. Returns refId (use for dot-notation console commands like 'refId.kill') " +
        "and baseId (use for setessential). Also includes name, race, level, distance, hostility, and dead status.")]
    public async Task<object> GetNearbyNPCs(float radius = 4096)
    {
        var data = await _pipe.SendRequestAsync("get_nearby_npcs", new JsonObject
        {
            ["radius"] = radius
        });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get detailed info about an NPC by reference ID — class, combat style, outfit, factions, stats, " +
        "state flags (essential, protected, ghost, child, follower, commanded), position, and hostility. " +
        "Much more detailed than GetActorInfo.")]
    public async Task<object> GetNPCDetailedInfo(string refId)
    {
        var data = await _pipe.SendRequestAsync("get_npc_detailed_info", new JsonObject { ["refId"] = refId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Read an NPC's inventory by reference ID. Shows what items they're carrying — " +
        "weapons, armor, potions, misc items with FormIDs, counts, and values. " +
        "Alias for GetInventory with a refId — kept for convenience.")]
    public async Task<object> GetNPCInventory(string refId)
    {
        var data = await _pipe.SendRequestAsync("get_inventory", new JsonObject { ["refId"] = refId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("List all current followers/teammates — NPCs flagged as player teammates. " +
        "Shows name, race, level, class, health, distance, combat state, and essential status.")]
    public async Task<object> GetFollowers()
    {
        var data = await _pipe.SendRequestAsync("get_followers");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Check if an NPC has detected the player. Returns detection level (0-100) and state " +
        "(undetected, lost, suspicious, detected). Use with GetNearbyNPCs to check stealth status.")]
    public async Task<object> GetDetectionLevel(string refId)
    {
        var data = await _pipe.SendRequestAsync("get_detection_level", new JsonObject { ["refId"] = refId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get the reference ID of whatever the player's crosshair is pointing at. " +
        "Returns refId and baseId. Use refId with dot-notation for console commands (e.g., 'refId.kill'). " +
        "Use baseId for commands like setessential. " +
        "Use this when the player says 'that NPC' or 'this object' — it tells you exactly what they're looking at.")]
    public async Task<object> GetCrosshairRef()
    {
        var data = await _pipe.SendRequestAsync("get_crosshair_ref");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("READ-ONLY. What the camera is looking at, statics included (GetCrosshairRef only sees activatable refs). " +
        "Casts the camera ray against every loaded reference within range: the 3D's bounding sphere, then the base " +
        "object's OBND box in the ref's own space. Returns the nearest hits first (refId, baseId, baseType, editorId, " +
        "model, definedIn, lastChangedBy, distance, pos). Bounds, not triangles: read the list, not only hits[0]; a box " +
        "the camera is inside (a room) is marked cameraInside and sorted last. playerFacing beside direction is a sanity check.")]
    public async Task<object> LookAt(int limit = 5, float range = 6000, bool debug = false)
        => DeserializeResponse(await _pipe.SendRequestAsync("look_at", new JsonObject { ["limit"] = limit, ["range"] = range, ["debug"] = debug }));

    [McpServerTool]
    [Description("READ-ONLY. Why does (or doesn't) this apply? Lists every condition on a record with its live value and pass / fail for an " +
        "actor, asked of the game's own evaluator. formId: FormID or EditorID of a spell, enchantment, potion, magic effect, dialogue " +
        "line (INFO) or topic (DIAL: all its lines, and which can be said), package, perk (requirements and entries), quest (dialogue, " +
        "story manager and alias conditions), scene, recipe, idle, message, loading screen or vendor faction. actor: refId or player: " +
        "who the effect lands on, the speaker, the package's or perk's owner. target: the other party (default: the caster is the " +
        "actor; the player is spoken to). failing says in one line what blocks it; a line marked orNext is joined by OR with the next. " +
        "value null = the function gave no answer. random and unknown lines are named, not guessed. failedOnly: only what blocks. " +
        "Use it before calling a spell, line or perk broken. Conditions only: a quest that is not running, a schedule or a script can " +
        "still stop it.")]
    public async Task<object> ExplainConditions(string formId, string actor = "player", string target = "", bool failedOnly = false, int limit = 40)
        => DeserializeResponse(await _pipe.SendRequestAsync("explain_conditions", new JsonObject
        {
            ["formId"] = formId, ["actor"] = actor, ["target"] = target, ["failedOnly"] = failedOnly, ["limit"] = limit
        }));

    [McpServerTool]
    [Description("Aim the camera for a screenshot: puts the free camera (tfc) in front of a reference or point, framed to fit, " +
        "without moving the player. Give refId (or 'player') or point=[x,y,z]. part: whole, head (a portrait at fov 45, from the way " +
        "the face points) or origin. angle: degrees clockwise from the target's own front (90 = its right side, 180 = behind); " +
        "height: units above the aim point; distance: 0 fits the target. When something blocks the view it turns, rises or " +
        "comes closer and says so (movedFor, turnedDeg); exact=true keeps the asked place. view says clear, partly or mostly hidden, with blockedBy. The answer's " +
        "pos, yaw, pitch and fov repeat the same shot: pass them back for before / after pictures. freeze stops time; the HUD " +
        "and the player's body are hidden unless told otherwise. action=read tells where the camera is, action=release gives " +
        "the player's camera back (a load or a save does it too). Refused while riding, in a kill move, or with tfc on already. Aim again after a teleport. Collision decides what blocks: leaves, " +
        "cloth and effects do not count, so look at the picture.")]
    public async Task<object> AimCamera(string? refId = null, float[]? point = null, string part = "whole", float angle = 0,
        float height = 0, float distance = 0, float[]? pos = null, float? yaw = null, float? pitch = null, float? fov = null,
        bool exact = false, bool freeze = false, bool hideHud = true, bool hidePlayer = true, string action = "aim")
    {
        var p = new JsonObject
        {
            ["action"] = action, ["part"] = part, ["angle"] = angle, ["height"] = height, ["distance"] = distance,
            ["exact"] = exact, ["freeze"] = freeze, ["hideHud"] = hideHud, ["hidePlayer"] = hidePlayer
        };
        if (!string.IsNullOrEmpty(refId)) p["refId"] = refId;
        if (point != null) p["point"] = new JsonArray(point.Select(v => (JsonNode)v).ToArray());
        if (pos != null) p["pos"] = new JsonArray(pos.Select(v => (JsonNode)v).ToArray());
        if (yaw != null) p["yaw"] = yaw;
        if (pitch != null) p["pitch"] = pitch;
        if (fov != null) p["fov"] = fov;
        return DeserializeResponse(await _pipe.SendRequestAsync("aim_camera", p));
    }

    [McpServerTool]
    [Description("Kill an actor by reference ID. Removes essential/protected flags first. " +
        "Use GetCrosshairRef or GetNearbyNPCs to get the refId. " +
        "CAUTION: Killing essential NPCs can break quests. Confirm with user first.")]
    public async Task<object> KillActor(string refId)
    {
        var data = await _pipe.SendRequestAsync("kill_actor", new JsonObject
        {
            ["refId"] = refId
        });
        var name = data?["name"]?.GetValue<string>() ?? refId;
        await NotifyInGame($"{name} killed");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Play an idle animation on the player or an NPC via native API (no console commands). " +
        "Pass the idle animation's FormID. Optional refId targets a specific NPC — leave empty for the player. " +
        "Use SearchForms with type='idle' to find animation FormIDs. " +
        "Works with all mod types including ESL-flagged plugins.")]
    public async Task<object> PlayIdle(string idleFormId, string? refId = null)
    {
        var data = await _pipe.SendRequestAsync("play_idle", new JsonObject
        {
            ["idleFormId"] = idleFormId,
            ["refId"] = refId ?? ""
        });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get the currently playing idle animation on the player or an NPC. " +
        "Returns the idle form's ID, editor ID, animation file, and event name. " +
        "Returns null if no idle is playing. Optional refId targets a specific NPC.")]
    public async Task<object> GetCurrentIdle(string? refId = null)
    {
        var data = await _pipe.SendRequestAsync("get_current_idle", new JsonObject
        {
            ["refId"] = refId ?? ""
        });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Stop the currently playing idle animation on the player or an NPC. " +
        "Use this to cancel an animation started by PlayIdle. " +
        "Optional refId targets a specific NPC — leave empty for the player.")]
    public async Task<object> StopIdle(string? refId = null)
    {
        var data = await _pipe.SendRequestAsync("stop_idle", new JsonObject
        {
            ["refId"] = refId ?? ""
        });
        return DeserializeResponse(data);
    }

    // from SkyLink upstream v1.7.0 NPCTools.cs (MIT, jarvann/SkryimMCM). The plugin handler already
    // existed (Durable tier); only the MCP tool was missing.
    [McpServerTool]
    [Description("Move an actor (an NPC or a follower left behind) to the player or to another reference, natively (no console). " +
        "refId: the actor's reference ID (GetNearbyNPCs, GetFollowers). target: 'player' (default) or a reference ID; an unknown " +
        "target is refused, not replaced by the player. For test setup: bring an NPC to a spot.")]
    public async Task<object> MoveActorTo(string refId, string target = "player")
    {
        var data = await _pipe.SendRequestAsync("move_actor_to", new JsonObject { ["actorFormId"] = refId, ["target"] = target });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Place 1-10 copies of a base form (an NPC, a leveled actor list such as a bandit list, an item or object) " +
        "at the player and return each new reference ID (placed[].refId, baseId, name). Unlike the console's placeatme it " +
        "says exactly what it created, so a test can later kill, move or delete precisely those. baseId: hex FormID. " +
        "A leveled NPC or item list (LVLN / LVLI) is rolled first with the engine's own CalculateCurrentFormList, as " +
        "Papyrus PlaceAtMe does: level (default 0 = the player's level) picks the entries, and each placed[] entry carries " +
        "rolledBase, rolledFrom and level; rolls lists every rolled entry with its plugin, and emptyRoll:true means the " +
        "list rolled nothing (chance-none or no entry at that level). A templated NPC still resolves its template on load.")]
    public async Task<object> PlaceAtPlayer(string baseId, int count = 1, int level = 0)
    {
        var data = await _pipe.SendRequestAsync("place_at_player",
            new JsonObject { ["baseId"] = baseId, ["count"] = count, ["level"] = level });
        return DeserializeResponse(data);
    }
}
