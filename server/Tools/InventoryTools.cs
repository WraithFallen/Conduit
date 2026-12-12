using System.ComponentModel;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// MCP Tools for inventory and item operations — get inventory, add/remove items, equip, bulk operations
/// </summary>
[McpServerToolType]
public class InventoryTools : ToolBase
{
    // BulkAddItems guard rails — block runaway/malformed batches without
    // breaking realistic blueprint-inventory restores.
    private const int MaxBulkDistinctItems = 500;
    private const int MaxBulkCountPerItem = 100_000;
    private const long MaxBulkTotalMutations = 1_000_000;

    public InventoryTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool]
    [Description("Get an actor's inventory. Defaults to the player if no refId is given. " +
        "Pass a refId to read any NPC's inventory. Supports paging: page (default 1), pageSize (default 50). " +
        "Set page=0 for summary only. Includes item names, counts, types, weights, values, display names, enchantments.")]
    public async Task<object> GetInventory(string? refId = null, int page = 1, int pageSize = 50)
    {
        var parms = new JsonObject();
        if (!string.IsNullOrEmpty(refId)) parms["refId"] = refId;
        var data = await _pipe.SendRequestAsync("get_inventory", parms);
        return PageResponse(data, "items", page, pageSize);
    }

    [McpServerTool]
    [Description("Get all currently equipped items including armor, weapons, jewelry, and shield. " +
        "Shows which slot each item occupies (head, body, hands, feet, leftHand, rightHand, etc.).")]
    public async Task<object> GetEquippedItems()
    {
        var data = await _pipe.SendRequestAsync("get_equipped_items");
        return DeserializeResponse(data);
    }

    [McpServerTool]
    [Description("Add an item to player inventory by name or FormID. " +
        "CAUTION: Invalid FormIDs that don't exist in the current load order will crash the game. " +
        "Use ListKnownItems for safe FormIDs, or verify the FormID exists before adding.")]
    public async Task<object> AddItem(string item, int count = 1)
    {
        // Resolve friendly name to FormID
        var formId = SkyrimOffsets.GetItemFormId(item) ?? item;

        var data = await _pipe.SendRequestAsync("add_item", new JsonObject
        {
            ["formId"] = formId,
            ["count"] = count
        });

        var name = data?["name"]?.GetValue<string>() ?? item;
        await NotifyInGame($"Added {count}x {name}");
        return new { success = true, message = $"Added {count}x {name} (FormID: {formId})" };
    }

    [McpServerTool]
    [Description("Remove an item from player inventory by name or FormID. " +
        "CAUTION: Removing quest items can break quest progression and may be irreversible. " +
        "Confirm with the user before removing items you're not sure about.")]
    public async Task<object> RemoveItem(string item, int count = 1)
    {
        var formId = SkyrimOffsets.GetItemFormId(item) ?? item;

        var data = await _pipe.SendRequestAsync("remove_item", new JsonObject
        {
            ["formId"] = formId,
            ["count"] = count
        });

        var name = data?["name"]?.GetValue<string>() ?? item;
        await NotifyInGame($"Removed {count}x {name}");
        return new { success = true, message = $"Removed {count}x {name} (FormID: {formId})" };
    }

    [McpServerTool]
    [Description("Add multiple items to player inventory in a single call. " +
        "Pass a JSON array of items, each with 'formId' (or 'name') and optional 'count' (default 1). " +
        "Example: [{\"formId\":\"0000000F\",\"count\":1000},{\"name\":\"iron_sword\",\"count\":5}] " +
        "Items that fail are skipped and reported in the errors list. " +
        "Use this for bulk operations like applying a character blueprint's inventory.")]
    public async Task<object> BulkAddItems(string items)
    {
        List<object> errors = new();
        int successCount = 0;

        JsonArray? itemArray;
        try
        {
            itemArray = JsonNode.Parse(items)?.AsArray();
        }
        catch (Exception ex)
        {
            return new { error = $"Failed to parse items: {ex.Message}" };
        }
        if (itemArray == null) return new { error = "Invalid JSON array" };

        // Pre-flight bounds check — one MCP call must not issue unbounded sequential
        // mutations (save-bloat / instability vector). Reject the whole batch if it
        // exceeds caps, before any item is added. Generous enough for any realistic
        // blueprint-inventory restore; blocks only runaway/malformed requests.
        if (itemArray.Count > MaxBulkDistinctItems)
            return new { error = $"Too many items: {itemArray.Count} (max {MaxBulkDistinctItems} per call)" };

        long totalMutations = 0;
        foreach (var item in itemArray)
        {
            int count;
            try { count = item?["count"]?.GetValue<int>() ?? 1; }
            catch { count = 1; }  // non-int count — flagged per-item in the main loop
            if (count > MaxBulkCountPerItem)
                return new { error = $"Per-item count {count} exceeds max {MaxBulkCountPerItem}" };
            if (count > 0) totalMutations += count;
        }
        if (totalMutations > MaxBulkTotalMutations)
            return new { error = $"Total item count {totalMutations} exceeds max {MaxBulkTotalMutations} per call" };

        foreach (var item in itemArray)
        {
            try
            {
                var formId = item?["formId"]?.GetValue<string>();
                var name = item?["name"]?.GetValue<string>();
                var count = item?["count"]?.GetValue<int>() ?? 1;

                if (count <= 0)
                {
                    errors.Add(new { item = name ?? formId, error = "count must be >= 1" });
                    continue;
                }

                var resolvedId = formId ?? SkyrimOffsets.GetItemFormId(name ?? "") ?? name;
                if (string.IsNullOrEmpty(resolvedId))
                {
                    errors.Add(new { item = name ?? formId, error = "Could not resolve FormID" });
                    continue;
                }

                await _pipe.SendRequestAsync("add_item", new JsonObject
                {
                    ["formId"] = resolvedId,
                    ["count"] = count
                });
                successCount++;
            }
            catch (Exception ex)
            {
                errors.Add(new { item = item?.ToJsonString(), error = ex.Message });
            }
        }

        await NotifyInGame($"Added {successCount} items");
        return new { success = true, added = successCount, failed = errors.Count, errors };
    }

    [McpServerTool]
    [Description("List all known item FormIDs and location names that can be used with other commands")]
    public object ListKnownItems()
    {
        return new
        {
            items = SkyrimOffsets.Items,
            locations = SkyrimOffsets.Locations,
            message = "Use these names with add_item, remove_item, and teleport commands, or provide FormIDs directly"
        };
    }

    // ---- , from SkyLink upstream v1.7.0 InventoryTools.cs (MIT, jarvann/SkryimMCM) ----

    [McpServerTool]
    [Description("Equip several items, spells or shouts in one call, on the player or an NPC (refId), natively (no console). " +
        "items: a JSON array of FormIDs or {\"formId\", \"hand\": left|right|both} objects, or \"a, b, c\"; known item names also work. " +
        "Items must already be in the actor's inventory. The game applies equips on its next update: confirm with GetEquippedItems. " +
        "A per-item 'warning' flags armor with no model for the actor's race and sex.")]
    public async Task<object> EquipItems(string items, string? refId = null) => await SendEquipItems(items, refId, unequip: false);

    [McpServerTool]
    [Description("Unequip several items in one call, on the player or an NPC (refId). Same items format as EquipItems. " +
        "Spells and shouts cannot be unequipped: equip something else in that slot instead.")]
    public async Task<object> UnequipItems(string items, string? refId = null) => await SendEquipItems(items, refId, unequip: true);

    private async Task<object> SendEquipItems(string items, string? refId, bool unequip)
    {
        JsonArray list;
        try { list = ParseItemList(items); }
        catch (Exception ex) { return new { error = $"Could not read items: {ex.Message}" }; }
        if (list.Count == 0) return new { error = "No items given" };

        var parms = new JsonObject { ["items"] = list, ["unequip"] = unequip };
        if (!string.IsNullOrEmpty(refId)) parms["refId"] = refId;
        var data = await _pipe.SendRequestAsync("equip_items", parms);
        return DeserializeResponse(data);
    }

    // A JSON array (strings or {formId, hand}) or "a, b, c". Known item names resolve through SkyrimOffsets; anything else
    // is passed on as a FormID.
    internal static JsonArray ParseItemList(string items)
    {
        var text = items.Trim();
        var list = new JsonArray();
        if (text.StartsWith('['))
        {
            var parsed = JsonNode.Parse(text)?.AsArray() ?? throw new FormatException("expected a JSON array");
            foreach (var node in parsed)
            {
                if (node is JsonValue v && v.TryGetValue<string>(out var id))
                    list.Add(SkyrimOffsets.GetItemFormId(id) ?? id);
                else if (node is JsonObject o)
                {
                    var formId = o["formId"]?.GetValue<string>() ?? o["name"]?.GetValue<string>()
                        ?? throw new FormatException("each object needs a formId");
                    var entry = new JsonObject { ["formId"] = SkyrimOffsets.GetItemFormId(formId) ?? formId };
                    if (o["hand"] is JsonNode hand) entry["hand"] = hand.GetValue<string>().ToLowerInvariant();
                    list.Add(entry);
                }
                else throw new FormatException("entries must be FormID strings or objects");
            }
            return list;
        }
        foreach (var part in text.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
            list.Add(SkyrimOffsets.GetItemFormId(part) ?? part);
        return list;
    }
}
