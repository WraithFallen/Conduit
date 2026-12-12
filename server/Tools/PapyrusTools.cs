using System.ComponentModel;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP Tools for Papyrus VM interaction — discover and call any Papyrus function from any installed mod
/// </summary>
[McpServerToolType]
public class PapyrusTools : ToolBase
{
    public PapyrusTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool]
    [Description("Get the full Papyrus function catalog — all native functions from all installed mods. " +
        "Scans .psc source files on first call (takes 2-3 seconds), caches for subsequent calls. " +
        "Returns scripts organized with function names, parameter types, return types, and global flags. " +
        "Use this to discover what functions are available from installed mods.")]
    public async Task<object> GetPapyrusCatalog()
    {
        var data = await _pipe.SendRequestAsync("get_papyrus_catalog");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get all Papyrus scripts currently attached to a reference at runtime. " +
        "Walks the Papyrus VM's live object table — shows what script classes are actually bound and running on the ref. " +
        "Pass refId as a hex FormID (e.g. '14' for player) or 'player'. " +
        "Omit refId to query the player. Returns an array of script class names.")]
    public async Task<object> GetScriptsOnRef(string? refId = null)
    {
        var effectiveRefId = string.IsNullOrEmpty(refId) ? "player" : refId;
        var data = await _pipe.SendRequestAsync("get_scripts_on_ref", new JsonObject { ["refId"] = effectiveRefId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("READ-ONLY. Pending Papyrus timers for a reference: every RegisterForUpdate / RegisterForSingleUpdate / " +
        "RegisterForUpdateGameTime / RegisterForSingleUpdateGameTime still queued in the VM (repeat vs single, interval, " +
        "time remaining), queued OnGainLOS/OnLostLOS checks, and whether it is registered for Sleep / TrackedStats / an " +
        "inventory event filter. An EMPTY 'updates' list for a script that should be ticking means its update chain died. " +
        "Pass refId as hex FormID, 'player', or 'all' to list every pending timer in the VM. " +
        "Does NOT cover SKSE registrations (key/menu/mod events) or animation events.")]
    public async Task<object> GetScriptTimers(string? refId = null)
    {
        var effectiveRefId = string.IsNullOrEmpty(refId) ? "player" : refId;
        var data = await _pipe.SendRequestAsync("get_script_timers", new JsonObject { ["refId"] = effectiveRefId });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Force rescan of Papyrus source files. Use after installing new mods to update the catalog.")]
    public async Task<object> ScanPapyrusSources()
    {
        var data = await _pipe.SendRequestAsync("scan_papyrus_sources");
        await NotifyInGame("Papyrus catalog updated");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Get all available functions for a specific Papyrus script class (e.g., 'ConsoleUtil', 'PapyrusUtil', 'JArray'). " +
        "Shows function names, parameter types, return types. Use GetPapyrusCatalog first to see available script classes.")]
    public async Task<object> GetScriptFunctions(string className)
    {
        var data = await _pipe.SendRequestAsync("get_script_functions", new JsonObject { ["className"] = className });
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Call any Papyrus function from any installed mod via the Papyrus VM. " +
        "Pass className (script class), functionName, and args (JSON array of values). " +
        "Supports string, int, float, bool arguments. Returns the function's return value. " +
        "WORKFLOW: Use GetScriptFunctions(className) first to see available functions and parameter types. " +
        "KEY PLUGINS AVAILABLE: " +
        "ConsoleUtil (6 funcs): ExecuteCommand, ReadMessage, GetVersion, SetSelectedReference. " +
        "PapyrusUtil (21 funcs): MorphManager for face/body morphs, array utilities, file I/O. " +
        "StorageUtil (171 funcs): Persistent key-value storage per form — SetIntValue, GetStringValue, etc. " +
        "JsonUtil (123 funcs): Read/write JSON files — Load, Save, SetStringValue, GetIntValue. " +
        "JContainers (431 funcs): Advanced data structures — JArray, JMap, JValue, JDB for persistent databases. " +
        "Experience (13 funcs): AddExperience, GetSkillCap, ShowNotification for XP-based leveling. " +
        "OActor (40 funcs): PlayExpression, Undress/Redress, EquipObject for character interaction. " +
        "IED (112 funcs): Equipment display management — show weapons/shields on character model. " +
        "DbSkseFunctions (159 funcs): Extended utilities — clipboard, save management, form queries. " +
        "Input (8 funcs): IsKeyPressed, TapKey, HoldKey for input simulation. " +
        "Camera (6 funcs): GetCameraState, SetWorldFieldOfView for camera control. " +
        "EXAMPLES: " +
        "Get ConsoleUtil version: className='ConsoleUtil', functionName='GetVersion', args=[] " +
        "Execute console command: className='ConsoleUtil', functionName='ExecuteCommand', args=['tgm'] " +
        "Add experience: className='Experience', functionName='AddExperience', args=[100, true] " +
        "FORM ARGUMENTS: write a Form / ObjectReference / Actor argument as {\"form\":\"<hex FormID>\"}; it " +
        "is packed as its most derived type. MEMBER CALLS: pass args as {\"self\":\"<hex>\",\"args\":[...]} to call a " +
        "member function on that form, e.g. className='ObjectReference', functionName='Disable', args='{\"self\":\"FF0055B2\",\"args\":[false]}'. " +
        "LATENT FUNCTIONS: add \"noWait\":true to the args object to return as soon as the call is " +
        "dispatched, then poll state yourself; e.g. walk an actor to a ref: className='Actor', " +
        "functionName='PathToReference', args='{\"self\":\"<actor ref>\",\"args\":[{\"form\":\"<target ref>\"},1.0],\"noWait\":true}', " +
        "then get_ref_state on the actor. Without it a latent call times out after 5 s.")]
    public async Task<object> CallPapyrusFunction(string className, string functionName, string? args = null)
    {
        var parms = new JsonObject
        {
            ["className"] = className,
            ["functionName"] = functionName
        };

        if (!string.IsNullOrEmpty(args))
        {
            try
            {
                parms["args"] = JsonNode.Parse(args);
            }
            catch
            {
                // Treat as single string argument
                var arr = new JsonArray();
                arr.Add(args);
                parms["args"] = arr;
            }
        }
        else
        {
            parms["args"] = new JsonArray();
        }

        // Vahlok Game.GetFormFromFile(id, "Old.esp") for a merged / ported plugin finds nothing; translate
        // the (id, plugin) pair to what loads now
        object? translated = null;
        if (functionName.Equals("GetFormFromFile", StringComparison.OrdinalIgnoreCase) &&
            parms["args"] is JsonArray a && a.Count == 2 && a[1] is JsonValue pv && pv.TryGetValue<string>(out var pl))
        {
            // only a non-negative JSON INTEGER is a FormID here (Papyrus packs a JSON string as a
            // string, which GetFormFromFile cannot take); anything else is forwarded untouched
            uint fid = 0;
            var ok = a[0] is JsonValue iv && (iv.TryGetValue<uint>(out fid) ||
                     (iv.TryGetValue<long>(out var sl) && sl >= 0 && sl <= uint.MaxValue && (fid = (uint)sl) == fid));
            var t = ok ? MergeMap.Translate(pl, fid) : null;
            if (t is not null)
            {
                parms["args"] = new JsonArray((int)t.Value.id, t.Value.plugin);
                translated = new { from = $"{fid & 0xFFFFFF:X6}:{pl}", to = $"{t.Value.id:X6}:{t.Value.plugin}" };
            }
        }
        var data = await _pipe.SendRequestAsync("call_papyrus_function", parms);
        return translated is null ? DeserializeResponse(data) : new { merge_translated = translated, result = DeserializeResponse(data) };
    }
}
