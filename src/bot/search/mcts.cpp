#include "bot/search/mcts.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <tuple>

#include "bot/eval/policy_prior.h"
#include "bot/search/search_internal.h"

namespace bot::mcts {

namespace {

using search::Action;
using search::leafValue;
using search::RootContext;
using search::sideAlive;
using search::SimState;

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
        return unvisited[std::uniform_int_distribution<size_t>(0, unvisited.size() - 1)(rng)];
    }

    size_t pickUcb(double parentVisits, std::mt19937& rng) const {
        // Try unvisited first (random order breaks ties).
        const size_t u = pickUnvisited(rng);
        if (u != SIZE_MAX) return u;
        double best = -1e18;
        size_t bestIdx = 0;
        const double logN = std::log(std::max(1.0, parentVisits));
        for (size_t i = 0; i < actions.size(); ++i) {
            const double ucb = total[i] / visits[i] + std::sqrt(2.0 * logN / visits[i]);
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
            const double puct = total[i] / visits[i] + 1.25 * p * sqrtN / (1.0 + visits[i]);
            if (puct > best) {
                best = puct;
                bestIdx = i;
            }
        }
        return bestIdx;
    }
};

struct Node;

// One joint-action child plus the value sum backed up through that pair —
// the root's joint table IS the payoff matrix regret matching solves.
struct Child {
    std::unique_ptr<Node> node;
    double sum = 0;
    double n = 0;
};

// Child key: the joint action pair PLUS the resulting active pair. Open-loop
// re-simulation means one joint action can lead to different actives (a KO
// and its greedy replacement in one sample, a survive in another); a child
// node's action lists are built from the first state that reaches it, so a
// node must only ever see states with the actives it was built for. The
// root's payoff matrix sums every child of a pair regardless of actives.
using ChildKey = std::tuple<size_t, size_t, size_t, size_t, uint64_t>;

struct Node {
    SideStats us, them;
    double visits = 0;
    // Children keyed by joint action + resulting actives. No cached child
    // STATES: the turn is re-simulated with sampled chance events on every
    // visit (open-loop MCTS), so a node's statistics average over the real
    // outcome distribution — an 80%-accurate lethal hit shows up as ~80%
    // losses instead of one frozen "expected damage" state that survives it.
    std::map<ChildKey, Child> children;
};

void initNode(Node& node, const SimState& s, const data::Dex& dex, const RootContext& ctx) {
    node.us.actions =
        search::legalActionsFor(s.us, true, dex, &ctx.usSwitchVeto, &s.them.mons[s.them.active]);
    node.them.actions =
        search::legalActionsFor(s.them, true, dex, nullptr, &s.us.mons[s.us.active]);
    search::filterUselessMoves(node.us.actions, s, true, dex, ctx);
    search::filterUselessMoves(node.them.actions, s, false, dex, ctx);
    if (node.us.actions.empty()) node.us.actions.push_back({Action::Move, "", 0, false});
    if (node.them.actions.empty()) node.them.actions.push_back({Action::Move, "", 0, false});
    node.us.visits.assign(node.us.actions.size(), 0);
    node.us.total.assign(node.us.actions.size(), 0);
    node.them.visits.assign(node.them.actions.size(), 0);
    node.them.total.assign(node.them.actions.size(), 0);
    // Imitation prior over THEIR actions, once per node (our side stays UCB1).
    node.them.priors = policy::opponentActionPriors(s, node.them.actions, dex);
}

// One MCTS iteration: descend by decoupled UCB1 / PUCT, expand, evaluate,
// backprop. Returns the leaf value from OUR perspective in [0,1].
double iterate(Node& node, const SimState& s, const data::Dex& dex, const RootContext& ctx,
               double rootEval, int depthLeft, std::mt19937& rng) {
    // Terminal or depth cap. Their side is tested FIRST so a simultaneous
    // last-mon double KO (Explosion / recoil / Life Orb trades) scores the
    // 0.5 tie the server gives it, not a loss (audit S20).
    if (!sideAlive(s.them) && s.them.hiddenCount == 0) return sideAlive(s.us) ? 1.0 : 0.5;
    if (!sideAlive(s.us)) return 0.0;
    if (depthLeft <= 0) return leafValue(s, dex, ctx, rootEval);

    if (node.us.actions.empty()) initNode(node, s, dex, ctx);

    const size_t ui = node.us.pickUcb(node.visits, rng);
    const size_t ti = node.them.pickPuct(node.visits, rng);

    // Re-simulate this joint action with sampled chance events — every visit
    // draws a fresh outcome (hit/miss, damage roll, full-turn status loss).
    const SimState next =
        search::simulateTurn(s, node.us.actions[ui], node.them.actions[ti], dex, &rng);
    const ChildKey key{ui, ti, next.us.active, next.them.active, legalityKey(next)};
    double value;
    auto child = node.children.find(key);
    if (child == node.children.end()) {
        // Expand: evaluate this sampled outcome as the leaf.
        value = (!sideAlive(next.them) && next.them.hiddenCount == 0)
                    ? (sideAlive(next.us) ? 1.0 : 0.5)
                : !sideAlive(next.us) ? 0.0
                                      : leafValue(next, dex, ctx, rootEval);
        child = node.children.emplace(key, Child{}).first;
        child->second.node = std::make_unique<Node>();
    } else {
        // Descend into the child with THIS visit's sampled state (iterate's
        // entry checks handle a sample that ended the game).
        value = iterate(*child->second.node, next, dex, ctx, rootEval, depthLeft - 1, rng);
    }
    child->second.sum += value;
    child->second.n += 1;

    node.visits += 1;
    node.us.visits[ui] += 1;
    node.us.total[ui] += value;
    node.them.visits[ti] += 1;
    node.them.total[ti] += 1.0 - value;  // decoupled: they maximize our loss
    return value;
}

}  // namespace

std::vector<double> regretMatchRow(const std::vector<std::vector<double>>& q, int iterations) {
    const size_t m = q.size();
    if (m == 0) return {};
    const size_t n = q[0].size();
    if (n == 0) return std::vector<double>(m, 1.0 / m);
    std::vector<double> regU(m, 0.0), regT(n, 0.0), su(m, 1.0 / m), st(n, 1.0 / n);
    std::vector<double> avg(m, 0.0), u(m), v(n);
    const auto strategy = [](const std::vector<double>& reg, std::vector<double>& s) {
        double sum = 0;
        for (double r : reg) sum += std::max(0.0, r);
        if (sum <= 0) {
            std::fill(s.begin(), s.end(), 1.0 / s.size());
            return;
        }
        for (size_t i = 0; i < s.size(); ++i) s[i] = std::max(0.0, reg[i]) / sum;
    };
    for (int t = 1; t <= iterations; ++t) {
        strategy(regU, su);
        strategy(regT, st);
        // ev = su^T q st is the same bilinear form from both sides.
        double ev = 0;
        for (size_t i = 0; i < m; ++i) {
            u[i] = 0;
            for (size_t j = 0; j < n; ++j) u[i] += st[j] * q[i][j];
            ev += su[i] * u[i];
        }
        for (size_t j = 0; j < n; ++j) {
            v[j] = 0;
            for (size_t i = 0; i < m; ++i) v[j] += su[i] * q[i][j];
        }
        // RM+: clamp cumulative regrets at zero (faster convergence, no
        // stale negative regret to dig out of).
        for (size_t i = 0; i < m; ++i) regU[i] = std::max(0.0, regU[i] + (u[i] - ev));
        for (size_t j = 0; j < n; ++j) regT[j] = std::max(0.0, regT[j] + (ev - v[j]));
        // Linear averaging: later iterates weigh more.
        for (size_t i = 0; i < m; ++i) avg[i] += t * su[i];
    }
    double total = 0;
    for (double a : avg) total += a;
    if (total <= 0) return std::vector<double>(m, 1.0 / m);
    for (double& a : avg) a /= total;
    return avg;
}

std::vector<PolicyEntry> runSearch(const SimState& root, const data::Dex& dex,
                                   const SearchOptions& opts, int* iterationsOut,
                                   const RootContext& ctx) {
    static thread_local std::mt19937 threadRng{std::random_device{}()};
    std::mt19937 seededRng;
    if (opts.seed) seededRng.seed(*opts.seed);
    std::mt19937& rng = opts.seed ? seededRng : threadRng;
    const int timeBudgetMs = opts.timeBudgetMs;
    // Fresh damage memo per search (the memo is also size-capped; this just
    // keeps the CALC_PROFILE hit rate a clean per-search number).
    battle::calc::clearDamageMemo();
#ifdef BOT_BENCH
    const uint64_t calcCalls0 = battle::calc::estimateDamageCalls();
    const uint64_t calcHits0 = battle::calc::estimateDamageMemoHits();
#endif
    Node rootNode;
    initNode(rootNode, root, dex, ctx);
    const double rootEval = search::evaluate(root, dex, ctx);

    const auto start = std::chrono::steady_clock::now();
    int iterations = 0;
    while (true) {
        iterate(rootNode, root, dex, ctx, rootEval, /*depthLeft=*/12, rng);
        ++iterations;
        if (opts.maxIterations > 0 && iterations >= opts.maxIterations) break;
        if (timeBudgetMs > 0 && iterations % 256 == 0) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
            if (ms >= timeBudgetMs) break;
        }
        // Runaway backstop, far above what a 750 ms world budget reaches
        // (was 200k, which the calc-memo speedup turned into the binding
        // limit).
        if (iterations >= 2000000) break;
    }
    if (iterationsOut) *iterationsOut = iterations;
#ifdef BOT_BENCH
    // Throughput instrumentation (-DBOT_BENCH=ON builds only).
    if (std::getenv("MCTS_ITER_LOG")) {
        std::fprintf(stderr, "[mcts] iterations=%d budget=%dms\n", iterations, timeBudgetMs);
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
#endif

    // Root payoff matrix from the joint table (every child of a joint pair,
    // whatever actives it led to). A pair the tree never sampled falls back
    // to our row's marginal average (0.5 if unvisited): unknown, not
    // adversarially bad.
    const size_t m = rootNode.us.actions.size(), n = rootNode.them.actions.size();
    std::vector<std::vector<double>> pairSum(m, std::vector<double>(n, 0.0));
    std::vector<std::vector<double>> pairN(m, std::vector<double>(n, 0.0));
    for (const auto& [key, child] : rootNode.children) {
        pairSum[std::get<0>(key)][std::get<1>(key)] += child.sum;
        pairN[std::get<0>(key)][std::get<1>(key)] += child.n;
    }
    std::vector<std::vector<double>> q(m, std::vector<double>(n, 0.5));
    for (size_t i = 0; i < m; ++i) {
        const double rowAvg =
            rootNode.us.visits[i] > 0 ? rootNode.us.total[i] / rootNode.us.visits[i] : 0.5;
        for (size_t j = 0; j < n; ++j) {
            q[i][j] = pairN[i][j] > 0 ? pairSum[i][j] / pairN[i][j] : rowAvg;
        }
    }
    const std::vector<double> mix = regretMatchRow(q);

    std::vector<PolicyEntry> policy;
    for (size_t i = 0; i < m; ++i) {
        PolicyEntry e;
        e.action = rootNode.us.actions[i];
        e.weight = rootNode.us.visits[i];
        e.avgScore = rootNode.us.visits[i] > 0 ? rootNode.us.total[i] / rootNode.us.visits[i] : 0;
        e.mixProb = i < mix.size() ? mix[i] : 0.0;
        policy.push_back(e);
    }
    return policy;
}

uint64_t legalityKey(const search::SimState& s) {
    // FNV-1a over the fields legalActions / lockedClick read.
    uint64_t h = 1469598103934665603ULL;
    const auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    const auto str = [&](const std::string& v) {
        for (unsigned char c : v) mix(c);
        mix(0xff);
    };
    for (const search::SimSide* side : {&s.us, &s.them}) {
        const search::SimMon& m = side->mons[side->active];
        str(search::lockedClick(m));
        mix(static_cast<uint64_t>(m.mustRecharge) | (static_cast<uint64_t>(m.tauntTurns > 0) << 1) |
            (static_cast<uint64_t>(m.healBlockTurns > 0) << 2) |
            (static_cast<uint64_t>(m.throatChopTurns > 0) << 3) |
            (static_cast<uint64_t>(m.lockedMoveTurns > 0) << 4) |
            (static_cast<uint64_t>(!m.chargingMove.empty()) << 5) |
            (static_cast<uint64_t>(m.partialTrapTurns > 0) << 6) |
            (static_cast<uint64_t>(m.turnsOnField > 0) << 7));
        str(m.lastMove);  // cantusetwice
        mix(0x77);
    }
    return h;
}

}  // namespace bot::mcts
