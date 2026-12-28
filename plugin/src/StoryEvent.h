#pragma once

#include <nlohmann/json.hpp>

// Starts a quest the story manager owns (wilderness encounters, marriages, radiant jobs) on
// demand, by sending the event it waits for and, for that moment, letting only this quest answer it. Pipe thread.
namespace Conduit::StoryEvent {
    nlohmann::json Start(const nlohmann::json& params);
}
