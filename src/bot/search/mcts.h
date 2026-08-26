#pragma once

#include <vector>

#include "bot/search/search.h"
#include "data/dex.h"

namespace bot::mcts {

// Root policy entry: one of OUR actions with its accumulated visit share.
struct PolicyEntry {
    search::Action action;
    double weight = 0;  // visits (aggregated across sampled worlds)
    double avgScore = 0;
    // Regret-matching equilibrium probability for this action at the root
    // (sums to 1 over a world's entries). Decoupled UCT converges to a
    // best-response spiral, not an equilibrium, in simultaneous-move games;
    // this is the calibrated mix over the root's joint payoff matrix.
    double mixProb = 0;
};

// Regret matching (RM+, linearly averaged) over a zero-sum payoff matrix:
// q[i][j] = OUR value in [0,1] when we play row i and they play column j.
// Returns our average strategy (size q.size(), sums to 1). Exposed for tests.
std::vector<double> regretMatchRow(const std::vector<std::vector<double>>& q,
                                   int iterations = 2000);

// Decoupled-UCT MCTS over the turn simulator (research: foul-play/poke-engine).
// Our side maximizes UCB1, their side PUCT with the imitation prior;
// simultaneous actions resolve through simulateTurn (open-loop: every visit
// re-samples the turn's chance); leaf values are sigmoid-normalized eval
// deltas vs the root. Runs until timeBudgetMs elapses. Returns the root policy
// (visits per action plus the regret-matching mix).
std::vector<PolicyEntry> runSearch(const search::SimState& root, const data::Dex& dex,
                                   int timeBudgetMs);

}  // namespace bot::mcts
