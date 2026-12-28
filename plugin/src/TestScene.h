#pragma once

#include <nlohmann/json.hpp>
#include <string>

// put a test in place in one call and answer when it is really ready. Runs on the pipe thread.
namespace Conduit::TestScene {
    using json = nlohmann::json;

    json Set(const json& params);
    bool MovesByLoading(const std::string& command);   // coc, cow and their long names
    json RunMove(const std::string& command);          // such a command, answered after its loading screen
    json SetCalm(bool on);                             // game thread
    bool IsCalm();                                     // nobody notices or fights anybody just now
    void OnLeaveGame();                                // calm does not outlive the game it was asked for
}
