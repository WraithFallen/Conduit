using System.ComponentModel;
using System.Text.Json;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP tools: exact editor-ID lookup and paged active-quest listing (GetScriptsOnRef lives in PapyrusTools).
/// </summary>
[McpServerToolType]
public class AdditionalTools2 : ToolBase
{
    public AdditionalTools2(IPipeClient pipe) : base(pipe) { }

    [McpServerTool(Name = "get_form_by_editor_id")]
    [Description("Look up a form by exact editor ID — equivalent to 'help X 4' in the console. Returns formId, " +
        "editorId, name, type, and source plugin. If no exact match exists, returns the closest prefix match " +
        "with matchType='prefix'. Use SearchForms for fuzzy name searches across all form types.")]
    public async Task<object> GetFormByEditorId(string editorId)
    {
        // Exact engine lookup first (any record type). The old path only scanned search_forms'
        // fixed type list AND read a "forms" key the plugin never sends ("results"), so it threw on every call.
        var exact = await _pipe.SendRequestAsync("lookup_form", new JsonObject { ["editorId"] = editorId });
        if (exact?["found"]?.GetValue<bool>() == true)
            return DeserializeResponse(exact);

        var data = await _pipe.SendRequestAsync("search_forms", new JsonObject
        {
            ["query"] = editorId,
            ["type"] = "all",
            ["maxResults"] = 10
        });

        var forms = (data?["results"] ?? data?["forms"])?.AsArray();
        if (forms != null)
        {
            foreach (var form in forms)
            {
                var candidate = form?["editorId"]?.GetValue<string>();
                if (candidate != null && string.Equals(candidate, editorId, StringComparison.OrdinalIgnoreCase))
                {
                    return DeserializeResponse(form);
                }
            }

            if (forms.Count > 0)
            {
                return new
                {
                    matchType = "prefix",
                    note = $"No exact match for '{editorId}'; returning closest result",
                    form = JsonSerializer.Deserialize<JsonElement>(forms[0]?.ToJsonString() ?? "{}")
                };
            }
        }

        throw new InvalidOperationException("No form found for editor ID: " + editorId);
    }

    [McpServerTool(Name = "lookup_form")]
    [Description("RAW form lookup that bypasses Conduit's merge translation (resolve_merged_form is the translated one). " +
        "Give ONE of: exact editorId; runtime formId (hex); or plugin + localId (hex). Returns type, editorId, name, " +
        "deleted, and EVERY file that defines or overrides the form (origin first, winner last), so it proves which " +
        "plugin a record really loads from after merges and ports. plugin + localId also reports pluginLoaded / " +
        "pluginInstalled, so a retired plugin shows as not loaded. Works for every record type (STAT, REFR, ...). " +
        "Editor IDs resolve only where the engine keeps them (powerofthree's Tweaks caches all types); a miss returns " +
        "editorIdMapSize so 'not cached' and 'absent' can be told apart.")]
    public async Task<object> LookupForm(string? editorId = null, string? formId = null, string? plugin = null, string? localId = null)
    {
        if (string.IsNullOrWhiteSpace(editorId) && string.IsNullOrWhiteSpace(formId) &&
            (string.IsNullOrWhiteSpace(plugin) || string.IsNullOrWhiteSpace(localId)))
            throw new ArgumentException("Give editorId, formId, or plugin + localId");

        var data = await _pipe.SendRequestAsync("lookup_form", new JsonObject
        {
            ["editorId"] = editorId ?? "",
            ["formId"] = formId ?? "",
            ["plugin"] = plugin ?? "",
            ["localId"] = localId ?? ""
        });
        return DeserializeResponse(data);
    }

    [McpServerTool(Name = "get_all_active_quests")]
    [Description("List all active quests with paging. Returns formId, name, current stage, running/completed " +
        "status per quest. page=0 returns count summary only. Prefer this over GetQuestInfo in heavily modded " +
        "installs — GetQuestInfo returns everything unpaged.")]
    public async Task<object> GetAllActiveQuests(int page = 1, int pageSize = 50)
    {
        return PageResponse(await _pipe.SendRequestAsync("get_quest_info"), "quests", page, pageSize);
    }
}
