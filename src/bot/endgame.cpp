#include "bot/endgame.h"

#include <algorithm>
#include <chrono>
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
// solve; genuine per-world constants (weather/terrain, threat-union flags,
// the profile) are deliberately excluded, as is SimState::turn (only the
// policy prior reads it — hashing it would destroy every transposition).
// EVERY mon gets the full identity treatment, bench included: a mon's typing,
// stats, moves and ability are NOT constant across a solve (Impostor rewrites
// all four on switch-in, Protean retypes and the retype only ends on
// switch-out), so an active-only key collided two genuinely different
// positions — and a memo holding hard terminals then handed a losing subtree
// a 1.0. depthLeft is part of the key because depth-capped leaf values differ
// by remaining horizon, and so is chanceFree: the same position reached
// through a coin flip may not claim an exact terminal.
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
    for (const SimMon& m : side.mons) {
        k.num(m.c.hpPercent);
        k.str(m.c.status);
        k.num(m.toxCounter);
        k.num(m.c.disguiseBusted);
        const auto& b = m.c.boosts;
        k.num(b.atk);
        k.num(b.def);
        k.num(b.spa);
        k.num(b.spd);
        k.num(b.spe);
        k.num((m.substitute << 4) | (m.leechSeed << 3) | (m.confused << 2) |
              (m.encored << 1) | m.proteanUsed);
        k.str(m.lastMove);
        // Every variable-length list mixes its SIZE first: three of them run
        // back to back here, so without a delimiter {a} + {b,c} and {a,b} + {c}
        // fed the hasher the same word stream.
        k.num(static_cast<int64_t>(m.usedOnceMoves.size()));
        for (const auto& id : m.usedOnceMoves) k.str(id);
        k.num(static_cast<int64_t>(m.c.types.size()));
        for (const auto& t : m.c.types) k.str(t);
        k.num(static_cast<int64_t>(m.baseTypes.size()));
        for (const auto& t : m.baseTypes) k.str(t);
        k.str(m.c.teraType);
        k.str(m.c.ability);
        k.str(m.c.item);
        // Impostor rewrites stats and moves on switch-in.
        k.num(m.c.stats.atk);
        k.num(m.c.stats.def);
        k.num(m.c.stats.spa);
        k.num(m.c.stats.spd);
        k.num(m.c.stats.spe);
        k.num(static_cast<int64_t>(m.moves.size()));
        for (const auto& id : m.moves) k.str(id);
    }
}

uint64_t positionKey(const SimState& s, int depthLeft, bool chanceFree) {
    Hasher k;
    k.num(depthLeft);
    k.num(chanceFree);
    hashSide(k, s.us);
    k.num(-7);  // side separator
    hashSide(k, s.them);
    return k.h;
}

// One side's click, judged against the chance the EV-mode sim smears away.
// `chanceFree` is false when ANY of these roll: an act-chance status
// (slp/frz/par) or confusion on the user, accuracy below 100%, a partial
// secondary effect, a variable multihit, a consecutive Protect (1/3) — or a
// damage roll that STRADDLES the KO boundary. That last one is the reason the
// bounds exist: the mid-roll expected value alone reads an 80%-to-KO hit as a
// clean survive and a 60%-to-KO hit as a clean kill, so only guaranteedKO and
// possibleKO agreeing settles the question. `s` is the POST-PRELUDE state
// (switches and teras already applied — see applyTurnPrelude), because that is
// what the move resolves into: a hit judged safe at a switch-in's 100% HP
// straddles the boundary at its real post-hazard 75%, and a tera retypes the
// target first. Within one turn the two clicks are still judged independently,
// so a second attacker into an already-chipped mon can straddle unseen: this
// is a necessary condition on exactness, not a sufficient one.
struct Click {
    bool chanceFree = true;
    bool guaranteedKO = false;  // this click definitely removes the target
};

Click checkClick(const SimState& s, const SimSide& atk, const SimSide& def, const Action& a,
                 const Action& b, const data::Dex& dex) {
    Click out;
    if (a.kind == Action::Switch) return out;  // switches always resolve, no roll
    if (a.moveId.empty()) return out;          // the maximin no-action filler
    const SimMon& user = atk.mons[atk.active];
    if (user.c.status == "slp" || user.c.status == "frz" || user.c.status == "par" ||
        user.confused) {
        out.chanceFree = false;
        return out;
    }
    const data::MoveData* m = dex.move(a.moveId);
    if (!m) {
        // The one genuine unknown in here. Optimism is backwards for a gate
        // whose whole job is licensing hard 0/1 terminals.
        out.chanceFree = false;
        return out;
    }
    if ((m->secondaryChance > 0 && m->secondaryChance < 1.0) ||
        (m->flinchChance > 0 && m->flinchChance < 1.0) ||
        (m->targetDropChance > 0 && m->targetDropChance < 1.0) ||
        m->variableMultihit ||
        (a.moveId == "protect" && user.lastMove == "protect")) {  // succeeds 1/3
        out.chanceFree = false;
        return out;
    }
    // `def` is already post-prelude, so def.active IS the mon this click lands
    // on and its HP is already hazard-chipped.
    const SimMon& target = def.mons[def.active];
    const std::string effWeather =
        battle::calc::weatherNegated(user.c, target.c) ? std::string() : s.weather;
    if (battle::calc::moveAccuracy(*m, effWeather) < 1.0) {
        out.chanceFree = false;
        return out;
    }
    if (m->category == data::MoveCategory::Status) return out;
    battle::calc::DamageContext ctx;
    ctx.weather = s.weather;
    ctx.terrain = s.terrain;
    ctx.defenderSide = &def.cond;
    ctx.defenderSwitchedIn = b.kind == Action::Switch;
    const battle::calc::DamageEstimate est =
        battle::calc::estimateDamage(user.c, target.c, *m, dex, ctx);
    // A Substitute absorbs before real HP, and applyMove carries the overflow
    // through (absorbed = min(dealt, 25), the remainder lands), so the HP this
    // click has to chew through is the sub's 25%-of-max body PLUS what stands
    // behind it. Judging against the raw HP read 40-48% into a 20%-HP target as
    // a clean kill and stamped a hard 0/1 on a coin flip — the sub eats 25 and
    // 15-23 goes into 20 real HP. (The old blanket `&& !target.substitute` went
    // the other way on the far side: a 130% hit through a sub IS still exact.)
    const int hp = target.c.hpPercent + (target.substitute ? 25 : 0);
    out.guaranteedKO = est.guaranteedKO(hp);
    out.chanceFree = !est.possibleKO(hp) || est.guaranteedKO(hp);
    return out;
}

// Mirrors search.cpp's actionPriority: switches resolve before every move.
double clickPriority(const Action& a, const data::Dex& dex) {
    if (a.kind == Action::Switch) return 100;
    const data::MoveData* m = dex.move(a.moveId);
    return m ? m->priority : 0;
}

// The whole turn is chance-free when neither click rolls dice — with one
// exemption: a click that never RESOLVES cannot inject chance. When the side
// that strictly wins the priority/speed race lands a chance-free guaranteed
// KO, the loser is gone before its own roll happens (Garchomp OHKOs Heatran
// 4x; Magma Storm's 75% accuracy never gets asked). A speed TIE is itself a
// coin flip the sim breaks deterministically, so it never earns the exemption.
bool turnChanceFree(const SimState& s, const Action& ours, const Action& theirs,
                    const data::Dex& dex) {
    // Judge both clicks against the state they RESOLVE into: switches (with
    // their entry hazards) and teras land before any move does, and the speeds
    // simulateTurn orders the turn by are read there too. Move-vs-move — the
    // common pair by far — has an empty prelude, so skip the state copy there.
    const auto opensTurn = [](const Action& a) {
        return a.kind == Action::Switch || (a.kind == Action::Move && a.tera);
    };
    SimState prelude;
    const bool hasPrelude = opensTurn(ours) || opensTurn(theirs);
    if (hasPrelude) prelude = applyTurnPrelude(s, ours, theirs, dex);
    const SimState& mid = hasPrelude ? prelude : s;
    const Click a = checkClick(mid, mid.us, mid.them, ours, theirs, dex);
    const Click b = checkClick(mid, mid.them, mid.us, theirs, ours, dex);
    if (a.chanceFree && b.chanceFree) return true;
    const double pa = clickPriority(ours, dex), pb = clickPriority(theirs, dex);
    const double sa = battle::calc::effectiveSpeed(mid.us.mons[mid.us.active].c,
                                                   mid.us.cond.tailwind, mid.weather);
    const double sb = battle::calc::effectiveSpeed(mid.them.mons[mid.them.active].c,
                                                   mid.them.cond.tailwind, mid.weather);
    if (pa > pb || (pa == pb && sa > sb)) return a.chanceFree && a.guaranteedKO;
    if (pb > pa || (pb == pa && sb > sa)) return b.chanceFree && b.guaranteedKO;
    return false;  // speed tie: the order itself is a roll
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
    // A node is no longer cheap (turnChanceFree runs checkClick twice per pair
    // and the full-identity memo key costs ~6x an active-only one), and a
    // declined sheet still pays for a full MCTS on top, so the count is half
    // what it was and a wall clock backs it up: nodes are not a time unit.
    int simBudget = 60000;
    bool budgetBlown = false;
    std::chrono::steady_clock::time_point deadline{};
    bool timed = false;
    unsigned clockTick = 0;

    // One simulateTurn's worth of budget. The clock is sampled every 256
    // nodes — steady_clock::now() per node is a measurable share of a node.
    void spend() {
        if (--simBudget < 0) budgetBlown = true;
        if (timed && (++clockTick & 0xFFu) == 0 && std::chrono::steady_clock::now() >= deadline) {
            budgetBlown = true;
        }
    }

    // Depth-cap / inexact-terminal fallback: the same relative sigmoid the
    // MCTS leaves use.
    double leaf(const SimState& s) const { return sigmoid(evaluate(s, dex) - rootEval); }

    // `chanceFree` is true only while EVERY turn on the path to `s` was
    // chance-free. A terminal reached through a coin flip is NOT exact — an
    // 80%-accuracy lethal deals 0.8x expected damage and never KOs in EV
    // mode, so a line we win 80% of the time got labelled a forced loss —
    // and must collapse to the heuristic leaf instead of a hard 0/1.
    double value(const SimState& s, int depthLeft, bool chanceFree) {
        if (!sideAlive(s.us)) return chanceFree ? 0.0 : leaf(s);
        if (!sideAlive(s.them) && s.them.hiddenCount == 0) {
            return chanceFree ? 1.0 : leaf(s);
        }
        if (depthLeft <= 0 || budgetBlown) {
            return leaf(s);
        }
        const uint64_t key = positionKey(s, depthLeft, chanceFree);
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
                spend();
                const SimState next = simulateTurn(s, a, b, dex, nullptr);
                worst = std::min(
                    worst,
                    value(next, depthLeft - 1, chanceFree && turnChanceFree(s, a, b, dex)));
                if (worst < best) break;  // alpha cut: row already dominated
            }
            best = std::max(best, worst);
        }
        memo.emplace(key, best);
        return best;
    }
};

}  // namespace

uint64_t endgamePositionKey(const SimState& s, int depthLeft, bool chanceFree) {
    return positionKey(s, depthLeft, chanceFree);
}

bool endgameTurnChanceFree(const SimState& s, const Action& ours, const Action& theirs,
                           const data::Dex& dex) {
    return turnChanceFree(s, ours, theirs, dex);
}

EndgameResult endgameSolve(const SimState& s, const data::Dex& dex, int maxDepth,
                           int budgetMs) {
    EndgameResult out;
    if (!sideAlive(s.us) || !sideAlive(s.them)) return out;
    battle::calc::clearDamageMemo();  // per-solve hygiene, same as runSearch

    Solver solver{dex, evaluate(s, dex)};
    if (budgetMs > 0) {
        solver.timed = true;
        solver.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    }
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
            solver.spend();
            const SimState next = simulateTurn(s, a, b, dex, nullptr);
            worst = std::min(worst,
                             solver.value(next, maxDepth - 1, turnChanceFree(s, a, b, dex)));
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
