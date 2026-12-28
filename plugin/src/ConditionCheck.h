#pragma once

#include <nlohmann/json.hpp>

// every condition on a record with its live value and pass / fail for a given actor, asked
// of the game's own evaluator. Game thread.
namespace Conduit::ConditionCheck {
    nlohmann::json Check(const nlohmann::json& params);
}
