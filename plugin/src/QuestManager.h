#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    namespace QuestManager {
        json GetQuestInfo();
        json GetQuestStage(const std::string& formIdHex);
        json GetQuestStages(const std::string& formIdHex);
        json SetQuestStage(const std::string& formIdHex, int stage);
        json CompleteQuest(const std::string& formIdHex);
        json StartQuest(const std::string& formIdHex);
        json StopQuest(const std::string& formIdHex);
        json GetQuestAliases(const std::string& formIdHex);
        json GetQuestItems();
    }

}
