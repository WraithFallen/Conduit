#pragma once

#include <nlohmann/json.hpp>

// frame rate, the slowest moments, and what limits them. Runs on the pipe thread.
namespace Conduit::Performance {
    using json = nlohmann::json;

    json Measure(const json& params);   // action: sample (waits), start, stop
    void Abandon();                     // this DLL is leaving: a started run ends and vsync is back
    json Scene();                       // Protocol.cpp: where the player is and what is open (asks the game thread)
}
