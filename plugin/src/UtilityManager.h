#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    namespace UtilityManager {
        // configs read through the game's VFS, and state getters
        json ReadPluginConfig(const std::string& filename);
        json ListPluginConfigs(const std::string& pattern);
        json GetToggleState();
        json SetMasterVolume(float volume);
        json AssetExists(const json& paths);
        // loaded model and owning form queries, inspired by Mesh Reload Framework
        json GetLoadedModels(const std::string& filter, int limit);
        json GetLoadedModelForms(const std::string& path, int limit);
        json ShowNotification(const std::string& message);
        json SearchForms(const std::string& query, const std::string& formTypeFilter, int maxResults);
        json LookupForm(const std::string& editorId, const std::string& formId,
                        const std::string& plugin, const std::string& localId);
        json GetLoadedSKSEPlugins();
        json SaveGame(const std::string& saveName);
        json GetLoadOrder();
        json GetModFormIdPrefix(const std::string& modName);
        json LoadSave(const std::string& saveName);
        json LoadMostRecentSave();
        // (SkyLink upstream v1.7.0 FEAT-278): where the session is, and a clean Quit to Desktop
        json GetSessionState();
        json QuitGame();
    }

}
