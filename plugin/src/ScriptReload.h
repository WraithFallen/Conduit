#pragma once

#include <nlohmann/json.hpp>
#include <string>

// run a changed Papyrus script without a relaunch.
namespace Conduit::ScriptReload {
    using json = nlohmann::json;

    // Game thread. from: a .pex anywhere on disk; empty = the game's own copy, loose or archived.
    json Reload(const std::string& script, const std::string& from, bool checkOnly);
    // Log lines in a script's functions: {script, functions[], watch[], lines} or {off: true, script?}
    json Probe(const json& params);
}
