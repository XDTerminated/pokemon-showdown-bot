#pragma once

#include <fstream>
#include <mutex>
#include <string>

#include "battle/battle_state.h"
#include "battle/request.h"

namespace bot {

// Appends one JSON line per decision to a .jsonl file — training data for a
// learned eval calibration. A single shared ofstream behind a mutex, flushed
// after EVERY line: a crash (or a kill after a stop.grind) must never leave a
// torn trailing line for the audit tooling to choke on, and per-decision
// writes are ~1 per 6s per battle -- the flush cost is irrelevant.
class DecisionLog {
public:
    // Opens (append) lazily on first write. Default path is the working
    // directory's decisions.jsonl.
    explicit DecisionLog(std::string path = "decisions.jsonl");

    // One line per choose(): battle id, turn, both actives (species/hp/
    // boosts/status), mons alive on both sides, hidden count, hazards,
    // weather/terrain, the chosen action + reason, the search's v and d, and
    // both sides' tera-used flags. Tera instrumentation: teraProposed (any
    // path proposed spending tera) and teraClause (which clause decided the
    // spend/suppression: gate/status/alreadyKO/convertsKO/flipsDefense/
    // breaks2HKO/noBenefit). Switch decisions also carry the incoming threat
    // numbers (typical/max %) into the chosen switch-in; -1 when not a switch.
    // pwin: the agent's calibrated P(win) at this decision (win_prob.h); -1
    // when no battle context was available.
    void logDecision(const std::string& battleId, const battle::Request& req,
                     const battle::BattleState& state, const std::string& choice,
                     const std::string& reason, double searchValue, double searchDelta,
                     bool teraProposed = false, const std::string& teraClause = "",
                     double threatTypical = -1, double threatMax = -1,
                     double pwin = -1);

    // One line per finished battle: {"type":"result","battle":...,"result":"W"|"L"|"T"}.
    void logResult(const std::string& battleId, const std::string& result);

private:
    void write(const std::string& line, bool flush);

    std::mutex mutex_;
    std::string path_;
    std::ofstream out_;  // shared, opened once, append mode
};

}  // namespace bot
