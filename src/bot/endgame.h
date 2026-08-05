#pragma once

#include <vector>

#include "bot/search.h"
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
};

// Solve `s` to `maxDepth` simulated turns (~14: deep enough for a setup +
// heal-race to resolve, shallow enough to stay exact). Positions are
// memoized within one solve call on a compact 64-bit key (active indices,
// hp/status/tox of every mon, boosts/volatiles/typing of the actives,
// hazards/screens, tera and delayed-move state, remaining depth) — hash
// collisions are accepted within a solve, exactly like the damage memo's.
EndgameResult endgameSolve(const SimState& s, const data::Dex& dex, int maxDepth = 14);

}  // namespace bot::search
