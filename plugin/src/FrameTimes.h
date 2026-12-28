#pragma once

#include <nlohmann/json.hpp>

// the length of every frame, taken where the game hands the picture to the screen.
// HOST DLL ONLY: the swap chain keeps our Present address for the life of the process.
namespace Conduit::FrameTimes {
    using json = nlohmann::json;

    json Start(const json& args);   // {seconds, noVsync}: room for that long; noVsync shows frames without waiting for the monitor meanwhile
    json State();                   // {on, loading, changes}: on is false once the time is up
    json Stop();                    // {frameUs, presentUs, loadingFrames, ...}
}
