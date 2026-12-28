#pragma once

#include <nlohmann/json.hpp>

// can somebody walk from A to B? Asked of the navmeshes the game has loaded.
namespace Conduit::PathCheck {
    using json = nlohmann::json;
    json Check(const json& params);
    json EditLink(const json& params);   // join or cut two triangles in memory; game thread
}
