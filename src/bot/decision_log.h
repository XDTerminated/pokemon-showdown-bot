#pragma once

#include <fstream>
#include <mutex>
#include <string>

#include "battle/battle_state.h"
#include "battle/request.h"

namespace bot {

// Appends one JSON line per decision to a .jsonl file — training data for a
// learned eval calibration. Cheap by design: a single shared ofstream behind
// a mutex, no per-line flush (results flush once per battle so a crash keeps
// the labels).
class DecisionLog {
public:
    // Opens (append) lazily on first write. Default path is the working
    // directory's decisions.jsonl.
    explicit DecisionLog(std::string path = "decisions.jsonl");

    // One line per choose(): battle id, turn, both actives (species/hp/
    // boosts/status), mons alive on both sides, hidden count, hazards,
    // weather/terrain, the chosen action + reason, the search's v and d, and
    // both sides' tera-used flags.
    void logDecision(const std::string& battleId, const battle::Request& req,
                     const battle::BattleState& state, const std::string& choice,
                     const std::string& reason, double searchValue, double searchDelta);

    // One line per finished battle: {"type":"result","battle":...,"result":"W"|"L"|"T"}.
    void logResult(const std::string& battleId, const std::string& result);

private:
    void write(const std::string& line, bool flush);

    std::mutex mutex_;
    std::string path_;
    std::ofstream out_;  // shared, opened once, append mode
};

}  // namespace bot
