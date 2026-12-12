#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    namespace UIManager {
        json GetMenuState();
        // (SkyLink upstream v1.7.0 FEAT-302): read and answer the message box on screen
        json GetMessageBox();
        json AnswerMessageBox(const std::string& boxId, int button);
    }

}
