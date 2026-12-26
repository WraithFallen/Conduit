#pragma once
// C: Conduit's front for the ported Where Is It index (whereisit/, uniwars, GPL-3.0).
// where_is_item: every way to get an item in THIS load order (world placements, containers, NPCs with leveled-list
// odds at the player's level, merchants, recipes, plants, SPID / CID distribution). where_is_npc: what an NPC sells,
// wears, carries and drops, and where it is placed.

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit::WhereIsIt
{
    using json = nlohmann::json;
    json Item(const std::string& query, int placeLimit, int timeoutMs, int listLimit = 25);  // pipe thread: starts on the game thread, waits
    json Npc(const std::string& query, int placeLimit, int listLimit = 25);                    // game thread
    int  LiveThreads();
}
