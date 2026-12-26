#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    namespace WorldManager {
        // native reference control and finders
        json GetRefState(const std::string& refFormIdHex);
        json SetRefEnabled(const std::string& refFormIdHex, bool enable, bool force = false);
        json DeleteRef(const std::string& refFormIdHex);
        json FindCell(const std::string& query, int limit);
        json FindForms(const std::string& query, const std::string& typeFilter, int limit);
        json FindItemInContainers(const std::string& itemHex, float radius, int limit);
        json GetNpcAiState(const std::string& refFormIdHex, const json& graphVars);
        json MoveToNpc(const std::string& query);
        json GetTrackedCollision();
        json Teleport(const std::string& cellId);
        json TeleportBack(bool move);
        void ForgetStartMarker();
        json PlaceAtPlayer(const std::string& baseIdHex, int count, int level = 0);
        json GetWeather();
        json SetWeather(const std::string& weatherFormIdOrName);
        json ListWeathers();
        json GetCellInfo();
        struct NearbyQuery {
            float radius = 2048.0f;
            std::string type = "all";   // category (container, door, actor, static ...) or a record type (MSTT, TREE ...)
            std::string match;          // substring of name, EditorID, model path or plugin
            std::string around;         // centre on this reference instead of the player
            bool onScreen = false;
            bool unblocked = false;     // with onScreen: drop what stands behind something
            bool includeDisabled = false;
            bool detail = false;
            bool group = false;
        };
        json GetNearbyObjects(const NearbyQuery& q);
        json UnlockDoor(const std::string& refFormIdHex);
        json LockDoor(const std::string& refFormIdHex, int lockLevel);
        json GetContainerInventory(const std::string& refFormIdHex);
        json DiscoverAllMapMarkers();
        json GetGameTime();
        json SetGameTime(float hours);
        json ToggleCollision(const std::string& refFormIdHex = "");

        // Economy (Phase 7)
        json GetNearbyMerchants(float radius);
        json GetMerchantInventory(const std::string& refFormIdHex);
        json GetBounties();
        json ClearBounty(const std::string& factionFormIdHex);

        // Music (native API)
        json PlayMusic(const std::string& formIdHex);
        json StopMusic();
    }

}
