#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    namespace PlayerQueries {
        json GetPlayerInfo();
        json GetInventory(const std::string& refId = "");
        json GetGoldCount();
        json GetActiveEffects();
        json GetActiveEffectsFor(const std::string& refId, const std::string& filterHex);
        json GetEquippedItems();
        json GetKnownSpells();
        json GetKnownShouts();
        json GetSkillLevels();
        json GetPerks();
        json GetAppearance();
        json GetFavorites();
        json GetCharacterBlueprint();
        json IsInCombat();
        json GetMagicResistances();
        json GetDiseaseStatus();
        json GetSpellDetails(const std::string& formIdHex);
        json GetEnchantmentInfo(const std::string& formIdHex);
        json GetPowers();
        json SetLevel(int level);
        json ToggleGodMode();
        json ToggleImmortalMode();
    }

}
