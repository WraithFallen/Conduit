#pragma once

#include <nlohmann/json.hpp>

// what a loaded reference really shows: its shapes, their textures, hidden parts, collision.
namespace Conduit::MeshInspect {
    using json = nlohmann::json;
    json Inspect(const json& params);
}
