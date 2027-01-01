#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "bot/search/search.h"
#include "data/dex.h"

namespace bot::mcts {

// Legality fingerprint of a position: what each active may click right now
// (lock state, recharge, Taunt / Heal Block / Throat Chop, switch vetoes,
// and — Step 7 — whether the side owes a replacement). Part of the child
// key so a node built under one lock state is never descended with a state
// whose legal action set differs (the frozen action lists would otherwise
// index a move the other state cannot make).
[[nodiscard]] uint64_t legalityKey(const search::SimState& s);

// Canonical action id (Step 7, the shared information-set tree): a key that
// depends on WHAT the action is, never on the sampled world's move-list
// order — a move by its symbol (+ tera, + pivot target species), a switch by
// the species in the slot. Two worlds' nodes pool their statistics per key.
[[nodiscard]] uint64_t canonicalActionKey(const search::Action& a, const search::SimSide& side);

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

// The same against an opponent who knows which world is real: one strategy for
// us across every world, a separate one for them in each. worlds[w][i][j] is
// OUR value of row i against THEIR column j in world w (rows aligned, columns
// free to differ); `weights` is each world's probability (any scale).
[[nodiscard]] std::vector<double> regretMatchWorlds(
    const std::vector<std::vector<std::vector<double>>>& worlds, const std::vector<double>& weights,
    int iterations = 2000);

// One search's root payoff matrix: our rows by canonical key, their columns.
struct RootMatrix {
    std::vector<uint64_t> usKeys;
    std::vector<std::vector<double>> q;
};

// gate_joint_root: replaces every world's own mix by the single mix that is best
// against all of them together (rows a world lacks count as its worst).
void solveJointRoot(std::vector<std::vector<PolicyEntry>>& policies,
                    const std::vector<RootMatrix>& matrices, const std::vector<double>& weights);

// What one search did (tests / audits): filled when SearchOptions::stats is
// set. Counts are summed over the replicas of a threaded shared search.
struct SearchStats {
    int iterations = 0;
    // Step 7 forced-choice (replacement) nodes visited — 0 unless
    // RootContext::treeReplacement is on AND a faint left a bench to choose.
    int replacementNodes = 0;
    // Shared tree: root-union actions that were illegal in the drawn world
    // and therefore skipped for that iteration (summed over iterations).
    int illegalSkips = 0;
    // Root picks that were NOT legal in the drawn world — always 0; a
    // non-zero count is a bug in the per-world views (tripwire).
    int illegalPicks = 0;
    // Iterations that used a regret-matching strategy at some interior node.
    int interiorRmPicks = 0;
};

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
    // Step 7 (gate_interior_rm): regret matching at interior nodes once a
    // node's joint table is populated (UCB1 / PUCT before that).
    bool interiorRm = false;
    // Shared tree only: replicas run in parallel (see runSharedSearch).
    int threads = 1;
    // Shared tree only (gate_shared_informed): the opponent keeps separate
    // statistics per world, since they know their own team; ours stay pooled.
    bool informedOpponent = false;
    RootMatrix* matrixOut = nullptr;  // single-world search: its root matrix
    SearchStats* stats = nullptr;     // optional readout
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

// Step 7 (gate_shared_tree): ONE information-set tree over K sampled worlds.
// Nodes are keyed by canonical action ids; each iteration draws a world (a
// deterministic quota schedule by RootContext::worldWeight — round-robin
// when the weights are equal), descends the shared tree re-simulating in
// that world, and only that world's legal actions are eligible (union
// actions illegal in the drawn world are skipped: the information-set
// abstraction). The root joint table pools every world and RM+ runs once
// on it. `opts.maxIterations` is the TOTAL over worlds; `opts.threads`
// replicas (root-parallel: independent trees, seeds derived from
// opts.seed, root tables merged by key before the one RM+) share the
// budget — the serial result is a pure function of (roots, seed,
// iterations). runSearch is this with K = 1.
[[nodiscard]] std::vector<PolicyEntry> runSharedSearch(
    const std::vector<const search::SimState*>& roots,
    const std::vector<const search::RootContext*>& ctxs, const data::Dex& dex,
    const SearchOptions& opts, int* iterationsOut = nullptr);

}  // namespace bot::mcts
