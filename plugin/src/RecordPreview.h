#pragma once

#include <nlohmann/json.hpp>
#include <string>

// Change numbers of a record in memory to judge a patch in game before it is written.
namespace Conduit::RecordPreview {
    using json = nlohmann::json;

    json Set(const std::string& id, const json& fields);   // game thread; a FormID, or the name of a game setting
    json Revert(const std::string& id);                    // game thread; the same, or "all"
    void OnSave();   // before a save is written: records a save can hold are as the plugins have them until the next task
}
