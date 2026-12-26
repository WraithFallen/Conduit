#pragma once

#include <nlohmann/json.hpp>

// put the engine's free camera (what `tfc` uses) at a chosen place, facing a
// reference or a point, so a shot can be taken from anywhere and repeated exactly. The player does not move.
namespace Conduit::CameraAim {
    using json = nlohmann::json;

    json Aim(const json& params);   // game thread; the pose the camera was given
    json Report();                  // game thread; where the camera really is, after a frame has been drawn
    json Release();                 // game thread; back to the player's camera, everything this changed put back

    void OnLeaveGame();             // before a load / at the main menu, and before a save: the save holds the camera's state and FOV
}
