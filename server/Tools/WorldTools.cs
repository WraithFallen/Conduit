using System.ComponentModel;
using System.Text.Json;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP Tools for world interaction — weather, cell info, objects, locks, containers, map, teleport, god mode, stats
/// </summary>
[McpServerToolType]
public class WorldTools : ToolBase
{
    public WorldTools(IPipeClient pipe) : base(pipe) { }

    // ---- native reference control and finders ----
    [McpServerTool]
    [Description("READ-ONLY. One reference's state: disabled, deleted, base object + its type and defining plugins, the " +
        "ref's own plugins, parent cell (EditorID, interior) and position. Replaces console GetBaseObject (Papyrus only) " +
        "and prid + getdisabled. refId is the runtime hex FormID (get_nearby_npcs / get_nearby_objects).")]
    public async Task<object> GetRefState(string refId)
        => DeserializeResponse(await _pipe.SendRequestAsync("get_ref_state", new JsonObject { ["refId"] = refId }));

    [McpServerTool]
    [Description("Disable a reference natively (TESObjectREFR::Disable). Console `prid X` + `disable` does nothing " +
        "through Conduit. Refuses the player and an already-disabled ref. On an ACTOR it clears the AI process and can " +
        "dispel actor / worn / alias effects, which enable_ref does NOT restore; an actor filling quest aliases is " +
        "refused unless force=true. Returns the ref's state after the call.")]
    public async Task<object> DisableRef(string refId, bool force = false)
        => DeserializeResponse(await _pipe.SendRequestAsync("disable_ref", new JsonObject { ["refId"] = refId, ["force"] = force }));

    [McpServerTool]
    [Description("Enable a disabled reference natively. Refuses an already-enabled or deleted ref, and an actor " +
        "filling quest aliases unless force=true. Does not restore an actor's previous AI package, combat state or " +
        "effects. Returns the ref's state after the call.")]
    public async Task<object> EnableRef(string refId, bool force = false)
        => DeserializeResponse(await _pipe.SendRequestAsync("enable_ref", new JsonObject { ["refId"] = refId, ["force"] = force }));

    [McpServerTool]
    [Description("Disable a RUNTIME reference (FF id, e.g. one made with placeatme) and queue the engine's own " +
        "ObjectReference.Delete. Refuses plugin-placed refs (use disable_ref), an already-deleted ref and the player. " +
        "The deleted flag lands a moment later: confirm with get_ref_state.")]
    public async Task<object> DeleteRef(string refId)
        => DeserializeResponse(await _pipe.SendRequestAsync("delete_ref", new JsonObject { ["refId"] = refId }));

    [McpServerTool]
    [Description("READ-ONLY. Find cells by words in their EditorID or name (all words must match, any case), e.g. " +
        "'karstaag castle' or 'dawnguard'. Returns editorId, name, formId, interior, and a ready 'teleport' argument. " +
        "Use this instead of guessing cell EditorIDs: a wrong one makes teleport a silent no-op.")]
    public async Task<object> FindCell(string query, int limit = 25)
        => DeserializeResponse(await _pipe.SendRequestAsync("find_cell", new JsonObject { ["query"] = query, ["limit"] = limit }));

    [McpServerTool]
    [Description("Move the player beside an NPC. query = an actor refId, an NPC base FormID (hex), or the NPC's exact " +
        "name. Resolves the placed reference itself (prefers an enabled, plugin-placed ref) and lists up to 10 " +
        "candidates. The move is QUEUED (applied on a later frame; moveQueued, not arrival): confirm with " +
        "get_player_info. CAUTION: like teleport, only in a safe state (no combat / dialogue / scene).")]
    public async Task<object> MoveToNpc(string query)
        => DeserializeResponse(await _pipe.SendRequestAsync("move_to_npc", new JsonObject { ["query"] = query }));

    [McpServerTool]
    [Description("READ-ONLY. Current god mode, the collision state Conduit has set per ref, and the fAudioMasterVolume " +
        "setting, so a change made by a toggle or set_volume can be restored exactly. Immortal mode has no getter " +
        "(toggle_immortal_mode reports what console tim printed).")]
    public async Task<object> GetToggleState()
        => DeserializeResponse(await _pipe.SendRequestAsync("get_toggle_state"));

    [McpServerTool]
    [Description("Get the current weather conditions.")]
    public async Task<object> GetWeather()
    {
        var data = await _pipe.SendRequestAsync("get_weather");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("List all available weather types with FormIDs, editor IDs, categories (clear, snow, rain, storm, fog, cloudy, ash), " +
        "and which mod they come from. Use the FormID or editor ID with SetWeather to change the weather.")]
    public async Task<object> ListWeathers(int page = 1, int pageSize = 50)
    {
        var data = await _pipe.SendRequestAsync("list_weathers");
        return PageResponse(data, "weathers", page, pageSize);
    }

    [McpServerTool]
    [Description("Change the weather. Pass a weather FormID or a search term like 'snow', 'rain', 'clear', 'storm', 'fog'. " +
        "The weather transitions naturally over a few seconds.")]
    public async Task<object> SetWeather(string weather)
    {
        var data = await _pipe.SendRequestAsync("set_weather", new JsonObject { ["weather"] = weather });
        var name = data?["weather"]?.GetValue<string>() ?? weather;
        await NotifyInGame($"Weather: {name}");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get detailed info about the player's current cell/location including interior/exterior status, " +
        "worldspace, exact coordinates, and facing angle.")]
    public async Task<object> GetCellInfo()
    {
        var data = await _pipe.SendRequestAsync("get_cell_info");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Find nearby objects like containers, doors, furniture, crafting stations, activators, and flora. " +
        "Filter by type: 'all', 'container', 'chest', 'door', 'furniture', 'crafting', 'activator', 'flora', 'light'. " +
        "Returns refId, name, type, distance, and locked status. Use this for 'what's nearby?' or 'find a forge'.")]
    public async Task<object> GetNearbyObjects(float radius = 2048, string type = "all", int page = 1, int pageSize = 50)
    {
        var data = await _pipe.SendRequestAsync("get_nearby_objects", new JsonObject
        {
            ["radius"] = radius,
            ["type"] = type
        });
        return PageResponse(data, "objects", page, pageSize);
    }

    [McpServerTool]
    [Description("Unlock a locked door or container by reference ID. Use GetNearbyObjects or GetCrosshairRef to find the refId.")]
    public async Task<object> UnlockDoor(string refId)
    {
        var data = await _pipe.SendRequestAsync("unlock_door", new JsonObject { ["refId"] = refId });
        await NotifyInGame("Unlocked");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Lock a door or container by reference ID. lockLevel: 1=novice, 25=apprentice, 50=adept, 75=expert, 100=master, 255=requires key.")]
    public async Task<object> LockDoor(string refId, int lockLevel = 50)
    {
        var data = await _pipe.SendRequestAsync("lock_door", new JsonObject { ["refId"] = refId, ["lockLevel"] = lockLevel });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Read the inventory of a container by reference ID. Use GetNearbyObjects to find containers, then pass the refId. " +
        "Shows all items with name, FormID, count, weight, and value. Also shows locked status.")]
    public async Task<object> GetContainerInventory(string refId)
    {
        var data = await _pipe.SendRequestAsync("get_container_inventory", new JsonObject { ["refId"] = refId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Discover all map markers on the map. Uses tmm 1 console command. " +
        "CAUTION: This reveals every location on the map and cannot be undone without reloading a save.")]
    public async Task<object> DiscoverAllMapMarkers()
    {
        var data = await _pipe.SendRequestAsync("discover_all_map_markers");
        await NotifyInGame("All map markers discovered");
        return DeserializeResponse(data);
    }

    private static double[]? ReadPos(System.Text.Json.Nodes.JsonNode? info)
    {
        try
        {
            var x = info?["posX"]?.GetValue<double>(); var y = info?["posY"]?.GetValue<double>(); var z = info?["posZ"]?.GetValue<double>();
            return x is null || y is null || z is null ? null : new[] { x.Value, y.Value, z.Value };
        }
        catch (Exception) { return null; }
    }

    [McpServerTool]
    [Description("Teleport the player: 'back' returns to the spot marked before the last Teleport; otherwise a cell " +
        "EditorID (coc), else the map marker whose name contains every word " +
        "(e.g. 'dragonbridge', 'riverwood'). Returns the method used, or an error when neither matches (then use " +
        "find_cell). CAUTION: never during combat, scripted scenes or dialogue. After the move it waits up to 20 s for " +
        "the new cell and lists followers left behind (followersLeftBehind; MoveActorTo brings each one).")]
    public async Task<object> Teleport(string location)
    {
        // this always answered success, even when coc silently did nothing
        var cellId = SkyrimOffsets.GetLocationCellId(location) ?? location;
        // SkyLink upstream BUG-072 (MIT): followers don't always come along, and once the player is far away
        // they aren't found at all, so compare with the followers she had before the move.
        var followersBefore = await FollowerDistances();
        string? fromCell = null;
        double[]? fromPos = null;
        try
        {
            var start = await _pipe.SendRequestAsync("get_cell_info");
            fromCell = start?["formId"]?.ToString();
            fromPos = ReadPos(start);
        }
        catch (ModelContextProtocol.McpException) { }
        // the move's own request can time out on the game-thread queue while the coc
        // still runs (the loading screen starts inside it), so a timeout here is "may have started", not a failure:
        // keep waiting for the cell to change and let that decide.
        JsonObject reply;
        var goingBack = string.Equals(location.Trim(), "back", StringComparison.OrdinalIgnoreCase);
        try
        {
            if (goingBack)
            {
                // SkyLink upstream BUG-072 (MIT): return to the spot marked before the last move. The plugin owns the one
                // marker (placed, replaced and deleted there; forgotten on every load), so nothing is stored here
                var back = await _pipe.SendRequestAsync("teleport_back", new JsonObject { ["move"] = true });
                if (back is not JsonObject b) return DeserializeResponse(back);
                reply = b;
                cellId = "";   // no destination EditorID: arrival is a change of cell or of position
            }
            else
            {
                var data = await _pipe.SendRequestAsync("teleport", new JsonObject { ["cellId"] = cellId });
                if (data is not JsonObject r) return DeserializeResponse(data);
                reply = r;
                if (!string.IsNullOrEmpty(reply["markerId"]?.ToString())) reply["backAvailable"] = true;
            }
        }
        catch (ModelContextProtocol.McpException ex) when (ex.Message.Contains("timed out", StringComparison.OrdinalIgnoreCase))
        {
            reply = new JsonObject
            {
                ["location"] = location,
                ["startTimedOut"] = true,
                ["startNote"] = "The move request timed out while the game was busy (usually the loading screen it started); " +
                                "arrival below says whether it happened.",
            };
        }

        // Wait out the loading screen (the game thread does not answer during it) for the cell to change.
        // a real 20 s deadline, not a count of sleeps (each failed read can itself take seconds).
        // after a timed-out start, a cell change only counts when the origin was known, or the new cell
        // is the requested one; an unknown origin would let the unchanged cell pass as "arrived".
        var startTimedOut = reply["startTimedOut"]?.GetValue<bool>() == true;
        string? arrivedCell = null;
        bool? destinationMatched = null;
        var clock = System.Diagnostics.Stopwatch.StartNew();
        while (clock.ElapsedMilliseconds < 20000 && arrivedCell is null)
        {
            await Task.Delay(750);
            try
            {
                var info = await _pipe.SendRequestAsync("get_cell_info");
                var cell = info?["formId"]?.ToString();
                var eid = info?["editorId"]?.ToString();
                var matches = eid != null && cellId.Length > 0 && string.Equals(eid, cellId, StringComparison.OrdinalIgnoreCase);
                if (cell == null) continue;
                // a same-cell move (back, a map marker) changes the position, not the cell
                var pos = ReadPos(info);
                var moved = fromPos != null && pos != null &&
                            Math.Sqrt(Math.Pow(pos[0] - fromPos[0], 2) + Math.Pow(pos[1] - fromPos[1], 2) + Math.Pow(pos[2] - fromPos[2], 2)) > 300;
                if (matches || (fromCell != null && cell != fromCell) || (goingBack && moved))
                {
                    arrivedCell = cell;
                    // a different cell that is not the requested one is an arrival, but not a verified one
                    destinationMatched = matches ? true : (cellId.Length > 0 ? false : null);
                }
                else if (fromCell == null && !startTimedOut && !goingBack) { arrivedCell = cell; }   // start confirmed
            }
            catch (ModelContextProtocol.McpException) { /* still loading */ }
        }
        reply["arrived"] = arrivedCell != null;
        if (destinationMatched == true) reply["destinationVerified"] = true;
        else if (destinationMatched == false || (arrivedCell != null && startTimedOut)) reply["destinationVerified"] = false;
        if (arrivedCell == null)
        {
            reply["arrivalNote"] = fromCell == null && startTimedOut
                ? "The move request timed out and the starting cell was unknown, so a cell change could not be judged. Check with GetCellInfo."
                : "The cell hadn't changed after 20 s (a long load, or the same cell). Check with GetCellInfo.";
            return DeserializeResponse(reply);
        }

        if (followersBefore.Count > 0)
        {
            await Task.Delay(1500);  // followers that do come along arrive just after the player
            var now = await FollowerDistances();
            // Followers often aren't found at the moment of arrival; a second look a few seconds later usually finds them.
            if (followersBefore.Keys.Any(id => !now.ContainsKey(id)))
            {
                await Task.Delay(3000);
                now = await FollowerDistances();
            }
            var left = new JsonArray();
            foreach (var (id, f) in followersBefore)
                if (!now.TryGetValue(id, out var n) || n.distance > 3000)
                    left.Add(new JsonObject { ["name"] = f.name, ["refId"] = id,
                        ["distance"] = now.ContainsKey(id) ? Math.Round(n.distance).ToString() : "not found nearby" });
            if (left.Count > 0)
            {
                reply["followersLeftBehind"] = left;
                reply["followersNote"] = "MoveActorTo(refId) brings a follower to the player. Whether followers travel depends " +
                                         "on how long the player stays; they may still catch up.";
            }
        }
        return DeserializeResponse(reply);
    }

    // Followers found by the plugin (loaded actors only), by reference ID, with name and distance to the player.
    private async Task<Dictionary<string, (string name, double distance)>> FollowerDistances()
    {
        var map = new Dictionary<string, (string, double)>();
        try
        {
            var followers = await _pipe.SendRequestAsync("get_followers");
            foreach (var f in (followers?["followers"] as JsonArray ?? new JsonArray()).OfType<JsonObject>())
                if (f["refId"]?.ToString() is string id)
                    map[id] = (f["name"]?.ToString() ?? id, f["distance"] is JsonValue v && v.TryGetValue<double>(out var d) ? d : 0);
        }
        catch (ModelContextProtocol.McpException) { }
        return map;
    }

    // ---- finders and diagnostics ----
    [McpServerTool]
    [Description("READ-ONLY. Search EVERY EditorID the engine keeps by words (all must match, any case), optionally one " +
        "record type ('REFR', 'STAT', 'NPC_', 'CELL', ...). Finds placed references and map markers by EditorID, which " +
        "lookup_form (exact only) cannot.")]
    public async Task<object> FindForms(string query, string? type = null, int limit = 25)
        => DeserializeResponse(await _pipe.SendRequestAsync("find_forms",
            new JsonObject { ["query"] = query, ["type"] = type ?? "", ["limit"] = limit }));

    [McpServerTool]
    [Description("READ-ONLY. The engine's own answer to whether assets exist, through MO2's VFS and every loaded BSA. " +
        "paths: JSON array of Data-relative paths, e.g. [\"meshes\\\\clutter\\\\x.nif\"]. Use it to confirm an offline " +
        "missing-asset finding in game.")]
    public async Task<object> AssetExists(string paths)
        => DeserializeResponse(await _pipe.SendRequestAsync("asset_exists",
            new JsonObject { ["paths"] = JsonNode.Parse(paths) }));

    [McpServerTool]
    [Description("READ-ONLY. Every model path the loaded game shows (lowercase, backslashes, under meshes\\), each with " +
        "how many things show it. Covers loaded references' models (a model swap first, else the base; an armor's " +
        "world model) and actor biped slots (armor addons, weapons; the player's first-person slots only in first " +
        "person); NOT art objects, effect shaders, preloads, particles, grass, LOD, facegen or destruction-stage " +
        "models. filter: substring, case-insensitive. Use it to confirm which " +
        "copy of a mesh is actually on screen, or that a fixed mesh is loaded at all.")]
    public async Task<object> GetLoadedModels(string filter = "", int limit = 200)
        => DeserializeResponse(await _pipe.SendRequestAsync("get_loaded_models",
            new JsonObject { ["filter"] = filter, ["limit"] = limit }));

    [McpServerTool]
    [Description("READ-ONLY. Which forms own a model the loaded game shows at this path (a reference's base, an armor " +
        "addon, a weapon or its first-person static), and the references showing it. path: as get_loaded_models spells " +
        "it, Data-relative (data\\meshes\\...), or relative to meshes\\. Same coverage as get_loaded_models: an empty " +
        "result means none of THOSE sources shows it, not that nothing does.")]
    public async Task<object> GetLoadedModelForms(string path, int limit = 50)
        => DeserializeResponse(await _pipe.SendRequestAsync("get_loaded_model_forms",
            new JsonObject { ["path"] = path, ["limit"] = limit }));

    [McpServerTool]
    [Description("READ-ONLY. Which nearby containers hold an item (hex FormID), with counts and lock state, in one call.")]
    public async Task<object> FindItemInContainers(string item, float radius = 4096, int limit = 25)
        => DeserializeResponse(await _pipe.SendRequestAsync("find_item_in_containers",
            new JsonObject { ["item"] = item, ["radius"] = radius, ["limit"] = limit }));

    [McpServerTool]
    [Description("READ-ONLY. An actor's AI state: AI enabled, in combat, current package (id + EditorID), whether it has " +
        "an AI process, and the named animation-graph variables (JSON array of names, e.g. [\"IsSneaking\",\"iState\"]; " +
        "null = not on its graph).")]
    public async Task<object> GetNpcAiState(string refId, string? graphVariables = null)
        => DeserializeResponse(await _pipe.SendRequestAsync("get_npc_ai_state", new JsonObject
        {
            ["refId"] = refId,
            ["graphVariables"] = string.IsNullOrEmpty(graphVariables) ? new JsonArray() : JsonNode.Parse(graphVariables)
        }));

    [McpServerTool]
    [Description("READ-ONLY. Active magic effects on ANY actor (refId; empty = player): effect, applying spell / " +
        "enchantment and the plugins that define each, source object and caster. Optional filter = one MGEF or spell id.")]
    public async Task<object> GetActorEffects(string? refId = null, string? filter = null)
        => DeserializeResponse(await _pipe.SendRequestAsync("get_actor_effects",
            new JsonObject { ["refId"] = refId ?? "", ["filter"] = filter ?? "" }));

    [McpServerTool]
    [Description("READ-ONLY. Batched lookup_form: a JSON array of selectors, each {\"formId\":..} or {\"editorId\":..} or " +
        "{\"plugin\":..,\"localId\":..}. Returns one result (or error) per item, in order. One call instead of N.")]
    public async Task<object> LookupForms(string queries)
    {
        var results = new JsonArray();
        if (JsonNode.Parse(queries) is not JsonArray arr) return new { error = "queries must be a JSON array" };
        foreach (var q in arr.Take(50))
        {
            // the pipe returns a node that still belongs to its response object;
            // adding it as-is threw "The node already has a parent" . Clone it into this array.
            try { results.Add((await _pipe.SendRequestAsync("lookup_form", q?.DeepClone() as JsonObject))?.DeepClone()); }
            catch (Exception ex) { results.Add(new JsonObject { ["query"] = q?.DeepClone(), ["error"] = ex.Message }); }
        }
        return DeserializeResponse(new JsonObject { ["results"] = results, ["count"] = results.Count });
    }

    [McpServerTool]
    [Description("READ-ONLY. One quest in one call: current stage, executed / waiting stages, objectives AND aliases " +
        "(each resolved to its reference). Replaces get_quest_stages + read_quest_variables + get_quest_aliases.")]
    public async Task<object> GetQuestSnapshot(string formId)
    {
        var stages = await _pipe.SendRequestAsync("get_quest_stages", new JsonObject { ["formId"] = formId });
        JsonNode? aliases;
        try { aliases = await _pipe.SendRequestAsync("get_quest_aliases", new JsonObject { ["formId"] = formId }); }
        catch (Exception ex) { aliases = new JsonObject { ["error"] = ex.Message }; }
        return DeserializeResponse(new JsonObject { ["stages"] = stages?.DeepClone(), ["aliases"] = aliases?.DeepClone() });
    }

    [McpServerTool]
    [Description("Toggle collision for the player or a specific actor/object. Uses direct engine API. " +
        "Pass refId to toggle collision on a specific target, or leave empty for the player. " +
        "CAUTION: Disabling collision can cause the target to fall through the world. " +
        "Remind the user to save before using and to re-enable collision when done.")]
    public async Task<object> ToggleCollision(string? refId = null)
    {
        var parms = new JsonObject();
        if (!string.IsNullOrEmpty(refId)) parms["refId"] = refId;
        var data = await _pipe.SendRequestAsync("toggle_collision", parms);
        var enabled = data?["collisionEnabled"]?.GetValue<bool>() ?? true;
        var target = data?["target"]?.GetValue<string>() ?? "Player";
        var msg = enabled ? $"Collision On ({target})" : $"No Clip ({target})";
        await NotifyInGame(msg);
        return new { success = true, collisionEnabled = enabled, target, message = msg };
    }

    [McpServerTool]
    [Description("Set player's health to a specific value")]
    public async Task<object> SetHealth(float value)
    {
        await _pipe.SendRequestAsync("set_actor_value", new JsonObject
        {
            ["attribute"] = "health",
            ["value"] = value
        });
        await NotifyInGame($"Health set to {value}");
        return new { success = true, message = $"Set health to {value}" };
    }

    [McpServerTool]
    [Description("Set player's magicka to a specific value")]
    public async Task<object> SetMagicka(float value)
    {
        await _pipe.SendRequestAsync("set_actor_value", new JsonObject
        {
            ["attribute"] = "magicka",
            ["value"] = value
        });
        await NotifyInGame($"Magicka set to {value}");
        return new { success = true, message = $"Set magicka to {value}" };
    }

    [McpServerTool]
    [Description("Set player's stamina to a specific value")]
    public async Task<object> SetStamina(float value)
    {
        await _pipe.SendRequestAsync("set_actor_value", new JsonObject
        {
            ["attribute"] = "stamina",
            ["value"] = value
        });
        await NotifyInGame($"Stamina set to {value}");
        return new { success = true, message = $"Set stamina to {value}" };
    }

    [McpServerTool]
    [Description("Find nearby merchants/vendors within a given radius. Returns their name, merchant faction, " +
        "distance, and refId for use with GetMerchantInventory.")]
    public async Task<object> GetNearbyMerchants(float radius = 4096)
    {
        var data = await _pipe.SendRequestAsync("get_nearby_merchants", new JsonObject { ["radius"] = radius });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Read a merchant's inventory — what they have for sale. Pass the refId from GetNearbyMerchants. " +
        "Shows items with name, FormID, count, value, weight, and type.")]
    public async Task<object> GetMerchantInventory(string refId)
    {
        var data = await _pipe.SendRequestAsync("get_merchant_inventory", new JsonObject { ["refId"] = refId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get all active bounties across all holds/factions. Shows which factions have bounties on the player and how much.")]
    public async Task<object> GetBounties()
    {
        var data = await _pipe.SendRequestAsync("get_bounties");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Clear the player's bounty with a specific faction. Pass the factionFormId from GetBounties. " +
        "CAUTION: This removes the bounty without paying — guards will still be hostile until you leave and return.")]
    public async Task<object> ClearBounty(string factionFormId)
    {
        var data = await _pipe.SendRequestAsync("clear_bounty", new JsonObject { ["factionFormId"] = factionFormId });
        await NotifyInGame("Bounty cleared");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Scan nearby containers for valuable loot. Finds all containers within radius, " +
        "reads their inventories, and returns items sorted by value. " +
        "Shows container name, distance, locked status, and top items by value.")]
    public async Task<object> ScanLoot(float radius = 2048, int minValue = 10)
    {
        // Step 1: find nearby containers
        var objectsData = await _pipe.SendRequestAsync("get_nearby_objects", new JsonObject
        {
            ["radius"] = radius,
            ["type"] = "container"
        });

        var objects = objectsData?["objects"]?.AsArray();
        if (objects == null || objects.Count == 0)
            return new { containers = Array.Empty<object>(), message = "No containers nearby" };

        var results = new List<object>();

        // Step 2: read each container's inventory
        foreach (var obj in objects)
        {
            var refId = obj?["refId"]?.GetValue<string>();
            if (string.IsNullOrEmpty(refId)) continue;

            try
            {
                var invData = await _pipe.SendRequestAsync("get_container_inventory", new JsonObject
                {
                    ["refId"] = refId
                });

                var items = invData?["items"]?.AsArray();
                if (items == null || items.Count == 0) continue;

                // Filter and sort by value
                var valuableItems = items
                    .Where(i => (i?["value"]?.GetValue<int>() ?? 0) >= minValue)
                    .OrderByDescending(i => i?["value"]?.GetValue<int>() ?? 0)
                    .Take(10)
                    .Select(i => new
                    {
                        name = i?["name"]?.GetValue<string>() ?? "",
                        value = i?["value"]?.GetValue<int>() ?? 0,
                        count = i?["count"]?.GetValue<int>() ?? 0,
                        formId = i?["formId"]?.GetValue<string>() ?? ""
                    })
                    .ToList();

                if (valuableItems.Count == 0) continue;

                var totalValue = valuableItems.Sum(i => i.value * i.count);

                results.Add(new
                {
                    container = obj?["name"]?.GetValue<string>() ?? "Unknown",
                    refId,
                    distance = obj?["distance"]?.GetValue<float>() ?? 0,
                    isLocked = obj?["isLocked"]?.GetValue<bool>() ?? false,
                    totalValue,
                    topItems = valuableItems
                });
            }
            catch { continue; }
        }

        // Sort containers by total value
        var sorted = results.OrderByDescending(r => ((dynamic)r).totalValue).ToList();

        return new { containers = sorted, count = sorted.Count };
    }
}
