#include "bot/endgame.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>

#include "battle/calc.h"

namespace bot::search {

namespace {

// Same 200-points-~certain squash the MCTS leaves use (bot/mcts.cpp), so the
// depth-capped heuristic leaves live on the same [0,1] scale as the exact
// 0/1 terminals.
double sigmoid(double x) {
    return 1.0 / (1.0 + std::exp(-0.0125 * x));
}

bool sideAlive(const SimSide& side) {
    for (const auto& m : side.mons) {
        if (!m.fainted()) return true;
    }
    return false;
}

// Word-mixing hasher (same construction as the damage memo's): collisions
// within a solve are accepted — a colliding transposition returns a slightly
// wrong value for one subtree, never a crash.
struct Hasher {
    uint64_t h = 1469598103934665603ull;
    void word(uint64_t w) {
        h ^= w + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    }
    void num(int64_t v) { word(static_cast<uint64_t>(v)); }
    void str(const std::string& s) {
        uint64_t w = 0;
        size_t n = 0;
        for (const char c : s) {
            w = (w << 8) | static_cast<unsigned char>(c);
            if (++n == 8) {
                word(w);
                w = n = 0;
            }
        }
        word(w ^ (static_cast<uint64_t>(n) << 56));
    }
};

// Compact position key. Covers everything simulateTurn can CHANGE within a
// solve; per-world constants (stats/moves/items/abilities of BENCH mons,
// weather/terrain, threat-union flags, the profile) are deliberately
// excluded, as is SimState::turn (only the policy prior reads it — hashing
// it would destroy every transposition). Actives get the full treatment
// (stats/moves/types too: Impostor and Protean rewrite them mid-solve).
// depthLeft is part of the key because depth-capped leaf values differ by
// remaining horizon.
void hashSide(Hasher& k, const SimSide& side) {
    k.num(static_cast<int64_t>(side.active));
    k.num((side.teraAvailable << 4) | (side.teraUsed << 3));
    k.num(side.futureSightPending);
    k.num(side.wishPending);
    const auto& c = side.cond;
    k.num((c.reflect << 7) | (c.lightScreen << 6) | (c.auroraVeil << 5) |
          (c.stealthRock << 4) | (c.stickyWeb << 3) | (c.tailwind << 2));
    k.num(c.spikes);
    k.num(c.toxicSpikes);
    for (size_t i = 0; i < side.mons.size(); ++i) {
        const SimMon& m = side.mons[i];
        k.num(m.c.hpPercent);
        k.str(m.c.status);
        k.num(m.toxCounter);
        k.num(m.c.disguiseBusted);
        if (i != side.active) continue;
        const auto& b = m.c.boosts;
        k.num(b.atk);
        k.num(b.def);
        k.num(b.spa);
        k.num(b.spd);
        k.num(b.spe);
        k.num((m.substitute << 4) | (m.leechSeed << 3) | (m.confused << 2) |
              (m.encored << 1) | m.proteanUsed);
        k.str(m.lastMove);
        for (const auto& id : m.usedOnceMoves) k.str(id);
        for (const auto& t : m.c.types) k.str(t);
        k.str(m.c.teraType);
        // Impostor rewrites stats and moves on switch-in.
        k.num(m.c.stats.atk);
        k.num(m.c.stats.def);
        k.num(m.c.stats.spa);
        k.num(m.c.stats.spd);
        k.num(m.c.stats.spe);
        for (const auto& id : m.moves) k.str(id);
    }
}

uint64_t positionKey(const SimState& s, int depthLeft) {
    Hasher k;
    k.num(depthLeft);
    hashSide(k, s.us);
    k.num(-7);  // side separator
    hashSide(k, s.them);
    return k.h;
}

struct Solver {
    const data::Dex& dex;
    const double rootEval;
    std::unordered_map<uint64_t, double> memo;
    // simulateTurn budget: a qualifying endgame converges far below this via
    // the transposition memo; blowing it means the tree was not
    // endgame-small (huge action sets, non-converging chip cycles) — the
    // remaining subtrees collapse to their depth-cap eval and the whole
    // result is flagged unsolved so the caller falls back to MCTS.
    int simBudget = 120000;
    bool budgetBlown = false;

    double value(const SimState& s, int depthLeft) {
        if (!sideAlive(s.us)) return 0.0;
        if (!sideAlive(s.them) && s.them.hiddenCount == 0) return 1.0;
        if (depthLeft <= 0 || budgetBlown) {
            return sigmoid(evaluate(s, dex) - rootEval);
        }
        const uint64_t key = positionKey(s, depthLeft);
        const auto it = memo.find(key);
        if (it != memo.end()) return it->second;

        std::vector<Action> ours = legalActionsFor(s.us, true, dex);
        std::vector<Action> theirs = legalActionsFor(s.them, true, dex);
        filterUselessMoves(ours, s, true, dex);
        filterUselessMoves(theirs, s, false, dex);
        // A side with no usable action still takes the turn (the maximin
        // convention in search.cpp): residuals/heals tick, the game moves on.
        if (ours.empty()) ours.push_back({Action::Move, "", 0, false});
        if (theirs.empty()) theirs.push_back({Action::Move, "", 0, false});

        double best = -1.0;
        for (const auto& a : ours) {
            double worst = 2.0;
            for (const auto& b : theirs) {
                if (--simBudget < 0) budgetBlown = true;
                const SimState next = simulateTurn(s, a, b, dex, nullptr);
                worst = std::min(worst, value(next, depthLeft - 1));
                if (worst < best) break;  // alpha cut: row already dominated
            }
            best = std::max(best, worst);
        }
        memo.emplace(key, best);
        return best;
    }
};

}  // namespace

EndgameResult endgameSolve(const SimState& s, const data::Dex& dex, int maxDepth) {
    EndgameResult out;
    if (!sideAlive(s.us) || !sideAlive(s.them)) return out;
    battle::calc::clearDamageMemo();  // per-solve hygiene, same as runSearch

    Solver solver{dex, evaluate(s, dex)};
    std::vector<Action> ours = legalActionsFor(s.us, true, dex);
    std::vector<Action> theirs = legalActionsFor(s.them, true, dex);
    filterUselessMoves(ours, s, true, dex);
    filterUselessMoves(theirs, s, false, dex);
    if (ours.empty()) return out;
    if (theirs.empty()) theirs.push_back({Action::Move, "", 0, false});

    // Root rows keep their EXACT min (no alpha cut across rows): callers
    // average per-row worst cases across sampled worlds, so every row's value
    // must be the true minimum, not an upper bound from a cutoff.
    for (const auto& a : ours) {
        double worst = 2.0;
        for (const auto& b : theirs) {
            if (--solver.simBudget < 0) solver.budgetBlown = true;
            const SimState next = simulateTurn(s, a, b, dex, nullptr);
            worst = std::min(worst, solver.value(next, maxDepth - 1));
        }
        out.entries.push_back({a, worst});
        if (out.entries.size() == 1 || worst > out.bestValue) {
            out.best = a;
            out.bestValue = worst;
        }
    }
    out.solved = !solver.budgetBlown;
    return out;
}

}  // namespace bot::search
