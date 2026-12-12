// Ported from SkyLink upstream v1.7.0 ScriptStats (MIT, jarvann/SkryimMCM; their FEAT-150 / FEAT-268 / FEAT-280),
// Renamed to Conduit's namespace and CommonLib layout only.
#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <cstdint>
#include <vector>

namespace Conduit {

    using json = nlohmann::json;

    // Papyrus VM diagnostics (FEAT-150): how busy the script engine is and which scripts are
    // running right now, to find the mod behind script lag.
    namespace ScriptStats {
        // A snapshot taken on the game thread. top = how many scripts/functions to list.
        json GetScriptStats(int top);
        // FEAT-280: the script objects whose stacks started at an entry point ("Script.Function", or "Script" for all of its
        // handlers), with each object's VM handle so a function can be called on it (UnregisterForUpdate).
        json FindStackObjects(const std::string& entry, int limit);
        // FEAT-280: drop the OnUpdate registrations of these objects (as UnregisterForUpdate does), without the script engine.
        json UnregisterUpdates(const std::vector<std::uint64_t>& handles, bool gameTime);
        // FEAT-280 (upstream HostCore): keep these objects' update registrations pruned every 100 ms for the session, so a
        // runaway that re-registers one second ahead stays stopped. params: {"handles":[hex...]} adds, {"clear":true} releases.
        // Runs on the pipe thread; the pruning itself is queued to the game thread.
        json BlockUpdates(const json& params);
        // drop every block (called on each finished game load).
        void ClearBlocks();
    }

}
