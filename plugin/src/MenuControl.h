#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// press keys, talk to people and use menus, the way the player does. These run on the pipe
// thread and queue their own game-thread steps, because each waits for the game to react between steps.
namespace Conduit::MenuControl {
    using json = nlohmann::json;

    json PressKey(const json& params);
    json ReadMenu(const json& params);
    json SelectItem(const json& params);
    json Dialogue(const json& params);

    // for Watch: the same keys, from its own sink. All but Lock and Guard on the game thread.
    namespace Input {
        struct Key { int device = 0; std::uint32_t id = 0; };
        std::optional<Key> Find(const std::string& key, const std::string& control);
        json Send(const std::vector<Key>& keys, float value, float held);
        std::string NotNow();
        json Guard();         // pipe thread: copies the MCM settings files when an MCM is open
        std::mutex& Lock();   // one press at a time
    }
}
