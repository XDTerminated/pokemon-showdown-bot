#include "bot/search/endgame.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>

#include "battle/calc.h"
#include "bot/search/search_internal.h"

namespace bot::search {

namespace {

// Depth-capped heuristic leaves live on the same [0,1] scale as the exact
// 0/1 terminals: the shared leafSigmoid (search_internal.h) the MCTS leaves
// use too.
// Word-mixing hasher (same construction as the damage memo's): collisions
// within a solve are accepted — a colliding transposition returns a slightly
// wrong value for one subtree, never a crash.
struct Hasher {
    uint64_t h = 1469598103934665603ull;
    void word(uint64_t w) { h ^= w + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); }
    void num(int64_t v) { word(static_cast<uint64_t>(v)); }
    void str(std::string_view s) {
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
// Field-count tripwire: hashSide below enumerates the
// fields by hand, so a field added to Combatant / SimMon / SimSide /
// SideConditions must be added here too. The sizes are this toolchain's
// (msys2 ucrt64 g++, libstdc++, x64); update them WITH the hash.
#if defined(__GLIBCXX__) && defined(_WIN64)
static_assert(sizeof(battle::calc::Combatant) == 104, "Combatant changed: update hashSide");
static_assert(sizeof(SimMon) == 512, "SimMon changed: update hashSide");
static_assert(sizeof(SimSide) == 3168, "SimSide changed: update hashSide");
static_assert(sizeof(battle::SideConditions) == 44, "SideConditions changed: update hashSide");
#endif

void hashSide(Hasher& k, const SimSide& side) {
    k.num(static_cast<int64_t>(side.active));
    k.num((side.teraAvailable << 4) | (side.teraUsed << 3) | (side.healingWishPending << 2) |
          (side.shedTailPending << 1));
    k.num(side.futureSightPending);
    k.num(side.futureSightPending > 0 ? side.futureSightBy : -1);
    k.str(side.futureSightPending > 0 ? side.futureSightMove.str() : "");
    k.num(side.wishPending);
    k.num(side.wishHeal);
    k.num(side.tailwindTurns);
    k.num(side.reflectTurns);
    k.num(side.lightScreenTurns);
    k.num(side.auroraVeilTurns);
    const auto& c = side.cond;
    k.num((c.reflect << 7) | (c.lightScreen << 6) | (c.auroraVeil << 5) | (c.stealthRock << 4) |
          (c.stickyWeb << 3) | (c.tailwind << 2));
    k.num(c.spikes);
    k.num(c.toxicSpikes);
    for (const SimMon& m : side.mons) {
        k.num(m.c.hpPercent);
        k.str(data::statusName(m.c.status));
        k.num(m.toxCounter);
        k.num(m.c.disguiseBusted);
        const auto& b = m.c.boosts;
        k.num(b.atk);
        k.num(b.def);
        k.num(b.spa);
        k.num(b.spd);
        k.num(b.spe);
        k.num((m.substitute << 4) | (m.leechSeed << 3) | (m.confused << 2) | (m.encored << 1) |
              m.c.proteanUsed);
        k.num((m.mustRecharge << 3) | (m.saltCure << 2) | (m.flinched << 1) | m.c.boosterActivated);
        k.num((m.swordShieldFired << 2) | (m.truantNext << 1) | m.c.slowStartDone);
        k.num(m.slowStartTurns * 8 + m.c.paradoxStat);
        k.num(m.subHpLeft);
        k.num(m.healBlockTurns);
        k.num(m.throatChopTurns);
        k.num(m.lockedMoveTurns);
        k.str(m.lockedMove.str());
        k.num(m.partialTrapTurns);
        k.num(m.partialTrapDivisor);
        k.num(m.partialTrapBy);
        k.str(m.chargingMove.str());
        k.num(m.transformed);  // the snapshot itself is implied by the species
        k.num(m.bondTriggered);
        k.str(m.consumedBerry.str());
        k.num(m.lastHitPercent);
        k.num(m.lastHitPhysical);
        k.num((m.destinyBond << 4) | (m.c.flashFire << 3) | (m.c.charged << 2) |
              (m.c.glaiveRush << 1) | m.c.magnetRise);
        k.num(m.disabledTurns);
        k.str(m.disabledTurns > 0 ? m.disabledMove.str() : "");
        k.num(m.magnetRiseTurns);
        k.num(m.gulp);
        k.num(m.cudTurns);
        k.str(m.c.species.str());  // Aura Wheel's type, Relic Song's forme
        k.num(m.c.timesAttacked);
        k.num((m.c.lastMoveFailed << 1) | m.c.statsLoweredThisTurn);
        k.num(m.sleepTurns);
        k.num(m.protectCount);
        k.num(m.turnsOnField);
        k.num(m.encoreTurns);
        k.num(m.tauntTurns);
        k.num(m.confusedTurns);
        k.num(m.yawnTurns);
        k.num(static_cast<int64_t>(m.hpUncertainty * 4));
        k.str(m.choiceLock.str());
        k.str(m.lastMove.str());
        // Every variable-length list mixes its SIZE first: three of them run
        // back to back here, so without a delimiter {a} + {b,c} and {a,b} + {c}
        // fed the hasher the same word stream.
        k.num(static_cast<int64_t>(m.usedOnceMoves.size()));
        for (const data::MoveId id : m.usedOnceMoves) k.str(id.str());
        k.num(static_cast<int64_t>(m.c.types.size()));
        for (const data::Type t : m.c.types) k.str(data::typeName(t));
        k.str(m.baseAbility.str());
        k.num(static_cast<int64_t>(m.baseTypes.size()));
        for (const data::Type t : m.baseTypes) k.str(data::typeName(t));
        k.num(static_cast<int64_t>(m.roostTypes.size()));
        for (const data::Type t : m.roostTypes) k.str(data::typeName(t));
        k.str(data::typeName(m.c.teraType));
        k.str(m.c.ability.str());
        k.str(m.c.item.str());
        k.num(m.c.itemGone);
        // Impostor rewrites stats and moves on switch-in.
        k.num(m.c.stats.atk);
        k.num(m.c.stats.def);
        k.num(m.c.stats.spa);
        k.num(m.c.stats.spd);
        k.num(m.c.stats.spe);
        k.num(static_cast<int64_t>(m.moves.size()));
        for (const data::MoveId id : m.moves) k.str(id.str());
    }
}

uint64_t positionKey(const SimState& s, int depthLeft, bool chanceFree) {
    Hasher k;
    k.num(depthLeft);
    k.num(chanceFree);
    hashSide(k, s.us);
    k.num(-7);  // side separator
    hashSide(k, s.them);
    // Weather / terrain / Trick Room change within a solve now (setters,
    // entry abilities, expiry), so they are state, not per-world constants.
    k.str(data::weatherName(s.weather));
    k.num(s.weatherTurns);
    k.str(data::terrainName(s.terrain));
    k.num(s.terrainTurns);
    k.num(s.trickRoomTurns);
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
    // Deterministic non-clicks roll nothing: a counted sleep, a flinch, a
    // recharge turn (runTurn skips them without dice).
    if ((sleepsThrough(user) && a.moveId != "sleeptalk") ||
        user.flinched || user.mustRecharge) {
        return out;
    }
    if ((user.c.status == data::Status::Slp && !wakesNow(user)) ||
        user.c.status == data::Status::Frz || user.c.status == data::Status::Par || user.confused) {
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
        (m->targetDropChance > 0 && m->targetDropChance < 1.0) || m->variableMultihit ||
        m->multiaccuracy ||
        (isProtectMove(a.moveId) && isProtectMove(user.lastMove))) {  // succeeds 1/3^n
        out.chanceFree = false;
        return out;
    }
    // `def` is already post-prelude, so def.active IS the mon this click lands
    // on and its HP is already hazard-chipped.
    const SimMon& target = def.mons[def.active];
    const data::Weather effWeather =
        battle::calc::weatherNegated(user.c, target.c) ? data::Weather::None : s.weather;
    if (battle::calc::moveAccuracy(*m, effWeather, user.c, target.c) < 1.0) {
        out.chanceFree = false;
        return out;
    }
    // Sleep lasts 1-3 turns: how many is a roll.
    if ((m->inflictsStatus == data::Status::Slp || a.moveId == "yawn") &&
        target.c.status == data::Status::None) {
        out.chanceFree = false;
        return out;
    }
    if (m->category == data::MoveCategory::Status || m->delayed) return out;
    // A contact / on-hit status ability on either side (Flame Body, Static,
    // Effect Spore, Poison Point, Poison Touch, Toxic Chain) is a 30% roll
    // the sim makes in sampled mode: never exact.
    if (hitReactionChance(user, target, *m)) {
        out.chanceFree = false;
        return out;
    }
    // Fickle Beam: 30% chance of double power — a roll in the damage itself.
    if (a.moveId == "ficklebeam") {
        out.chanceFree = false;
        return out;
    }
    // Turn-order-conditional power (Analytic, Payback, Avalanche) is priced
    // by the sim with the real order; this gate judges the click alone and
    // would read a different number. Not chance, but not provable here.
    if (user.c.ability == "analytic" || a.moveId == "payback" || a.moveId == "avalanche") {
        out.chanceFree = false;
        return out;
    }
    battle::calc::DamageContext ctx = attackContext(s, atk, def);
    ctx.defenderSwitchedIn = b.kind == Action::Switch;
    const battle::calc::DamageEstimate est =
        battle::calc::estimateDamage(user.c, target.c, *m, dex, ctx);
    // A standing Substitute takes the WHOLE hit (the server clips sub damage:
    // nothing overflows to real HP — Step 3 / S2), so a click into a sub can
    // never KO the mon behind it: the only exact verdicts are "breaks the sub
    // for sure" (min roll >= sub HP) and "cannot break it" (max roll < sub
    // HP); anything in between is a coin flip. Sound moves / Infiltrator
    // bypass the sub and are judged against real HP like an unsubbed target.
    // Earlier EV-smeared hits left the target's HP uncertain by their
    // accumulated half-spans (SimMon::hpUncertainty): a KO is exact only
    // when the low roll clears the HIGH end of that band, a survive only
    // when the high roll misses the LOW end. Without this, two mid-roll hits
    // "settled" a boundary the real rolls could straddle (the fix10/fix12
    // class the header warns about, across turns instead of within one).
    const bool subTakesIt =
        target.substitute && !(m->isSound || m->bypassSub || user.c.ability == "infiltrator");
    if (subTakesIt) {
        const double subHp = target.subHp();
        out.guaranteedKO = false;
        out.chanceFree = est.minPercent >= subHp || est.maxPercent < subHp;
        return out;
    }
    const double hp = target.c.hpPercent;
    const double slack = target.hpUncertainty;
    out.guaranteedKO = est.minPercent >= hp + slack;
    out.chanceFree = out.guaranteedKO || est.maxPercent < hp - slack;
    // A crit from a Stone Edge class move may KO. The 1/24 every other hit
    // carries is left out: counting it would leave no exact position at all.
    if (out.chanceFree && !out.guaranteedKO &&
        battle::calc::critChance(user.c, target.c, *m) >= 0.125) {
        ctx.crit = true;
        out.chanceFree = battle::calc::estimateDamage(user.c, target.c, *m, dex, ctx).maxPercent <
                         hp - slack;
    }
    return out;
}

// Who clicks first from the post-prelude state: 1 us, -1 them, 0 a speed tie.
int firstMover(const SimState& mid, const Action& ours, const Action& theirs,
               const data::Dex& dex) {
    const double pa = actionPriority(mid.us, ours, dex, mid.terrain);
    const double pb = actionPriority(mid.them, theirs, dex, mid.terrain);
    if (pa != pb) return pa > pb ? 1 : -1;
    const double sa = battle::calc::effectiveSpeed(mid.us.mons[mid.us.active].c,
                                                   mid.us.cond.tailwind, mid.weather, mid.terrain);
    const double sb = battle::calc::effectiveSpeed(
        mid.them.mons[mid.them.active].c, mid.them.cond.tailwind, mid.weather, mid.terrain);
    if (sa == sb) return 0;
    return (sa > sb) != (mid.trickRoomTurns > 0) ? 1 : -1;
}

bool isClick(const Action& a) { return a.kind == Action::Move && !a.moveId.empty(); }

// The simulator's own actionPriority (search_internal.h) orders the clicks:
// the chance-free race exemption and the tie branching agree with the order
// simulateTurn will actually use by construction.
// The whole turn is chance-free when neither click rolls dice — with one
// exemption: a click that never RESOLVES cannot inject chance. When the side
// that strictly wins the priority/speed race lands a chance-free guaranteed
// KO, the loser is gone before its own roll happens (Garchomp OHKOs Heatran
// 4x; Magma Storm's 75% accuracy never gets asked). A speed TIE is itself a
// coin flip the sim breaks deterministically, so it never earns the exemption.
bool turnChanceFree(const SimState& s, const Action& ours, const Action& theirs,
                    const data::Dex& dex) {
    // A Future Sight landing this turn is one more damage roll.
    if (s.us.futureSightPending == 1 || s.them.futureSightPending == 1) return false;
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
    const int first = firstMover(mid, ours, theirs, dex);
    if (a.chanceFree && b.chanceFree) {
        // The slower click meets what the faster one left: a Will-O-Wisp, a
        // Calm Mind or recoil can turn a sure hit into a roll.
        if (first == 0 || !isClick(ours) || !isClick(theirs)) return true;
        const auto after = std::make_unique<SimState>(
            simulateFirstClick(s, ours, theirs, nullptr, nullptr, dex, false));
        const SimSide& slow = first > 0 ? after->them : after->us;
        const SimSide& fast = first > 0 ? after->us : after->them;
        if (slow.mons[slow.active].fainted() || fast.mons[fast.active].fainted()) return true;
        return checkClick(*after, slow, fast, first > 0 ? theirs : ours, first > 0 ? ours : theirs,
                          dex)
            .chanceFree;
    }
    if (first > 0) return a.chanceFree && a.guaranteedKO;
    if (first < 0) return b.chanceFree && b.guaranteedKO;
    return false;  // speed tie: the order itself is a roll
}

// Budget, clock, memo and leaf shared by both solvers (Q8): the node budget
// and the wall-clock backstop are one mechanism, not two copies.
struct SolverBase {
    SolverBase(const data::Dex& d, double root, const RootContext& c)
        : dex(d), rootEval(root), ctx(c) {}
    const data::Dex& dex;
    const double rootEval;
    const RootContext& ctx;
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
    bool cutOff = false;  // some line ended at the depth cap instead of a result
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
    double leaf(const SimState& s) const {
        // Step 7: a depth-capped PENDING replacement is priced as the greedy
        // physics would have resolved it, so leaves sit on the same scale
        // as the shipped tree's.
        if (s.deferReplacement && (replacementPending(s.us) || replacementPending(s.them))) {
            const auto r = std::make_unique<SimState>(s);  // heap: deep recursion below
            resolvePendingReplacements(*r, dex);
            return leafValue(*r, dex, ctx, rootEval);
        }
        return leafValue(s, dex, ctx, rootEval);
    }

    void setDeadline(int budgetMs) {
        if (budgetMs <= 0) return;
        timed = true;
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    }
};

// Step 7 (RootContext::treeReplacement): a pending replacement is an
// explicit decision, ours a MAX over our living bench, theirs a MIN over
// theirs (both pending: the max-min), at NO depth cost. `childValue(next)`
// values the resolved state. Only reached with deferReplacement on.
template <class ValueFn>
double enumerateReplacements(const SimState& s, const data::Dex& dex, ValueFn&& childValue) {
    const bool usPending = replacementPending(s.us);
    const bool themPending = replacementPending(s.them);
    const auto bench = [](const SimSide& side, bool pending) {
        std::vector<size_t> out;
        if (!pending) {
            out.push_back(side.active);  // "no decision" placeholder
            return out;
        }
        for (size_t i = 0; i < side.mons.size(); ++i) {
            if (i != side.active && !side.mons[i].fainted()) out.push_back(i);
        }
        return out;
    };
    const std::vector<size_t> ours = bench(s.us, usPending);
    const std::vector<size_t> theirs = bench(s.them, themPending);
    double best = -1.0;
    // The child state lives on the heap: this runs inside the solvers'
    // 14-24-deep recursion, whose frames already carry several SimStates.
    const auto next = std::make_unique<SimState>();
    for (const size_t o : ours) {
        double worst = 2.0;
        for (const size_t t : theirs) {
            *next = s;
            if (usPending && themPending) {
                applyReplacements(*next, o, t, dex);
            } else if (usPending) {
                applyReplacement(*next, true, o, dex);
            } else if (themPending) {
                applyReplacement(*next, false, t, dex);
            }
            worst = std::min(worst, childValue(*next));
            if (worst < best) break;
        }
        best = std::max(best, worst);
    }
    return best;
}

// Both sides' legal + useful actions at a solver node; with treeReplacement
// each pivot row is one row per target (Step 7).
void solverActions(const SimState& s, const data::Dex& dex, const RootContext& ctx,
                   std::vector<Action>& ours, std::vector<Action>& theirs, bool atRoot = false) {
    ours = legalActionsFor(s.us, !(atRoot && ctx.trappedNow), dex, &ctx.usSwitchVeto, &s.them.mons[s.them.active]);
    theirs = legalActionsFor(s.them, true, dex, nullptr, &s.us.mons[s.us.active]);
    filterUselessMoves(ours, s, true, dex, ctx);
    filterUselessMoves(theirs, s, false, dex, ctx);
    if (ctx.treeReplacement) {
        ours = expandPivotTargets(ours, s.us);
        theirs = expandPivotTargets(theirs, s.them);
    }
}

// The chance-free solver: exact 0/1 only along provably diceless lines.
struct Solver : SolverBase {
    using SolverBase::SolverBase;

    // `chanceFree` is true only while EVERY turn on the path to `s` was
    // chance-free. A terminal reached through a coin flip is NOT exact — an
    // 80%-accuracy lethal deals 0.8x expected damage and never KOs in EV
    // mode, so a line we win 80% of the time got labelled a forced loss —
    // and must collapse to the heuristic leaf instead of a hard 0/1. A
    // simultaneous last-mon double KO goes to the side that fainted last.
    double value(const SimState& s, int depthLeft, bool chanceFree) {
        const bool usDead = !sideAlive(s.us);
        const bool themDead = themDefeated(s);
        if (usDead && themDead) return chanceFree ? s.doubleKoValue() : leaf(s);
        if (usDead) return chanceFree ? 0.0 : leaf(s);
        if (themDead) return chanceFree ? 1.0 : leaf(s);
        if (depthLeft <= 0 || budgetBlown) {
            return leaf(s);
        }
        const uint64_t key = positionKey(s, depthLeft, chanceFree);
        const auto it = memo.find(key);
        if (it != memo.end()) return it->second;
        // Step 7: a pending replacement is decided here, at no depth cost.
        if (s.deferReplacement && (replacementPending(s.us) || replacementPending(s.them))) {
            const double v = enumerateReplacements(
                s, dex, [&](const SimState& next) { return value(next, depthLeft, chanceFree); });
            memo.emplace(key, v);
            return v;
        }

        std::vector<Action> ours, theirs;
        solverActions(s, dex, ctx, ours, theirs);
        // A side with no usable action still takes the turn (the maximin
        // convention in search.cpp): residuals/heals tick, the game moves on.
        if (ours.empty()) ours.push_back(Action::noop());
        if (theirs.empty()) theirs.push_back(Action::noop());

        double best = -1.0;
        for (const auto& a : ours) {
            double worst = 2.0;
            for (const auto& b : theirs) {
                spend();
                const SimState next = simulateTurn(s, a, b, dex, nullptr);
                worst = std::min(
                    worst, value(next, depthLeft - 1, chanceFree && turnChanceFree(s, a, b, dex)));
                if (worst < best) break;  // alpha cut: row already dominated
            }
            best = std::max(best, worst);
        }
        memo.emplace(key, best);
        return best;
    }
};

// ---------------------------------------------------------------------------
// Stochastic 1v1 solver: chance enumerated, not refused.
// ---------------------------------------------------------------------------

// One probability branch of a single click: does it happen, and if it deals
// damage, exactly how much (the branch's CONDITIONAL damage).
struct ClickBranch {
    double p = 1.0;
    ForcedClick f;
};

// Enumerate one side's click into probability branches against the
// POST-PRELUDE state `mid`. Dimensions branched: act-chance (slp/frz/par),
// accuracy, and a damage roll straddling the target's KO threshold. The
// "misses/doesn't act" arms collapse into one no-act branch since their
// resulting state is identical.
std::vector<ClickBranch> clickBranches(const SimState& mid, const SimSide& atk, const SimSide& def,
                                       const Action& a, const Action& b, const data::Dex& dex,
                                       bool movesLast) {
    std::vector<ClickBranch> out;
    if (a.kind != Action::Move || a.moveId.empty()) {
        out.push_back({1.0, {true, -1}});
        return out;
    }
    const SimMon& user = atk.mons[atk.active];
    const data::MoveData* m = dex.move(a.moveId);
    if (m == nullptr) {
        out.push_back({1.0, {true, -1}});
        return out;
    }
    // Deterministic non-clicks (a counted sleep, a flinch, a recharge turn)
    // are one branch that never acts — runTurn skips them without dice and
    // still ticks the sleep counter. Sleep Talk acts through a counted sleep.
    if ((sleepsThrough(user) && a.moveId != "sleeptalk") ||
        user.flinched || user.mustRecharge) {
        out.push_back({1.0, {false, -1}});
        return out;
    }
    double actP = actChanceOf(user);
    if (sleepsThrough(user)) actP = 1.0;  // Sleep Talk

    const SimMon& target = def.mons[def.active];
    const data::Weather effWeather =
        battle::calc::weatherNegated(user.c, target.c) ? data::Weather::None : mid.weather;
    const double acc = battle::calc::moveAccuracy(*m, effWeather, user.c, target.c);
    const double pLand = actP * acc;

    if (pLand < 1.0) out.push_back({1.0 - pLand, {false, -1}});

    if (m->category == data::MoveCategory::Status || m->delayed || pLand <= 0.0) {
        // Status click: no damage to force; the acts branch runs the move's
        // real effects (forceAct bypasses the act-chance gate inside).
        if (pLand > 0.0) out.push_back({pLand, {true, -1}});
        return out;
    }

    battle::calc::DamageContext ctx = attackContext(mid, atk, def);
    ctx.defenderSwitchedIn = b.kind == Action::Switch;
    ctx.movesLast = movesLast;
    const battle::calc::DamageEstimate est =
        battle::calc::estimateDamage(user.c, target.c, *m, dex, ctx);
    // The threshold the roll straddles: the Substitute's HP when one stands
    // in the way (the sub clips the hit — the branch is "breaks it" vs "does
    // not", never a KO of the mon behind it; Step 3 / S2), else real HP.
    const bool subTakesIt =
        target.substitute && !(m->isSound || m->bypassSub || user.c.ability == "infiltrator");
    const int hp = subTakesIt ? target.subHp() : target.c.hpPercent;
    // Share of the rolls that reach the threshold. Floor at 1/16: the real roll
    // is 16 discrete values, so whenever the max roll reaches it (possibleKO,
    // including maxPercent == hp exactly, where the continuous fraction is 0)
    // the share is at least the max roll's own probability.
    const auto koShare = [hp](double lo, double hi) {
        if (lo >= hp) return 1.0;
        if (hi < hp) return 0.0;
        return std::clamp((hi - hp) / (hi - lo), 1.0 / 16.0, 1.0);
    };
    double pKo = koShare(est.minPercent, est.maxPercent);
    double maxDmg = est.maxPercent;
    if (pKo < 1.0) {
        // ... and of the crits. One hit of a multi-hit move crits at a time.
        const double hits = std::max(1.0, std::round(m->expectedHits));
        const double perHit = battle::calc::critChance(user.c, target.c, *m);
        const double critP = 1.0 - std::pow(1.0 - perHit, hits);
        if (critP > 0.0) {
            ctx.crit = true;
            const battle::calc::DamageEstimate crit =
                battle::calc::estimateDamage(user.c, target.c, *m, dex, ctx);
            const double lo = est.minPercent + (crit.minPercent - est.minPercent) / hits;
            const double hi = est.maxPercent + (crit.maxPercent - est.maxPercent) / hits;
            const double critKo = koShare(lo, hi);
            if (critKo > 0.0) maxDmg = std::max(maxDmg, hi);
            pKo += critP * (critKo - pKo);
        }
    }
    if (pKo >= 1.0 || pKo <= 0.0) {
        // One hit branch at the unconditional expected roll.
        out.push_back({pLand, {true, static_cast<int>(est.expected())}});
        return out;
    }
    // Each arm gets its conditional mean so drain/recoil scale sensibly.
    const int koDmg = static_cast<int>((maxDmg + hp) / 2.0);
    out.push_back({pLand * pKo, {true, std::max(koDmg, hp)}});
    const double top = std::min(est.maxPercent, hp - 1.0);
    const int liveDmg = static_cast<int>((est.minPercent + top) / 2.0);
    out.push_back({pLand * (1.0 - pKo), {true, std::max(0, std::min(liveDmg, hp - 1))}});
    return out;
}

// Protect handling for the stochastic solver: success is a real branch, not
// an EV smear. Certain when fresh, 1/3^n after n consecutive successes (the
// sim's stall counter); conditioned on the protector's own click resolving
// (a fully-slept Protect blocks nothing).
struct ProtectSpec {
    bool active = false;    // this side clicked a Protect-class move
    double pSucceed = 0.0;  // block chance GIVEN the click resolves
};

ProtectSpec protectSpec(const SimSide& side, const Action& a) {
    ProtectSpec out;
    if (a.kind != Action::Move || !isProtectMove(a.moveId)) return out;
    const SimMon& mon = side.mons[side.active];
    out.active = true;
    out.pSucceed =
        isProtectMove(mon.lastMove) ? std::pow(1.0 / 3.0, mon.protectCount) : 1.0;
    return out;
}

// Which clicks Protect intercepts: everything aimed at the foe. Future Sight
// class is exempt — its damage bypasses Protect on the server, and the sim
// prices the hit on the click turn.
bool blockableByProtect(const Action& a, const data::Dex& dex) {
    if (a.kind != Action::Move || a.moveId.empty()) return false;
    if (a.moveId == "futuresight" || a.moveId == "doomdesire") return false;
    const data::MoveData* m = dex.move(a.moveId);
    if (!m) return false;
    return m->category != data::MoveCategory::Status || m->targetsFoe;
}

// Split every acting branch into a blocked arm and a scaled-down original.
// All blocked arms collapse into one (the successor state doesn't depend on
// which damage roll Protect swallowed).
std::vector<ClickBranch> withProtect(const std::vector<ClickBranch>& in, double pBlock) {
    std::vector<ClickBranch> out;
    double blockedP = 0.0;
    for (const auto& br : in) {
        if (!br.f.acts) {
            out.push_back(br);
            continue;
        }
        blockedP += br.p * pBlock;
        if (pBlock < 1.0) out.push_back({br.p * (1.0 - pBlock), br.f});
    }
    if (blockedP > 0.0) out.push_back({blockedP, {true, -1, true}});
    return out;
}

// The stochastic solver: chance enumerated into probability branches.
struct Solver1v1 : SolverBase {
    using SolverBase::SolverBase;
    std::unordered_map<uint64_t, int> onPath;  // repetition guard (heal loops)

    // Expected value of one joint action: sum over both sides' click branches
    // (and both speed-tie orders when the tie is real) of the child's value.
    double jointValue(const SimState& s, const Action& a, const Action& b, int depthLeft) {
        const auto opensTurn = [](const Action& x) {
            return x.kind == Action::Switch || (x.kind == Action::Move && x.tera);
        };
        SimState prelude;
        const bool hasPrelude = opensTurn(a) || opensTurn(b);
        if (hasPrelude) prelude = applyTurnPrelude(s, a, b, dex);
        const SimState& mid = hasPrelude ? prelude : s;

        // A speed tie between equal priorities is itself a 50/50: both orders.
        const int first = firstMover(mid, a, b, dex);
        if (first != 0 || !isClick(a) || !isClick(b)) {
            return orderedValue(s, mid, a, b, depthLeft, first >= 0);
        }
        return 0.5 * (orderedValue(s, mid, a, b, depthLeft, true) +
                      orderedValue(s, mid, a, b, depthLeft, false));
    }

    // One order of the turn. The slower click's branches are read off the state
    // the faster one leaves (burned, boosted, chipped by recoil, behind a
    // screen), not off the start of the turn.
    double orderedValue(const SimState& s, const SimState& mid, const Action& a, const Action& b,
                        int depthLeft, bool usFirst) {
        const Action& fastAct = usFirst ? a : b;
        const Action& slowAct = usFirst ? b : a;
        const auto side = [usFirst](const SimState& st, bool fast) -> const SimSide& {
            return fast == usFirst ? st.us : st.them;
        };
        const std::vector<ClickBranch> fastBranches =
            clickBranches(mid, side(mid, true), side(mid, false), fastAct, slowAct, dex, false);
        const ProtectSpec fastProt = protectSpec(side(mid, true), fastAct);
        const ProtectSpec slowProt = protectSpec(side(mid, false), slowAct);

        double v = 0.0;
        for (const ClickBranch& fb : fastBranches) {
            if (fb.p <= 1e-9) continue;
            Action slowNow = slowAct;
            std::vector<ClickBranch> slowBranches;
            if (isClick(fastAct) && isClick(slowAct) && !slowProt.active) {
                spend();
                const auto after = std::make_unique<SimState>(
                    simulateFirstClick(s, a, b, &fb.f, &fb.f, dex, !usFirst));
                const SimSide& slow = side(*after, false);
                const SimMon& mon = slow.mons[slow.active];
                if (mon.fainted()) {
                    slowBranches.push_back({1.0, {true, -1}});  // never gets to click
                } else {
                    // An Encore that just landed replaces the click.
                    if (mon.encored && !mon.lastMove.empty() &&
                        !side(mid, false).mons[side(mid, false).active].encored) {
                        slowNow.moveId = mon.lastMove;
                    }
                    slowBranches = clickBranches(*after, slow, side(*after, true), slowNow, fastAct,
                                                 dex, true);
                }
            } else {
                slowBranches = clickBranches(mid, side(mid, false), side(mid, true), slowAct,
                                             fastAct, dex, isClick(fastAct));
            }
            // Protect intercepts only when its own click resolves: a fully
            // statused protector blocks nothing.
            if (fastProt.active && fb.f.acts && blockableByProtect(slowNow, dex)) {
                slowBranches = withProtect(slowBranches, fastProt.pSucceed);
            }
            for (const ClickBranch& sb : slowBranches) {
                const double pw = fb.p * sb.p;
                if (pw <= 1e-9) continue;
                spend();
                if (budgetBlown) return leaf(s);
                const SimState next = simulateTurnForced(s, a, b, usFirst ? fb.f : sb.f,
                                                         usFirst ? sb.f : fb.f, dex, !usFirst);
                v += pw * afterSleepRoll(s, next, depthLeft - 1);
            }
        }
        return v;
    }

    // A sleep that landed this turn lasts one turn less or more than the mean
    // the simulator gave it, each as likely.
    double afterSleepRoll(const SimState& before, const SimState& next, int depthLeft) {
        for (const bool us : {true, false}) {
            const SimSide& now = us ? next.us : next.them;
            const SimSide& was = us ? before.us : before.them;
            const SimMon& m = now.mons[now.active];
            if (m.fainted() || m.c.status != data::Status::Slp || m.sleepTurns < 2 ||
                m.lastMove == "rest" ||
                was.mons[now.active].c.status == data::Status::Slp) {
                continue;
            }
            double sum = 0.0;
            for (const int d : {-1, 0, 1}) {
                const auto rolled = std::make_unique<SimState>(next);
                SimSide& side = us ? rolled->us : rolled->them;
                side.mons[side.active].sleepTurns += d;
                sum += value(*rolled, depthLeft);
            }
            return sum / 3.0;
        }
        return value(next, depthLeft);
    }

    double value(const SimState& s, int depthLeft) {
        const bool usDead = !sideAlive(s.us);
        const bool themDead = themDefeated(s);
        // Genuine terminals: every branch is a real state, so faints are real.
        if (usDead && themDead) return s.doubleKoValue();
        if (usDead) return 0.0;
        if (themDead) return 1.0;
        if (depthLeft <= 0 || budgetBlown) {
            cutOff = true;
            return leaf(s);
        }

        // One full-identity hash per node; the memo key mixes the depth in.
        // Heal loops revisit exact positions (HP is integer %): a cycle with
        // neither side able to break it is a standoff — 0.5, not a stack
        // overflow. Keyed depth-free so the SAME position deeper in the loop
        // still matches.
        const uint64_t cycleKey = positionKey(s, 0, true);
        const uint64_t key =
            cycleKey ^ (static_cast<uint64_t>(depthLeft + 1) * 0x9E3779B97F4A7C15ull);
        const auto it = memo.find(key);
        if (it != memo.end()) return it->second;
        // Step 7: a pending replacement is decided here, at no depth cost
        // (and outside the cycle guard: it is a transition, not a turn).
        if (s.deferReplacement && (replacementPending(s.us) || replacementPending(s.them))) {
            const double v = enumerateReplacements(
                s, dex, [&](const SimState& next) { return value(next, depthLeft); });
            memo.emplace(key, v);
            return v;
        }
        if (onPath[cycleKey] > 0) return 0.5;
        ++onPath[cycleKey];

        std::vector<Action> ours, theirs;
        solverActions(s, dex, ctx, ours, theirs);
        if (ours.empty()) ours.push_back(Action::noop());
        if (theirs.empty()) theirs.push_back(Action::noop());

        double best = -1.0;
        for (const auto& a : ours) {
            double worst = 2.0;
            for (const auto& b : theirs) {
                worst = std::min(worst, jointValue(s, a, b, depthLeft));
                if (worst < best) break;
            }
            best = std::max(best, worst);
        }
        --onPath[cycleKey];
        memo.emplace(key, best);
        return best;
    }
};

// The root loop both solvers share: legal + useful actions for both sides,
// every OUR row valued by its EXACT min over their replies (no alpha cut
// across rows: callers average per-row worst cases across sampled worlds,
// so every row's value must be the true minimum, not an upper bound from a
// cutoff). `jointValue(a, b)` is the solver-specific child value.
template <class Solver, class JointValue>
EndgameResult rootRows(const SimState& s, const data::Dex& dex, int budgetMs,
                       const RootContext& ctx, Solver& solver, JointValue jointValue) {
    EndgameResult out;
    if (!sideAlive(s.us) || !sideAlive(s.them)) return out;
    battle::calc::clearDamageMemo();  // per-solve hygiene, same as runSearch
    solver.setDeadline(budgetMs);

    std::vector<Action> ours, theirs;
    solverActions(s, dex, ctx, ours, theirs, true);
    if (ours.empty()) return out;
    if (theirs.empty()) theirs.push_back(Action::noop());

    for (const auto& a : ours) {
        double worst = 2.0;
        for (const auto& b : theirs) worst = std::min(worst, jointValue(a, b));
        // Step 7: our pivot's targets are OUR choice — the root row of the
        // pivot move is its best target's value (one entry per move, as the
        // agent's action keys expect); `best` keeps the target.
        if (a.pivotTo >= 0) {
            EndgameEntry* row = nullptr;
            for (auto& e : out.entries) {
                if (e.action.kind == Action::Move && e.action.moveId == a.moveId &&
                    e.action.tera == a.tera) {
                    row = &e;
                }
            }
            if (row) {
                if (worst > row->value) *row = {a, worst};
                if (worst > out.bestValue) {
                    out.best = a;
                    out.bestValue = worst;
                }
                continue;
            }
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

}  // namespace

EndgameResult endgameSolve1v1(const SimState& root, const data::Dex& dex, int maxDepth,
                              int budgetMs, const RootContext& ctx) {
    SimState s = root;
    s.deferReplacement = ctx.treeReplacement;  // Step 7: replacements are decisions
    Solver1v1 solver(dex, evaluate(s, dex, ctx), ctx);
    return rootRows(s, dex, budgetMs, ctx, solver, [&](const Action& a, const Action& b) {
        return solver.jointValue(s, a, b, maxDepth - 1);
    });
}

EndgameResult endgameSolveDeepening(const SimState& root, const data::Dex& dex, int minDepth,
                                    int maxDepth, int budgetMs, const RootContext& ctx) {
    SimState s = root;
    s.deferReplacement = ctx.treeReplacement;
    const auto start = std::chrono::steady_clock::now();
    const double rootEval = evaluate(s, dex, ctx);
    EndgameResult out;
    int nodes = budgetMs > 0 ? std::numeric_limits<int>::max() : kDeepNodes;
    for (int depth = std::min(4, maxDepth); depth <= maxDepth; depth += 2) {
        int left = 0;
        if (budgetMs > 0) {
            left = budgetMs - static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now() - start)
                                                   .count());
            if (left <= 0) break;
        }
        Solver1v1 solver(dex, rootEval, ctx);
        solver.simBudget = nodes;
        EndgameResult pass =
            rootRows(s, dex, left, ctx, solver, [&](const Action& a, const Action& b) {
                return solver.jointValue(s, a, b, depth - 1);
            });
        if (!pass.solved) break;
        nodes = solver.simBudget;
        const bool exact = !solver.cutOff;  // nothing hit the cap: deeper changes nothing
        out = std::move(pass);
        out.depth = depth;
        if (exact) return out;
    }
    out.solved = out.depth >= minDepth;
    return out;
}

uint64_t endgamePositionKey(const SimState& s, int depthLeft, bool chanceFree) {
    return positionKey(s, depthLeft, chanceFree);
}

bool endgameTurnChanceFree(const SimState& s, const Action& ours, const Action& theirs,
                           const data::Dex& dex) {
    return turnChanceFree(s, ours, theirs, dex);
}

EndgameResult endgameSolve(const SimState& root, const data::Dex& dex, int maxDepth, int budgetMs,
                           const RootContext& ctx) {
    SimState s = root;
    s.deferReplacement = ctx.treeReplacement;  // Step 7: replacements are decisions
    Solver solver(dex, evaluate(s, dex, ctx), ctx);
    return rootRows(s, dex, budgetMs, ctx, solver, [&](const Action& a, const Action& b) {
        solver.spend();
        const SimState next = simulateTurn(s, a, b, dex, nullptr);
        return solver.value(next, maxDepth - 1, turnChanceFree(s, a, b, dex));
    });
}

}  // namespace bot::search
