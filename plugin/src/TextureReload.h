#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace RE { class NiSourceTexture; }

// reload a texture in the running game from its loose DDS file, so a Slen texture fix is
// judged live without a relaunch. Game thread only.
namespace TextureReload
{
    // {game path, file}: an empty file re-reads the game's own loose file; else that DDS is shown as a preview
    nlohmann::json Reload(const std::vector<std::pair<std::string, std::string>>& paths);
    std::pair<unsigned, unsigned> PictureSize(RE::NiSourceTexture* s);   // what is on the graphics card; 0, 0 = nothing
    nlohmann::json Revert(const std::vector<std::string>& paths);   // empty = every preview
}
