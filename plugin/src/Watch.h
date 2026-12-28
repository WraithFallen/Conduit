#pragma once

#include <nlohmann/json.hpp>

// Do something and record, frame by frame, what it changed on the people named. Runs
// on the pipe thread; keys, samples and events are handled on the game thread.
namespace Conduit::Watch {
    nlohmann::json Run(const nlohmann::json& params);
}
