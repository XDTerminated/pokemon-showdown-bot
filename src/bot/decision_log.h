#pragma once

#include <fstream>
#include <mutex>
#include <string>

#include "battle/battle_state.h"
#include "battle/request.h"
#include "bot/decision_readout.h"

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

    // One line per choose() (schema 2): battle id, turn, both actives
    // (species/hp/boosts/status), mons alive on both sides, hidden count,
    // hazards, weather/terrain, the chosen action, and the agent's
    // DecisionReadout: `stage` (pipeline stage id) + `reason`, `v`/`d` (null
    // when a shortcut answered before any search ran), pwin, tera
    // instrumentation (teraProposed / teraClause), the switch-threat numbers
    // (-1 when not a switch), mixedPick, and for search decisions the root
    // candidate table: `candidates` [{key, visits, mixProb, avgScore, worlds:
    // [{visits, avgScore, mixProb} per sampled world]}], `chosen` (the played
    // row's key), `worldSeeds`, `worldIterations`, `vetoedSwitches`.
    void logDecision(const std::string& battleId, const battle::Request& req,
                     const battle::BattleState& state, const std::string& choice,
                     const DecisionReadout& readout);

    // One line per finished battle: {"type":"result","battle":...,"result":"W"|"L"|"T"}.
    void logResult(const std::string& battleId, const std::string& result);

private:
    void write(const std::string& line);  // appends + flushes (never a torn line)

    std::mutex mutex_;
    std::string path_;
    std::ofstream out_;  // shared, opened once, append mode
};

}  // namespace bot
