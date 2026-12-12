#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    namespace InventoryManager {
        json AddItem(const std::string& formIdHex, int count);
        json RemoveItem(const std::string& formIdHex, int count);
        json EquipItem(const std::string& formIdHex);
        json UnequipItem(const std::string& formIdHex);
        // (SkyLink upstream v1.7.0 FEAT-205): several items, spells or shouts, player or NPC
        json EquipItems(const json& items, const std::string& refId, bool unequip);
    }

}
