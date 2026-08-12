#include "bot/search/mcts.h"

#include "bot/eval/leaf_eval.h"
#include "bot/eval/policy_prior.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>

namespace bot::mcts {

namespace {

using search::Action;
using search::SimState;

// ~200 eval points ~ certain win (poke-engine mcts.rs).
double sigmoid(double x) {
    return 1.0 / (1.0 + std::exp(-0.0125 * x));
}

// Leaf value in eval units: the distilled net correction when the root opted
// in (SimState::leafNet), the raw hand-crafted eval otherwise. Root and leaves
// MUST use the same one — the sigmoid squashes their DIFFERENCE, and mixing
// scales here is precisely the fix10 failure mode.
double leafEval(const SimState& s, const data::Dex& dex) {
    return s.leafNet ? leafeval::leafNetValue(s, dex) : search::evaluate(s, dex);
}

struct SideStats {
    std::vector<Action> actions;
    std::vector<double> visits;
    std::vector<double> total;  // accumulated score (our-side perspective per side)
    // Imitation-model action prior (THEM side only; empty = uniform): PUCT
    // spends their simulation budget where a human would actually click.
    std::vector<double> priors;

    // Random unvisited action, or SIZE_MAX once every action has a visit.
    size_t pickUnvisited(std::mt19937& rng) const {
        std::vector<size_t> unvisited;
        unvisited.reserve(actions.size());
        for (size_t i = 0; i < actions.size(); ++i) {
            if (visits[i] == 0) unvisited.push_back(i);
        }
        if (unvisited.empty()) return SIZE_MAX;
        return unvisited[std::uniform_int_distribution<size_t>(
            0, unvisited.size() - 1)(rng)];
    }

    size_t pickUcb(double parentVisits, std::mt19937& rng) const {
        // Try unvisited first (random order breaks ties).
        const size_t u = pickUnvisited(rng);
        if (u != SIZE_MAX) return u;
        double best = -1e18;
        size_t bestIdx = 0;
        const double logN = std::log(std::max(1.0, parentVisits));
        for (size_t i = 0; i < actions.size(); ++i) {
            const double ucb =
                total[i] / visits[i] + std::sqrt(2.0 * logN / visits[i]);
            if (ucb > best) {
                best = ucb;
                bestIdx = i;
            }
        }
        return bestIdx;
    }

    // PUCT with the imitation prior (AlphaZero form, c_puct = 1.25): same
    // unvisited-first policy, then Q + c * P * sqrt(N) / (1 + n).
    size_t pickPuct(double parentVisits, std::mt19937& rng) const {
        const size_t u = pickUnvisited(rng);
        if (u != SIZE_MAX) return u;
        double best = -1e18;
        size_t bestIdx = 0;
        const double sqrtN = std::sqrt(parentVisits);
        const double flatP = 1.0 / static_cast<double>(actions.size());
        for (size_t i = 0; i < actions.size(); ++i) {
            const double p = priors.empty() ? flatP : priors[i];
            const double puct =
                total[i] / visits[i] + 1.25 * p * sqrtN / (1.0 + visits[i]);
            if (puct > best) {
                best = puct;
                bestIdx = i;
            }
        }
        return bestIdx;
    }
};

struct Node {
    SideStats us, them;
    double visits = 0;
    // Children keyed by the joint action pair chosen at this node. No cached
    // child STATES: the turn is re-simulated with sampled chance events on
    // every visit (open-loop MCTS), so a node's statistics average over the
    // real outcome distribution — an 80%-accurate lethal hit shows up as ~80%
    // losses instead of one frozen "expected damage" state that survives it.
    std::map<std::pair<size_t, size_t>, std::unique_ptr<Node>> children;
};

void initNode(Node& node, const SimState& s, const data::Dex& dex) {
    node.us.actions = search::legalActionsFor(s.us, true, dex);
    node.them.actions = search::legalActionsFor(s.them, true, dex);
    search::filterUselessMoves(node.us.actions, s, true, dex);
    search::filterUselessMoves(node.them.actions, s, false, dex);
    if (node.us.actions.empty()) node.us.actions.push_back({Action::Move, "", 0, false});
    if (node.them.actions.empty()) node.them.actions.push_back({Action::Move, "", 0, false});
    node.us.visits.assign(node.us.actions.size(), 0);
    node.us.total.assign(node.us.actions.size(), 0);
    node.them.visits.assign(node.them.actions.size(), 0);
    node.them.total.assign(node.them.actions.size(), 0);
    // Imitation prior over THEIR actions, once per node (our side stays UCB1).
    node.them.priors = policy::opponentActionPriors(s, node.them.actions, dex);
}

bool sideAlive(const search::SimSide& side) {
    for (const auto& m : side.mons) {
        if (!m.fainted()) return true;
    }
    return false;
}

// One MCTS iteration: descend by decoupled UCB1, expand, evaluate, backprop.
// Returns the leaf value from OUR perspective in [0,1].
double iterate(Node& node, const SimState& s, const data::Dex& dex, double rootEval,
               int depthLeft, std::mt19937& rng) {
    // Terminal or depth cap.
    if (!sideAlive(s.us)) return 0.0;
    if (!sideAlive(s.them) && s.them.hiddenCount == 0) return 1.0;
    if (depthLeft <= 0) return sigmoid(leafEval(s, dex) - rootEval);

    if (node.us.actions.empty()) initNode(node, s, dex);

    const size_t ui = node.us.pickUcb(node.visits, rng);
    const size_t ti = node.them.pickPuct(node.visits, rng);
    const auto key = std::make_pair(ui, ti);

    // Re-simulate this joint action with sampled chance events — every visit
    // draws a fresh outcome (hit/miss, damage roll, full-turn status loss).
    const SimState next = search::simulateTurn(s, node.us.actions[ui],
                                               node.them.actions[ti], dex, &rng);
    double value;
    auto child = node.children.find(key);
    if (child == node.children.end()) {
        // Expand: evaluate this sampled outcome as the leaf.
        value = !sideAlive(next.us) ? 0.0
                : (!sideAlive(next.them) && next.them.hiddenCount == 0)
                    ? 1.0
                    : sigmoid(leafEval(next, dex) - rootEval);
        node.children.emplace(key, std::make_unique<Node>());
    } else {
        // Descend into the child with THIS visit's sampled state (iterate's
        // entry checks handle a sample that ended the game).
        value = iterate(*child->second, next, dex, rootEval, depthLeft - 1, rng);
    }

    node.visits += 1;
    node.us.visits[ui] += 1;
    node.us.total[ui] += value;
    node.them.visits[ti] += 1;
    node.them.total[ti] += 1.0 - value;  // decoupled: they maximize our loss
    return value;
}

}  // namespace

std::vector<PolicyEntry> runSearch(const SimState& root, const data::Dex& dex,
                                   int timeBudgetMs) {
    static thread_local std::mt19937 rng{std::random_device{}()};
    // Fresh damage memo per search (the memo is also size-capped; this just
    // keeps the CALC_PROFILE hit rate a clean per-search number).
    battle::calc::clearDamageMemo();
    const uint64_t calcCalls0 = battle::calc::estimateDamageCalls();
    const uint64_t calcHits0 = battle::calc::estimateDamageMemoHits();
    Node rootNode;
    initNode(rootNode, root, dex);
    const double rootEval = leafEval(root, dex);

    const auto start = std::chrono::steady_clock::now();
    int iterations = 0;
    while (true) {
        iterate(rootNode, root, dex, rootEval, /*depthLeft=*/12, rng);
        if (++iterations % 256 == 0) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
            if (ms >= timeBudgetMs) break;
        }
        // Runaway backstop. Was 200k, which the calc-memo speedup (+64%
        // iters/sec) turned into the BINDING limit — a 6s production search
        // would cap out well before its clock and throw the speedup away.
        if (iterations >= 2000000) break;
    }
    // Throughput instrumentation (benchmarks only; off in normal runs).
    if (std::getenv("MCTS_ITER_LOG")) {
        std::fprintf(stderr, "[mcts] iterations=%d budget=%dms\n", iterations,
                     timeBudgetMs);
    }
    // Damage-calc profile (benchmarks only): estimateDamage volume and memo
    // hit rate for THIS runSearch call.
    if (std::getenv("CALC_PROFILE")) {
        const uint64_t calls = battle::calc::estimateDamageCalls() - calcCalls0;
        const uint64_t hits = battle::calc::estimateDamageMemoHits() - calcHits0;
        std::fprintf(stderr,
                     "[calc] estimateDamage calls=%llu perIter=%.1f memoHits=%llu "
                     "hitRate=%.3f\n",
                     static_cast<unsigned long long>(calls),
                     iterations > 0 ? static_cast<double>(calls) / iterations : 0.0,
                     static_cast<unsigned long long>(hits),
                     calls > 0 ? static_cast<double>(hits) / calls : 0.0);
    }

    std::vector<PolicyEntry> policy;
    for (size_t i = 0; i < rootNode.us.actions.size(); ++i) {
        PolicyEntry e;
        e.action = rootNode.us.actions[i];
        e.weight = rootNode.us.visits[i];
        e.avgScore = rootNode.us.visits[i] > 0
                         ? rootNode.us.total[i] / rootNode.us.visits[i]
                         : 0;
        policy.push_back(e);
    }
    return policy;
}

}  // namespace bot::mcts
