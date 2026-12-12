#pragma once

#include <nlohmann/json.hpp>

namespace Conduit {

    using json = nlohmann::json;

    // (bridge-less plugin integrations): Conduit reads another SKSE plugin's live state through that plugin's
    // OWN published interface, one small function per target, in process. A plugin's answer is what IT believes
    // happened, not proof of what the engine did.
    namespace Integrations {
        // Step 1, our own plugins: Miin's own statistics (its exported Miin_Stats)
        // and the guard plugins' fire counts (the shared Local\MiinGuardTelemetry_v1 section, opened read-only).
        // Pure memory reads, safe off the game thread.
        json GetFixCounters();
        // Step 2, distributors: SPID / KID / SkyPatcher publish no read interface, but what they distribute lands on
        // the records in memory. Given a form and NPC base FormIDs (e.g. houseCARL's `spid reaches <line>` set), report
        // which NPCs have it: spell / levelled spell / shout, perk, keyword, faction, outfit, or an item in inventory.
        // Game thread.
        json CheckDistribution(const std::string& valueId, const json& npcIds);
        // SkyPatcher readback: weapon / armor fields as held in memory (compare with houseCARL's post-SkyPatcher state).
        json ReadRecordFields(const json& ids);
        // session-only, in-memory preview of weapon / armor numeric fields, and its revert ("all" or one).
        json PreviewRecordFields(const std::string& id, const json& fields);
        json RevertRecordPreview(const std::string& id);
    }

}
