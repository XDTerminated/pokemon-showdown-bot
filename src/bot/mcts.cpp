#include "bot/mcts.h"

#include "bot/policy_prior.h"
#include "bot/win_prob.h"

#include <algorithm>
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

// Calibrated leaf value: winProbability() on the leaf state. Backing up TRUE
// win probabilities makes averaging maximize P(win) by construction — the
// search gambles when behind and consolidates when ahead with no explicit
// risk knob. (The old sigmoid(eval - rootEval) squash averaged in EVAL
// space, which is risk-neutral there: a guaranteed small chip outscored a
// 25% chance to remove a sweeper even when the gamble maximized P(win).)
double leafValue(const SimState& s, const data::Dex& dex) {
    int ourAlive = 0, oppAlive = s.them.hiddenCount;
    for (const auto& m : s.us.mons) {
        if (!m.fainted()) ++ourAlive;
    }
    for (const auto& m : s.them.mons) {
        if (!m.fainted()) ++oppAlive;
    }
    const double ourHp =
        std::max(0.0, static_cast<double>(s.us.mons[s.us.active].c.hpPercent));
    const double oppHp =
        std::max(0.0, static_cast<double>(s.them.mons[s.them.active].c.hpPercent));
    return winProbability(search::evaluate(s, dex), ourAlive, oppAlive, ourHp,
                          oppHp, s.turn, s.them.hiddenCount,
                          hazardScore(s.us.cond), hazardScore(s.them.cond));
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
        for (size_t i = 0; i < actions.size(); ++i) {
            if (visits[i] == 0) unvisited.push_back(i);
        }
        if (unvisited.empty()) return SIZE_MAX;
        return unvisited[std::uniform_int_distribution<size_t>(
            0, unvisited.size() - 1)(rng)];
    }

    size_t pickUcb(double parentVisits, std::mt19937& rng) {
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
    size_t pickPuct(double parentVisits, std::mt19937& rng) {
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
double iterate(Node& node, const SimState& s, const data::Dex& dex,
               int depthLeft, std::mt19937& rng) {
    // Terminal or depth cap.
    if (!sideAlive(s.us)) return 0.0;
    if (!sideAlive(s.them) && s.them.hiddenCount == 0) return 1.0;
    if (depthLeft <= 0) return leafValue(s, dex);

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
                    : leafValue(next, dex);
        node.children.emplace(key, std::make_unique<Node>());
    } else {
        // Descend into the child with THIS visit's sampled state (iterate's
        // entry checks handle a sample that ended the game).
        value = iterate(*child->second, next, dex, depthLeft - 1, rng);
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
    Node rootNode;
    initNode(rootNode, root, dex);

    const auto start = std::chrono::steady_clock::now();
    int iterations = 0;
    while (true) {
        iterate(rootNode, root, dex, /*depthLeft=*/12, rng);
        if (++iterations % 256 == 0) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
            if (ms >= timeBudgetMs) break;
        }
        if (iterations >= 200000) break;  // runaway backstop
    }
    // Throughput instrumentation (benchmarks only; off in normal runs).
    if (std::getenv("MCTS_ITER_LOG")) {
        std::fprintf(stderr, "[mcts] iterations=%d budget=%dms\n", iterations,
                     timeBudgetMs);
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
