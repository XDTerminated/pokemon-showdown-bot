#include "bot/agent/random_agent.h"

#include <vector>

namespace bot {

RandomAgent::RandomAgent() : rng_(std::random_device{}()) {}

std::string RandomAgent::choose(const battle::Request& req) {
    if (req.wait) return "";

    if (req.forceSwitch) {
        std::vector<size_t> options;
        for (size_t i = 0; i < req.team.size(); ++i) {
            if (!req.team[i].active && !req.team[i].fainted()) options.push_back(i);
        }
        if (options.empty()) return "default";
        size_t pick = options[std::uniform_int_distribution<size_t>(0, options.size() - 1)(rng_)];
        return "switch " + std::to_string(pick + 1);  // 1-based team order
    }

    if (!req.moves.empty()) {
        std::vector<size_t> usable;
        for (size_t i = 0; i < req.moves.size(); ++i) {
            if (!req.moves[i].disabled && req.moves[i].pp > 0) usable.push_back(i);
        }
        // No usable move shouldn't happen (Struggle appears as the only move),
        // but the server resolves "default" to a legal action either way.
        if (usable.empty()) return "default";
        size_t pick = usable[std::uniform_int_distribution<size_t>(0, usable.size() - 1)(rng_)];
        std::string choice = "move " + std::to_string(pick + 1);
        if (!req.teraType.empty() &&
            std::uniform_int_distribution<int>(0, 3)(rng_) == 0) {  // tera 25% of the time
            choice += " terastallize";
        }
        return choice;
    }

    // Team preview or anything unexpected: let the server pick a legal default.
    return "default";
}

}  // namespace bot
