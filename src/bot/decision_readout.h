#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace bot {

// Which stage of the per-turn pipeline (CLAUDE.md "The per-turn decision
// pipeline") produced the decision. Logged as `stage` next to the prose
// `reason`; tools filter on the id, humans read the string.
enum class Stage {
    Wait,               // request said wait
    TeamPreview,        // "default" at team preview
    Bailout,            // no usable option: "default"
    Recharge,           // Hyper Beam-class recharge turn
    Opening,            // opponent unknown: strongest STAB
    Forced,             // trapped with a single usable move
    GuaranteedKO,       // stage 2 shortcut
    PriorityFinisher,   // stage 3
    SackHold,           // forced switch: hold vs an unbreakable wall
    SackRevenge,        // forced switch: revenge candidate after the sack cap
    Sack,               // forced switch: scored sack
    SwitchPick,         // forced switch: score ranking
    Endgame1v1,         // stochastic solver (<= 3 living mons)
    EndgameChanceFree,  // chance-free <= 2v2 solver
    Mcts,               // MCTS root, visit-best row played
    MctsMix,            // MCTS root, the regret-matching mix picked another row
    Maximin,            // depth-limited maximin ("smart" agent / MCTS fallback)
    Fallback,           // emission fell back to the best expected-damage move
};
const char* toString(Stage s);

// The historical `reason` text of the stages whose reason is a pure label
// (no numbers, no sub-case). Kept byte-identical so old logs still parse;
// nullptr for the stages that compose their reason (bailout sub-cases,
// opening, switch score, search v=/d=, fallback).
inline const char* stageLabel(Stage s) {
    switch (s) {
        case Stage::Wait:
            return "bailout: wait";
        case Stage::TeamPreview:
            return "bailout: team preview";
        case Stage::Recharge:
            return "bailout: recharge turn";
        case Stage::Forced:
            return "forced: only move";
        case Stage::GuaranteedKO:
            return "guaranteed KO";
        case Stage::PriorityFinisher:
            return "priority finisher";
        case Stage::SackHold:
            return "hold vs unbreakable";
        case Stage::SackRevenge:
            return "switch-revenge after sack cap";
        case Stage::Sack:
            return "switch-sack lowest-hp chipper vs sweeper";
        default:
            return nullptr;
    }
}

// Either endgame solver decided.
inline bool endgameStage(Stage s) {
    return s == Stage::Endgame1v1 || s == Stage::EndgameChanceFree;
}

// One world's share of a root candidate row.
struct CandidateWorld {
    double visits = 0;       // MCTS visits (endgame: 1 = the world solved)
    double avgScore = 0;     // MCTS mean leaf value / endgame worst-case value, [0,1]
    double mixProb = 0;      // MCTS regret-matching mix probability (endgame: 0)
    double worldWeight = 1;  // the world's normalized likelihood weight (mean 1)
};

// One row of the search's root candidate table, aggregated over the K
// sampled worlds the way choose() aggregates it (policies, never values).
struct CandidateRow {
    std::string key;  // "m<move>" / "m<move>T" (tera) / "s<slot>"
    double visits = 0;
    double mixProb = 0;                  // world-SUMMED regret-matching probability
    double avgScore = 0;                 // visit-weighted mean over worlds
    std::vector<CandidateWorld> worlds;  // one per sampled world, in world order
};

// Everything SmartAgent reports about its most recent decision: what the
// decision log writes (schema 2), what tests assert on, what a golden
// replay diffs. Reset at every choose().
struct DecisionReadout {
    Stage stage = Stage::Bailout;
    std::string reason;  // one-line rationale (the historical `reason` string)
    // Record a pure-label stage: the stage id and its historical reason text.
    void decide(Stage s) {
        stage = s;
        reason = stageLabel(s);
    }
    // The search's root value and its delta vs the root eval. Unset when a
    // shortcut answered before any search ran (logged as null).
    std::optional<double> v;
    std::optional<double> d;
    // Calibrated P(win) at the decision context (win_prob.h); -1 = no context.
    double pwin = -1;
    // Tera instrumentation: whether any path proposed spending tera, and the
    // clause that decided the spend/suppression (empty = never came up).
    bool teraProposed = false;
    std::string teraClause;
    // Incoming threat (typical / max %) into a chosen switch-in; -1 = not a switch.
    double threatTypical = -1;
    double threatMax = -1;
    // MCTS root: the mix picked a non-visit-best row ("search mix", 5-15%).
    bool mixedPick = false;
    // The search root table (MCTS or endgame solver); empty for shortcuts.
    std::vector<CandidateRow> candidates;
    std::string chosenKey;             // candidates key of the played action
    std::vector<unsigned> worldSeeds;  // per sampled world (MCTS)
    std::vector<int> worldIterations;  // per sampled world (MCTS)
    // Per sampled world (MCTS): likelihood weights normalized to mean 1 — the
    // weights the mix average used (Step 3 weighted worlds).
    std::vector<double> worldWeights;
    // Per sampled world (MCTS): the concrete set each REVEALED opponent mon
    // was drawn with, in the opponent team's reveal order — what an offline
    // belief model needs to re-weight the logged per-world mixes (Step 7,
    // tools/ml/candidate_table.py belief_reweight_flip_rate). Empty until
    // the live half of Step 7 fills it at the sampling site; the log writes
    // it as `worldSets` (schema 2 stays: an additive field).
    struct WorldSet {
        std::string species;  // display name
        std::string role;     // randbats role name ("" = species unknown)
        std::string item;     // id ("" = none / unknown)
        std::string ability;  // id
    };
    std::vector<std::vector<WorldSet>> worldSets;
    std::vector<size_t> vetoedSwitches;  // our slots vetoed at the root
};

}  // namespace bot
