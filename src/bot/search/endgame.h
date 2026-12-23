#pragma once

#include <cstdint>
#include <vector>

#include "bot/search/search.h"
#include "data/dex.h"

namespace bot::search {

// Exact endgame analysis for small positions (both sides <= 2 living mons,
// every opponent mon revealed): depth-limited SIMULTANEOUS-move maximin over
// EV-mode simulateTurn (rng = nullptr, deterministic) — for each of our
// actions, the MIN over their replies of the recursive value, the same
// conservative resolution of the simultaneous structure search.cpp's maximin
// uses. Values live in [0,1]: win = 1, loss = 0, depth cap =
// sigmoid(evaluate(s) - rootEval) on the MCTS leaf scale (0.0125/pt), so
// exact terminals and heuristic leaves mix in one maximin.
//
// The 0/1 terminals are claimed ONLY for CHANCE-FREE lines: no sub-100%
// accuracy click, no partial secondary, no slp/frz/par/confusion on either
// active, and every KO settled by the damage estimate's guaranteed-KO /
// possible-KO bounds rather than its mid-roll expected value. EV mode smears
// coin flips (an 80%-accurate lethal deals 0.8x expected damage and never
// KOs), so a line reached through one falls back to the heuristic leaf —
// otherwise a line we win 80% of the time reads as a forced loss (0.0).
struct EndgameEntry {
    Action action;
    double value = 0;  // worst case over their replies, [0,1]
};

struct EndgameResult {
    std::vector<EndgameEntry> entries;  // one per surviving root action
    Action best;
    double bestValue = 0;
    // False when the position had no legal root actions or the solve blew its
    // node budget (the tree was not endgame-small after all): callers must
    // fall back to the normal search then.
    bool solved = false;
    int depth = 0;  // turns looked ahead by the pass the sheet comes from
};

// Solve `s` to `maxDepth` simulated turns (~14: deep enough for a setup +
// heal-race to resolve, shallow enough to stay exact). Positions are
// memoized within one solve call on a compact 64-bit key (active indices,
// the full mutable identity of EVERY mon — hp/status/tox/boosts/volatiles
// plus typing, stats, moves, ability, item, tera type, all of which Impostor
// and Protean rewrite mid-solve — hazards/screens, delayed-move state,
// remaining depth, and whether the path stayed chance-free) — hash collisions
// are accepted within a solve, exactly like the damage memo's.
//
// `budgetMs` (0 = none) caps the solve by WALL CLOCK on top of the node count:
// nodes are not a time unit, and the solve is a bonus pass — a sheet that
// declines to preempt still pays for a full MCTS afterwards, so the caller
// must be able to bound what it costs out of its per-decision budget. On
// either cap the result comes back `solved == false` and the caller falls
// through to MCTS exactly as it does for a non-qualifying position.
[[nodiscard]] EndgameResult endgameSolve(const SimState& s, const data::Dex& dex, int maxDepth = 14,
                                         int budgetMs = 0, const RootContext& ctx = kNoRoot);

// The transposition key itself (exposed for tests): positions the solver must
// NOT confuse have to hash apart, and the ones it may share have to collapse.
[[nodiscard]] uint64_t endgamePositionKey(const SimState& s, int depthLeft, bool chanceFree);

// STOCHASTIC small-endgame solve: at most three living mons in total (1v1,
// 2v1, 1v2 — the agent's gate), everything revealed. Unlike endgameSolve
// above, chance is ENUMERATED rather than refused: act-chance (slp/frz/par),
// accuracy, speed ties, Protect success (1/3^n on a chain, conditioned on
// the protector acting), and damage rolls that straddle the KO boundary each
// become explicit probability branches (via simulateTurnForced), so every
// faint reached is a genuine terminal and the returned values are honest win
// PROBABILITIES — an 80%-accuracy lethal really is 0.8, not a "forced loss"
// EV artifact. Chance the solver does not branch (secondaries, confusion
// self-hits) stays EV-smeared;
// repeated positions (heal loops) value 0.5. Sized for 1v1 trees: measured
// over S33-S36, 13.2% of games end in a true 1v1 and the bot won only 35.8%
// of them — the largest bucket where exact play is computable at all.
//
// Because the values are honest probabilities, the caller may act on a losing
// sheet too: the maximin row is the best available gamble, unlike the
// chance-free solver whose sub-0.5 sheets are usually EV artifacts.
[[nodiscard]] EndgameResult endgameSolve1v1(const SimState& s, const data::Dex& dex,
                                            int maxDepth = 24, int budgetMs = 0,
                                            const RootContext& ctx = kNoRoot);

// The same solve by iterative deepening: 4, 6, 8, ... turns until the budget
// (wall clock, or kDeepNodes without one) runs out. The sheet is the deepest
// FINISHED pass's, and counts as solved from `minDepth` turns on, so a tree too
// big for maxDepth still answers with what it did prove.
inline constexpr int kDeepNodes = 1000000;
[[nodiscard]] EndgameResult endgameSolveDeepening(const SimState& s, const data::Dex& dex,
                                                  int minDepth, int maxDepth = 24, int budgetMs = 0,
                                                  const RootContext& ctx = kNoRoot);

// The chance-free verdict for one turn (exposed for tests): true only when
// nothing in `ours` vs `theirs` rolls dice — no act-chance status, no sub-100%
// accuracy, no partial secondary, no variable multihit, and no damage range
// straddling the target's HP. The judgment is made against the POST-PRELUDE
// state (see applyTurnPrelude): the HP a KO is measured against is the
// arrival's post-hazard one and the typing is the post-tera one, because that
// is the state the move resolves into.
[[nodiscard]] bool endgameTurnChanceFree(const SimState& s, const Action& ours,
                                         const Action& theirs, const data::Dex& dex);

}  // namespace bot::search
