#include "bot/search/mcts.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <unordered_map>

#include "bot/eval/policy_prior.h"
#include "bot/search/search_internal.h"
#include "util/parallel.h"

namespace bot::mcts {

namespace {

using search::Action;
using search::leafValue;
using search::RootContext;
using search::sideAlive;
using search::SimState;

// One sampled world of a (shared) search: its root, context and the eval
// the leaf sigmoid is centred on. K = 1 for the per-world tree.
struct World {
    const SimState* root = nullptr;
    const RootContext* ctx = nullptr;
    double rootEval = 0;
    int index = 0;
};

// Per-side statistics of a node. `rows` is the UNION over the worlds
// that reached the node (Step 7 shared tree; a single-world tree's union is
// just that world's list), `key` the canonical id per entry. Visits and
// values pool across worlds — the information-set abstraction: one
// statistic per action WE can tell apart, whatever the hidden set behind it.
struct ActionStat {
    Action action;
    uint64_t key = 0;
    double visits = 0;
    double total = 0;   // accumulated score, from the acting side's view
    double regret = 0;  // interior RM+: cumulative positive regret
    uint32_t base = 0;  // first row of the same click (differs from the row's own
                        // index only when their rows are kept per world)
    int world = -1;     // the world a per-world row belongs to
};

struct SideStats {
    std::vector<ActionStat> rows;

    size_t add(const Action& a, uint64_t key) {
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].key == key) return i;
        }
        rows.push_back({a, key});
        rows.back().base = static_cast<uint32_t>(rows.size() - 1);
        return rows.size() - 1;
    }

    // A row of world `w` only; `base` still names the click itself.
    size_t addForWorld(const Action& a, uint64_t key, int w) {
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].key == key && rows[i].world == w) return i;
        }
        uint32_t base = static_cast<uint32_t>(rows.size());
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].key == key) {
                base = rows[i].base;
                break;
            }
        }
        rows.push_back({a, key});
        rows.back().base = base;
        rows.back().world = w;
        return rows.size() - 1;
    }

    // Random unvisited legal action, or SIZE_MAX once every legal action
    // has a visit.
    size_t pickUnvisited(const std::vector<size_t>& legal, std::mt19937& rng) const {
        size_t unvisited = 0;
        for (const size_t i : legal) unvisited += rows[i].visits == 0;
        if (unvisited == 0) return SIZE_MAX;
        size_t skip = std::uniform_int_distribution<size_t>(0, unvisited - 1)(rng);
        for (const size_t i : legal) {
            if (rows[i].visits == 0 && skip-- == 0) return i;
        }
        return SIZE_MAX;
    }

    size_t pickUcb(const std::vector<size_t>& legal, double parentVisits, std::mt19937& rng) const {
        // Try unvisited first (random order breaks ties).
        const size_t u = pickUnvisited(legal, rng);
        if (u != SIZE_MAX) return u;
        double best = -1e18;
        size_t bestIdx = legal.front();
        const double logN = std::log(std::max(1.0, parentVisits));
        for (const size_t i : legal) {
            const double ucb = rows[i].total / rows[i].visits + std::sqrt(2.0 * logN / rows[i].visits);
            if (ucb > best) {
                best = ucb;
                bestIdx = i;
            }
        }
        return bestIdx;
    }

    // PUCT with the imitation prior (AlphaZero form, c_puct = 1.25 as shipped): same
    // unvisited-first policy, then Q + c * P * sqrt(N) / (1 + n). `priors`
    // is per LEGAL entry (empty = uniform).
    size_t pickPuct(const std::vector<size_t>& legal, const std::vector<double>& priors,
                    double parentVisits, double c, double fpu, std::mt19937& rng) const {
        double untried = 0;
        if (fpu < 0) {
            const size_t u = pickUnvisited(legal, rng);
            if (u != SIZE_MAX) return u;
        } else {
            double sum = 0, n = 0;
            for (const size_t i : legal) sum += rows[i].total, n += rows[i].visits;
            if (n == 0 && priors.empty()) return pickUnvisited(legal, rng);
            untried = n > 0 ? sum / n - fpu : 0.0;
        }
        double best = -1e18;
        size_t bestIdx = legal.front();
        const double sqrtN = std::sqrt(std::max(1.0, parentVisits));
        const double flatP = 1.0 / static_cast<double>(legal.size());
        for (size_t k = 0; k < legal.size(); ++k) {
            const size_t i = legal[k];
            const double p = priors.empty() ? flatP : priors[k];
            const double q = rows[i].visits > 0 ? rows[i].total / rows[i].visits : untried;
            const double puct = q + c * p * sqrtN / (1.0 + rows[i].visits);
            if (puct > best) {
                best = puct;
                bestIdx = i;
            }
        }
        return bestIdx;
    }

    // Interior regret matching (gate_interior_rm): the RM+ strategy over
    // the legal entries, 10% uniform exploration mixed in; falls back to
    // the caller's bandit pick (SIZE_MAX) until every legal entry has a
    // visit and the node has seen enough samples for the regrets to mean
    // anything.
    size_t pickRegret(const std::vector<size_t>& legal, double parentVisits,
                      std::mt19937& rng) const {
        if (parentVisits < 4.0 * static_cast<double>(legal.size())) return SIZE_MAX;
        std::vector<double> w(legal.size(), 0.0);
        double sum = 0;
        for (size_t k = 0; k < legal.size(); ++k) {
            if (rows[legal[k]].visits == 0) return SIZE_MAX;
            w[k] = std::max(0.0, rows[legal[k]].regret);
            sum += w[k];
        }
        const double eps = 0.10;
        for (size_t k = 0; k < legal.size(); ++k) {
            w[k] = (sum > 0 ? (1.0 - eps) * w[k] / sum : 0.0) +
                   eps / static_cast<double>(legal.size());
        }
        std::discrete_distribution<size_t> dist(w.begin(), w.end());
        return legal[dist(rng)];
    }
};

struct Node;

// Child key: the joint action pair (union indices) PLUS the resulting active
// pair and legality fingerprint. Open-loop re-simulation means one joint
// action can lead to different actives (a KO and its replacement in one
// sample, a survive in another); a child node's action lists are built
// from the first state that reaches it, so a node must only ever see states
// with the actives (and legal-action shape) it was built for. The root's
// payoff matrix sums every child of a pair regardless of actives.
struct ChildKey {
    uint32_t us = 0, them = 0;  // union indices of the joint action
    uint8_t usActive = 0, themActive = 0;
    uint64_t legality = 0;
    bool operator==(const ChildKey&) const = default;
    uint64_t hash() const {
        uint64_t h = legality ^ (static_cast<uint64_t>(us) << 40 | static_cast<uint64_t>(them) << 16 |
                                 static_cast<uint64_t>(usActive) << 8 | themActive);
        h *= 0x9E3779B97F4A7C15ull;
        return h ^ (h >> 32);
    }
};

// One joint-action child plus the value sum backed up through that pair —
// the root's joint table IS the payoff matrix regret matching solves.
struct Child {
    ChildKey key;
    std::unique_ptr<Node> node;
    double sum = 0;
    double n = 0;
};

// A node's children in creation order. Few enough to scan at most nodes;
// past kScan an open-addressed index (entry + 1, 0 = free) finds them.
class Children {
public:
    // The child for `key`; `created` says whether it is new (no node yet).
    Child& at(const ChildKey& key, bool& created) {
        created = false;
        if (index_.empty()) {
            for (Child& c : items_) {
                if (c.key == key) return c;
            }
        } else {
            const size_t mask = index_.size() - 1;
            for (size_t i = key.hash() & mask; index_[i] != 0; i = (i + 1) & mask) {
                Child& c = items_[index_[i] - 1];
                if (c.key == key) return c;
            }
        }
        created = true;
        items_.push_back(Child{key, nullptr, 0, 0});
        if (items_.size() > kScan) {
            if (items_.size() * 2 > index_.size()) {
                index_.assign(std::max<size_t>(64, index_.size() * 2), 0);
                for (size_t i = 0; i < items_.size(); ++i) place(i);
            } else {
                place(items_.size() - 1);
            }
        }
        return items_.back();
    }
    auto begin() const { return items_.begin(); }
    auto end() const { return items_.end(); }

private:
    static constexpr size_t kScan = 12;
    void place(size_t item) {
        const size_t mask = index_.size() - 1;
        size_t i = items_[item].key.hash() & mask;
        while (index_[i] != 0) i = (i + 1) & mask;
        index_[i] = static_cast<uint32_t>(item + 1);
    }
    std::vector<Child> items_;
    std::vector<uint32_t> index_;
};


// One world's slice of a node: which union entries are legal for it (in
// that world's own generation order) and the prior over its legal THEM
// entries. Built the first time the world reaches the node.
struct WorldView {
    bool built = false;
    double visits = 0;
    std::vector<size_t> us, them;
    std::vector<double> themPriors;  // per `them` entry; empty = uniform
    std::vector<double> usPriors;    // gate_our_prior; empty = uniform
};

struct Node {
    explicit Node(size_t worlds) : views(worlds) {}
    SideStats us, them;
    double visits = 0;
    bool isRoot = false;
    // Step 7 forced-choice node: a side (or both) owes a replacement; the
    // transition is applyReplacement, not a turn, and costs no depth.
    bool replacement = false;
    std::vector<WorldView> views;
    // Children keyed by joint action + resulting actives. No cached child
    // STATES: the turn is re-simulated with sampled chance events on every
    // visit (open-loop MCTS), so a node's statistics average over the real
    // outcome distribution — an 80%-accurate lethal hit shows up as ~80%
    // losses instead of one frozen "expected damage" state that survives it.
    Children children;
    // Interior RM and the informed opponent's root: the joint table (ui << 32 | ti) -> (sum, n).
    std::unordered_map<uint64_t, std::pair<double, double>> pairs;
};

uint64_t mixKey(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h;
}

// The union action lists of a node grow by appending, so a world's legal
// entries are recorded as union indices in the world's own order — the
// per-world tree's pick order is unchanged by construction.
void buildView(Node& node, const SimState& s, const World& w, const data::Dex& dex,
               bool informed) {
    WorldView& view = node.views[static_cast<size_t>(w.index)];
    const RootContext& ctx = *w.ctx;
    const bool usPending = s.deferReplacement && search::replacementPending(s.us);
    const bool themPending = s.deferReplacement && search::replacementPending(s.them);
    const bool firstBuild = node.us.rows.empty() && node.them.rows.empty();
    if (firstBuild) node.replacement = usPending || themPending;
    std::vector<Action> ours, theirs;
    if (node.replacement) {
        const auto bench = [](const search::SimSide& side, bool pending) {
            std::vector<Action> out;
            if (pending) {
                for (size_t i = 0; i < side.mons.size(); ++i) {
                    if (i != side.active && !side.mons[i].fainted()) {
                        out.push_back(Action::switchIn(i));
                    }
                }
            }
            if (out.empty()) out.push_back(Action::noop());
            return out;
        };
        ours = bench(s.us, usPending);
        theirs = bench(s.them, themPending);
    } else {
        // Mid-pivot (themMustMove) our mon is already on its way out: nothing
        // traps it.
        ours = search::legalActionsFor(
            s.us, !(ctx.trappedNow && node.isRoot), dex, &ctx.usSwitchVeto,
            ctx.themMustMove && node.isRoot ? nullptr : &s.them.mons[s.them.active]);
        theirs = search::legalActionsFor(s.them, !(ctx.themMustMove && node.isRoot), dex, nullptr,
                                         &s.us.mons[s.us.active]);
        search::filterUselessMoves(ours, s, true, dex, ctx);
        search::filterUselessMoves(theirs, s, false, dex, ctx);
        if (ctx.treeReplacement) {
            ours = search::expandPivotTargets(ours, s.us);
            theirs = search::expandPivotTargets(theirs, s.them);
        }
        if (ours.empty()) ours.push_back(Action::noop());
        if (theirs.empty()) theirs.push_back(Action::noop());
    }
    view.us.reserve(ours.size());
    view.them.reserve(theirs.size());
    if (firstBuild) {
        node.us.rows.reserve(ours.size());
        node.them.rows.reserve(theirs.size());
    }
    for (const Action& a : ours) view.us.push_back(node.us.add(a, canonicalActionKey(a, s.us)));
    for (const Action& a : theirs) {
        const uint64_t key = canonicalActionKey(a, s.them);
        view.them.push_back(informed ? node.them.addForWorld(a, key, w.index)
                                     : node.them.add(a, key));
    }
    // Imitation prior over THEIR actions, once per (node, world); our side
    // stays UCB1. A replacement node's prior is uniform over the bench.
    if (!node.replacement && !ctx.uniformPrior) {
        view.themPriors = policy::opponentActionPriors(s, theirs, dex, ctx.theirPrior);
        // A pivot expanded into per-target rows keeps the MOVE's prior mass:
        // split it evenly over the targets.
        if (ctx.treeReplacement && view.themPriors.size() == theirs.size()) {
            for (size_t i = 0; i < theirs.size(); ++i) {
                if (theirs[i].pivotTo < 0) continue;
                int count = 0;
                for (const Action& b : theirs) {
                    if (b.kind == Action::Move && b.moveId == theirs[i].moveId &&
                        b.tera == theirs[i].tera) {
                        ++count;
                    }
                }
                if (count > 1) view.themPriors[i] /= count;
            }
        }
    }
    if (!node.replacement && ctx.ourPrior > 0) {
        // The same model asked about us: swap the sides, drop what is only
        // known about them.
        SimState mirror = s;
        std::swap(mirror.us, mirror.them);
        mirror.themProfile = {};
        mirror.themStayStreak = -1;  // unknown
        view.usPriors = policy::opponentActionPriors(mirror, ours, dex, ctx.ourPrior);
    }
    view.built = true;
}

// Leaf value of a sampled state: a pending replacement (Step 7) is priced
// as the greedy physics would have resolved it, so leaves sit on the same
// scale as the shipped tree's.
double leafOf(const SimState& s, const World& w, const data::Dex& dex) {
    if (s.deferReplacement &&
        (search::replacementPending(s.us) || search::replacementPending(s.them))) {
        const auto r = std::make_unique<SimState>(s);  // heap: under the tree recursion
        search::resolvePendingReplacements(*r, dex);
        return leafValue(*r, dex, *w.ctx, w.rootEval);
    }
    return leafValue(s, dex, *w.ctx, w.rootEval);
}

double terminalOrLeaf(const SimState& s, const World& w, const data::Dex& dex) {
    // Their side is tested FIRST so a simultaneous last-mon double KO
    // (Explosion / recoil / Life Orb trades) goes to whoever fainted last.
    if (themDefeated(s)) return sideAlive(s.us) ? 1.0 : s.doubleKoValue();
    if (!sideAlive(s.us)) return 0.0;
    return leafOf(s, w, dex);
}

struct Tree {
    const data::Dex& dex;
    std::vector<World> worlds;
    bool interiorRm = false;
    bool informed = false;  // SearchOptions::informedOpponent
    SearchStats stats;
    // The root's joint pick of the current iteration (tripwire above).
    Action lastRootUs, lastRootThem;
};

// One MCTS iteration in world `w`: descend by decoupled UCB1 / PUCT (or the
// interior RM+ strategy), expand, evaluate, backprop. Returns the leaf value
// from OUR perspective in [0,1].
double iterate(Node& node, const SimState& s, const World& w, Tree& t, int depthLeft,
               std::mt19937& rng) {
    if (themDefeated(s)) return sideAlive(s.us) ? 1.0 : s.doubleKoValue();
    if (!sideAlive(s.us)) return 0.0;
    if (depthLeft <= 0) return leafOf(s, w, t.dex);

    WorldView& view = node.views[static_cast<size_t>(w.index)];
    if (!view.built) buildView(node, s, w, t.dex, t.informed);
    if (node.replacement) ++t.stats.replacementNodes;

    size_t ui = SIZE_MAX, ti = SIZE_MAX;
    bool rmPick = false;
    if (t.interiorRm && !node.replacement) {
        ui = node.us.pickRegret(view.us, node.visits, rng);
        if (ui != SIZE_MAX) {
            ti = node.them.pickRegret(view.them, node.visits, rng);
            rmPick = ti != SIZE_MAX;
        }
    }
    if (!rmPick) {
        const double themVisits = t.informed ? view.visits : node.visits;
        ui = w.ctx->ourPuct ? node.us.pickPuct(view.us, view.usPriors, node.visits, w.ctx->puct, w.ctx->fpu, rng)
                            : node.us.pickUcb(view.us, node.visits, rng);
        ti = w.ctx->uniformPrior
                 ? node.them.pickUcb(view.them, themVisits, rng)
                 : node.them.pickPuct(view.them, view.themPriors, themVisits, w.ctx->puct, w.ctx->fpu,
                                       rng);
    } else {
        ++t.stats.interiorRmPicks;
    }
    // gate_root_explore: a row that starts slowly is judged on a handful of
    // shallow samples while the early leader takes every other visit, so one
    // visit in four goes round the root rows in turn.
    const bool exploring = w.ctx->rootExplore && depthLeft == 12 && !rmPick &&
                           static_cast<uint64_t>(node.visits) % 4 == 3;
    if (exploring) ui = view.us[static_cast<uint64_t>(node.visits) / 4 % view.us.size()];

    if (depthLeft == 12) {  // the root
        t.lastRootUs = node.us.rows[ui].action;
        t.lastRootThem = node.them.rows[ti].action;
    }
    const int childDepth = node.replacement ? depthLeft : depthLeft - 1;
    const SimState next = [&] {
        const Action& a = node.us.rows[ui].action;
        const Action& b = node.them.rows[ti].action;
        // Re-simulate this joint action with sampled chance events — every
        // visit draws a fresh outcome (hit/miss, damage roll, full-turn
        // status loss).
        if (!node.replacement) return search::simulateTurn(s, a, b, t.dex, &rng);
        // Forced choice: the chosen mons come in, no turn passes.
        SimState r = s;
        if (a.kind == Action::Switch && b.kind == Action::Switch) {
            search::applyReplacements(r, a.switchTo, b.switchTo, t.dex);
        } else if (a.kind == Action::Switch) {
            search::applyReplacement(r, true, a.switchTo, t.dex);
        } else if (b.kind == Action::Switch) {
            search::applyReplacement(r, false, b.switchTo, t.dex);
        }
        return r;
    }();
    const ChildKey key{static_cast<uint32_t>(ui), node.them.rows[ti].base,
                       static_cast<uint8_t>(next.us.active), static_cast<uint8_t>(next.them.active),
                       legalityKey(next)};
    double value;
    bool created = false;
    // Stays valid through the recursion: only this node's own iterate adds
    // to its child list, and a descendant is never this node.
    Child& child = node.children.at(key, created);
    if (created) {
        // Expand: evaluate this sampled outcome as the leaf.
        value = terminalOrLeaf(next, w, t.dex);
        child.node = std::make_unique<Node>(t.worlds.size());
    } else {
        // Descend into the child with THIS visit's sampled state (iterate's
        // entry checks handle a sample that ended the game).
        value = iterate(*child.node, next, w, t, childDepth, rng);
    }
    child.sum += value;
    child.n += 1;

    node.visits += 1;
    // By index: the recursion never touches this node, but keep it plain.
    node.views[static_cast<size_t>(w.index)].visits += 1;
    if (t.informed && node.isRoot) {
        auto& pr = node.pairs[(static_cast<uint64_t>(ui) << 32) | ti];
        pr.first += value;
        pr.second += 1;
    }
    node.us.rows[ui].visits += 1;
    node.us.rows[ui].total += value;
    if (!exploring) {  // their replies answer what we would play, not our probes
        node.them.rows[ti].visits += 1;
        node.them.rows[ti].total += 1.0 - value;  // decoupled: they maximize our loss
    }

    if (t.interiorRm && !node.replacement) {
        // Joint table + regret update (RM+): each legal row's counterfactual
        // value against the sampled column is its pair mean when the pair
        // has been sampled, else its marginal mean.
        auto& pr = node.pairs[(static_cast<uint64_t>(ui) << 32) | ti];
        pr.first += value;
        pr.second += 1;
        const auto pairMean = [&](size_t i, size_t j, double fallback) {
            const auto it = node.pairs.find((static_cast<uint64_t>(i) << 32) | j);
            return it != node.pairs.end() && it->second.second > 0
                       ? it->second.first / it->second.second
                       : fallback;
        };
        for (const size_t i : view.us) {
            const double marginal =
                node.us.rows[i].visits > 0 ? node.us.rows[i].total / node.us.rows[i].visits : value;
            const double u = pairMean(i, ti, marginal);
            node.us.rows[i].regret = std::max(0.0, node.us.rows[i].regret + (u - value));
        }
        for (const size_t j : view.them) {
            const double marginal =
                node.them.rows[j].visits > 0 ? node.them.rows[j].total / node.them.rows[j].visits : 1.0 - value;
            const double u = 1.0 - pairMean(ui, j, 1.0 - marginal);
            node.them.rows[j].regret = std::max(0.0, node.them.rows[j].regret + (u - (1.0 - value)));
        }
    }
    return value;
}

// The root's raw statistics, mergeable across replicas by canonical key.
struct RootTable {
    std::vector<Action> us, them;
    std::vector<uint64_t> usKeys, themKeys;
    std::vector<int> themWorld;  // -1, or the one world the column belongs to
    std::vector<double> usVisits, usTotal;
    // Joint sums per (us index, them index) of THIS table.
    std::vector<std::vector<double>> pairSum, pairN;
};

RootTable tableOf(const Node& root, bool informed) {
    RootTable t;
    for (const ActionStat& row : root.us.rows) {
        t.us.push_back(row.action);
        t.usKeys.push_back(row.key);
        t.usVisits.push_back(row.visits);
        t.usTotal.push_back(row.total);
    }
    for (const ActionStat& row : root.them.rows) {
        t.them.push_back(row.action);
        t.themKeys.push_back(row.key);
        t.themWorld.push_back(row.world);
    }
    const size_t m = t.us.size(), n = t.them.size();
    t.pairSum.assign(m, std::vector<double>(n, 0.0));
    t.pairN.assign(m, std::vector<double>(n, 0.0));
    if (informed) {  // children pool the worlds; the pair table does not
        for (const auto& [key, sum] : root.pairs) {
            t.pairSum[key >> 32][key & 0xFFFFFFFFu] += sum.first;
            t.pairN[key >> 32][key & 0xFFFFFFFFu] += sum.second;
        }
        return t;
    }
    // Every child of a joint pair, whatever actives it led to.
    for (const Child& child : root.children) {
        t.pairSum[child.key.us][child.key.them] += child.sum;
        t.pairN[child.key.us][child.key.them] += child.n;
    }
    return t;
}

// Merge `from` into `into` by canonical key (replica merge of the shared
// tree). A single table merges into an empty one as itself.
void mergeTable(RootTable& into, const RootTable& from) {
    const auto index = [](std::vector<Action>& acts, std::vector<uint64_t>& keys, const Action& a,
                          uint64_t key) {
        for (size_t i = 0; i < keys.size(); ++i) {
            if (keys[i] == key) return i;
        }
        acts.push_back(a);
        keys.push_back(key);
        return keys.size() - 1;
    };
    std::vector<size_t> mapUs(from.us.size()), mapThem(from.them.size());
    for (size_t i = 0; i < from.us.size(); ++i) {
        mapUs[i] = index(into.us, into.usKeys, from.us[i], from.usKeys[i]);
    }
    for (size_t j = 0; j < from.them.size(); ++j) {
        size_t at = 0;
        while (at < into.them.size() && (into.themKeys[at] != from.themKeys[j] ||
                                         into.themWorld[at] != from.themWorld[j])) {
            ++at;
        }
        if (at == into.them.size()) {
            into.them.push_back(from.them[j]);
            into.themKeys.push_back(from.themKeys[j]);
            into.themWorld.push_back(from.themWorld[j]);
        }
        mapThem[j] = at;
    }
    into.usVisits.resize(into.us.size(), 0.0);
    into.usTotal.resize(into.us.size(), 0.0);
    for (auto& row : into.pairSum) row.resize(into.them.size(), 0.0);
    for (auto& row : into.pairN) row.resize(into.them.size(), 0.0);
    into.pairSum.resize(into.us.size(), std::vector<double>(into.them.size(), 0.0));
    into.pairN.resize(into.us.size(), std::vector<double>(into.them.size(), 0.0));
    for (size_t i = 0; i < from.us.size(); ++i) {
        into.usVisits[mapUs[i]] += from.usVisits[i];
        into.usTotal[mapUs[i]] += from.usTotal[i];
        for (size_t j = 0; j < from.them.size(); ++j) {
            into.pairSum[mapUs[i]][mapThem[j]] += from.pairSum[i][j];
            into.pairN[mapUs[i]][mapThem[j]] += from.pairN[i][j];
        }
    }
}

// Root payoff matrix from the joint table. A pair the tree never sampled
// falls back to our row's marginal average (0.5 if unvisited): unknown, not
// adversarially bad.
std::vector<PolicyEntry> policyOf(const RootTable& t, const std::vector<double>& worldWeights,
                                  RootMatrix* matrixOut) {
    const size_t m = t.us.size(), n = t.them.size();
    std::vector<std::vector<double>> q(m, std::vector<double>(n, 0.5));
    for (size_t i = 0; i < m; ++i) {
        const double rowAvg = t.usVisits[i] > 0 ? t.usTotal[i] / t.usVisits[i] : 0.5;
        for (size_t j = 0; j < n; ++j) {
            q[i][j] = t.pairN[i][j] > 0 ? t.pairSum[i][j] / t.pairN[i][j] : rowAvg;
        }
    }
    if (matrixOut) *matrixOut = RootMatrix{t.usKeys, q};
    std::vector<double> mix;
    if (std::any_of(t.themWorld.begin(), t.themWorld.end(), [](int w) { return w >= 0; })) {
        std::vector<std::vector<std::vector<double>>> perWorld;
        std::vector<double> weights;
        for (size_t w = 0; w < worldWeights.size(); ++w) {
            std::vector<std::vector<double>> qw(m);
            for (size_t j = 0; j < n; ++j) {
                if (t.themWorld[j] != static_cast<int>(w)) continue;
                for (size_t i = 0; i < m; ++i) qw[i].push_back(q[i][j]);
            }
            if (m == 0 || qw[0].empty()) continue;
            perWorld.push_back(std::move(qw));
            weights.push_back(worldWeights[w]);
        }
        mix = regretMatchWorlds(perWorld, weights);
    } else {
        mix = regretMatchRow(q);
    }

    std::vector<PolicyEntry> policy;
    for (size_t i = 0; i < m; ++i) {
        PolicyEntry e;
        e.action = t.us[i];
        e.weight = t.usVisits[i];
        e.avgScore = t.usVisits[i] > 0 ? t.usTotal[i] / t.usVisits[i] : 0;
        e.mixProb = i < mix.size() ? mix[i] : 0.0;
        policy.push_back(e);
    }
    // Step 7: a pivot's per-target rows fold into ONE row per move (the
    // agent's root table is keyed by move): visits and mix summed, the
    // score visit-weighted, the action the most-visited target's.
    std::vector<PolicyEntry> folded;
    for (const PolicyEntry& e : policy) {
        PolicyEntry* row = nullptr;
        if (e.action.kind == Action::Move && e.action.pivotTo >= 0) {
            for (PolicyEntry& f : folded) {
                if (f.action.kind == Action::Move && f.action.moveId == e.action.moveId &&
                    f.action.tera == e.action.tera && f.action.pivotTo >= 0) {
                    row = &f;
                }
            }
        }
        if (!row) {
            folded.push_back(e);
            continue;
        }
        const double w = row->weight + e.weight;
        row->avgScore = w > 0 ? (row->avgScore * row->weight + e.avgScore * e.weight) / w : 0;
        if (e.weight > row->weight) row->action = e.action;
        row->weight = w;
        row->mixProb += e.mixProb;
    }
    return folded;
}

// Deterministic world schedule: the world furthest below its weight quota
// runs next (round-robin when the weights are equal).
size_t nextWorld(const std::vector<double>& weights, const std::vector<int>& counts,
                 int iterations) {
    size_t best = 0;
    double bestDeficit = -1e300;
    for (size_t w = 0; w < weights.size(); ++w) {
        const double deficit = weights[w] * iterations - counts[w];
        if (deficit > bestDeficit) {
            bestDeficit = deficit;
            best = w;
        }
    }
    return best;
}

// One replica: its own tree over every world, its own generator.
RootTable runReplica(Tree& t, const std::vector<SimState>& roots, const SearchOptions& opts,
                     std::optional<unsigned> seed, int maxIterations, int* iterationsOut) {
    static thread_local std::mt19937 threadRng{std::random_device{}()};
    std::mt19937 seededRng;
    if (seed) seededRng.seed(*seed);
    std::mt19937& rng = seed ? seededRng : threadRng;
    const int timeBudgetMs = opts.timeBudgetMs;
    // Fresh damage memo per search (the memo is also size-capped; this just
    // keeps the CALC_PROFILE hit rate a clean per-search number).
    battle::calc::clearDamageMemo();
#ifdef BOT_BENCH
    const uint64_t calcCalls0 = battle::calc::estimateDamageCalls();
    const uint64_t calcHits0 = battle::calc::estimateDamageMemoHits();
#endif
    const size_t K = t.worlds.size();
    std::vector<double> weights(K, 1.0);
    {
        double sum = 0;
        for (size_t w = 0; w < K; ++w) sum += std::max(0.0, t.worlds[w].ctx->worldWeight);
        if (sum > 0) {
            for (size_t w = 0; w < K; ++w) {
                weights[w] = std::max(0.0, t.worlds[w].ctx->worldWeight) / sum;
            }
        } else {
            for (double& x : weights) x = 1.0 / static_cast<double>(K);
        }
    }
    std::vector<int> counts(K, 0);
    Node rootNode(K);
    rootNode.isRoot = true;

    const auto start = std::chrono::steady_clock::now();
    int iterations = 0;
    while (true) {
        const size_t w = K == 1 ? 0 : nextWorld(weights, counts, iterations);
        ++counts[w];
        iterate(rootNode, roots[w], t.worlds[w], t, /*depthLeft=*/12, rng);
        ++iterations;
        if (K > 1) {
            const WorldView& v = rootNode.views[w];
            t.stats.illegalSkips += static_cast<int>(rootNode.them.rows.size() - v.them.size()) +
                                    static_cast<int>(rootNode.us.rows.size() - v.us.size());
            // Tripwire: the root pick this iteration made must be a click the
            // drawn world's actives can actually make.
            const auto canMake = [](const Action& a, const search::SimSide& side) {
                const search::SimMon& m = side.mons[side.active];
                if (a.kind == Action::Switch) {
                    return a.switchTo < side.mons.size() && !side.mons[a.switchTo].fainted();
                }
                return a.moveId.empty() || search::contains(m.moves, a.moveId);
            };
            if (!canMake(t.lastRootUs, roots[w].us) || !canMake(t.lastRootThem, roots[w].them)) {
                ++t.stats.illegalPicks;
            }
        }
        if (maxIterations > 0 && iterations >= maxIterations) break;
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
    t.stats.iterations += iterations;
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
    return tableOf(rootNode, t.informed);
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

std::vector<double> regretMatchWorlds(
    const std::vector<std::vector<std::vector<double>>>& worlds, const std::vector<double>& weights,
    int iterations) {
    const size_t K = worlds.size();
    if (K == 0) return {};
    const size_t m = worlds[0].size();
    if (m == 0) return {};
    double weightSum = 0;
    for (size_t w = 0; w < K; ++w) weightSum += weights[w];
    std::vector<double> p(K, 1.0 / static_cast<double>(K));
    if (weightSum > 0) {
        for (size_t w = 0; w < K; ++w) p[w] = weights[w] / weightSum;
    }
    const auto strategy = [](const std::vector<double>& reg, std::vector<double>& s) {
        double sum = 0;
        for (double r : reg) sum += r;
        for (size_t i = 0; i < s.size(); ++i) {
            s[i] = sum > 0 ? reg[i] / sum : 1.0 / static_cast<double>(s.size());
        }
    };
    std::vector<double> regU(m, 0.0), su(m), avg(m, 0.0), u(m);
    std::vector<std::vector<double>> regT(K), st(K);
    for (size_t w = 0; w < K; ++w) {
        regT[w].assign(worlds[w][0].size(), 0.0);
        st[w].resize(worlds[w][0].size());
    }
    for (int t = 1; t <= iterations; ++t) {
        strategy(regU, su);
        std::fill(u.begin(), u.end(), 0.0);
        for (size_t w = 0; w < K; ++w) {
            const auto& q = worlds[w];
            const size_t n = st[w].size();
            strategy(regT[w], st[w]);
            double ev = 0;
            for (size_t i = 0; i < m; ++i) {
                double row = 0;
                for (size_t j = 0; j < n; ++j) row += st[w][j] * q[i][j];
                u[i] += p[w] * row;
                ev += su[i] * row;
            }
            for (size_t j = 0; j < n; ++j) {
                double v = 0;
                for (size_t i = 0; i < m; ++i) v += su[i] * q[i][j];
                regT[w][j] = std::max(0.0, regT[w][j] + (ev - v));
            }
        }
        double ev = 0;
        for (size_t i = 0; i < m; ++i) ev += su[i] * u[i];
        for (size_t i = 0; i < m; ++i) {
            regU[i] = std::max(0.0, regU[i] + (u[i] - ev));
            avg[i] += t * su[i];
        }
    }
    double total = 0;
    for (double a : avg) total += a;
    if (total <= 0) return std::vector<double>(m, 1.0 / static_cast<double>(m));
    for (double& a : avg) a /= total;
    return avg;
}

void solveJointRoot(std::vector<std::vector<PolicyEntry>>& policies,
                    const std::vector<RootMatrix>& matrices, const std::vector<double>& weights) {
    std::vector<uint64_t> keys;
    std::vector<Action> actions;
    for (size_t w = 0; w < matrices.size(); ++w) {
        // Pivot targets fold policy rows, and then rows and entries disagree.
        if (policies[w].size() != matrices[w].usKeys.size()) return;
        for (size_t i = 0; i < matrices[w].usKeys.size(); ++i) {
            if (std::find(keys.begin(), keys.end(), matrices[w].usKeys[i]) != keys.end()) continue;
            keys.push_back(matrices[w].usKeys[i]);
            actions.push_back(policies[w][i].action);
        }
    }
    std::vector<std::vector<std::vector<double>>> aligned;
    std::vector<double> used;
    for (size_t w = 0; w < matrices.size(); ++w) {
        const RootMatrix& mat = matrices[w];
        if (mat.q.empty() || mat.q[0].empty()) continue;
        std::vector<double> worst = mat.q[0];
        for (const auto& row : mat.q) {
            for (size_t j = 0; j < row.size(); ++j) worst[j] = std::min(worst[j], row[j]);
        }
        std::vector<std::vector<double>> q(keys.size(), worst);
        for (size_t i = 0; i < mat.q.size(); ++i) {
            q[std::find(keys.begin(), keys.end(), mat.usKeys[i]) - keys.begin()] = mat.q[i];
        }
        aligned.push_back(std::move(q));
        used.push_back(weights[w]);
    }
    const std::vector<double> mix = regretMatchWorlds(aligned, used);
    if (mix.size() != keys.size()) return;
    for (size_t w = 0; w < policies.size(); ++w) {
        for (size_t k = 0; k < keys.size(); ++k) {
            const auto& own = matrices[w].usKeys;
            const size_t i = std::find(own.begin(), own.end(), keys[k]) - own.begin();
            if (i < own.size()) {
                policies[w][i].mixProb = mix[k];
            } else {  // unsearched here: carries only its share of the mix
                PolicyEntry e;
                e.action = actions[k];
                e.mixProb = mix[k];
                policies[w].push_back(e);
            }
        }
    }
}

std::vector<PolicyEntry> runSharedSearch(const std::vector<const SimState*>& rootPtrs,
                                         const std::vector<const RootContext*>& ctxPtrs,
                                         const data::Dex& dex, const SearchOptions& opts,
                                         int* iterationsOut) {
    const size_t K = rootPtrs.size();
    if (K == 0 || ctxPtrs.size() != K) return {};
    // Root copies carry the Step 7 physics switch; the rest is read-only.
    std::vector<SimState> roots;
    roots.reserve(K);
    std::vector<World> worlds(K);
    for (size_t w = 0; w < K; ++w) {
        roots.push_back(*rootPtrs[w]);
        roots.back().deferReplacement = ctxPtrs[w]->treeReplacement;
        worlds[w].root = &roots[w];
        worlds[w].ctx = ctxPtrs[w];
        worlds[w].rootEval = search::evaluate(roots[w], dex, *ctxPtrs[w]);
        worlds[w].index = static_cast<int>(w);
    }
    const int threads = std::max(1, opts.threads);
    // Root-parallel replicas: independent trees (no locks, no shared
    // mutable state), seeds derived from the search seed, root tables
    // merged by canonical key before the one RM+. T = 1 is the serial
    // search unchanged.
    std::vector<RootTable> tables(threads);
    std::vector<SearchStats> stats(threads);
    std::vector<int> iters(threads, 0);
    const int perReplica =
        opts.maxIterations > 0 ? (opts.maxIterations + threads - 1) / threads : 0;
    util::parallelFor(threads, threads, [&](int r) {
        Tree t{dex,           worlds,   opts.interiorRm, opts.informedOpponent && K > 1,
               SearchStats{}, Action{}, Action{}};
        std::optional<unsigned> seed;
        if (opts.seed) seed = *opts.seed + 0x9E3779B1u * static_cast<unsigned>(r);
        tables[r] = runReplica(t, roots, opts, seed, perReplica, &iters[r]);
        stats[r] = t.stats;
    });
    RootTable merged;
    int total = 0;
    SearchStats sum;
    for (int r = 0; r < threads; ++r) {
        if (r == 0) {
            merged = tables[0];
        } else {
            mergeTable(merged, tables[r]);
        }
        total += iters[r];
        sum.iterations += stats[r].iterations;
        sum.replacementNodes += stats[r].replacementNodes;
        sum.illegalSkips += stats[r].illegalSkips;
        sum.illegalPicks += stats[r].illegalPicks;
        sum.interiorRmPicks += stats[r].interiorRmPicks;
    }
    if (iterationsOut) *iterationsOut = total;
    if (opts.stats) *opts.stats = sum;
    std::vector<double> worldWeights;
    for (const RootContext* c : ctxPtrs) worldWeights.push_back(std::max(0.0, c->worldWeight));
    return policyOf(merged, worldWeights, opts.matrixOut);
}

std::vector<PolicyEntry> runSearch(const SimState& root, const data::Dex& dex,
                                   const SearchOptions& opts, int* iterationsOut,
                                   const RootContext& ctx) {
    SearchOptions o = opts;
    o.threads = 1;
    return runSharedSearch({&root}, {&ctx}, dex, o, iterationsOut);
}

uint64_t canonicalActionKey(const Action& a, const search::SimSide& side) {
    uint64_t h = 0x243F6A8885A308D3ull;
    if (a.kind == Action::Switch) {
        h = mixKey(h, 1);
        const uint32_t species =
            a.switchTo < side.mons.size() ? side.mons[a.switchTo].c.species.h : 0xFFFFFFFFu;
        h = mixKey(h, species);
        h = mixKey(h, a.switchTo);  // two slots of one species stay distinct
        return h;
    }
    h = mixKey(h, 2);
    h = mixKey(h, a.moveId.h);
    h = mixKey(h, a.tera ? 1 : 0);
    if (a.pivotTo >= 0) {
        const size_t p = static_cast<size_t>(a.pivotTo);
        h = mixKey(h, 3);
        h = mixKey(h, p < side.mons.size() ? side.mons[p].c.species.h : 0xFFFFFFFFu);
        h = mixKey(h, p);
    }
    return h;
}

uint64_t legalityKey(const search::SimState& s) {
    // Everything legalActions / lockedClick read, by symbol.
    uint64_t h = 1469598103934665603ULL;
    const auto mix = [&h](uint64_t v) {
        h = (h ^ v) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    };
    for (const search::SimSide* side : {&s.us, &s.them}) {
        const search::SimMon& m = side->mons[side->active];
        mix(search::lockedClick(m).h);
        mix(static_cast<uint64_t>(m.mustRecharge) | (static_cast<uint64_t>(m.tauntTurns > 0) << 1) |
            (static_cast<uint64_t>(m.healBlockTurns > 0) << 2) |
            (static_cast<uint64_t>(m.throatChopTurns > 0) << 3) |
            (static_cast<uint64_t>(m.lockedMoveTurns > 0) << 4) |
            (static_cast<uint64_t>(!m.chargingMove.empty()) << 5) |
            (static_cast<uint64_t>(m.partialTrapTurns > 0) << 6) |
            (static_cast<uint64_t>(m.turnsOnField > 1) << 7) |
            // Step 7: a side owing a replacement has a different action set
            // (its bench) than the same actives after the greedy pick.
            (static_cast<uint64_t>(s.deferReplacement && search::replacementPending(*side)) << 8));
        mix(m.lastMove.h);  // cantusetwice
        mix(m.disabledTurns > 0 ? m.disabledMove.h : 0);
        // What the useless-move filter reads: a child built from the sample
        // where the foe missed must not lend its list to the ones it hit in.
        const battle::SideConditions& c = side->cond;
        mix(static_cast<uint64_t>(m.c.hpPercent >= 100) |
            (static_cast<uint64_t>(m.c.hpPercent <= 25) << 1) |
            (static_cast<uint64_t>(m.c.status != data::Status::None) << 2) |
            (static_cast<uint64_t>(m.substitute) << 3) |
            (static_cast<uint64_t>(m.leechSeed) << 4) |
            (static_cast<uint64_t>(m.yawnTurns > 0) << 5) |
            (static_cast<uint64_t>(m.encored) << 6) |
            (static_cast<uint64_t>(c.stealthRock) << 7) |
            (static_cast<uint64_t>(c.spikes) << 8) | (static_cast<uint64_t>(c.toxicSpikes) << 10) |
            (static_cast<uint64_t>(c.stickyWeb) << 12) | (static_cast<uint64_t>(c.reflect) << 13) |
            (static_cast<uint64_t>(c.lightScreen) << 14) |
            (static_cast<uint64_t>(c.auroraVeil) << 15) |
            (static_cast<uint64_t>(c.tailwind) << 16));
    }
    return h;
}

}  // namespace bot::mcts
