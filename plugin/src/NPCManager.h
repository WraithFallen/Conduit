#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    namespace NPCManager {
        json GetNearbyNPCs(float radius);
        json GetActorInfo(const std::string& formIdHex);
        json GetNPCDetailedInfo(const std::string& refFormIdHex);
        json GetFollowers();
        json GetDetectionLevel(const std::string& refFormIdHex);
        json MoveActorTo(const std::string& actorFormIdHex, const std::string& targetCellOrRefId);
        json SetRelationshipRank(const std::string& actorFormIdHex, int rank);
        json KillActor(const std::string& refFormIdHex);
        // native walk (run-once travel package), its status poll and its cancel
        json GetCrosshairRef();
        json LookAt(int limit, float range, bool debug = false);
        json SetActorValue(const std::string& attribute, float value, const std::string& refId = "");
        json GetFactions(const std::string& refId = "");
        json PlayIdle(const std::string& idleFormIdHex, const std::string& refId = "");
        json GetCurrentIdle(const std::string& refId = "");
        json StopIdle(const std::string& refId = "");
        // read-only diagnostics
        json GetActorLimits();
        json GetStuckAnimStates();
    }

}
