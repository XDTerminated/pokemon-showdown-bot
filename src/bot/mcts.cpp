#include "bot/mcts.h"

#include <chrono>
#include <cmath>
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

struct SideStats {
    std::vector<Action> actions;
    std::vector<double> visits;
    std::vector<double> total;  // accumulated score (our-side perspective per side)

    size_t pickUcb(double parentVisits, std::mt19937& rng) {
        // Try unvisited first (random order breaks ties).
        std::vector<size_t> unvisited;
        for (size_t i = 0; i < actions.size(); ++i) {
            if (visits[i] == 0) unvisited.push_back(i);
        }
        if (!unvisited.empty()) {
            return unvisited[std::uniform_int_distribution<size_t>(
                0, unvisited.size() - 1)(rng)];
        }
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
};

struct Node {
    SideStats us, them;
    double visits = 0;
    // Children keyed by the joint action pair chosen at this node.
    std::map<std::pair<size_t, size_t>, std::unique_ptr<Node>> children;
    std::map<std::pair<size_t, size_t>, SimState> childStates;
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
    if (depthLeft <= 0) return sigmoid(search::evaluate(s, dex) - rootEval);

    if (node.us.actions.empty()) initNode(node, s, dex);

    const size_t ui = node.us.pickUcb(node.visits, rng);
    const size_t ti = node.them.pickUcb(node.visits, rng);
    const auto key = std::make_pair(ui, ti);

    double value;
    auto child = node.children.find(key);
    if (child == node.children.end()) {
        // Expand: simulate this joint action once and evaluate the leaf.
        SimState next = search::simulateTurn(s, node.us.actions[ui],
                                             node.them.actions[ti], dex);
        value = !sideAlive(next.us) ? 0.0
                : (!sideAlive(next.them) && next.them.hiddenCount == 0)
                    ? 1.0
                    : sigmoid(search::evaluate(next, dex) - rootEval);
        auto fresh = std::make_unique<Node>();
        node.childStates.emplace(key, std::move(next));
        node.children.emplace(key, std::move(fresh));
    } else {
        value = iterate(*child->second, node.childStates.at(key), dex, rootEval,
                        depthLeft - 1, rng);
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
    const double rootEval = search::evaluate(root, dex);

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
        if (iterations >= 200000) break;  // runaway backstop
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
