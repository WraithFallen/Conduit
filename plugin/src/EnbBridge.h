#pragma once

#include <nlohmann/json.hpp>

// ENB's settings, live. Host DLL only (EnbBridge.cpp says why). Called from the pipe thread, never the game
// thread: a set waits for ENB's next frame. items: [{file, category, key, value}].
namespace Conduit::EnbBridge {
    using json = nlohmann::json;

    json Get(const json& items);
    json Set(const json& items);
    json Changes();
    json Revert(const json& items);   // empty = everything
}
