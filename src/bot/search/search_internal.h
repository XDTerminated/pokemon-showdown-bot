#pragma once

// Small helpers shared by search.cpp (evaluation / action selection),
// search_sim.cpp (the turn simulator), endgame.cpp (the exact solvers) and
// mcts.cpp. Header-inline so the split TUs share ONE definition; everything
// else in each TU stays in its own anonymous namespace. Do not add state here.

#include <algorithm>
#include <cmath>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "battle/calc.h"
#include "bot/search/search.h"
#include "data/dex.h"

namespace bot::search {

inline bool hasType(const data::TypeList& types, data::Type t) {
    return types.has(t);
}

template <class List, class V>
inline bool contains(const List& list, const V& v) {
    return std::find(list.begin(), list.end(), v) != list.end();
}

inline int clampStage(int v) {
    return std::clamp(v, -6, 6);
}

// The target's CURRENT defensive typing: a (non-Stellar) tera replaces the
// originals entirely, and it persists across switches — every hazard,
// grounding and immunity check reads this, never `c.types`.
inline data::TypeList effectiveTypes(const battle::calc::Combatant& c) {
    if (c.teraType == data::Type::None || c.teraType == data::Type::Stellar) return c.types;
    return data::TypeList{c.teraType};
}

// Grounded for Spikes / Toxic Spikes / Sticky Web / terrain: not Flying by
// CURRENT typing, no Levitate, no (unpopped) Air Balloon.
inline bool isGrounded(const SimMon& m) {
    return battle::calc::isGroundedMon(m.c);
}

// SR entry damage as % of max HP; also used by applySwitch so the search's
// switch costs agree with the evaluator. Boots / Magic Guard take none.
inline double stealthRockDamage(const SimMon& m, const data::Dex& dex) {
    if (m.c.heldItem() == "heavydutyboots" || m.c.ability == "magicguard") return 0;
    return 12.5 * dex.effectiveness(data::Type::Rock, effectiveTypes(m.c));
}

// Spikes entry damage (% of max HP) by layer count: 1/8, 1/6, 1/4.
inline int spikesDamage(int layers) {
    return layers <= 0 ? 0 : layers == 1 ? 12 : layers == 2 ? 16 : 25;
}

// Can `target` be given status `st` by `move` from a user with `userAbility`?
// `move` is the move CARRYING the status (the status move itself, or the
// damaging move whose secondary it is): a status move that respects type
// immunity is blanked by the type chart for its OWN type — Thunder Wave is
// Electric and fails into Ground types, tera included (audit: T-Wave clicked
// into a tera-Ground repeatedly). Type immunities (Poison/Steel vs poison,
// Fire vs burn, Electric vs paralysis, Ice vs freeze — Corrosion lifts the
// poison one), ability immunities (Purifying Salt, Comatose, Thermal
// Exchange, Water Veil / Water Bubble, Limber, Insomnia / Vital Spirit,
// Immunity / Pastel Veil, Leaf Guard in sun, Shields Down at full HP) and
// terrain (Misty blocks every status, Electric blocks sleep, on grounded
// targets) all count.
inline bool statusImmune(const SimMon& target, const data::MoveData& move, data::Status st,
                         const data::Dex& dex, data::AbilityId userAbility = data::AbilityId(),
                         data::Terrain terrain = data::Terrain::None,
                         data::Weather weather = data::Weather::None) {
    const data::TypeList types = effectiveTypes(target.c);
    if (move.isPowder && (hasType(types, data::Type::Grass) || target.c.ability == "overcoat" ||
                          target.c.heldItem() == "safetygoggles")) {
        return true;
    }
    if (move.respectsTypeImmunity && dex.effectiveness(move.type, types) == 0.0) {
        return true;
    }
    if ((st == data::Status::Psn || st == data::Status::Tox) && userAbility != "corrosion" &&
        (hasType(types, data::Type::Poison) || hasType(types, data::Type::Steel))) {
        return true;
    }
    if (st == data::Status::Brn && hasType(types, data::Type::Fire)) return true;
    if (st == data::Status::Par && hasType(types, data::Type::Electric)) return true;
    if (st == data::Status::Frz && hasType(types, data::Type::Ice)) return true;
    const data::AbilityId a = target.c.ability;
    if (a == "purifyingsalt" || a == "comatose") return true;
    if (a == "leafguard" && weather == data::Weather::SunnyDay) return true;
    if (a == "shieldsdown" && target.c.hpPercent > 50) return true;
    if (st == data::Status::Brn &&
        (a == "thermalexchange" || a == "waterveil" || a == "waterbubble")) {
        return true;
    }
    if (st == data::Status::Par && a == "limber") return true;
    if (st == data::Status::Slp && (a == "insomnia" || a == "vitalspirit" || a == "sweetveil"))
        return true;
    if ((st == data::Status::Psn || st == data::Status::Tox) &&
        (a == "immunity" || a == "pastelveil"))
        return true;
    if (terrain != data::Terrain::None && isGrounded(target)) {
        if (terrain == data::Terrain::Misty) return true;
        if (terrain == data::Terrain::Electric && st == data::Status::Slp) return true;
    }
    return false;
}

// Move priority including conditional boosts: Prankster (+1 status), Gale
// Wings (+1 Flying at full HP), Triage (+3 heal-flagged, drain moves
// included), Grassy Glide (+1 in grassy terrain). Shared by the simulator's
// turn ordering and the 1v1 solver's race checks so both agree on who moves
// first — the solver's chance-free speed-race exemption depends on it.
inline double movePriorityOf(const SimMon& user, const data::MoveData& m, data::MoveId moveId,
                             data::Terrain terrain) {
    double p = m.priority;
    if (user.c.ability == "prankster" && m.category == data::MoveCategory::Status) {
        p += 1;
    } else if (user.c.ability == "galewings" && m.type == data::Type::Flying &&
               user.c.hpPercent >= 100) {
        p += 1;
    } else if (user.c.ability == "triage" && m.heals) {
        p += 3;
    }
    if (moveId == "grassyglide" && terrain == data::Terrain::Grassy) p += 1;
    // Mycelium Might: status moves go last within their bracket.
    if (user.c.ability == "myceliummight" && m.category == data::MoveCategory::Status) p -= 0.1;
    return p;
}

// Priority of a whole action: switches resolve before every move (100).
inline double actionPriority(const SimSide& side, const Action& a, const data::Dex& dex,
                             data::Terrain terrain) {
    if (a.kind == Action::Switch) return 100;
    const data::MoveData* m = dex.move(a.moveId);
    if (!m) return 0;
    return movePriorityOf(side.mons[side.active], *m, a.moveId, terrain);
}

// A contact / on-hit status ability can fire on this click: a CHANCE source
// the sim rolls in sampled mode and the chance-free gate must refuse to
// call exact. Target-side (contact): Flame Body / Static / Poison Point
// 30%, Effect Spore 30% (Grass / Overcoat / Safety Goggles immune).
// Cursed Body disables 30% of the moves that hit it.
// User-side: Poison Touch 30% on contact, Toxic Chain 30% on ANY damaging
// hit (Shield Dust / Covert Cloak block both).
inline bool hitReactionChance(const SimMon& user, const SimMon& target,
                              const data::MoveData& move) {
    if (move.category == data::MoveCategory::Status) return false;
    const data::AbilityId ta = target.c.ability;
    const data::AbilityId ua = user.c.ability;
    if (ta == "cursedbody") return true;
    if (ta == "dancer" && move.isDance) return true;  // it attacks back with a full roll
    if (move.makesContact) {
        if (ta == "flamebody" || ta == "static" || ta == "poisonpoint") return true;
        if (ta == "effectspore" && !hasType(effectiveTypes(user.c), data::Type::Grass) &&
            ua != "overcoat" && user.c.heldItem() != "safetygoggles") {
            return true;
        }
    }
    const bool dustProof = ta == "shielddust" || target.c.heldItem() == "covertcloak";
    if (!dustProof && ((ua == "poisontouch" && move.makesContact) || ua == "toxicchain")) {
        return true;
    }
    return false;
}

// Trapping abilities: `active` cannot switch while `trapper` (the other
// side's active) holds Shadow Tag (not against another Shadow Tag), Arena
// Trap (grounded targets) or Magnet Pull (Steel types). Ghost-types and a
// held Shed Shell are always free. The root already reads the request's
// `trapped` flag; this is the in-tree rule for every simulated turn.
inline bool isTrappedBy(const SimMon& active, const SimMon* trapper) {
    if (!trapper || trapper->fainted() || active.fainted()) return false;
    const data::TypeList types = effectiveTypes(active.c);
    if (hasType(types, data::Type::Ghost)) return false;
    if (active.c.heldItem() == "shedshell") return false;
    const data::AbilityId ab = trapper->c.ability;
    if (ab == "shadowtag") return active.c.ability != "shadowtag";
    if (ab == "arenatrap") return isGrounded(active);
    if (ab == "magnetpull") return hasType(types, data::Type::Steel);
    return false;
}

// The move a lock forces on `m` this turn, or "" when it may choose freely.
// Precedence matches legalActions: a two-turn move mid-charge, an Outrage
// rampage, Encore (into lastMove), a HELD Choice item's lock. The sim's
// runTurn resolves any other click as this move (closes the MCTS
// frozen-action-list case: a node built under one lock state can be
// descended with another — the illegal click now resolves legally instead
// of executing a move the server would refuse).
inline data::MoveId lockedClick(const SimMon& m) {
    if (!m.chargingMove.empty() && contains(m.moves, m.chargingMove)) return m.chargingMove;
    if (m.lockedMoveTurns > 0 && !m.lockedMove.empty() && contains(m.moves, m.lockedMove)) {
        return m.lockedMove;
    }
    if (m.encored && !m.lastMove.empty() && contains(m.moves, m.lastMove)) return m.lastMove;
    if (!m.choiceLock.empty() && isChoiceItem(m.c.heldItem()) && contains(m.moves, m.choiceLock)) {
        return m.choiceLock;
    }
    return data::MoveId();
}

// The turn simulator's three chance modes, in ONE place (Q15). Every dice
// read inside applyMove goes through this object:
//  * EV mode (no rng, no forced dice): nothing is rolled. A MAGNITUDE
//    (damage, a heal, Life Orb chip) is smeared by its probability; a
//    BOOLEAN outcome (a status landing, a boost, a phaze, a screen break)
//    is gated at >= 0.5 of its probability; a random duration takes its
//    mean (`range(lo, hi, ev)` returns `ev`).
//  * Sampled mode (rng set): every dimension is rolled once — chance(),
//    uniform(), range(), index() all draw from the same rng in the same
//    order (the golden dump and the search_test three-mode pin depend on
//    that order).
//  * Forced mode (the stochastic solver's ForcedClick): `forceAct` skips
//    the act roll, `forcedBlocked` is Protect's intercept, `forcedDamage`
//    is the enumerated branch's exact damage; every dimension the solver
//    does not enumerate falls back to the EV rule.
// A site that still reads `dice.sampled() ? roll : evRule` is choosing
// between the sampled roll and its EV rule — the rule text is the
// authority on what "EV" means there.
struct Dice {
    std::mt19937* rng = nullptr;
    std::optional<int> forcedDamage;  // forced mode: exact damage %
    bool forceAct = false;
    bool forcedBlocked = false;

    bool sampled() const { return rng != nullptr; }
    bool forced() const { return forcedDamage.has_value(); }
    // Sampled-mode rolls (never called in EV mode; callers gate on sampled()).
    bool chance(double p) const {
        return std::uniform_real_distribution<double>(0.0, 1.0)(*rng) < p;
    }
    double uniform(double lo, double hi) const {
        return std::uniform_real_distribution<double>(lo, hi)(*rng);
    }
    size_t index(size_t n) const { return std::uniform_int_distribution<size_t>(0, n - 1)(*rng); }
    // An integer duration in [lo, hi] when sampled, `ev` (the mean) otherwise.
    int range(int lo, int hi, int ev) const {
        return sampled() ? lo + std::uniform_int_distribution<int>(0, hi - lo)(*rng) : ev;
    }
};

// The provable move-failure rules the simulator enforces, in ONE place (Q10)
// so uselessMove (action generation) and applyMove (the turn) cannot drift.
// Pure: no state is touched. Each mirrors the server's fail condition.
//
// Before the act roll: a delayed move (Future Sight / Doom Desire / Wish)
// re-clicked while one is pending, and Sleep Talk clicked awake.
inline bool moveFailsBeforeAct(const SimSide& atkSide, const SimMon& attacker,
                               data::MoveId moveId) {
    if ((moveId == "futuresight" || moveId == "doomdesire") && atkSide.futureSightPending > 0) {
        return true;
    }
    if (attacker.disabledTurns > 0 && attacker.disabledMove == moveId) return true;
    if (moveId == "doubleshock" && !hasType(effectiveTypes(attacker.c), data::Type::Electric)) {
        return true;
    }
    if (moveId == "wish" && atkSide.wishPending > 0) return true;
    if (moveId == "sleeptalk" && attacker.c.status != data::Status::Slp) return true;
    return false;
}

// A disabled CLASS of move (Taunt: status; Heal Block: healing; Throat
// Chop: sound) fails outright (|cant|). Enforced by the sim; uselessMove
// does not veto these yet (they are legal clicks the server rejects the
// same way; a candidate for the gate experiments).
inline bool moveClassDisabled(const SimMon& attacker, const data::MoveData& move) {
    if (attacker.tauntTurns > 0 && move.category == data::MoveCategory::Status) return true;
    if (attacker.healBlockTurns > 0 && move.heals) return true;
    if (attacker.throatChopTurns > 0 && move.isSound) return true;
    return false;
}

// Mold Breaker class: the target's breakable abilities are ignored.
inline bool ignoresAbilities(const SimMon& user) {
    return user.c.ability == "moldbreaker" || user.c.ability == "teravolt" ||
           user.c.ability == "turboblaze";
}

// Psychic Terrain shields a grounded target from every move with raised
// priority - Prankster's status moves and Gale Wings / Triage included (the
// damage calc only knows a move's own priority).
inline bool terrainBlocks(const SimState& s, const SimMon& user, const SimMon& target,
                          const data::MoveData& move, data::MoveId moveId) {
    return s.terrain == data::Terrain::Psychic && move.targetsFoe && isGrounded(target) &&
           movePriorityOf(user, move, moveId, s.terrain) > 0;
}

// A STATUS move that provably fails against the current target / in the
// user's current state: Good as Gold and Soundproof blank foe-targeted
// clicks, a Prankster user's status moves fail into Dark types, a
// once-per-stay move repeated during the same stay, the HP-priced setups
// (Belly Drum / Fillet Away need more than half, Clangorous Soul more than a
// third; Belly Drum also fails at +6), Rest at full HP or when the user
// cannot be put to sleep. (Revival Blessing with nobody to revive is still
// the sim's own check: adopting it as a root veto changes the action set in
// 2/300 golden positions, so it waits for a measured commit.)
inline bool statusMoveFails(const SimState& s, bool ours, data::MoveId moveId,
                            const data::MoveData& move, const data::Dex& dex) {
    const SimSide& atkSide = s.side(ours);
    const SimSide& defSide = s.other(ours);
    const SimMon& user = atkSide.mons[atkSide.active];
    const SimMon& target = defSide.mons[defSide.active];
    if (move.targetsFoe) {
        if (!ignoresAbilities(user) &&
            battle::calc::defenderImmuneToMove(target.c, move, move.type)) {
            return true;
        }
        if (terrainBlocks(s, user, target, move, moveId)) return true;
        if (user.c.ability == "prankster" && hasType(effectiveTypes(target.c), data::Type::Dark)) {
            return true;
        }
    }
    if (isOncePerStayMove(moveId) && contains(user.usedOnceMoves, moveId)) return true;
    if (moveId == "destinybond" && user.destinyBond) return true;  // never twice in a row
    if (moveId == "healingwish" || moveId == "lunardance") {
        // Nobody left to receive it.
        bool bench = atkSide.hiddenCount > 0;
        for (size_t i = 0; i < atkSide.mons.size(); ++i) {
            bench = bench || (i != atkSide.active && !atkSide.mons[i].fainted());
        }
        if (!bench) return true;
    }
    if (moveId == "magnetrise" && user.c.magnetRise) return true;
    if (moveId == "bellydrum" && (user.c.hpPercent <= 50 || user.c.boosts.atk >= 6)) return true;
    if (moveId == "filletaway" && user.c.hpPercent <= 50) return true;
    if (moveId == "clangoroussoul" && user.c.hpPercent <= 33) return true;
    if (moveId == "rest") {
        if (user.c.hpPercent >= 100) return true;
        if (statusImmune(user, move, data::Status::Slp, dex, data::AbilityId(), s.terrain,
                         s.weather)) {
            return true;
        }
    }
    return false;
}

// Protect does not stop the contact moves of an Unseen Fist user.
inline bool stoppedByProtect(const SimMon& user, const data::MoveData& move) {
    return move.protectable && !(user.c.ability == "unseenfist" && move.makesContact);
}

// `foe` keeps the mon in front of it from eating berries.
inline bool unnerves(const SimMon& foe) {
    return !foe.fainted() && (foe.c.ability == "unnerve" || foe.c.ability == "asoneglastrier" ||
                              foe.c.ability == "asonespectrier");
}

inline bool sideAlive(const SimSide& side) {
    for (const auto& m : side.mons) {
        if (!m.fainted()) return true;
    }
    return false;
}

// Terminal test for THEIR side: every revealed mon fainted and nothing
// hidden left to come. (Our side has no hidden slots: !sideAlive(s.us).)
inline bool themDefeated(const SimState& s) {
    return !sideAlive(s.them) && s.them.hiddenCount == 0;
}

// The chance a statused mon gets its click off: sleep 0.45 (0.65 with Early
// Bird — the legacy wake-on-act model for a sleep of unknown length),
// freeze 0.20, paralysis 0.75; 1.0 otherwise. The ONE table applyMove, the
// Protect gate in runTurn and the stochastic solver's click branches read.
inline int sleepStep(const SimMon& m) { return m.c.ability == "earlybird" ? 2 : 1; }
// A counted sleep (sleepTurns > 0) is certain either way: the next click is
// lost, or the mon wakes and acts on it.
inline bool sleepsThrough(const SimMon& m) {
    return m.c.status == data::Status::Slp && m.sleepTurns > sleepStep(m);
}
inline bool wakesNow(const SimMon& m) {
    return m.c.status == data::Status::Slp && m.sleepTurns > 0 && !sleepsThrough(m);
}
inline double actChanceOf(const SimMon& m) {
    if (wakesNow(m)) return 1.0;
    if (sleepsThrough(m)) return 0.0;
    if (m.c.status == data::Status::Slp) return m.c.ability == "earlybird" ? 0.65 : 0.45;
    if (m.c.status == data::Status::Frz) return 0.20;
    if (m.c.status == data::Status::Par) return 0.75;
    return 1.0;
}

// Fainted mons on a side (Supreme Overlord's `fallen`, DamageContext::
// attackerFallen). Hidden opponent mons are alive by definition.
inline int fallenCount(const SimSide& side) {
    int n = 0;
    for (const auto& m : side.mons) {
        if (m.fainted()) ++n;
    }
    return n;
}

// Expected residual damage on `m` next end of turn, in HP % (Q9): poison
// 12, burn 6, toxic 6.25 x (turns served + 1), Leech Seed 12. The two
// planning readers (uselessMove's heal-vs-chip arithmetic, evaluate's
// no-progress ledger) share it; endOfTurn stays the authority on the real
// tick (Magic Guard / Poison Heal / integer truncation live there).
inline double residualChipPct(const SimMon& m) {
    double chip = 0;
    if (m.c.status == data::Status::Tox) {
        chip += 6.25 * (m.toxCounter + 1);
    } else if (m.c.status == data::Status::Psn) {
        chip += 12;
    } else if (m.c.status == data::Status::Brn) {
        chip += 6;
    }
    if (m.leechSeed) chip += 12;
    return chip;
}

// DamageContext factories: the field (weather / terrain) alone, or the
// field plus the defender's screens and the attacker's fallen count.
inline battle::calc::DamageContext fieldContext(const SimState& s) {
    battle::calc::DamageContext ctx;
    ctx.weather = s.weather;
    ctx.terrain = s.terrain;
    return ctx;
}
inline battle::calc::DamageContext attackContext(const SimState& s, const SimSide& atk,
                                                 const SimSide& def) {
    battle::calc::DamageContext ctx = fieldContext(s);
    ctx.defenderSide = &def.cond;
    ctx.attackerFallen = fallenCount(atk);
    return ctx;
}

// The root-union threat flags of a mon from its move list: Body Press,
// phazing, Pain Split, sustained recovery (the allowlist, Wish included,
// not md->heals — drain moves are damage, not recovery — plus drain moves
// once the user is >= 2 offensive stages up), setup. ONE setter for the
// root import and the sampled worlds.
template <class MoveIds>
inline ThreatFlags threatFlagsOf(const MoveIds& moves, int liveOffStages, const data::Dex& dex) {
    ThreatFlags tf;
    for (const data::MoveId mid : moves) {
        if (mid == "bodypress") tf.bodyPress = true;
        if (isPhazeMove(mid)) tf.phaze = true;
        if (mid == "painsplit") tf.painSplit = true;
        if (isSustainedRecoveryId(mid) && mid != "painsplit") tf.heal = true;
        if (isDrainSustainedRecovery(dex.move(mid), liveOffStages)) tf.heal = true;
        if (isSetupMoveId(mid)) tf.setup = true;
    }
    return tf;
}

// The one squash every [0,1]-valued consumer shares (MCTS leaves, both
// endgame solvers' depth-capped leaves; the agent's probToEval inverts it):
// ~200 eval points is a near-certain win (poke-engine mcts.rs).
inline double leafSigmoid(double evalDelta) {
    return 1.0 / (1.0 + std::exp(-EvalScale::kLeafSigmoid * evalDelta));
}

// THE leaf value: the position's eval relative to the root's, squashed to
// [0,1]. MCTS leaves and both endgame solvers' depth caps use exactly this —
// root and leaves MUST share one evaluator (the sigmoid squashes their
// DIFFERENCE; mixing scales here is precisely the fix10 failure mode).
inline double leafValue(const SimState& s, const data::Dex& dex, const RootContext& ctx,
                        double rootEval) {
    return leafSigmoid(ctx.leafScale * (evaluate(s, dex, ctx) - ctx.rootCentre * rootEval));
}

}  // namespace bot::search
