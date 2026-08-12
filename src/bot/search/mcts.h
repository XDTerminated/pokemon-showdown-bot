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
};

// Decoupled-UCT MCTS over the turn simulator (research: foul-play/poke-engine).
// Both sides independently maximize UCB1; simultaneous actions resolve through
// simulateTurn; leaf values are sigmoid-normalized eval deltas vs the root.
// Runs until timeBudgetMs elapses. Returns the root policy (visits per action).
std::vector<PolicyEntry> runSearch(const search::SimState& root, const data::Dex& dex,
                                   int timeBudgetMs);

}  // namespace bot::mcts
