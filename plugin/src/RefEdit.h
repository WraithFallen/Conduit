#pragma once

#include <RE/Skyrim.h>
#include <nlohmann/json.hpp>
#include <string>

// move, turn, scale or swap a placed object live, undo it, and list the result so it can
// be written into a patch. A preview: the engine's change flags are stripped again, so an edit does not reach a save.
namespace Conduit::RefEdit {
    using json = nlohmann::json;

    json Edit(const std::string& refId, const json& params);
    json Edits(const std::string& action, const std::string& refId);   // list / revert / reapply; refId empty = all

    // a light bakes its record into the scene light when it is created (TESObjectLIGH::GenDynamic), so after a
    // record preview every loaded reference of that base is rebuilt in place. Returns how many. Game thread.
    int RebuildRefsOf(RE::FormID baseId);

    void OnNewGame();   // a new game in the same process: drops a list OnLeaveGame did not see
    void OnMainMenu();    // the last game is gone: previews off, its saved values not brought back
    void OnLeaveGame();   // before a load: put everything back, or the edit would leak into the loaded save
    void OnSave();      // before a save is written: the refs hold the game's own values until the next task; our marks come off
}
