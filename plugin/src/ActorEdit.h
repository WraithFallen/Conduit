#pragma once

#include <nlohmann/json.hpp>

// the changes a test needs on a person or a quest, each read back after it was made.
namespace Conduit::ActorEdit {
    using json = nlohmann::json;

    json Change(const json& params);          // game thread: spells, perks, factions, values, relationship
    json ChangeAndCheck(const json& params);  // pipe thread: the same, a perk read back when the game has done it
    json ControlQuest(const json& params);   // start, stop, complete, reset
}
