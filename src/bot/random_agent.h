#pragma once

#include <random>
#include <string>

#include "battle/request.h"

namespace bot {

// Picks a uniformly random legal action. The baseline agent — smarter ones
// will share this interface.
class RandomAgent {
public:
    RandomAgent();

    // Returns the /choose payload without the command prefix: "move 2",
    // "move 1 terastallize", "switch 3", "default" — or "" when no action
    // is allowed (wait requests).
    std::string choose(const battle::Request& req);

private:
    std::mt19937 rng_;
};

}  // namespace bot
