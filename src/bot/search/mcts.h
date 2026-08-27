#pragma once

#include <optional>
#include <vector>

#include "bot/search/search.h"
#include "data/dex.h"

namespace bot::mcts {

// Legality fingerprint of a position: what each active may click right now
// (lock state, recharge, Taunt / Heal Block / Throat Chop, switch vetoes).
// Part of the child key so a node built under one lock state is never
// descended with a state whose legal action set differs (the frozen action
// lists would otherwise index a move the other state cannot make).
[[nodiscard]] uint64_t legalityKey(const search::SimState& s);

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
[[nodiscard]] std::vector<double> regretMatchRow(const std::vector<std::vector<double>>& q,
                                                 int iterations = 2000);

// How long one runSearch runs and which dice it rolls.
struct SearchOptions {
    int timeBudgetMs = 0;   // wall clock; 0 = no clock (iterations only)
    int maxIterations = 0;  // 0 = the runaway backstop only (2,000,000)
    // Seed for THIS search's generator. Unset = the thread-local generator
    // seeded from random_device (a live decision without a config seed).
    // Set = a fresh mt19937(seed): the search is then a pure function of
    // (root, seed, iteration count) — what golden replays and the serial-
    // vs-parallel identity test rely on.
    std::optional<unsigned> seed;
};

// Decoupled-UCT MCTS over the turn simulator (research: foul-play/poke-engine).
// Our side maximizes UCB1, their side PUCT with the imitation prior;
// simultaneous actions resolve through simulateTurn (open-loop: every visit
// re-samples the turn's chance); leaf values are sigmoid-normalized eval
// deltas vs the root. Runs until the clock or the iteration cap is hit.
// Returns the root policy (visits per action plus the regret-matching mix);
// `iterationsOut` receives the iteration count when non-null.
// `ctx` is the root's RootContext (union threat flags, switch vetoes),
// shared read-only by every node of the tree.
[[nodiscard]] std::vector<PolicyEntry> runSearch(const search::SimState& root, const data::Dex& dex,
                                                 const SearchOptions& opts,
                                                 int* iterationsOut = nullptr,
                                                 const search::RootContext& ctx = search::kNoRoot);
// Clock-only convenience (tests).
[[nodiscard]] inline std::vector<PolicyEntry> runSearch(const search::SimState& root,
                                                        const data::Dex& dex, int timeBudgetMs) {
    SearchOptions o;
    o.timeBudgetMs = timeBudgetMs;
    return runSearch(root, dex, o);
}

}  // namespace bot::mcts
