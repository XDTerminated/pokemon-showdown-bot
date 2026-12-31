// The turn simulator: how one joint action pair becomes the next SimState.
// Split from search.cpp (which keeps evaluation, action generation/filtering
// and maximin). applyMove and friends stay in this TU's anonymous namespace -
// the only public entry points are applyTurnPrelude, simulateTurn and
// simulateTurnForced (declared in bot/search/search.h); all three run the
// same runTurn() with different dice.

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <random>

#include "bot/search/search.h"
#include "bot/search/search_internal.h"

namespace bot::search {

namespace {

using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

// Everything one click needs to know about its dice.
struct MoveOpts {
    bool defenderSwitchedIn = false;   // Stakeout doubles into switch-ins
    double defenderProtectChance = 0;  // P(the defender's Protect blocks this click)
    std::mt19937* rng = nullptr;       // non-null: sampled mode (see search.h)
    int forcedDamagePercent = -1;      // >= 0: the solver decided the damage
    bool forceAct = false;             // the solver's "acts" branch
    bool forcedBlocked = false;        // the solver's "Protect intercepted" branch
    double actChanceOverride = -1;     // Sleep Talk: the still-asleep share
    bool movesFirst = false;           // a flinch can only cancel a slower target
    bool bounced = false;              // Magic Bounce reflection: cannot bounce again
    int pivotTarget = -1;              // Step 7: the tree's pivot target (-1 = greedy)
    bool intoBeakBlast = false;        // the defender is heating its beak: contact burns
};

void applySwitch(SimState& st, bool ours, size_t to, const data::Dex& dex);
void entryEffects(SimState& st, bool ours, const data::Dex& dex);

// --- field ------------------------------------------------------------------

// Weather / terrain setters: a same-kind field already up makes the move (or
// ability) fail, so the timer is NOT refreshed.
void setWeather(SimState& st, data::Weather w, int turns = 5) {
    if (st.weather == w) return;
    st.weather = w;
    st.weatherTurns = turns;
}

void setTerrain(SimState& st, data::Terrain t, int turns = 5) {
    if (st.terrain == t) return;
    st.terrain = t;
    st.terrainTurns = turns;
}

// The item leaves without being used (Knock Off).
void removeItem(SimMon& m) {
    m.c.item.clear();
    m.c.itemGone = true;
    m.consumedBerry.clear();
}

void consumeItem(SimMon& m) {
    // Harvest remembers an eaten berry.
    if (data::isBerryItem(m.c.item)) {
        m.consumedBerry = m.c.item;
    }
    m.c.item.clear();
    m.c.itemGone = true;
}

// Every HP gain goes through here: Heal Block blanks ALL healing on its
// target (server healblock onTryHeal returns false for drain, Leftovers,
// Grassy Terrain, Wish, Leech Seed's drain, Ice Body, berries ...).
void healPercent(SimMon& m, int amount) {
    if (amount <= 0 || m.healBlockTurns > 0) return;
    m.c.hpPercent = std::min(100, m.c.hpPercent + amount);
    // A heal to FULL pins the HP again: the roll slack of earlier smeared
    // hits no longer straddles anything (audit LOW: hpUncertainty never
    // reset, so the chance-free gate degraded after ~4 hits for good).
    if (m.c.hpPercent >= 100) m.hpUncertainty = 0;
}

// Sitrus Berry: eaten the moment HP is at or below half, whatever took it.
void checkBerry(SimMon& m, const SimMon& foe) {
    if (unnerves(foe)) return;
    if (m.fainted() || m.c.hpPercent > 50 || m.c.heldItem() != "sitrusberry") return;
    healPercent(m, m.c.ability == "cheekpouch" ? 58 : 25);
    if (m.c.ability == "cudchew") m.cudTurns = 2;
    consumeItem(m);
}

// The heal / boost an ability pays for absorbing a move of type `mt`.
void absorbPayoff(SimMon& m, const data::MoveData& move, data::Type mt);

// --- stat stages ------------------------------------------------------------

void applySelfBoosts(SimMon& m, int atk, int def, int spa, int spd, int spe, int dir) {
    auto& b = m.c.boosts;
    b.atk = clampStage(b.atk + dir * atk);
    b.def = clampStage(b.def + dir * def);
    b.spa = clampStage(b.spa + dir * spa);
    b.spd = clampStage(b.spd + dir * spd);
    b.spe = clampStage(b.spe + dir * spe);
    if (dir * atk > 0 || dir * def > 0 || dir * spa > 0 || dir * spd > 0 || dir * spe > 0) {
        m.statsRaisedThisTurn = true;
    }
    // White Herb restores every negative stage the moment one appears.
    if (m.c.heldItem() == "whiteherb" &&
        (b.atk < 0 || b.def < 0 || b.spa < 0 || b.spd < 0 || b.spe < 0)) {
        b.atk = std::max(0, b.atk);
        b.def = std::max(0, b.def);
        b.spa = std::max(0, b.spa);
        b.spd = std::max(0, b.spd);
        b.spe = std::max(0, b.spe);
        consumeItem(m);
    }
}

// Stage changes a FOE inflicts (Intimidate, Charm, Icy Wind, secondaries):
// a Substitute blocks them; Clear Body / White Smoke / Full Metal Body block
// the drops; Mirror Armor bounces them onto the source; Contrary inverts;
// Defiant (+2 Atk) and Competitive (+2 SpA) punish any drop that landed.
void applyForeignBoosts(SimMon& target, SimMon* source, int atk, int def, int spa, int spd,
                        int spe) {
    if (target.substitute) return;
    const data::AbilityId ab = target.c.ability;
    const bool blocksDrops = ab == "clearbody" || ab == "whitesmoke" || ab == "fullmetalbody";
    int amounts[5] = {atk, def, spa, spd, spe};
    int* stages[5] = {&target.c.boosts.atk, &target.c.boosts.def, &target.c.boosts.spa,
                      &target.c.boosts.spd, &target.c.boosts.spe};
    int* sourceStages[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    if (source) {
        sourceStages[0] = &source->c.boosts.atk;
        sourceStages[1] = &source->c.boosts.def;
        sourceStages[2] = &source->c.boosts.spa;
        sourceStages[3] = &source->c.boosts.spd;
        sourceStages[4] = &source->c.boosts.spe;
    }
    int dropped = 0;
    for (int i = 0; i < 5; ++i) {
        int amt = amounts[i];
        if (amt == 0) continue;
        if (amt < 0) {
            if (blocksDrops || (ab == "bigpecks" && i == 1)) continue;
            if (ab == "mirrorarmor") {
                if (sourceStages[i] && !source->fainted()) {
                    *sourceStages[i] = clampStage(*sourceStages[i] + amt);
                }
                continue;
            }
        }
        if (ab == "contrary") amt = -amt;
        const int before = *stages[i];
        *stages[i] = clampStage(before + amt);
        if (*stages[i] < before) ++dropped;
    }
    if (dropped > 0) {
        target.c.statsLoweredThisTurn = true;  // Lash Out doubles this turn
        // Once per lowered stat.
        if (ab == "defiant") target.c.boosts.atk = clampStage(target.c.boosts.atk + 2 * dropped);
        if (ab == "competitive") {
            target.c.boosts.spa = clampStage(target.c.boosts.spa + 2 * dropped);
        }
    }
    // White Herb undoes the drops (and is consumed).
    applySelfBoosts(target, 0, 0, 0, 0, 0, 1);
}

void absorbPayoff(SimMon& m, const data::MoveData& move, data::Type mt) {
    const data::AbilityId da = m.c.ability;
    if (((da == "waterabsorb" || da == "dryskin") && mt == data::Type::Water) ||
        (da == "voltabsorb" && mt == data::Type::Electric) ||
        (da == "eartheater" && mt == data::Type::Ground)) {
        healPercent(m, 25);
    } else if (da == "flashfire" && mt == data::Type::Fire) {
        m.c.flashFire = true;
    } else if (da == "sapsipper" && mt == data::Type::Grass) {
        applySelfBoosts(m, 1, 0, 0, 0, 0, 1);
    } else if ((da == "lightningrod" && mt == data::Type::Electric) ||
               (da == "stormdrain" && mt == data::Type::Water)) {
        applySelfBoosts(m, 0, 0, 1, 0, 0, 1);
    } else if (da == "motordrive" && mt == data::Type::Electric) {
        applySelfBoosts(m, 0, 0, 0, 0, 1, 1);
    } else if (da == "wellbakedbody" && mt == data::Type::Fire) {
        applySelfBoosts(m, 0, 2, 0, 0, 0, 1);
    } else if (da == "windrider" && move.isWind) {
        applySelfBoosts(m, 1, 0, 0, 0, 0, 1);
    }
}

void intimidate(SimMon& opp, SimMon& source) {
    if (opp.fainted()) return;
    const data::AbilityId ab = opp.c.ability;
    if (ab == "innerfocus" || ab == "owntempo" || ab == "oblivious" || ab == "scrappy") return;
    if (ab == "guarddog") {
        opp.c.boosts.atk = clampStage(opp.c.boosts.atk + 1);
        return;
    }
    if (ab == "rattled") opp.c.boosts.spe = clampStage(opp.c.boosts.spe + 1);
    applyForeignBoosts(opp, &source, -1, 0, 0, 0, 0);
}

// --- status ---------------------------------------------------------------------

int rollSleepTurns(std::mt19937* rng) {
    // The server's counter: 1-3 lost turns, then the click that wakes.
    if (!rng) return 3;  // EV / solver: the mean
    return 2 + static_cast<int>(std::uniform_int_distribution<int>(0, 2)(*rng));
}

// Give `target` the status `st` from a foe's move. Lum Berry cures it on the
// spot (and is gone), Chesto does the same for sleep. A blank `move` (an
// ability, Toxic Spikes) is not stopped by a Substitute.
bool inflictStatus(SimMon& target, data::Status st, const data::MoveData& move, SimMon& user,
                   const SimState& state, std::mt19937* rng, const data::Dex& dex) {
    if (target.c.status != data::Status::None || target.fainted()) return false;
    if (target.substitute && !move.id.empty() && !move.bypassSub && !move.isSound &&
        user.c.ability != "infiltrator") {
        return false;
    }
    if (statusImmune(target, move, st, dex, user.c.ability, state.terrain, state.weather)) {
        return false;
    }
    const bool poison = st == data::Status::Psn || st == data::Status::Tox;
    if (poison && user.c.ability == "poisonpuppeteer" && !move.id.empty() && !target.confused &&
        target.c.ability != "owntempo") {
        target.confused = true;
        target.confusedTurns = rng ? std::uniform_int_distribution<int>(2, 5)(*rng) : 3;
    }
    target.c.status = st;  // before Synchronize: two of them must not bounce forever
    if (target.c.ability == "synchronize" && &user != &target && !user.fainted() &&
        (poison || st == data::Status::Brn || st == data::Status::Par)) {
        static const data::MoveData kNoMove;
        inflictStatus(user, st, kNoMove, target, state, rng, dex);
    }
    if ((&user == &target || !unnerves(user)) &&
        (target.c.heldItem() == "lumberry" ||
         (target.c.heldItem() == "chestoberry" && st == data::Status::Slp))) {
        target.c.status = data::Status::None;
        consumeItem(target);
        return false;
    }
    if (st == data::Status::Slp) target.sleepTurns = rollSleepTurns(rng);
    if (st == data::Status::Tox) target.toxCounter = 0;
    return true;
}

// Sleep Talk's callee: the user's best damaging move into the target, else
// its first non-Sleep-Talk / non-Rest move.
data::MoveId sleepTalkPick(const SimMon& user, const SimMon& target, const SimState& st,
                           const data::Dex& dex) {
    data::MoveId best;
    double bestDmg = -1;
    data::MoveId firstOther;
    for (const auto& id : user.moves) {
        if (id == "sleeptalk" || id == "rest") continue;
        if (firstOther.empty()) firstOther = id;
        const data::MoveData* m = dex.move(id);
        if (!m || m->category == data::MoveCategory::Status) continue;
        const double d =
            battle::calc::estimateDamage(user.c, target.c, *m, dex, fieldContext(st)).expected();
        if (d > bestDmg) {
            bestDmg = d;
            best = id;
        }
    }
    return best.empty() ? firstOther : best;
}

// --- replacements / pivots ---------------------------------------------------

// Greedy bench pick: best expected damage into their active (the real
// player's choice is unknown; the server's phaze pick is random).
size_t bestReplacement(const SimSide& side, const SimSide& other, const SimState& st,
                       const data::Dex& dex) {
    // With one candidate left there is nothing to compare.
    size_t candidates = 0, last = side.active;
    for (size_t i = 0; i < side.mons.size(); ++i) {
        if (i == side.active || side.mons[i].fainted()) continue;
        ++candidates;
        last = i;
    }
    if (candidates <= 1) return last;
    double best = -1;
    size_t bestIdx = side.active;
    const SimMon& oppActive = other.mons[other.active];
    for (size_t i = 0; i < side.mons.size(); ++i) {
        if (i == side.active || side.mons[i].fainted()) continue;
        const double score = battle::calc::bestExpectedDamage(
            side.mons[i].c, oppActive.c, side.mons[i].moves, dex, fieldContext(st));
        if (score > best) {
            best = score;
            bestIdx = i;
        }
    }
    return bestIdx;
}

// Phazing (Roar/Whirlwind/Dragon Tail/Circle Throw): drag the active out to
// the lowest-index living bench mon (the server picks randomly; lowest index
// keeps the sim deterministic). applySwitch does the bookkeeping — boosts /
// volatiles / tox ramp cleared, entry hazards applied.
void phazeOut(SimState& st, bool ours, const data::Dex& dex) {
    const SimSide& side = st.side(ours);
    for (size_t i = 0; i < side.mons.size(); ++i) {
        if (i == side.active || side.mons[i].fainted()) continue;
        applySwitch(st, ours, i, dex);
        return;
    }
}

// U-turn class: the user leaves for the greedy replacement — or for the
// tree's chosen `target` (Action::pivotTo, Step 7) when that is a living
// bench mon. Baton Pass hands over boosts and the Substitute; Shed Tail a
// fresh Substitute.
void pivotOut(SimState& st, bool ours, bool passBoosts, bool passSub, const data::Dex& dex,
              int target = -1) {
    SimSide& side = st.side(ours);
    const SimSide& other = st.other(ours);
    const bool targetOk = target >= 0 && static_cast<size_t>(target) < side.mons.size() &&
                          static_cast<size_t>(target) != side.active &&
                          !side.mons[static_cast<size_t>(target)].fainted();
    const size_t to =
        targetOk ? static_cast<size_t>(target) : bestReplacement(side, other, st, dex);
    if (to == side.active) return;  // nobody to pivot to
    const SimMon& outgoing = side.mons[side.active];
    const battle::Boosts boosts = outgoing.c.boosts;
    const bool sub = outgoing.substitute;
    const int subHp = outgoing.subHp();
    // Baton Pass (server copyVolatileFrom: every volatile without noCopy).
    // Of the ones the sim tracks that means Leech Seed, confusion, Taunt,
    // Yawn, Heal Block, Throat Chop and partial trapping; NOT Encore, Salt
    // Cure or a Choice lock (noCopy), and a rampage / charge never reaches
    // a Baton Pass click. Server volatiles the sim does not track at all
    // (Aqua Ring, Ingrain, Curse, Perish count, Focus Energy, Magnet Rise,
    // Lock-On, Embargo, Telekinesis, Power Trick) are listed in
    // docs/known-gaps.md.
    const bool leech = outgoing.leechSeed;
    const bool conf = outgoing.confused;
    const int confTurns = outgoing.confusedTurns;
    const int taunt = outgoing.tauntTurns;
    const int yawn = outgoing.yawnTurns;
    const int healBlock = outgoing.healBlockTurns;
    const int throatChop = outgoing.throatChopTurns;
    const int trapTurns = outgoing.partialTrapTurns;
    const int trapDiv = outgoing.partialTrapDivisor;
    const int trapBy = outgoing.partialTrapBy;
    applySwitch(st, ours, to, dex);
    SimMon& in = side.mons[side.active];
    if (passBoosts) {
        // The passed stages arrive FIRST (copyVolatileFrom runs at switch-in,
        // before hazards); the arrival's own Sticky Web drop / Intimidate
        // then apply on top — they used to be overwritten by the copy.
        const battle::Boosts entry = in.c.boosts;
        in.c.boosts.atk = clampStage(boosts.atk + entry.atk);
        in.c.boosts.def = clampStage(boosts.def + entry.def);
        in.c.boosts.spa = clampStage(boosts.spa + entry.spa);
        in.c.boosts.spd = clampStage(boosts.spd + entry.spd);
        in.c.boosts.spe = clampStage(boosts.spe + entry.spe);
        in.leechSeed = leech || in.leechSeed;
        if (conf) {
            in.confused = true;
            in.confusedTurns = confTurns;
        }
        in.tauntTurns = std::max(in.tauntTurns, taunt);
        in.yawnTurns = std::max(in.yawnTurns, yawn);
        in.healBlockTurns = std::max(in.healBlockTurns, healBlock);
        in.throatChopTurns = std::max(in.throatChopTurns, throatChop);
        if (trapTurns > 0) {
            in.partialTrapTurns = trapTurns;
            in.partialTrapDivisor = trapDiv;
            in.partialTrapBy = trapBy;
        }
    }
    if (passSub) {
        // Baton Pass hands over the sub AS IT STANDS; Shed Tail makes a
        // fresh 25% one (its user paid half its HP for it).
        in.substitute = passBoosts ? sub : true;
        in.subHpLeft = passBoosts ? (sub ? subHp : 0) : 25;
    }
}

// --- the click ----------------------------------------------------------------

// Apply one side's move to the state. Returns true if the defender fainted.
// Chance handling per mode (search.h): EV smears act-chance / accuracy /
// Protect into fractional damage and >=50% gates for boolean effects; sampled
// mode rolls every one of them; forced mode executes the solver's branch.
// What a hit that reached real HP provokes from the mon it hit, KO or not:
// contact and on-hit abilities, stolen items, Cramorant's catch. The 30%
// rolls exist in sampled mode only (the chance-free gate refuses these
// clicks, search_internal.h hitReactionChance).
void hitReactions(SimState& st, bool ours, const data::MoveData& move, int hits, const MoveOpts& o,
                  const Dice& dice, const data::Dex& dex) {
    static const data::MoveData kNoMove;  // an ability's status carries no move
    SimSide& atkSide = st.side(ours);
    SimMon& attacker = atkSide.mons[atkSide.active];
    SimMon& defender = st.other(ours).mons[st.other(ours).active];
    const data::AbilityId da = defender.c.ability;
    const data::AbilityId ua = attacker.c.ability;
    const bool contact = move.makesContact;
    const auto hurtAttacker = [&](int percent) {
        if (ua != "magicguard") {
            attacker.c.hpPercent = std::max(0, attacker.c.hpPercent - percent);
        }
    };
    if (da == "electromorphosis" || (da == "windpower" && move.isWind)) defender.c.charged = true;
    if (da == "toxicdebris" && move.category == data::MoveCategory::Physical) {
        atkSide.cond.toxicSpikes = std::min(2, atkSide.cond.toxicSpikes + hits);
    }
    if (contact && da == "aftermath" && defender.fainted() && ua != "damp") hurtAttacker(25);
    if (defender.gulp > 0) {
        hurtAttacker(25);
        if (!attacker.fainted()) {
            if (defender.gulp == 1) {
                applyForeignBoosts(attacker, &defender, 0, -1, 0, 0, 0);
            } else {
                inflictStatus(attacker, data::Status::Par, kNoMove, defender, st, dice.rng, dex);
            }
        }
        defender.gulp = 0;
    }
    if (contact && !attacker.fainted()) {
        if (da == "gooey" || da == "tanglinghair") {
            applyForeignBoosts(attacker, &defender, 0, 0, 0, 0, -hits);
        }
        if (o.intoBeakBlast) {
            inflictStatus(attacker, data::Status::Brn, kNoMove, defender, st, dice.rng, dex);
        }
        if (da == "pickpocket" && !defender.fainted() && defender.c.itemGone &&
            !attacker.c.heldItem().empty() && !battle::calc::itemUnremovable(attacker.c)) {
            defender.c.item = attacker.c.item;
            defender.c.itemGone = false;
            removeItem(attacker);
        }
    }
    if (!dice.sampled() || !hitReactionChance(attacker, defender, move)) return;
    if (contact && !attacker.fainted()) {
        if (da == "flamebody" && dice.chance(0.3)) {
            inflictStatus(attacker, data::Status::Brn, kNoMove, defender, st, dice.rng, dex);
        } else if (da == "static" && dice.chance(0.3)) {
            inflictStatus(attacker, data::Status::Par, kNoMove, defender, st, dice.rng, dex);
        } else if (da == "poisonpoint" && dice.chance(0.3)) {
            inflictStatus(attacker, data::Status::Psn, kNoMove, defender, st, dice.rng, dex);
        } else if (da == "effectspore" && dice.chance(0.3)) {
            // 9% slp / 10% par / 11% psn of every contact.
            const double r = dice.uniform(0.0, 0.3);
            inflictStatus(attacker,
                          r < 0.09   ? data::Status::Slp
                          : r < 0.19 ? data::Status::Par
                                     : data::Status::Psn,
                          kNoMove, defender, st, dice.rng, dex);
        }
    }
    if (da == "cursedbody" && !attacker.fainted() && attacker.disabledTurns == 0 &&
        dice.chance(0.3)) {
        attacker.disabledMove = move.id;
        attacker.disabledTurns = 4;  // this turn and the next three
    }
    if (defender.fainted() || da == "shielddust" || defender.c.heldItem() == "covertcloak") return;
    if (ua == "poisontouch" && contact && dice.chance(0.3)) {
        inflictStatus(defender, data::Status::Psn, kNoMove, attacker, st, dice.rng, dex);
    } else if (ua == "toxicchain" && dice.chance(0.3)) {
        inflictStatus(defender, data::Status::Tox, kNoMove, attacker, st, dice.rng, dex);
    }
}

bool applyMove(SimState& st, bool ours, data::MoveId moveId, const data::Dex& dex,
               const MoveOpts& o) {
    SimSide& atkSide = st.side(ours);
    SimSide& defSide = st.other(ours);
    SimMon& attacker = atkSide.mons[atkSide.active];
    SimMon& defender = defSide.mons[defSide.active];
    const data::MoveData* move = dex.move(moveId);
    if (!move || attacker.fainted()) return false;
    // A fainted target only stops moves aimed AT it: Swords Dance / Recover /
    // hazards (foeSide) / weather still resolve on a turn the other side's
    // mon was KO'd first (audit S22: hazards used to fail there).
    if (defender.fainted() && !move->targetsSelfOrAlly && !move->targetsSide) return false;
    // lastMove feeds the consecutive-Protect chance and Encore targeting, so
    // it is recorded only once the click actually resolves into an attempt
    // (below) — a full-turn sleep or a cancelled click breaks a Protect chain.
    attacker.lastMove.clear();
    const Dice dice{
        o.rng,
        o.forcedDamagePercent >= 0 ? std::optional<int>(o.forcedDamagePercent) : std::nullopt,
        o.forceAct, o.forcedBlocked};
    // Protect intercepts only moves carrying the protect flag: Roar /
    // Whirlwind / hazards / weather / Perish Song go straight through one
    // (the sim used to gate phazing on it).
    const bool stoppable = stoppedByProtect(attacker, *move);
    const double protectChance = stoppable ? o.defenderProtectChance : 0.0;
    const bool forcedBlocked = dice.forcedBlocked && stoppable;

    // Delayed-move locks: a Future Sight / Doom Desire / Wish click while one
    // is already pending FAILS outright (audit: Future Sight clicked twice in
    // a row — the second click did nothing). uselessMove vetoes the re-click
    // at action generation; this is the backstop for callers that bypass it.
    // Future Sight hits at the end of the second turn after the click, Wish
    // heals at the end of the NEXT turn (endOfTurn).
    if (moveFailsBeforeAct(atkSide, attacker, moveId)) return false;
    if (moveClassDisabled(attacker, *move)) return false;

    // Sleep Talk: only works asleep, and calls another move. A COUNTED sleep
    // (Rest, an inflicted sleep) reaches here via runTurn with forceAct — the
    // callee runs in full. A root-observed sleep of unknown length is still
    // asleep 55% of the time (the legacy 0.45 act chance is the wake chance).
    if (moveId == "sleeptalk") {
        const data::MoveId callee = sleepTalkPick(attacker, defender, st, dex);
        if (callee.empty()) return false;
        MoveOpts o2 = o;
        if (!dice.forceAct) {
            const double stillAsleep = attacker.c.ability == "earlybird" ? 0.35 : 0.55;
            if (dice.sampled()) {
                if (!dice.chance(stillAsleep)) {
                    attacker.c.status = data::Status::None;  // woke up: Sleep Talk fails
                    return false;
                }
                o2.forceAct = true;
            } else {
                o2.actChanceOverride = stillAsleep;
            }
        }
        const bool ko = applyMove(st, ours, callee, dex, o2);
        attacker.lastMove = moveId;
        return ko;
    }

    // Turn-loss modeling: a statused attacker only acts part of the time —
    // slp 0.45 (0.65 with Early Bird), frz 0.20, par 0.75. Damage and side
    // effects are EV-scaled by the act chance; 122 phantom sim turns were
    // audited in one session (a Smeargle reached +4 during "our" sleep turns).
    // Acting while asleep / frozen IS waking / thawing: sampled and forced
    // modes clear the status when the act roll succeeds. (Counted sleeps
    // never reach here asleep — runTurn skips those clicks.)
    double actChance = 1.0;
    bool wakesOnAct = false;
    if (attacker.c.status == data::Status::Frz && move->defrost) {
        attacker.c.status = data::Status::None;  // Flame Wheel / Scald class: the user thaws first
    } else {
        actChance = actChanceOf(attacker);
        wakesOnAct =
            attacker.c.status == data::Status::Slp || attacker.c.status == data::Status::Frz;
    }
    if (dice.forceAct) {
        if (wakesOnAct) attacker.c.status = data::Status::None;
        actChance = 1.0;
    } else if (dice.sampled() && actChance < 1.0) {
        // Sampled mode: the status either eats the whole turn or it doesn't —
        // no phantom fractional turns.
        if (!dice.chance(actChance)) return false;
        if (wakesOnAct) attacker.c.status = data::Status::None;
        actChance = 1.0;
    }
    if (o.actChanceOverride >= 0) actChance = o.actChanceOverride;

    // Confusion: a counted one ends when its timer runs out (snapping out
    // happens before the move); otherwise 33% of turns are a 40-BP typeless
    // self-hit with the user's own (boosted) Atk into its own Def.
    if (attacker.confused && attacker.confusedTurns > 0 && --attacker.confusedTurns == 0) {
        attacker.confused = false;
    }
    if (attacker.confused) {
        const double atk =
            attacker.c.stats.atk * battle::calc::boostMultiplier(attacker.c.boosts.atk);
        const double def = std::max(
            1.0, attacker.c.stats.def * battle::calc::boostMultiplier(attacker.c.boosts.def));
        const double selfHit =
            std::floor(
                std::floor(std::floor(2.0 * attacker.c.level / 5.0 + 2.0) * 40.0 * atk / def) /
                50.0) +
            2.0;
        const double selfHitPct = selfHit * 100.0 / std::max(1, attacker.c.stats.hp);
        if (dice.sampled()) {
            // Sampled: 33% the mon whacks itself for the FULL self-hit and the
            // move is cancelled; otherwise it acts cleanly.
            if (dice.chance(0.33)) {
                attacker.c.hpPercent =
                    std::max(0, attacker.c.hpPercent - static_cast<int>(selfHitPct));
                return false;
            }
        } else {
            attacker.c.hpPercent =
                std::max(0, attacker.c.hpPercent - static_cast<int>(0.33 * actChance * selfHitPct));
        }
        if (attacker.fainted()) return false;
    }
    attacker.lastMove = moveId;
    if (isChoiceItem(attacker.c.heldItem())) attacker.choiceLock = moveId;
    if (!isProtectMove(moveId)) attacker.protectCount = 0;  // the chain breaks

    // Two-turn moves (flags.charge): the first click charges — Meteor Beam
    // +1 SpA, Skull Bash +1 Def — and the move fires on the NEXT click; a
    // Power Herb (consumed) or Solar Beam / Solar Blade in sun fire at once.
    if (move->charge) {
        const bool firing = attacker.chargingMove == moveId;
        attacker.chargingMove.clear();
        if (!firing) {
            if (moveId == "meteorbeam") {
                applySelfBoosts(attacker, 0, 0, 1, 0, 0, attacker.c.ability == "contrary" ? -1 : 1);
            } else if (moveId == "skullbash") {
                applySelfBoosts(attacker, 0, 1, 0, 0, 0, attacker.c.ability == "contrary" ? -1 : 1);
            }
            const bool instant = (attacker.c.heldItem() == "powerherb") ||
                                 ((moveId == "solarbeam" || moveId == "solarblade") &&
                                  st.weather == data::Weather::SunnyDay);
            if (!instant) {
                attacker.chargingMove = moveId;  // the turn is spent charging
                return false;
            }
            if (attacker.c.heldItem() == "powerherb") consumeItem(attacker);
        }
    }
    // Outrage class: the first click that hits starts a 2-3 click rampage
    // (server trueDuration random(2,4) = 2 or 3 total); the last click ends in
    // fatigue confusion. A click made while already locked counts down, and one
    // that hits nothing before the last sets the user free.
    const auto rampage = [&](bool landed) {
        if (!move->locksUser || attacker.fainted()) return;
        if (attacker.lockedMoveTurns > 0 && attacker.lockedMove == moveId) {
            if (--attacker.lockedMoveTurns == 0) {
                attacker.lockedMove.clear();
                if (attacker.c.status != data::Status::Slp && attacker.c.ability != "owntempo" &&
                    !attacker.confused) {
                    attacker.confused = true;
                    attacker.confusedTurns = dice.range(2, 5, 3);
                }
            } else if (!landed) {
                attacker.lockedMoveTurns = 0;
                attacker.lockedMove.clear();
            }
        } else if (landed) {
            attacker.lockedMove = moveId;
            attacker.lockedMoveTurns = dice.range(1, 2, 1);
        }
    };

    // Protean / Libero: the user BECOMES the move's type as it uses it — the
    // changed move gets fresh STAB and the user's DEFENSIVE typing is the new
    // single type until switch-out — but only ONCE per switch-in (gen 9);
    // later moves keep the first change's typing. Status moves change it too.
    // Tera locks the typing, so a terastallized user never fires it. The
    // retype happens BEFORE the move resolves, so a Protect that then blocks
    // the move (the solver's blocked arm below) still leaves it retyped.
    if ((attacker.c.ability == "protean" || attacker.c.ability == "libero") &&
        !attacker.c.proteanUsed && attacker.c.teraType == data::Type::None &&
        move->type != data::Type::None && moveId != "struggle") {
        attacker.baseTypes = attacker.c.types;  // applySwitch puts it back
        attacker.c.types = {move->type};
        attacker.c.proteanUsed = true;  // the calc's STAB now reads the typing
    }
    // The solver's Protect-block arm: the click was an attempt (lastMove
    // stands, Protect chains and Encore see it) but Protect swallowed it —
    // no damage, no effects.
    if (forcedBlocked) {
        rampage(false);
        if (move->hasCrashDamage && attacker.c.ability != "magicguard") {
            attacker.c.hpPercent = std::max(0, attacker.c.hpPercent - 50);
        }
        return false;
    }

    if (move->delayed || moveId == "wish") {
        if (actChance < 0.5) return false;
        if (moveId == "wish") {
            atkSide.wishPending = 2;
            atkSide.wishHeal = attacker.c.stats.hp / 2;
        } else {
            atkSide.futureSightPending = 3;
            atkSide.futureSightBy = static_cast<int>(atkSide.active);
            atkSide.futureSightMove = moveId;
        }
        return false;
    }

    // Contrary inverts every stat change applied to its owner: Leaf Storm /
    // Superpower / Overheat users GAIN instead of dropping.
    const int selfBoostDir = attacker.c.ability == "contrary" ? -1 : 1;
    if (move->category == data::MoveCategory::Status) {
        // A sleeping/frozen attacker's status click mostly fizzles: boolean
        // effects (boosts, hazards, volatiles) can't be EV-scaled, so gate
        // them at the act chance. Paralysis (0.75) keeps its effects, with
        // the heal fraction scaled below.
        if (actChance < 0.5) return false;
        // Magic Bounce: a reflectable status move (hazards, status, Taunt,
        // Encore, Leech Seed ...) aimed at the bouncer's side is used BY the
        // bouncer against its user instead. The bouncer's own click state
        // (lastMove / Protect chain / Choice lock / once-per-stay) is not
        // spent by the bounce, and a bounced move cannot bounce back.
        if (move->reflectable && !o.bounced && defender.c.ability == "magicbounce" &&
            !defender.fainted() && (move->targetsFoe || move->targetsSide) &&
            !move->targetsSelfOrAlly) {
            const data::MoveId keepLast = defender.lastMove;
            const int keepProtect = defender.protectCount;
            const data::MoveId keepChoice = defender.choiceLock;
            const data::MoveList4 keepOnce = defender.usedOnceMoves;
            MoveOpts o2 = o;
            o2.bounced = true;
            o2.pivotTarget = -1;  // the tree's target indexes OUR bench, not the bouncer's
            o2.defenderProtectChance = 0;
            o2.forcedBlocked = false;
            o2.forceAct = true;
            applyMove(st, !ours, moveId, dex, o2);
            SimMon& bouncer = st.other(ours).mons[st.other(ours).active];
            bouncer.lastMove = keepLast;
            bouncer.protectCount = keepProtect;
            bouncer.choiceLock = keepChoice;
            bouncer.usedOnceMoves = keepOnce;
            return false;
        }
        // The provable status-move fails (Good as Gold / Soundproof /
        // Prankster-into-Dark, once-per-stay repeats, HP-priced setups, Rest
        // at full or un-sleepable) live in statusMoveFails, the same
        // predicate uselessMove vetoes by.
        if (statusMoveFails(st, ours, moveId, *move, dex)) {
            attacker.destinyBond = false;  // a repeated Destiny Bond ends the first
            // Thunder Wave into Volt Absorb, Leech Seed into Sap Sipper ...
            if (move->targetsFoe && !defender.fainted() && protectChance < 0.5) {
                absorbPayoff(defender, *move, move->type);
            }
            return false;
        }
        if (isOncePerStayMove(moveId) && !attacker.usedOnceMoves.contains(moveId) &&
            attacker.usedOnceMoves.size() < attacker.usedOnceMoves.capacity()) {
            attacker.usedOnceMoves.push_back(moveId);
        }
        if (moveId == "noretreat") {  // it cannot leave any more
            attacker.partialTrapTurns = 99;
            attacker.partialTrapDivisor = 0;
            attacker.partialTrapBy = kTrappedSelf;
        }
        // HP-priced setup: Belly Drum / Fillet Away cost half, Clangorous
        // Soul a third.
        if (moveId == "bellydrum" || moveId == "filletaway") {
            attacker.c.hpPercent -= 50;
            // Belly Drum goes to +6 from any stage.
            if (moveId == "bellydrum") attacker.c.boosts.atk = std::max(0, attacker.c.boosts.atk);
        } else if (moveId == "clangoroussoul") {
            attacker.c.hpPercent -= 33;
        }
        // Self boosts (Belly Drum's +6 is in the data via dex.cpp).
        applySelfBoosts(attacker, move->selfBoostAtk, move->selfBoostDef, move->selfBoostSpa,
                        move->selfBoostSpd, move->selfBoostSpe, selfBoostDir);
        if (moveId == "takeheart") {
            attacker.c.status = data::Status::None;
            attacker.sleepTurns = attacker.toxCounter = 0;
        }
        if (move->isSound && attacker.c.heldItem() == "throatspray") {
            applySelfBoosts(attacker, 0, 0, 1, 0, 0, selfBoostDir);
            consumeItem(attacker);
        }
        // Healing. Rest is a full heal plus a 2-turn sleep (none with a
        // Chesto Berry; fails under Insomnia / Vital Spirit); the weather
        // heals are 2/3 in sun and 1/4 in other weather; Strength Sap heals
        // the target's Attack stat; Pain Split averages raw HP.
        if ((move->heals && !move->userFaints) || moveId == "painsplit" || moveId == "healbell" ||
            moveId == "aromatherapy") {
            int heal = 50;
            if (moveId == "rest") {
                // (Fails at full HP or when un-sleepable: statusMoveFails.)
                heal = 100;
                attacker.c.status = data::Status::None;
                attacker.toxCounter = 0;  // Rest replaces tox: the ramp is gone
                if (attacker.c.heldItem() == "chestoberry" && !unnerves(defender)) {
                    consumeItem(attacker);
                } else {
                    attacker.c.status = data::Status::Slp;
                    attacker.sleepTurns = 3;  // two lost turns
                }
            } else if (moveId == "strengthsap") {
                const int targetAtk = std::max(
                    1, static_cast<int>(defender.c.stats.atk *
                                        battle::calc::boostMultiplier(defender.c.boosts.atk)));
                heal = std::clamp(targetAtk * 100 / std::max(1, attacker.c.stats.hp), 1, 100);
                if (defender.c.ability == "liquidooze") heal = -heal;
            } else if (moveId == "painsplit") {
                if (defender.substitute && attacker.c.ability != "infiltrator") return false;
                const int uRaw = attacker.c.hpPercent * attacker.c.stats.hp / 100;
                const int tRaw = defender.c.hpPercent * defender.c.stats.hp / 100;
                const int avg = (uRaw + tRaw) / 2;
                attacker.c.hpPercent =
                    std::clamp(avg * 100 / std::max(1, attacker.c.stats.hp), 0, 100);
                defender.c.hpPercent =
                    std::clamp(avg * 100 / std::max(1, defender.c.stats.hp), 0, 100);
                heal = 0;
            } else if (moveId == "moonlight" || moveId == "synthesis" || moveId == "morningsun") {
                heal = st.weather == data::Weather::SunnyDay ? 66
                       : st.weather == data::Weather::None   ? 50
                                                             : 25;
            } else if (moveId == "shoreup") {
                heal = st.weather == data::Weather::Sandstorm ? 66 : 50;
            } else if (moveId == "junglehealing" || moveId == "lifedew" ||
                       moveId == "lunarblessing") {
                heal = 25;
                attacker.c.status = data::Status::None;
            } else if (moveId == "healbell" || moveId == "aromatherapy") {
                for (auto& mon : atkSide.mons) {
                    mon.c.status = data::Status::None;
                    mon.sleepTurns = mon.toxCounter = 0;
                }
                heal = 0;
            } else if (moveId == "revivalblessing") {
                // Revives one fainted bench mon at half HP (the first fainted
                // slot stands in for the player's pick); the user itself
                // heals nothing (flags.heal is about the revived mon), and
                // the move fails with nobody to revive.
                heal = 0;
                bool revived = false;
                for (size_t i = 0; i < atkSide.mons.size() && !revived; ++i) {
                    SimMon& bench = atkSide.mons[i];
                    if (i == atkSide.active || !bench.fainted()) continue;
                    bench.c.hpPercent = 50;
                    bench.c.status = data::Status::None;
                    bench.sleepTurns = 0;
                    revived = true;
                }
                if (!revived) return false;
            }
            if (heal > 0) {
                healPercent(attacker, static_cast<int>(heal * actChance));
            } else if (heal < 0) {
                attacker.c.hpPercent =
                    std::clamp(attacker.c.hpPercent + static_cast<int>(heal * actChance), 0, 100);
            }
            // Roost strips Flying for the rest of the turn (restored at end
            // of turn): a Ground hit landing after it connects.
            if (moveId == "roost" && attacker.roostTypes.empty() &&
                attacker.c.teraType == data::Type::None &&
                hasType(attacker.c.types, data::Type::Flying)) {
                attacker.roostTypes = attacker.c.types;
                attacker.c.types.erase(data::Type::Flying);
                if (attacker.c.types.empty()) attacker.c.types = {data::Type::Normal};
            }
        }
        // Status infliction. EV mode: apply if likely (>=70% accuracy, no
        // coin-flip Protect). Sampled mode: roll the accuracy and the Protect
        // for real — a Will-O-Wisp is a live 15% whiff, not a certainty.
        // Forced mode: the 1v1 solver already priced accuracy into its
        // "landed" branch (pLand), so re-gating here double-counts it and a
        // Hypnosis-class (<70%) landed branch would never inflict.
        const double acc = battle::calc::moveAccuracy(
            *move,
            battle::calc::weatherNegated(attacker.c, defender.c) ? data::Weather::None : st.weather,
            attacker.c, defender.c);
        const bool inflictionLands =
            dice.forceAct ? protectChance < 0.5
            : dice.sampled()
                ? dice.chance(acc) && !(protectChance > 0 && dice.chance(protectChance))
                : acc >= 0.7 && protectChance < 0.5;
        if (move->inflictsStatus != data::Status::None && inflictionLands) {
            inflictStatus(defender, move->inflictsStatus, *move, attacker, st, dice.rng, dex);
        }
        const battle::Boosts targetBefore = defender.c.boosts;
        const bool targetHadHerb = defender.c.heldItem() == "whiteherb";
        // Guaranteed target stage changes (Charm, Parting Shot, Strength Sap).
        if (move->targetsFoe && inflictionLands &&
            (move->targetBoostAtk != 0 || move->targetBoostDef != 0 || move->targetBoostSpa != 0 ||
             move->targetBoostSpd != 0 || move->targetBoostSpe != 0)) {
            const bool sub = defender.substitute;
            if (move->bypassSub || move->isSound || attacker.c.ability == "infiltrator") {
                defender.substitute = false;  // the drop goes past it
            }
            applyForeignBoosts(defender, &attacker, move->targetBoostAtk, move->targetBoostDef,
                               move->targetBoostSpa, move->targetBoostSpd, move->targetBoostSpe);
            defender.substitute = sub;
        }
        // Hazards / removal / screens / field / key volatiles.
        const data::MoveId id = moveId;
        const int screenTurns = attacker.c.heldItem() == "lightclay" ? 8 : 5;
        if (id == "substitute" && !attacker.substitute && attacker.c.hpPercent > 25) {
            attacker.substitute = true;
            attacker.subHpLeft = 25;  // its body: 25% of max HP (S2)
            attacker.c.hpPercent -= 25;
        } else if (id == "leechseed" && !defender.substitute && inflictionLands &&
                   !hasType(effectiveTypes(defender.c), data::Type::Grass)) {
            // inflictionLands carries the 90% accuracy (rolled in sampled
            // mode) and the Protect gate; Grass immunity reads the CURRENT
            // typing — tera-Grass is immune, tera'd off Grass is not.
            defender.leechSeed = true;
        } else if (id == "yawn" && inflictionLands &&
                   (!defender.substitute || attacker.c.ability == "infiltrator") &&
                   defender.c.status == data::Status::None &&
                   defender.yawnTurns == 0 &&
                   !statusImmune(defender, *move, data::Status::Slp, dex, attacker.c.ability,
                                 st.terrain, st.weather)) {
            defender.yawnTurns = 2;  // falls asleep at the end of the next turn
        } else if (id == "encore" && inflictionLands && !defender.encored &&
                   !defender.lastMove.empty() && defender.c.ability != "aromaveil" &&
                   !(dex.move(defender.lastMove) && dex.move(defender.lastMove)->failEncore)) {
            defender.encored = true;
            // Server: duration 3, +1 when the target has no move left this
            // turn (it already moved) — the turn it is set on doesn't count.
            defender.encoreTurns = o.movesFirst ? 3 : 4;
        } else if (id == "taunt" && inflictionLands && defender.tauntTurns == 0 &&
                   defender.c.ability != "oblivious" && defender.c.ability != "aromaveil") {
            // Same +1 as Encore, except a target that switched in this turn
            // (activeTurns 0) gets the plain 3.
            defender.tauntTurns = o.movesFirst || o.defenderSwitchedIn ? 3 : 4;
        } else if ((id == "trick" || id == "switcheroo") && inflictionLands &&
                   !defender.substitute &&  // Trick fails into a Substitute (M8)
                   !battle::calc::itemUnremovable(defender.c) &&
                   !battle::calc::itemUnremovable(attacker.c)) {
            std::swap(attacker.c.item, defender.c.item);
            std::swap(attacker.c.itemGone, defender.c.itemGone);
            // A Choice item that changes hands locks from its holder's next move.
            attacker.choiceLock.clear();
            defender.choiceLock.clear();
        }
        if (id == "destinybond") {
            attacker.destinyBond = true;
        } else if (id == "magnetrise") {
            attacker.c.magnetRise = true;
            attacker.magnetRiseTurns = 5;
        }
        if (id == "stealthrock")
            defSide.cond.stealthRock = true;
        else if (id == "spikes")
            defSide.cond.spikes = std::min(defSide.cond.spikes + 1, 3);
        else if (id == "toxicspikes") {
            defSide.cond.toxicSpikes = std::min(defSide.cond.toxicSpikes + 1, 2);
        } else if (id == "stickyweb")
            defSide.cond.stickyWeb = true;
        else if (id == "defog") {
            // Both sides' hazards, the target's screens, and the terrain.
            for (SimSide* side : {&atkSide, &defSide}) {
                side->cond.stealthRock = false;
                side->cond.spikes = side->cond.toxicSpikes = 0;
                side->cond.stickyWeb = false;
            }
            defSide.cond.reflect = defSide.cond.lightScreen = defSide.cond.auroraVeil = false;
            defSide.reflectTurns = defSide.lightScreenTurns = defSide.auroraVeilTurns = 0;
            // Its evasion drop (not tracked) still provokes these two.
            if (!defender.fainted() && !defender.substitute) {
                if (defender.c.ability == "defiant") {
                    applySelfBoosts(defender, 2, 0, 0, 0, 0, 1);
                } else if (defender.c.ability == "competitive") {
                    applySelfBoosts(defender, 0, 0, 2, 0, 0, 1);
                }
            }
            st.terrain = data::Terrain::None;
            st.terrainTurns = 0;
        } else if (id == "tidyup") {
            for (SimSide* side : {&atkSide, &defSide}) {
                side->cond.stealthRock = false;
                side->cond.spikes = side->cond.toxicSpikes = 0;
                side->cond.stickyWeb = false;
                side->mons[side->active].substitute = false;
                side->mons[side->active].subHpLeft = 0;
            }
        } else if (id == "courtchange") {
            std::swap(atkSide.cond, defSide.cond);
            std::swap(atkSide.tailwindTurns, defSide.tailwindTurns);
            std::swap(atkSide.reflectTurns, defSide.reflectTurns);
            std::swap(atkSide.lightScreenTurns, defSide.lightScreenTurns);
            std::swap(atkSide.auroraVeilTurns, defSide.auroraVeilTurns);
        } else if (id == "reflect" && !atkSide.cond.reflect) {
            atkSide.cond.reflect = true;
            atkSide.reflectTurns = screenTurns;
        } else if (id == "lightscreen" && !atkSide.cond.lightScreen) {
            atkSide.cond.lightScreen = true;
            atkSide.lightScreenTurns = screenTurns;
        } else if (id == "auroraveil" && !atkSide.cond.auroraVeil &&
                   st.weather == data::Weather::Snow) {
            atkSide.cond.auroraVeil = true;
            atkSide.auroraVeilTurns = screenTurns;
        } else if (id == "tailwind" && !atkSide.cond.tailwind) {
            atkSide.cond.tailwind = true;
            atkSide.tailwindTurns = 4;
            if (attacker.c.ability == "windrider") applySelfBoosts(attacker, 1, 0, 0, 0, 0, 1);
        } else if (id == "raindance")
            setWeather(st, data::Weather::RainDance, attacker.c.heldItem() == "damprock" ? 8 : 5);
        else if (id == "sunnyday")
            setWeather(st, data::Weather::SunnyDay, attacker.c.heldItem() == "heatrock" ? 8 : 5);
        else if (id == "sandstorm")
            setWeather(st, data::Weather::Sandstorm);
        else if (id == "snowscape" || id == "chillyreception")
            setWeather(st, data::Weather::Snow);
        else if (id == "electricterrain")
            setTerrain(st, data::Terrain::Electric);
        else if (id == "psychicterrain")
            setTerrain(st, data::Terrain::Psychic);
        else if (id == "grassyterrain")
            setTerrain(st, data::Terrain::Grassy);
        else if (id == "mistyterrain")
            setTerrain(st, data::Terrain::Misty);
        else if (id == "trickroom")
            st.trickRoomTurns = st.trickRoomTurns > 0 ? 0 : 5;
        // Phazing: Roar/Whirlwind drag the defender out, clearing
        // boosts/volatiles/tox ramp and applying entry hazards via the normal
        // switch path. Both BYPASS a Substitute (Roar is sound, Whirlwind has
        // bypasssub) — only the damaging phazes are sub-blocked. The bot
        // clicked Dragon Dance 7x into a thrice-revealed Roar before the sim
        // modeled phazing at all.
        else if ((id == "roar" || id == "whirlwind") && protectChance < 0.5 &&
                 defender.c.ability != "suctioncups") {
            phazeOut(st, !ours, dex);
        }
        // Haze resets every stat stage on the field (both actives).
        else if (id == "haze") {
            attacker.c.boosts.reset();
            defender.c.boosts.reset();
        }
        // Self-sacrifices: Memento drops the target -2/-2, Healing Wish /
        // Lunar Dance fully heal the next mon in; the user faints.
        if (move->userFaints) {
            if (id == "memento" && inflictionLands) {
                applyForeignBoosts(defender, &attacker, -2, 0, -2, 0, 0);
            } else if (id == "healingwish" || id == "lunardance") {
                atkSide.healingWishPending = true;
            }
            attacker.c.hpPercent = 0;
            return false;
        }
        // Status pivots: Parting Shot / Teleport / Baton Pass / Shed Tail /
        // Chilly Reception leave after their effect. Shed Tail costs half HP.
        if (isPivotMove(id) && !attacker.fainted()) {
            if (id == "shedtail") {
                if (attacker.c.hpPercent <= 50) return false;
                attacker.c.hpPercent -= 50;
            }
            // Parting Shot stays in when it lowered nothing (Clear Body, -6).
            const battle::Boosts& now = defender.c.boosts;
            if (id == "partingshot" && !targetHadHerb &&
                defender.c.ability != "mirrorarmor" && now.atk == targetBefore.atk &&
                now.spa == targetBefore.spa) {
                return false;
            }
            pivotOut(st, ours, id == "batonpass", id == "batonpass" || id == "shedtail", dex,
                     o.pivotTarget);
        }
        return false;
    }

    // Damp: nothing explodes.
    if (move->userFaints && moveId != "finalgambit" &&
        (attacker.c.ability == "damp" || defender.c.ability == "damp")) {
        attacker.lastMove.clear();
        return false;
    }
    if (terrainBlocks(st, attacker, defender, *move, moveId)) return false;
    DamageContext ctx = fieldContext(st);
    ctx.defenderSide = &defSide.cond;
    ctx.defenderSwitchedIn = o.defenderSwitchedIn;  // Stakeout doubling
    // Analytic / Payback / Avalanche: this click is the turn's last action
    // when the defender already moved, or already switched in (its action is
    // spent; Payback / Avalanche additionally require a non-switch target,
    // which the calc checks against defenderSwitchedIn).
    ctx.movesLast = !o.movesFirst || o.defenderSwitchedIn;
    ctx.attackerFallen = fallenCount(atkSide);  // Supreme Overlord
    // Screen-breakers (Brick Break / Psychic Fangs / Raging Bull) remove the
    // target side's screens BEFORE the damage is dealt (server onTryHit),
    // whenever the move can hit at all (a Ghost blanks Brick Break).
    if ((moveId == "brickbreak" || moveId == "psychicfangs" || moveId == "ragingbull") &&
        (dice.sampled() ? true : actChance >= 0.5) && !dice.forcedBlocked &&
        battle::calc::estimateDamage(attacker.c, defender.c, *move, dex, ctx).maxDamage > 0) {
        defSide.cond.reflect = defSide.cond.lightScreen = defSide.cond.auroraVeil = false;
        defSide.reflectTurns = defSide.lightScreenTurns = defSide.auroraVeilTurns = 0;
    }
    // Beat Up: one hit per healthy party member at floor(baseAtk / 10) + 5
    // each, all with the USER's Attack — priced as a single hit of the
    // summed power (the dex data lists it at 0).
    data::MoveData beatUp;
    if (moveId == "beatup") {
        beatUp = *move;
        int power = 0;
        for (const auto& ally : atkSide.mons) {
            if (ally.fainted() || ally.c.status != data::Status::None) continue;
            if (const data::Species* sp = dex.species(ally.c.species)) {
                power += sp->baseStats.atk / 10 + 5;
            }
        }
        beatUp.basePower = std::max(1, power);
        move = &beatUp;
    }
    const DamageEstimate est =
        battle::calc::estimateDamage(attacker.c, defender.c, *move, dex, ctx);
    const data::Type moveType = battle::calc::effectiveMoveType(
        *move, attacker.c,
        battle::calc::weatherNegated(attacker.c, defender.c) ? data::Weather::None : st.weather);
    // Absorb-ability payoffs: the calc already zeroes the damage; the
    // holder's heal / boost was priced at nothing. Fires whenever the click
    // executes into the immunity (act chance, Protect); a miss is not rolled
    // - the immunity is checked before accuracy on the server.
    if (est.maxDamage <= 0 && !defender.fainted()) {
        const bool executes = dice.sampled() ? !(protectChance > 0 && dice.chance(protectChance))
                                             : (dice.forceAct || actChance >= 0.5) &&
                                                   protectChance < 0.5 && !dice.forcedBlocked;
        if (executes) {
            absorbPayoff(defender, *move, moveType);
        }
    }
    // Fixed-by-callback damage the calc lists at 0: Endeavor (target's raw
    // HP down to the user's; fails when the user is not lower), Counter /
    // Mirror Coat / Metal Burst (2x / 1.5x the last hit taken THIS turn from
    // a physical / special / any move — the user must move after it, which
    // their -5 priority arranges; nothing to return = the move fails).
    double callbackPercent = -1;  // >= 0: exact damage in % of the target's max HP
    if (moveId == "endeavor" || moveId == "counter" || moveId == "mirrorcoat" ||
        moveId == "metalburst") {
        // Base power 0: the calc's maxDamage is 0 for these whatever the
        // target — only the type chart (Ghost vs Endeavor / Counter, Dark
        // vs Mirror Coat) can blank them.
        const bool typeImmune = dex.effectiveness(move->type, effectiveTypes(defender.c)) == 0.0 ||
                                (defender.c.ability == "wonderguard" && moveId != "metalburst");
        const double toDefPct = defender.c.stats.hp > 0 ? 100.0 / defender.c.stats.hp
                                                        : 0.0;  // raw HP -> % of the defender's max
        if (moveId == "endeavor") {
            const int uRaw = attacker.c.hpPercent * attacker.c.stats.hp / 100;
            const int tRaw = defender.c.hpPercent * defender.c.stats.hp / 100;
            callbackPercent = !typeImmune && tRaw > uRaw ? (tRaw - uRaw) * toDefPct : 0.0;
        } else if (moveId == "counter" || moveId == "mirrorcoat" || moveId == "metalburst") {
            const bool matches = moveId == "metalburst" ||
                                 (moveId == "counter" && attacker.lastHitPhysical) ||
                                 (moveId == "mirrorcoat" && !attacker.lastHitPhysical);
            const double mult = moveId == "metalburst" ? 1.5 : 2.0;
            const double tookRaw = attacker.lastHitPercent * attacker.c.stats.hp / 100.0;
            callbackPercent = !typeImmune && matches && attacker.lastHitPercent > 0 && !o.movesFirst
                                  ? tookRaw * mult * toDefPct
                                  : 0.0;
        }
    }
    // Weather-dependent accuracy (Thunder/Hurricane in rain, Blizzard in
    // snow), suppressed when an Air Lock / Cloud Nine active negates weather;
    // the attacker's own accuracy modifiers (Hustle, Compound Eyes ...) count.
    const data::Weather effWeather =
        battle::calc::weatherNegated(attacker.c, defender.c) ? data::Weather::None : st.weather;
    const double acc = battle::calc::moveAccuracy(*move, effWeather, attacker.c, defender.c);
    // `hit` is the sampled connect verdict (accuracy roll, then Protect roll);
    // EV mode keeps it true and smears the probabilities into `dealt` instead.
    bool hit = true;
    double dealt;
    const int hits = std::max(1, static_cast<int>(std::lround(move->expectedHits)));
    const double critP =
        est.maxDamage > 0 ? battle::calc::critChance(attacker.c, defender.c, *move) : 0.0;
    if (dice.forced()) {
        // The 1v1 solver decided this branch's dice: exact damage, no
        // accuracy/act/confusion/Protect scaling (those are its branches).
        dealt = *dice.forcedDamage;
    } else if (dice.sampled()) {
        hit = dice.chance(acc);
        if (hit && protectChance > 0 && dice.chance(protectChance)) hit = false;
        dealt = hit ? dice.uniform(est.minPercent, est.maxPercent) : 0.0;
        // Every hit rolls its own crit; a crit keeps the damage roll.
        int crits = 0;
        for (int i = 0; hit && critP > 0 && i < hits; ++i) crits += dice.chance(critP);
        if (crits > 0) {
            ctx.crit = true;
            const DamageEstimate critEst =
                battle::calc::estimateDamage(attacker.c, defender.c, *move, dex, ctx);
            ctx.crit = false;
            const double span = est.maxPercent - est.minPercent;
            const double roll = span > 0 ? (dealt - est.minPercent) / span : 0.5;
            const double critDealt =
                critEst.minPercent + roll * (critEst.maxPercent - critEst.minPercent);
            dealt += (critDealt - dealt) * crits / hits;
        }
    } else {
        dealt = est.expected() * acc;
        dealt *= actChance;                    // slp/frz/par: the move may not happen
        if (attacker.confused) dealt *= 0.67;  // the self-hit chance above
        // Protect: a fresh Protect blanks the hit outright; a consecutive one
        // only succeeds 1/3 of the time, so EV-scale instead of skipping.
        if (protectChance > 0) dealt *= 1.0 - protectChance;
        // High-crit moves only: 1/24 would move the expectation by 2%.
        if (critP >= 0.125) dealt *= 1.0 + 0.5 * critP;
        // The smeared roll leaves the target's HP uncertain by half the span:
        // the chance-free solver reads this before calling a KO exact.
        if (dealt > 0 && est.maxPercent > est.minPercent) {
            defender.hpUncertainty += (est.maxPercent - est.minPercent) / 2.0;
        }
    }
    if (callbackPercent >= 0 && !dice.forced()) {
        // Exact by construction: the roll span is 0 (no hpUncertainty).
        dealt = hit ? callbackPercent : 0.0;
        if (!dice.sampled()) dealt *= acc * actChance * (1.0 - protectChance);
    }
    // Fickle Beam: 30% of clicks fire at double power. Sampled: rolled; EV:
    // 1.3x with the widened roll band feeding hpUncertainty; forced: the
    // solver never calls it exact (checkClick).
    if (moveId == "ficklebeam" && dealt > 0 && !dice.forced()) {
        if (dice.sampled()) {
            if (dice.chance(0.3)) dealt *= 2.0;
        } else {
            dealt *= 1.3;
            defender.hpUncertainty += 0.35 * est.expected();
        }
    }
    // Final Gambit deals the user's current HP (raw) and faints it.
    if (moveId == "finalgambit" && hit) {
        dealt = attacker.c.hpPercent * static_cast<double>(attacker.c.stats.hp) /
                std::max(1, defender.c.stats.hp);
    }
    // An intact Ice Face takes a physical hit for no damage; it still counts
    // as a hit (forced mode cannot tell it from a miss: call it the hit).
    const bool intoFace = data::startsWith(defender.c.species.str(), "Eiscue") &&
                          !defender.c.disguiseBusted && est.maxDamage <= 0 &&
                          move->category == data::MoveCategory::Physical &&
                          defender.c.ability == "iceface" &&
                          dex.effectiveness(moveType, effectiveTypes(defender.c)) > 0;
    // High Jump Kick class: a miss (or a Protect) crashes the user for half
    // its max HP — sampled when the dice are, smeared otherwise.
    // Into an immune target (a Ghost) the move FAILS, so the crash is certain.
    if (move->hasCrashDamage) {
        const double crashP = est.maxDamage <= 0 && !intoFace ? 1.0
                              : dice.sampled()   ? (hit ? 0.0 : 1.0)
                              : dice.forced()    ? (dealt > 0 || intoFace ? 0.0 : 1.0)
                                                 : (1.0 - acc * (1.0 - protectChance));
        if (crashP > 0 && attacker.c.ability != "magicguard") {
            attacker.c.hpPercent = std::max(
                0, attacker.c.hpPercent - static_cast<int>(std::lround(50 * crashP * actChance)));
        }
    }
    if (moveType == data::Type::Electric) attacker.c.charged = false;
    // Substitute takes the WHOLE hit (S2/M8): damage into it is capped at
    // the sub's remaining HP, nothing overflows to real HP, and it breaks at
    // 0. Sound / bypasssub moves and Infiltrator go straight through.
    const bool hadSub = defender.substitute;
    const bool bypassesSub =
        move->isSound || move->bypassSub || attacker.c.ability == "infiltrator";
    // The rest of a multi-hit move goes on into the mon once the sub is gone.
    double pastSub = 0;
    const bool landed = dealt > 0;
    // `subHit`: this click resolved into the sub — real HP, items, contact
    // punishment, secondaries and Knock Off all stay untouched below.
    if (hadSub && !bypassesSub && hits > 1 && dealt > 0) {
        const double perHit = dealt / hits;
        const int breaking = static_cast<int>(std::ceil(defender.subHp() / perHit));
        pastSub = perHit * std::max(0, hits - breaking);
        dealt -= pastSub;
    }
    const bool subHit = hadSub && !bypassesSub && pastSub <= 0;
    const bool intoSub = hadSub && !bypassesSub;
    int subDealt = 0;
    rampage(dealt > 0);
    // Cramorant comes up from Surf with something in its beak.
    if (moveId == "surf" && attacker.c.ability == "gulpmissile" && dealt > 0) {
        attacker.gulp = attacker.c.hpPercent <= 50 ? 2 : 1;
    }
    if (intoSub) {
        if (dealt > 0) {
            const int subDmg = std::min(defender.subHp(), static_cast<int>(dealt + 1e-9));
            subDealt = subDmg;
            defender.subHpLeft = defender.subHp() - subDmg;
            if (defender.subHpLeft <= 0) {
                defender.substitute = false;
                defender.subHpLeft = 0;
            }
            // A hit the Substitute took still pops an Air Balloon (server:
            // onAfterSubDamage).
            if (defender.c.heldItem() == "airballoon") consumeItem(defender);
        }
        dealt = pastSub;
    }
    // Damage is floored to whole percent: the bounds the solvers reason with
    // (minPercent >= hp is a guaranteed KO) then agree with what the sim
    // actually does — truncating the REMAINDER instead finished off targets
    // the bounds said would survive.
    const int preHp = defender.c.hpPercent;
    // (+1e-9: a product like 0.9 * 30 sits a hair below the integer it means;
    // floor must not turn 27 into 26.)
    const int dmg = static_cast<int>(dealt + 1e-9);
    defender.c.hpPercent = std::max(0, defender.c.hpPercent - dmg);
    // Damage actually DEALT (the server clips to the target's remaining HP):
    // what recoil, drain and Knock Off's removal read. A 90% Brave Bird into
    // a 10% target costs 10% x 1/3, not 30%.
    const int dealtHp = std::min(dmg, preHp);
    const bool connected =
        dice.sampled() ? hit : (dice.forced() ? landed || intoFace : acc > 0);
    const data::ItemId hitItem = defender.c.heldItem();  // Knock Off still touches the Helmet
    if (dmg > 0) {
        ++defender.c.timesAttacked;     // Rage Fist (a Substitute taking it: dmg 0)
        defender.lastHitPercent = dmg;  // Counter / Mirror Coat this turn
        defender.lastHitPhysical = move->category == data::MoveCategory::Physical;
    }
    // First real hit busts Mimikyu's Disguise: later sim turns deal full
    // damage. Eiscue's Ice Face breaks on the first PHYSICAL hit that
    // connects — which the calc prices at zero, so it cannot key on dmg —
    // and special hits leave it intact.
    bool faceBroke = false;  // a hit for no damage that still counts as a hit
    if (data::startsWith(defender.c.species.str(), "Eiscue")) {
        if (connected && move->category == data::MoveCategory::Physical) {
            faceBroke = intoFace && !hadSub;
            if (!subHit) defender.c.disguiseBusted = true;
        }
    } else if (dmg > 0) {
        defender.c.disguiseBusted = true;
    }
    // Items that react to being hit: a Focus Sash that just held at 1 HP is
    // gone, an Air Balloon pops, a Weakness Policy fires on a super-effective
    // hit, a Sitrus Berry restores 25% below half. None of it through a sub
    // (dmg is 0 when the sub took the hit).
    if (dmg > 0 && connected) {
        // Focus Sash: a hit that would have KO'd from full leaves 1 HP and
        // consumes the sash. The calc already caps the roll; here the EV
        // smear reads "the max roll KOs" as the sash having been needed.
        if (defender.c.heldItem() == "focussash" && preHp >= 100 &&
            (dice.sampled() || dice.forced() ? dmg >= 99 : est.maxPercent >= 99.0)) {
            defender.c.hpPercent = std::max(1, defender.c.hpPercent);
            consumeItem(defender);
        }
        if (defender.c.heldItem() == "airballoon") consumeItem(defender);
        if (defender.c.heldItem() == "weaknesspolicy" && est.effectivenessSteps > 0 &&
            !defender.fainted()) {
            applySelfBoosts(defender, 2, 0, 2, 0, 0, defender.c.ability == "contrary" ? -1 : 1);
            consumeItem(defender);
        }
        // Knock Off removes what it can (when it actually dealt damage).
        if (moveId == "knockoff" && dealtHp > 0 && !defender.c.itemGone &&
            !battle::calc::itemUnremovable(defender.c)) {
            removeItem(defender);
        }
        // Bug Bite eats the berry before its holder can.
        if ((moveId == "bugbite" || moveId == "pluck") && !attacker.fainted() &&
            data::isBerryItem(defender.c.heldItem()) &&
            !battle::calc::itemUnremovable(defender.c)) {
            const data::ItemId berry = defender.c.heldItem();
            removeItem(defender);
            if (berry == "sitrusberry") healPercent(attacker, 25);
            if (berry == "lumberry" || (berry == "chestoberry" &&
                                        attacker.c.status == data::Status::Slp)) {
                attacker.c.status = data::Status::None;
                attacker.sleepTurns = attacker.toxCounter = 0;
            }
        }
        if (moveId == "saltcure") defender.saltCure = true;
        // Throat Chop: 2 turns of no sound moves for the target.
        if (moveId == "throatchop" && attacker.c.ability != "sheerforce") {
            defender.throatChopTurns = 2;
        }
        // Partial trapping (Fire Spin class): 5-6 turns of 1/8 chip (Binding
        // Band 1/6) and no switching while the trapper stays in.
        if (move->partialTrap && !defender.fainted() && defender.partialTrapTurns == 0) {
            defender.partialTrapTurns = dice.range(5, 6, 5);
            defender.partialTrapDivisor = attacker.c.heldItem() == "bindingband" ? 6 : 8;
            defender.partialTrapBy = static_cast<int>(atkSide.active);
        }
        // Spirit Shackle holds without the chip, until its user leaves.
        if (moveId == "spiritshackle" && !defender.fainted() && defender.partialTrapTurns == 0 &&
            attacker.c.ability != "sheerforce" && defender.c.ability != "shielddust" &&
            defender.c.heldItem() != "covertcloak") {
            defender.partialTrapTurns = 99;
            defender.partialTrapDivisor = 0;
            defender.partialTrapBy = static_cast<int>(atkSide.active);
        }
    }
    if (faceBroke && moveId == "knockoff" && !defender.c.itemGone &&
        !battle::calc::itemUnremovable(defender.c)) {
        removeItem(defender);
    }
    // On-hit boosts of the DEFENDER's ability (deterministic, every mode):
    // Justified +1 Atk on a Dark hit, Stamina +1 Def, Weak Armor -1 Def /
    // +2 Spe on a physical hit, Thermal Exchange +1 Atk on Fire, Water
    // Compaction +2 Def on Water, Rattled +1 Spe on Bug / Dark / Ghost,
    // Berserk +1 SpA / Anger Shell +1 Atk,SpA,Spe -1 Def,SpD when the hit
    // crosses 50%. (dmg is 0 when a Substitute took the hit.)
    if (dmg > 0 && connected) {
        hitReactions(st, ours, *move, hits, o, dice, dex);
        if (defender.c.ability == "seedsower") setTerrain(st, data::Terrain::Grassy);  // KO'd too
    }
    if (dmg > 0 && connected && !defender.fainted()) {
        const data::AbilityId da = defender.c.ability;
        const data::Type mt = moveType;
        const bool physicalHit = move->category == data::MoveCategory::Physical;
        if (da == "justified" && mt == data::Type::Dark) {
            applySelfBoosts(defender, 1, 0, 0, 0, 0, 1);
        } else if (da == "stamina") {
            applySelfBoosts(defender, 0, hits, 0, 0, 0, 1);
        } else if (da == "weakarmor" && physicalHit) {
            applySelfBoosts(defender, 0, -hits, 0, 0, 2 * hits, 1);
        } else if (da == "thermalexchange" && mt == data::Type::Fire) {
            applySelfBoosts(defender, 1, 0, 0, 0, 0, 1);
        } else if (da == "watercompaction" && mt == data::Type::Water) {
            applySelfBoosts(defender, 0, 2, 0, 0, 0, 1);
        } else if (da == "rattled" &&
                   (mt == data::Type::Bug || mt == data::Type::Dark || mt == data::Type::Ghost)) {
            applySelfBoosts(defender, 0, 0, 0, 0, 1, 1);
        } else if ((da == "berserk" || da == "angershell") && preHp > 50 &&
                   defender.c.hpPercent <= 50) {
            if (da == "berserk") {
                applySelfBoosts(defender, 0, 0, 1, 0, 0, 1);
            } else {
                applySelfBoosts(defender, 1, -1, 1, -1, 1, 1);
            }
        }
    }
    if (dmg > 0 && connected) checkBerry(defender, attacker);
    // Psychic Noise: 2 turns of Heal Block ride the hit (sound: through a
    // sub; Sheer Force deletes it like any secondary).
    if (moveId == "psychicnoise" && connected && est.maxDamage > 0 && !defender.fainted() &&
        attacker.c.ability != "sheerforce" && defender.c.ability != "shielddust" &&
        defender.c.ability != "aromaveil" && defender.c.heldItem() != "covertcloak") {
        defender.healBlockTurns = 2;
    }
    // A Fire-type hit (or a Scald-class thawsTarget move) thaws a frozen
    // target; a Substitute taking the hit doesn't.
    if (defender.c.status == data::Status::Frz && connected && est.maxDamage > 0 &&
        (!hadSub || bypassesSub) && (move->thawsTarget || move->type == data::Type::Fire)) {
        defender.c.status = data::Status::None;
    }

    // Recoil/drain are fractions of damage dealt in real HP; convert across HP pools.
    const double hpRatio = defender.c.stats.hp > 0 && attacker.c.stats.hp > 0
                               ? static_cast<double>(defender.c.stats.hp) / attacker.c.stats.hp
                               : 1.0;
    const int tookHp = dealtHp + subDealt;  // a Substitute's HP counts
    const bool magicGuard = attacker.c.ability == "magicguard";
    if (move->recoilFraction > 0 && !magicGuard && attacker.c.ability != "rockhead") {
        attacker.c.hpPercent = std::max(
            0, attacker.c.hpPercent - static_cast<int>(tookHp * move->recoilFraction * hpRatio));
    }
    if (move->drainFraction > 0) {
        const int drained = static_cast<int>(tookHp * move->drainFraction * hpRatio);
        if (defender.c.ability != "liquidooze") {
            healPercent(attacker, drained);
        } else if (!magicGuard) {
            attacker.c.hpPercent = std::max(0, attacker.c.hpPercent - drained);
        }
    }
    // Connect-gated chip (Life Orb, contact punishment) is EV-scaled by the
    // same accuracy/Protect fraction as the damage it accompanies — a 70%
    // move pays 70% of the expected helmet chip, matching sampled mode. In
    // forced mode the branch's dice already decided connect.
    const bool forcedHit = dice.forced() && (*dice.forcedDamage > 0 || faceBroke);
    const double evConnect = dice.forced()    ? (forcedHit ? 1.0 : 0.0)
                             : dice.sampled() ? 1.0
                                              : acc * (1.0 - protectChance);
    const bool sheerForced = attacker.c.ability == "sheerforce" && move->hasSecondaries;
    // Life Orb chips the attacker 10% max HP whenever the move connects
    // (not under Magic Guard, and not on a Sheer Force-boosted move).
    if (attacker.c.heldItem() == "lifeorb" && (est.expected() > 0 || faceBroke) && !magicGuard && !sheerForced &&
        (dice.sampled() ? hit : evConnect > 0)) {
        attacker.c.hpPercent =
            std::max(0, attacker.c.hpPercent - static_cast<int>(10 * actChance * evConnect));
    }
    // Contact punishment (Rocky Helmet 1/6, Rough Skin / Iron Barbs 1/8);
    // a sampled miss makes no contact, Magic Guard takes none, and a hit the
    // Substitute took made contact with the sub, not the holder (M8).
    if (move->makesContact && !attacker.fainted() && !magicGuard && !subHit &&
        (dice.sampled() ? hit : evConnect > 0)) {
        const double touches = hits * actChance * evConnect;
        if (hitItem == "rockyhelmet") {
            attacker.c.hpPercent =
                std::max(0, attacker.c.hpPercent - static_cast<int>(16 * touches));
        }
        if (defender.c.ability == "roughskin" || defender.c.ability == "ironbarbs") {
            attacker.c.hpPercent =
                std::max(0, attacker.c.hpPercent - static_cast<int>(12 * touches));
        }
    }
    // Magician: an empty-handed user takes the target's item.
    if (dmg > 0 && connected && attacker.c.ability == "magician" && !attacker.fainted() &&
        attacker.c.itemGone && !isPivotMove(moveId) && !defender.c.heldItem().empty() &&
        !battle::calc::itemUnremovable(defender.c)) {
        attacker.c.item = defender.c.item;
        attacker.c.itemGone = false;
        attacker.choiceLock.clear();
        removeItem(defender);
    }
    // Secondary effects: Sheer Force deletes them, Shield Dust / Covert Cloak
    // block them on the target, Serene Grace doubles their odds. A move the
    // target is outright immune to (Nuzzle into a Ground type) has none.
    const double graceMul = attacker.c.ability == "serenegrace" ? 2.0 : 1.0;
    const bool secondariesBlocked = sheerForced || defender.c.ability == "shielddust" ||
                                    defender.c.heldItem() == "covertcloak" || est.maxDamage <= 0;
    if (!secondariesBlocked && connected) {
        const auto procs = [&](double p) {
            if (p <= 0) return false;
            // EV mode: the secondary rides the hit, so its accuracy and
            // the Protect fraction scale it too (a 100% secondary on a
            // 90%-accurate move procs at 0.9; forced mode's evConnect is
            // the solver's own hit verdict).
            return dice.sampled() ? hit && dice.chance(std::min(1.0, p * graceMul))
                                  : std::min(1.0, p * graceMul) * actChance * evConnect >= 0.5;
        };
        if (move->secondaryStatus != data::Status::None && !hadSub &&
            procs(move->secondaryChance)) {
            inflictStatus(defender, move->secondaryStatus, *move, attacker, st, dice.rng, dex);
        }
        // Random-status pool (Dire Claw 50% psn/par/slp, Tri Attack 20%
        // brn/par/frz): sampled mode rolls the proc then draws one status;
        // EV mode gates each option at its own share (never >= 0.5).
        if (!move->secondaryStatusPool.empty() && !hadSub) {
            const size_t n = move->secondaryStatusPool.size();
            if (dice.sampled()) {
                if (procs(move->secondaryChance)) {
                    const size_t pick = dice.index(n);
                    inflictStatus(defender, move->secondaryStatusPool[pick], *move, attacker, st,
                                  dice.rng, dex);
                }
            } else if (procs(move->secondaryChance / static_cast<double>(n))) {
                inflictStatus(defender, move->secondaryStatusPool[0], *move, attacker, st, dice.rng,
                              dex);
            }
        }
        // Confusion secondary (Hurricane 30%, Dynamic Punch 100%, Water
        // Pulse 20%): Own Tempo / Oblivious are immune; an already-confused
        // target stays as it is.
        if (move->confusionChance > 0 && !defender.fainted() && !hadSub && !defender.confused &&
            defender.c.ability != "owntempo" && defender.c.ability != "oblivious" &&
            procs(move->confusionChance)) {
            defender.confused = true;
            // Server: 2-5 turns; EV / solver: the 3-turn mean.
            defender.confusedTurns = dice.range(2, 5, 3);
        }
        if (moveId == "alluringvoice" && defender.statsRaisedThisTurn && !defender.fainted() &&
            !hadSub && !defender.confused && defender.c.ability != "owntempo" && procs(1.0)) {
            defender.confused = true;
            defender.confusedTurns = dice.range(2, 5, 3);
        }
        if (moveId == "burningjealousy" && defender.statsRaisedThisTurn && !hadSub && procs(1.0)) {
            inflictStatus(defender, data::Status::Brn, *move, attacker, st, dice.rng, dex);
        }
        if (moveId == "sparklingaria" && defender.c.status == data::Status::Brn && procs(1.0)) {
            defender.c.status = data::Status::None;
        }
        // Flinch: only a faster attacker can cancel the target's click.
        if (o.movesFirst && move->flinchChance > 0 && !defender.fainted() && !hadSub &&
            defender.c.ability != "innerfocus" && procs(move->flinchChance)) {
            defender.flinched = true;
        }
        if (move->targetDropChance > 0 && !defender.fainted() && !hadSub &&
            procs(move->targetDropChance)) {
            applyForeignBoosts(defender, &attacker, move->secondaryTargetAtk,
                               move->secondaryTargetDef, move->secondaryTargetSpa,
                               move->secondaryTargetSpd, move->secondaryTargetSpe);
        }
    }
    // Phazing hits: Dragon Tail / Circle Throw drag the survivor out (blocked
    // by a Substitute, even one this hit just broke); Clear Smog resets the
    // target's boosts. Both are gated like other boolean effects.
    if (!defender.fainted() && est.maxDamage > 0 &&
        (dice.sampled() ? hit : actChance >= 0.5 && protectChance < 0.5)) {
        if ((moveId == "dragontail" || moveId == "circlethrow") && !hadSub &&
            !defender.substitute && defender.c.ability != "suctioncups") {
            phazeOut(st, !ours, dex);
        } else if (moveId == "clearsmog" && !hadSub) {
            defender.c.boosts.reset();
        }
    }
    // Ice Spinner clears the terrain; Ceaseless Edge lays Spikes and Stone
    // Axe Stealth Rock on the target's side — all on a connected hit
    // (onAfterHit; a Substitute taking the hit still counts on the server).
    if (connected && est.maxDamage > 0) {
        if (moveId == "icespinner") {
            st.terrain = data::Terrain::None;
            st.terrainTurns = 0;
        } else if (moveId == "ceaselessedge") {
            defSide.cond.spikes = std::min(defSide.cond.spikes + 1, 3);
        } else if (moveId == "stoneaxe") {
            defSide.cond.stealthRock = true;
        }
    }
    // Rapid Spin / Mortal Spin clear the user's own hazards (and Mortal Spin
    // poisons) when they connect; Mortal Spin's poison rides the hit.
    if ((moveId == "rapidspin" || moveId == "mortalspin") && connected && est.maxDamage > 0) {
        atkSide.cond.stealthRock = false;
        atkSide.cond.spikes = atkSide.cond.toxicSpikes = 0;
        atkSide.cond.stickyWeb = false;
        attacker.leechSeed = false;
        if (moveId == "mortalspin" && !hadSub) {
            inflictStatus(defender, data::Status::Psn, *move, attacker, st, dice.rng, dex);
        }
    }
    // Self stat changes of damaging moves (Leaf Storm -2 SpA, Superpower
    // -1 Atk/-1 Def, Rapid Spin +1 Spe ...), inverted into free setup by
    // Contrary above. They ride the HIT: a miss, a Protect or an immune
    // target grants none (audit S11/M7 — Draco Meteor into Protect dropped
    // the user anyway). Sheer Force deletes a move's `self` effect along
    // with its secondaries (server: sheerforce onModifyMove), which covers
    // the folded self-boost secondaries (Power-Up Punch, Rapid Spin). Gated
    // on the act chance too: a mostly-immobilized attacker mostly doesn't
    // get them.
    const bool selfEffectsLand = !attacker.fainted() && actChance >= 0.5 &&
                                 (dice.sampled() ? hit : evConnect > 0) &&
                                 (est.maxDamage > 0 || faceBroke) && !sheerForced;
    // A chance-gated self boost (Fiery Dance 50%, Meteor Mash 20%, Diamond
    // Storm 50%) rolls in sampled mode and takes the >= 0.5 EV gate
    // otherwise (Serene Grace doubles it like any secondary).
    const bool selfBoostLands =
        selfEffectsLand &&
        (move->selfBoostChance <= 0 ||
         (dice.sampled() ? dice.chance(std::min(1.0, move->selfBoostChance * graceMul))
                         : std::min(1.0, move->selfBoostChance * graceMul) >= 0.5));
    if (selfBoostLands &&
        (move->selfBoostAtk != 0 || move->selfBoostSpa != 0 || move->selfBoostDef != 0 ||
         move->selfBoostSpd != 0 || move->selfBoostSpe != 0)) {
        applySelfBoosts(attacker, move->selfBoostAtk, move->selfBoostDef, move->selfBoostSpa,
                        move->selfBoostSpd, move->selfBoostSpe, selfBoostDir);
    }
    if (selfEffectsLand && moveId == "glaiverush") attacker.c.glaiveRush = true;
    // Double Shock burns out the user's Electric type until it leaves.
    if (selfEffectsLand && moveId == "doubleshock" && attacker.c.teraType == data::Type::None) {
        if (attacker.baseTypes.empty()) attacker.baseTypes = attacker.c.types;
        attacker.c.types.erase(data::Type::Electric);
    }
    if (selfEffectsLand && moveId == "relicsong") {
        if (attacker.c.species == "Meloetta") {
            changeForme(attacker.c, "Meloetta-Pirouette", dex);
        } else if (attacker.c.species == "Meloetta-Pirouette") {
            changeForme(attacker.c, "Meloetta", dex);
        }
    }
    // Throat Spray: after a sound move that HIT (Sheer Force negates it).
    if (move->isSound && attacker.c.heldItem() == "throatspray" && selfEffectsLand) {
        applySelfBoosts(attacker, 0, 0, 1, 0, 0, selfBoostDir);
        consumeItem(attacker);
    }
    // Explosion class: the user faints (before any KO-triggered snowball).
    if (move->userFaints) {
        attacker.c.hpPercent = 0;
        if (!defender.fainted() && defender.c.ability == "soulheart") {
            defender.c.boosts.spa = clampStage(defender.c.boosts.spa + 1);
        }
        return defender.fainted();
    }
    if (move->needsRecharge && connected) attacker.mustRecharge = true;
    if (defender.fainted() && defender.destinyBond && dmg > 0 && !attacker.fainted()) {
        attacker.c.hpPercent = 0;
        return true;
    }
    // KO-triggered snowball abilities: Moxie / Chilling Neigh +1 Atk, Grim
    // Neigh +1 SpA, Beast Boost +1 to the best raw stat (4 of 10 audited
    // losses were snowballs the sim priced at zero).
    if (defender.fainted() && !attacker.fainted()) {
        const data::AbilityId ab = attacker.c.ability;
        auto& b = attacker.c.boosts;
        if (ab == "moxie" || ab == "chillingneigh" || ab == "asoneglastrier") {
            b.atk = clampStage(b.atk + 1);
        } else if (ab == "grimneigh" || ab == "asonespectrier" || ab == "soulheart") {
            b.spa = clampStage(b.spa + 1);
        } else if (ab == "battlebond" && !attacker.bondTriggered) {
            attacker.bondTriggered = true;  // once per battle
            b.atk = clampStage(b.atk + 1);
            b.spa = clampStage(b.spa + 1);
            b.spe = clampStage(b.spe + 1);
        } else if (ab == "beastboost") {
            const auto& stt = attacker.c.stats;
            int* best = &b.atk;
            int bestStat = stt.atk;
            if (stt.def > bestStat) {
                bestStat = stt.def;
                best = &b.def;
            }
            if (stt.spa > bestStat) {
                bestStat = stt.spa;
                best = &b.spa;
            }
            if (stt.spd > bestStat) {
                bestStat = stt.spd;
                best = &b.spd;
            }
            if (stt.spe > bestStat) {
                bestStat = stt.spe;
                best = &b.spe;
            }
            *best = clampStage(*best + 1);
        }
    }
    // Soul-Heart on the DEFENDER: the attacker fainting to its own recoil /
    // helmet chip is a faint too (+1 SpA on any faint on the field).
    if (attacker.fainted() && !defender.fainted() && defender.c.ability == "soulheart") {
        defender.c.boosts.spa = clampStage(defender.c.boosts.spa + 1);
    }
    const bool ko = defender.fainted();
    // Damaging pivots leave after a connected hit (a Volt Switch into a
    // Ground type stays in).
    if (isPivotMove(moveId) && connected && (est.maxDamage > 0 || faceBroke) &&
        !attacker.fainted()) {
        pivotOut(st, ours, false, false, dex, o.pivotTarget);
    }
    return ko;
}

// --- entry / exit -----------------------------------------------------------------

// Trace: `m` takes the ability of the mon in front of it until it leaves the
// field. A no-op for anything else, and when there is nothing to copy (an
// unknown ability, or one the server marks notrace).
void traceAbility(SimMon& m, const SimMon& foe, const data::Dex& dex) {
    if (m.c.ability != "trace" || m.fainted() || foe.fainted() || foe.c.ability.empty()) return;
    const data::AbilityData* ad = dex.ability(foe.c.ability);
    if (!ad || ad->noTrace) return;
    m.baseAbility = m.c.ability;
    m.c.ability = foe.c.ability;
}

// Everything that greets a mon on entry, in server order: hazards first,
// then item/ability triggers (Booster Energy, Imposter transform, Intimidate,
// weather and terrain setters, Download, Screen Cleaner) — so hazard chip and
// Toxic Spikes grounding read the mon's OWN typing, not a copied one. Shared
// by applySwitch and replaceFainted so post-KO replacements pay hazards too.
void entryEffects(SimState& st, bool ours, const data::Dex& dex) {
    SimSide& side = st.side(ours);
    SimSide& otherSide = st.other(ours);
    SimMon& m = side.mons[side.active];
    m.turnsOnField = 0;
    m.truantNext = false;  // a fresh switch-in acts on its first turn
    if (m.c.species == "Terapagos" && m.c.ability == "terashift") {
        changeForme(m.c, "Terapagos-Terastal", dex);
    }
    if (side.shedTailPending) {
        m.substitute = true;
        m.subHpLeft = 25;
        side.shedTailPending = false;
    }
    if (side.healingWishPending && (m.c.hpPercent < 100 || m.c.status != data::Status::None)) {
        m.c.hpPercent = 100;
        m.hpUncertainty = 0;
        m.c.status = data::Status::None;
        m.sleepTurns = 0;
        side.healingWishPending = false;
    }
    if (side.cond.stealthRock) {
        m.c.hpPercent = std::max(0, m.c.hpPercent - static_cast<int>(stealthRockDamage(m, dex)));
    }
    if (m.c.heldItem() != "heavydutyboots" && m.c.ability != "magicguard" && isGrounded(m) &&
        side.cond.spikes > 0) {
        m.c.hpPercent = std::max(0, m.c.hpPercent - spikesDamage(side.cond.spikes));
    }
    // Sticky Web: grounded switch-ins arrive at -1 Spe (not damage, so Magic
    // Guard doesn't help; Boots do). Defiant / Contrary / Clear Body react.
    if (side.cond.stickyWeb && isGrounded(m) && m.c.heldItem() != "heavydutyboots") {
        applyForeignBoosts(m, nullptr, 0, 0, 0, 0, -1);
    }
    // Toxic Spikes: a grounded Poison-type absorbs the layers; other grounded
    // non-Steel mons without Boots are poisoned (badly at 2 layers).
    if (side.cond.toxicSpikes > 0 && isGrounded(m)) {
        const data::TypeList types = effectiveTypes(m.c);
        if (hasType(types, data::Type::Poison)) {
            side.cond.toxicSpikes = 0;
        } else if (!hasType(types, data::Type::Steel) && m.c.heldItem() != "heavydutyboots" &&
                   m.c.status == data::Status::None) {
            static const data::MoveData kNoMove;
            inflictStatus(m, side.cond.toxicSpikes >= 2 ? data::Status::Tox : data::Status::Psn,
                          kNoMove, m, st, nullptr, dex);
        }
    }
    if (m.fainted()) return;  // hazards can finish the switch-in
    checkBerry(m, otherSide.mons[otherSide.active]);
    // Booster Energy: consumed on entry; the Protosynthesis / Quark Drive
    // boost then rides boosterActivated (the calc reads either). NOT consumed
    // while the ability's own sun / Electric Terrain is up (server: the
    // weather activates the ability first, the item only fires without it).
    if (m.c.heldItem() == "boosterenergy" &&
        (m.c.ability.empty() || m.c.ability == "protosynthesis" || m.c.ability == "quarkdrive") &&
        !(m.c.ability == "protosynthesis" && st.weather == data::Weather::SunnyDay) &&
        !(m.c.ability == "quarkdrive" && st.terrain == data::Terrain::Electric)) {
        m.c.boosterActivated = true;
        consumeItem(m);
    }
    // Impostor: a Ditto entering copies the opposing active on arrival —
    // stats (not HP), types, CURRENT boosts, moves, ability. Without this the
    // search boosted freely with a revealed Ditto waiting to clone the sweep.
    SimMon& mirror = otherSide.mons[otherSide.active];
    // Imposter fails into a target behind a Substitute (server: Transform's
    // onTryHit) and never re-transforms an already transformed mon.
    if (m.c.ability == "imposter" && !m.transformed && !mirror.fainted() && !mirror.substitute) {
        m.transformed = true;  // S21: leaveField restores the snapshot
        m.preTransformStats = m.c.stats;
        m.preTransformTypes = m.c.types;
        // A real set is at most four moves; a longer list is a root union,
        // and Ditto's own union is just Transform.
        m.preTransformMoves.clear();
        for (size_t i = 0; i < std::min<size_t>(4, m.moves.size()); ++i) {
            m.preTransformMoves.push_back(m.moves[i]);
        }
        m.preTransformAbility = m.c.ability;
        const int hpStat = m.c.stats.hp;  // Transform keeps the user's HP
        m.c.stats = mirror.c.stats;
        m.c.stats.hp = hpStat;
        m.c.types = mirror.c.types;
        m.c.boosts = mirror.c.boosts;
        m.moves = mirror.moves;
        m.c.ability = mirror.c.ability;
    }
    traceAbility(m, mirror, dex);
    traceAbility(mirror, m, dex);  // it had nobody to copy until now
    const data::AbilityId ab = m.c.ability;
    // Slow Start: 5 turns of halved Atk / Spe from every entry.
    if (ab == "slowstart") {
        m.slowStartTurns = 5;
        m.c.slowStartDone = false;
    }
    if (ab == "intimidate")
        intimidate(mirror, m);
    else if (ab == "drizzle")
        setWeather(st, data::Weather::RainDance, m.c.heldItem() == "damprock" ? 8 : 5);
    else if (ab == "drought" || ab == "orichalcumpulse")
        setWeather(st, data::Weather::SunnyDay, m.c.heldItem() == "heatrock" ? 8 : 5);
    else if (ab == "sandstream")
        setWeather(st, data::Weather::Sandstorm);
    else if (ab == "snowwarning")
        setWeather(st, data::Weather::Snow);
    else if (ab == "electricsurge" || ab == "hadronengine")
        setTerrain(st, data::Terrain::Electric);
    else if (ab == "psychicsurge")
        setTerrain(st, data::Terrain::Psychic);
    else if (ab == "grassysurge")
        setTerrain(st, data::Terrain::Grassy);
    else if (ab == "mistysurge")
        setTerrain(st, data::Terrain::Misty);
    else if (ab == "download" && !mirror.fainted()) {
        // Raises SpA when the foe's Def >= SpD, else Atk (boosted stats).
        const int def = battle::calc::boostMultiplier(mirror.c.boosts.def) * mirror.c.stats.def;
        const int spd = battle::calc::boostMultiplier(mirror.c.boosts.spd) * mirror.c.stats.spd;
        if (def >= spd)
            m.c.boosts.spa = clampStage(m.c.boosts.spa + 1);
        else
            m.c.boosts.atk = clampStage(m.c.boosts.atk + 1);
    } else if (ab == "dauntlessshield" || ab == "intrepidsword") {
        // ONCE per battle (gen 9): Zacian does not restack +1 per pivot.
        if (!m.swordShieldFired) {
            m.swordShieldFired = true;
            if (ab == "dauntlessshield")
                m.c.boosts.def = clampStage(m.c.boosts.def + 1);
            else
                m.c.boosts.atk = clampStage(m.c.boosts.atk + 1);
        }
    } else if (ab == "screencleaner") {
        for (SimSide* s2 : {&side, &otherSide}) {
            s2->cond.reflect = s2->cond.lightScreen = s2->cond.auroraVeil = false;
            s2->reflectTurns = s2->lightScreenTurns = s2->auroraVeilTurns = 0;
        }
    }
}

// The outgoing mon's bookkeeping (shared by switches, pivots, phazes and
// faints): volatiles, tox ramp, locks, once-per-stay history, the Protean
// retype and stat stages all end with the stay.
void leaveField(SimMon& out) {
    out.substitute = out.leechSeed = out.confused = out.encored = false;
    out.subHpLeft = 0;
    out.healBlockTurns = out.throatChopTurns = out.lockedMoveTurns = 0;
    out.lockedMove.clear();
    out.partialTrapTurns = 0;
    out.partialTrapBy = -1;
    out.chargingMove.clear();
    out.encoreTurns = out.tauntTurns = out.confusedTurns = out.yawnTurns = 0;
    out.saltCure = out.flinched = out.mustRecharge = false;
    out.toxCounter = 0;  // the toxic ramp restarts after a switch
    out.protectCount = 0;
    out.lastMove.clear();
    out.choiceLock.clear();
    out.usedOnceMoves.clear();  // No Retreat-class moves work again next stay
    // The root's filtered candidate list ends with the stay: the mon comes
    // back with everything it can still click (S17).
    if (!out.fullMoves.empty()) out.moves = out.fullMoves;
    // Protean/Libero: the retype ENDS when its user leaves the field (gen 9),
    // so the pre-retype typing comes back. Without this the bench mon kept the
    // phantom single type for the rest of the search — and bench typing is
    // live (Stealth Rock 2x vs 0.5x, Spikes grounding, Toxic Spikes
    // absorption all read off it the moment the mon comes back in).
    if (!out.baseTypes.empty()) {
        out.c.types = out.baseTypes;
        out.baseTypes.clear();
    }
    if (!out.roostTypes.empty()) {
        out.c.types = out.roostTypes;
        out.roostTypes.clear();
    }
    out.c.proteanUsed = false;  // Protean/Libero re-arms for the next stay
    // S21: a Transform ends with the stay — the Ditto goes back to being a
    // Ditto (its own HP stat was never overwritten).
    if (out.transformed) {
        const int hpStat = out.c.stats.hp;
        out.c.stats = out.preTransformStats;
        out.c.stats.hp = hpStat;
        out.c.types = out.preTransformTypes;
        out.moves = out.preTransformMoves;
        out.c.ability = out.preTransformAbility;
        out.transformed = false;
        out.preTransformTypes.clear();
        out.preTransformMoves.clear();
        out.preTransformAbility.clear();
    }
    out.c.boosterActivated = false;
    out.c.paradoxStat = 0;
    out.c.flashFire = out.c.charged = out.c.glaiveRush = out.c.magnetRise = false;
    out.destinyBond = false;
    out.disabledMove.clear();
    out.disabledTurns = out.magnetRiseTurns = out.gulp = out.cudTurns = 0;
    out.statsRaisedThisTurn = false;
    out.truantNext = false;
    out.slowStartTurns = 0;  // Slow Start restarts its 5 turns on re-entry
    out.c.slowStartDone = false;
    // Stat stages don't follow a mon to the bench: without this reset the
    // bench sweep census read phantom +N stages off previously-active mons.
    out.c.boosts.reset();
    // A traced Regenerator / Natural Cure still works on the way out.
    const data::AbilityId leavingWith = out.c.ability;
    if (!out.baseAbility.empty()) {
        out.c.ability = out.baseAbility;
        out.baseAbility.clear();
    }
    if (out.fainted()) return;
    if (leavingWith == "regenerator") out.c.hpPercent = std::min(100, out.c.hpPercent + 33);
    if (leavingWith == "naturalcure") {
        out.c.status = data::Status::None;
        out.sleepTurns = 0;
    }
}

// Palafin comes back as the Hero; Relic Song's and Hunger Switch's formes end.
void formeOnLeaving(battle::calc::Combatant& c, const data::Dex& dex) {
    if (c.hpPercent <= 0) return;
    if (c.species == "Palafin" && c.ability == "zerotohero") {
        changeForme(c, "Palafin-Hero", dex);
    } else if (c.species == "Meloetta-Pirouette") {
        changeForme(c, "Meloetta", dex);
    } else if (c.species == "Morpeko-Hangry" && c.teraType == data::Type::None) {
        c.species = "Morpeko";
    }
}

void applySwitch(SimState& st, bool ours, size_t to, const data::Dex& dex) {
    SimSide& side = st.side(ours);
    if (to >= side.mons.size() || to == side.active) return;
    if (side.mons[to].fainted()) return;
    leaveField(side.mons[side.active]);
    formeOnLeaving(side.mons[side.active].c, dex);
    side.active = to;
    side.mons[side.active].c.boosts.reset();
    // Hazards first, then Imposter/Intimidate (server order — the copied
    // typing must not decide Spikes grounding or SR effectiveness).
    entryEffects(st, ours, dex);
}

void applySwitchAction(SimState& st, bool ours, const Action& a, const data::Dex& dex) {
    if (a.kind != Action::Switch) return;
    applySwitch(st, ours, a.switchTo, dex);
}

// Bring `to` in for a fainted active, entry effects still to come.
bool standIn(SimState& st, bool ours, size_t to) {
    SimSide& side = st.side(ours);
    if (to >= side.mons.size() || to == side.active || side.mons[to].fainted()) return false;
    // Death ends the stay too — Revival Blessing can put this mon back in,
    // and it must not return with its death-stay substitute, seed, tox ramp,
    // once-per-stay history or phantom Protean typing.
    leaveField(side.mons[side.active]);
    side.active = to;
    side.mons[side.active].c.boosts.reset();
    return true;
}

// The replacement pays entry like any switch-in: hazards, then
// Imposter/Intimidate — a post-KO switch-in does NOT arrive clean.
void settleIn(SimState& st, bool ours, const data::Dex& dex) {
    entryEffects(st, ours, dex);
    SimSide& side = st.side(ours);
    side.mons[side.active].turnsOnField = 1;  // it arrives between turns
}

void bringInReplacement(SimState& st, bool ours, size_t to, const data::Dex& dex) {
    if (standIn(st, ours, to)) settleIn(st, ours, dex);
}

// Both at once: both stand on the field, then the faster one's effects.
void bringInBoth(SimState& st, size_t ourTo, size_t theirTo, const data::Dex& dex) {
    const bool us = standIn(st, true, ourTo), them = standIn(st, false, theirTo);
    const double usSpe = battle::calc::effectiveSpeed(
        st.us.mons[st.us.active].c, st.us.cond.tailwind, st.weather, st.terrain);
    const double themSpe = battle::calc::effectiveSpeed(
        st.them.mons[st.them.active].c, st.them.cond.tailwind, st.weather, st.terrain);
    const bool usFirst = st.trickRoomTurns > 0 ? usSpe <= themSpe : usSpe >= themSpe;
    if (usFirst && us) settleIn(st, true, dex);
    if (them) settleIn(st, false, dex);
    if (!usFirst && us) settleIn(st, true, dex);
}

// Greedy replacement after a faint: best expected damage into their active.
void replaceFainted(SimState& st, bool ours, const data::Dex& dex) {
    SimSide& side = st.side(ours);
    const SimSide& other = st.other(ours);
    if (!side.mons[side.active].fainted()) return;
    const size_t bestIdx = bestReplacement(side, other, st, dex);
    if (bestIdx == side.active) return;
    bringInReplacement(st, ours, bestIdx, dex);
}

void replaceBothFainted(SimState& st, const data::Dex& dex) {
    if (st.us.mons[st.us.active].fainted() && st.them.mons[st.them.active].fainted()) {
        const size_t ours = bestReplacement(st.us, st.them, st, dex);
        const size_t theirs = bestReplacement(st.them, st.us, st, dex);
        bringInBoth(st, ours, theirs, dex);
        return;
    }
    replaceFainted(st, true, dex);
    replaceFainted(st, false, dex);
}

// --- end of turn ------------------------------------------------------------------

// The other side's Future Sight hits this side's active. A user that has left
// the field hits without its item and ability. `share` < 1 only for leaves.
void landFutureSight(SimState& st, bool onUs, std::mt19937* rng, const data::Dex& dex,
                     double share) {
    const SimSide& from = st.other(onUs);
    SimSide& side = st.side(onUs);
    SimMon& target = side.mons[side.active];
    const data::MoveData* move = dex.move(from.futureSightMove);
    if (!move || target.fainted() || from.futureSightBy < 0 ||
        static_cast<size_t>(from.futureSightBy) >= from.mons.size()) {
        return;
    }
    const size_t by = static_cast<size_t>(from.futureSightBy);
    battle::calc::Combatant user = from.mons[by].c;
    if (by != from.active || from.mons[by].fainted()) {
        user.ability.clear();
        user.item.clear();
        user.boosts.reset();
    }
    DamageContext ctx = attackContext(st, from, side);
    const DamageEstimate est = battle::calc::estimateDamage(user, target.c, *move, dex, ctx);
    if (est.maxDamage <= 0) return;
    double dealt = est.expected() * share;
    if (rng) {
        const Dice dice{rng, std::nullopt, false, false};
        dealt = dice.uniform(est.minPercent, est.maxPercent);
        if (dice.chance(battle::calc::critChance(user, target.c, *move))) dealt *= 1.5;
    } else {
        target.hpUncertainty += (est.maxPercent - est.minPercent) / 2.0;
    }
    int dmg = static_cast<int>(dealt + 1e-9);
    if (target.substitute && user.ability != "infiltrator") {
        target.subHpLeft = target.subHp() - dmg;
        if (target.subHpLeft <= 0) {
            target.substitute = false;
            target.subHpLeft = 0;
        }
        return;
    }
    const bool sash = target.c.hpPercent >= 100 && target.c.heldItem() == "focussash" && dmg >= 99;
    if (share < 1.0 || sash) dmg = std::min(dmg, target.c.hpPercent - 1);
    target.c.hpPercent = std::max(0, target.c.hpPercent - dmg);
    if (sash || target.c.heldItem() == "airballoon") consumeItem(target);
    if (dmg > 0) {
        ++target.c.timesAttacked;
        target.c.disguiseBusted = true;
    }
    if (rng && by == from.active && user.heldItem() == "lifeorb" &&
        user.ability != "magicguard") {
        SimMon& source = st.other(onUs).mons[by];
        source.c.hpPercent = std::max(0, source.c.hpPercent - 10);
    }
}

void endOfTurn(SimState& st, bool ours, std::mt19937* rng, const data::Dex& dex) {
    SimSide& side = st.side(ours);
    SimSide& other = st.other(ours);
    // Delayed moves count down whether or not the active survived.
    const bool sightLands = other.futureSightPending > 0 && --other.futureSightPending == 0;

    SimMon& m = side.mons[side.active];
    // Wish lands at the end of the turn AFTER its click (pending 1 -> 0) —
    // on the server AFTER weather damage (residual order 4 vs 1), so it is
    // resolved below the sand chip. The lock ticks even if the active died.
    const bool wishLands = side.wishPending == 1;
    if (side.wishPending > 0) --side.wishPending;
    // A residual KO is a faint (audit S4): nothing later in the residual
    // order — Leftovers, Grassy Terrain, Black Sludge, Ice Body, Poison
    // Heal, the orbs — touches a mon that just dropped to 0. Every damage
    // block below re-checks; the server skips residuals once fainted.
    if (m.fainted()) return;
    const bool magicGuard = m.c.ability == "magicguard";
    const data::TypeList types = effectiveTypes(m.c);
    const data::Weather weather = battle::calc::weatherNegated(m.c, other.mons[other.active].c)
                                      ? data::Weather::None
                                      : st.weather;
    // Sand chips 1/16 off everything that is not Rock / Ground / Steel or
    // otherwise sand-proof.
    if (weather == data::Weather::Sandstorm && !magicGuard &&
        !hasType(types, data::Type::Rock) && !hasType(types, data::Type::Ground) &&
        !hasType(types, data::Type::Steel) && m.c.ability != "overcoat" &&
        m.c.ability != "sandrush" && m.c.ability != "sandforce" && m.c.ability != "sandveil" &&
        m.c.heldItem() != "safetygoggles") {
        m.c.hpPercent = std::max(0, m.c.hpPercent - 6);
        if (m.fainted()) return;
        checkBerry(m, other.mons[other.active]);
    }
    if (sightLands) {
        landFutureSight(st, ours, rng, dex, 1.0);
        if (m.fainted()) return;
        checkBerry(m, other.mons[other.active]);
    }
    if (wishLands) {
        const int maxHp = std::max(1, m.c.stats.hp);
        healPercent(m, side.wishHeal > 0 ? (side.wishHeal * 100 + maxHp / 2) / maxHp : 50);
        side.wishHeal = 0;
    }
    // Residual heals: Grassy Terrain (grounded), Leftovers, Black Sludge (a
    // heal for Poison-types, 1/8 damage for anyone else), Ice Body / Rain
    // Dish / Dry Skin in their weather; Hydration cures in rain. All of them
    // go through healPercent: Heal Block blanks every one.
    if (st.terrain == data::Terrain::Grassy && isGrounded(m)) healPercent(m, 6);
    if (m.c.heldItem() == "leftovers") {
        healPercent(m, 6);
    } else if (m.c.heldItem() == "blacksludge") {
        if (hasType(types, data::Type::Poison)) {
            healPercent(m, 6);
        } else if (!magicGuard) {
            m.c.hpPercent = std::max(0, m.c.hpPercent - 12);
            if (m.fainted()) return;
        }
    }
    if ((m.c.ability == "icebody" && weather == data::Weather::Snow) ||
        ((m.c.ability == "raindish" || m.c.ability == "dryskin") &&
         weather == data::Weather::RainDance)) {
        healPercent(m, m.c.ability == "dryskin" ? 12 : 6);
    }
    if (m.c.ability == "dryskin" && weather == data::Weather::SunnyDay && !magicGuard) {
        m.c.hpPercent = std::max(0, m.c.hpPercent - 12);
        if (m.fainted()) return;
    }
    if (m.c.ability == "hydration" && weather == data::Weather::RainDance) {
        m.c.status = data::Status::None;
        m.sleepTurns = 0;
    }
    // Shed Skin: 1/3 per turn (sampled only; EV keeps the status).
    if (m.c.ability == "shedskin" && rng && m.c.status != data::Status::None &&
        std::uniform_real_distribution<double>(0.0, 1.0)(*rng) < 1.0 / 3.0) {
        m.c.status = data::Status::None;
        m.sleepTurns = 0;
    }
    // The seed feeds the other side's active the raw HP it takes, and does
    // nothing while that slot is empty.
    if (SimMon& seeder = other.mons[other.active];
        m.leechSeed && !magicGuard && !seeder.fainted()) {
        const int took = std::min(12, m.c.hpPercent);
        m.c.hpPercent -= took;
        const int gain = took * m.c.stats.hp / std::max(1, seeder.c.stats.hp);
        if (m.c.ability == "liquidooze") {
            seeder.c.hpPercent = std::max(0, seeder.c.hpPercent - gain);
        } else {
            healPercent(seeder, gain);
        }
        if (m.fainted()) return;
        checkBerry(m, other.mons[other.active]);
    }
    // Status damage: burn 1/16, poison 1/8, toxic 1/16 x turns served. Magic
    // Guard takes no residual damage at all; Poison Heal turns its poison
    // into 12.5%/turn RECOVERY — the audited sign error charged a tox'd
    // Poison Heal mon residual damage instead and the sim fed it kills all
    // game (a 6-0).
    const bool poisonHeal = m.c.ability == "poisonheal" &&
                            (m.c.status == data::Status::Psn || m.c.status == data::Status::Tox);
    if (poisonHeal) {
        m.c.hpPercent = std::min(100, m.c.hpPercent + 12);
        if (m.c.status == data::Status::Tox) ++m.toxCounter;  // the ramp still ticks silently
    } else if (m.c.status == data::Status::Brn) {
        if (!magicGuard) m.c.hpPercent = std::max(0, m.c.hpPercent - 6);
    } else if (m.c.status == data::Status::Psn) {
        if (!magicGuard) m.c.hpPercent = std::max(0, m.c.hpPercent - 12);
    } else if (m.c.status == data::Status::Tox) {
        // Real toxic ramp: 6.25% x turns served. Switching out resets the
        // counter, so the sim can discover switching as a cure.
        ++m.toxCounter;
        if (!magicGuard) {
            m.c.hpPercent = std::max(0, m.c.hpPercent - static_cast<int>(6.25 * m.toxCounter));
        }
    }
    if (m.fainted()) return;
    checkBerry(m, other.mons[other.active]);
    if (m.saltCure && !magicGuard) {
        const bool doubled = hasType(types, data::Type::Water) || hasType(types, data::Type::Steel);
        m.c.hpPercent = std::max(0, m.c.hpPercent - (doubled ? 25 : 12));
        if (m.fainted()) return;
    }
    // Partial trapping: 1/8 (Binding Band 1/6) per turn while the trapper is
    // still the other side's active; it ends the moment the trapper leaves.
    if (m.partialTrapTurns > 0 && m.partialTrapBy != kTrappedSelf) {
        if (m.partialTrapBy < 0 || static_cast<size_t>(m.partialTrapBy) != other.active ||
            other.mons[other.active].fainted()) {
            m.partialTrapTurns = 0;
            m.partialTrapBy = -1;
        } else if (m.partialTrapDivisor == 0) {
            // held, not hurt
        } else if (--m.partialTrapTurns == 0) {
            m.partialTrapBy = -1;  // the last turn only ends it
        } else if (!magicGuard) {
            m.c.hpPercent = std::max(0, m.c.hpPercent - 100 / m.partialTrapDivisor);
            if (m.fainted()) return;
        }
    }
    checkBerry(m, other.mons[other.active]);
    // Yawn lands its sleep at the end of the turn after the click.
    if (m.yawnTurns > 0 && --m.yawnTurns == 0 && m.c.status == data::Status::None) {
        m.c.status = data::Status::Slp;
        m.sleepTurns = rollSleepTurns(rng);
    }
    if (m.encoreTurns > 0 && --m.encoreTurns == 0) m.encored = false;
    if (m.tauntTurns > 0) --m.tauntTurns;
    if (m.healBlockTurns > 0) --m.healBlockTurns;
    if (m.throatChopTurns > 0) --m.throatChopTurns;
    if (m.disabledTurns > 0 && --m.disabledTurns == 0) m.disabledMove.clear();
    if (m.magnetRiseTurns > 0 && --m.magnetRiseTurns == 0) m.c.magnetRise = false;
    if (m.cudTurns > 0 && --m.cudTurns == 0) healPercent(m, 25);
    m.lastHitPercent = 0;  // Counter's window is the turn
    m.c.statsLoweredThisTurn = false;
    m.statsRaisedThisTurn = false;
    // A sleeping rampager drops its lock without the fatigue confusion.
    if (m.lockedMoveTurns > 0 && m.c.status == data::Status::Slp) {
        m.lockedMoveTurns = 0;
        m.lockedMove.clear();
    }
    // Harvest: an eaten berry comes back - certain in sun, 50% otherwise
    // (sampled roll; EV takes the >= 0.5 gate and re-issues it).
    if (m.c.ability == "harvest" && m.c.itemGone && !m.consumedBerry.empty() &&
        (weather == data::Weather::SunnyDay || !rng ||
         std::uniform_real_distribution<double>(0.0, 1.0)(*rng) < 0.5)) {
        m.c.item = m.consumedBerry;
        m.c.itemGone = false;
        m.consumedBerry.clear();
    }
    // Speed Boost: +1 Spe at every end of turn after the entry turn (capped
    // +6). The sim priced Blaziken/Yanmega-class sweepers at their base speed
    // tier forever.
    if (m.c.ability == "speedboost" && m.turnsOnField > 0) {
        m.c.boosts.spe = std::min(6, m.c.boosts.spe + 1);
    }
    // Slow Start: the 5-turn counter ticks on the same schedule; the halving
    // ends when it runs out.
    if (m.c.ability == "slowstart" && m.slowStartTurns > 0 && m.turnsOnField > 0 &&
        --m.slowStartTurns == 0) {
        m.c.slowStartDone = true;
    }
    // Flame Orb / Toxic Orb (residual order 28, after every heal and status
    // tick): the holder burns / badly poisons itself unless it already has a
    // status or is immune (Fire vs burn, Poison / Steel vs poison, Comatose,
    // Misty Terrain when grounded ...). A Lum Berry cures it on the spot.
    // Poison Heal + Toxic Orb then heals 1/8 from the NEXT residual on.
    if ((m.c.heldItem() == "flameorb" || m.c.heldItem() == "toxicorb") &&
        m.c.status == data::Status::None) {
        static const data::MoveData kNoMove;  // no move carries the status
        const data::Status st2 =
            m.c.heldItem() == "flameorb" ? data::Status::Brn : data::Status::Tox;
        if (!statusImmune(m, kNoMove, st2, dex, data::AbilityId(), st.terrain, st.weather)) {
            if (m.c.heldItem() == "lumberry") {
                consumeItem(m);
            } else {
                m.c.status = st2;
                if (st2 == data::Status::Tox) m.toxCounter = 0;
            }
        }
    }
    if (m.c.status == data::Status::Slp && !magicGuard && !other.mons[other.active].fainted() &&
        other.mons[other.active].c.ability == "baddreams") {
        m.c.hpPercent = std::max(0, m.c.hpPercent - 12);
        if (m.fainted()) return;
    }
    // Hunger Switch turns Aura Wheel from Electric to Dark and back.
    if (m.c.ability == "hungerswitch" && m.c.teraType == data::Type::None) {
        if (m.c.species == "Morpeko") {
            m.c.species = "Morpeko-Hangry";
        } else if (m.c.species == "Morpeko-Hangry") {
            m.c.species = "Morpeko";
        }
    }
    ++m.turnsOnField;
    // Roost's Flying suppression ends with the turn.
    if (!m.roostTypes.empty()) {
        m.c.types = m.roostTypes;
        m.roostTypes.clear();
    }
}

// Field timers: weather / terrain / Trick Room (0 = unknown: no expiry).
void tickWeather(SimState& st) {
    if (st.weather != data::Weather::None && st.weatherTurns > 0 && --st.weatherTurns == 0)
        st.weather = data::Weather::None;
}

// Terrain, Trick Room and side conditions end after the residual heals and
// damage: Grassy Terrain still heals, and a screen still cuts a Future Sight,
// on the last turn (server residual orders 26 and 27).
void tickField(SimState& st) {
    // (0 = unknown remaining: never expires here.)
    const auto tick = [](bool& flag, int& turns) {
        if (flag && turns > 0 && --turns == 0) flag = false;
    };
    for (SimSide* side : {&st.us, &st.them}) {
        tick(side->cond.tailwind, side->tailwindTurns);
        tick(side->cond.reflect, side->reflectTurns);
        tick(side->cond.lightScreen, side->lightScreenTurns);
        tick(side->cond.auroraVeil, side->auroraVeilTurns);
    }
    if (st.terrain != data::Terrain::None && st.terrainTurns > 0 && --st.terrainTurns == 0)
        st.terrain = data::Terrain::None;
    if (st.trickRoomTurns > 0) --st.trickRoomTurns;
}

// --- the turn -------------------------------------------------------------------

// Dancer: the mon facing a dance performs it too, right away. It is not that
// mon's click: its last move, Choice lock and Protect chain stay as they were.
// True when it danced.
bool danceAlong(SimState& st, bool ours, data::MoveId moveId, std::mt19937* rng,
                const data::Dex& dex) {
    const SimMon& first = st.side(ours).mons[st.side(ours).active];
    SimMon& dancer = st.other(ours).mons[st.other(ours).active];
    const data::MoveData* move = dex.move(moveId);
    if (!move || !move->isDance || dancer.c.ability != "dancer" || dancer.fainted() ||
        first.lastMove != moveId || dancer.c.status == data::Status::Slp ||
        dancer.c.status == data::Status::Frz) {
        return false;
    }
    if (move->category != data::MoveCategory::Status && dancer.lastHitPercent <= 0) return false;
    const data::MoveId keepLast = dancer.lastMove;
    const int keepProtect = dancer.protectCount;
    const data::MoveId keepChoice = dancer.choiceLock;
    MoveOpts o;
    o.rng = rng;
    applyMove(st, !ours, moveId, dex, o);
    dancer.lastMove = keepLast;
    dancer.protectCount = keepProtect;
    dancer.choiceLock = keepChoice;
    dancer.lockedMove.clear();
    dancer.lockedMoveTurns = 0;
    return true;
}

// Success chance of this side's Protect click GIVEN it resolves: certain when
// fresh, 1/3^n after n consecutive successes.
double protectChanceOf(const SimMon& mon, const Action& a) {
    if (a.kind != Action::Move || !isProtectMove(a.moveId)) return 0.0;
    if (!isProtectMove(mon.lastMove)) return 1.0;
    return std::pow(1.0 / 3.0, mon.protectCount);
}

// Protosynthesis / Quark Drive fix their stat when they activate and drop it
// when what activated them is gone.
void refreshParadox(SimState& st) {
    for (SimSide* side : {&st.us, &st.them}) {
        battle::calc::Combatant& c = side->mons[side->active].c;
        if (c.paradoxStat == 0 && !c.boosterActivated && c.ability != "protosynthesis" &&
            c.ability != "quarkdrive") {
            continue;
        }
        const int pick = battle::calc::paradoxPick(c, st.weather, st.terrain);
        if (pick == 0 || c.paradoxStat == 0) c.paradoxStat = pick;
    }
}

// The one turn resolver. `rng` non-null = sampled dice; `oursF`/`theirsF`
// non-null = the solver's pre-decided dice (forced mode); both null = EV.
SimState runTurn(const SimState& s, const Action& ours, const Action& theirs, const data::Dex& dex,
                 std::mt19937* rng, const ForcedClick* oursF, const ForcedClick* theirsF,
                 bool themFirstOnTie, bool firstOnly = false) {
    // Step 7: a caller that deferred the replacements and then ran another
    // turn without deciding them gets the greedy physics (never a turn with
    // a fainted active). The tree handles pending states before it gets here.
    // (Heap copy: runTurn sits under 24-deep solver recursions whose frames
    // already hold several SimStates — another 6 KB per level overflows.)
    std::unique_ptr<SimState> resolvedStart;
    if (s.deferReplacement && (replacementPending(s.us) || replacementPending(s.them))) {
        resolvedStart = std::make_unique<SimState>(s);
        resolvePendingReplacements(*resolvedStart, dex);
    }
    const SimState& start = resolvedStart ? *resolvedStart : s;
    SimState next = applyTurnPrelude(start, ours, theirs, dex);
    refreshParadox(next);
    next.turn = s.turn + 1;  // policy prior's turn feature tracks sim depth
    const bool forced = oursF != nullptr;
    // Who fainted last, as the server's faint queue orders it.
    next.lastFainted = 0;
    bool usDown = start.us.mons[start.us.active].fainted();
    bool themDown = start.them.mons[start.them.active].fainted();
    const auto noteFaints = [&](bool usFirst) {
        const bool us = next.us.mons[next.us.active].fainted();
        const bool them = next.them.mons[next.them.active].fainted();
        const bool newUs = us && !usDown, newThem = them && !themDown;
        if (newUs && newThem) {
            next.lastFainted = usFirst ? 2 : 1;
        } else if (newUs || newThem) {
            next.lastFainted = newUs ? 1 : 2;
        }
        usDown = us;
        themDown = them;
    };
    noteFaints(true);
    const auto chance = [&](double p) {
        return std::uniform_real_distribution<double>(0.0, 1.0)(*rng) < p;
    };

    struct Turn {
        bool us;
        const Action* action;
        const ForcedClick* click;
        double priority;
        double speed;
    };
    const double ourSpe = battle::calc::effectiveSpeed(
        next.us.mons[next.us.active].c, next.us.cond.tailwind, next.weather, next.terrain);
    const double theirSpe = battle::calc::effectiveSpeed(
        next.them.mons[next.them.active].c, next.them.cond.tailwind, next.weather, next.terrain);
    std::array<Turn, 2> order{
        Turn{true, &ours, oursF, actionPriority(next.us, ours, dex, next.terrain), ourSpe},
        Turn{false, &theirs, theirsF, actionPriority(next.them, theirs, dex, next.terrain), theirSpe}};
    // Speed ties: the solver branches them itself (themFirstOnTie), sampled
    // mode flips a coin, EV mode keeps the deterministic us-first order.
    const bool tie = order[0].priority == order[1].priority && order[0].speed == order[1].speed;
    if (tie && ((forced && themFirstOnTie) || (rng && chance(0.5)))) {
        std::swap(order[0], order[1]);
    }
    const bool trickRoom = next.trickRoomTurns > 0;
    const auto before = [trickRoom](const Turn& a, const Turn& b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        return trickRoom ? a.speed < b.speed : a.speed > b.speed;
    };
    if (before(order[1], order[0])) std::swap(order[0], order[1]);

    // Protect: success is decided by the PRE-turn chain (captured before any
    // click overwrites lastMove) and conditioned on the protector actually
    // acting — a fully slept Protect blocks nothing. Sampled mode rolls the
    // protector's act and the success up front; EV mode multiplies them in;
    // forced mode reads the attacker's `blocked` branch. A Protect that
    // would act LAST — the other side switched (already resolved) or
    // out-prioritized it — FAILS outright (server: `!queue.willAct()`), and
    // a failed Protect leaves no chain to extend.
    double protectP[2] = {0.0, 0.0};  // index: 0 = us protecting, 1 = them
    bool protectorSkips[2] = {false, false};
    bool protectorRolled[2] = {false, false};  // sampled: act already rolled here
    for (int i = 0; i < 2; ++i) {
        const bool usSide = i == 0;
        const SimSide& side = usSide ? next.us : next.them;
        const Action& a = usSide ? ours : theirs;
        const SimMon& mon = side.mons[side.active];
        double p = protectChanceOf(mon, a);
        if (p <= 0) continue;
        const Action& otherAction = usSide ? theirs : ours;
        const bool actsLast = order[0].us != usSide || otherAction.kind != Action::Move;
        if (actsLast) {
            protectorSkips[i] = true;
            continue;
        }
        double act = actChanceOf(mon);
        if (mon.flinched || mon.mustRecharge) act = 0.0;
        if (forced) {
            const ForcedClick* other = usSide ? theirsF : oursF;
            p = other->blocked ? 1.0 : 0.0;
        } else if (rng) {
            // The protector's act roll happens HERE, once: the click below
            // runs with forceAct so a paralyzed Protect isn't rolled twice.
            if (act < 1.0 && !chance(act)) {
                protectorSkips[i] = true;
                p = 0.0;
            } else {
                protectorRolled[i] = true;
                p = chance(p) ? 1.0 : 0.0;
            }
        } else {
            p *= act;
        }
        protectP[i] = p;
    }

    // The move each side will actually click (a faster Encore can rewrite
    // the slower side's before it resolves). A click the mon's lock forbids
    // (Choice / Encore / rampage / charge) resolves as the locked move.
    data::MoveId clicks[2] = {ours.kind == Action::Move ? ours.moveId : data::MoveId(),
                              theirs.kind == Action::Move ? theirs.moveId : data::MoveId()};
    for (int i = 0; i < 2; ++i) {
        if (clicks[i].empty()) continue;
        const SimSide& side = i == 0 ? next.us : next.them;
        const data::MoveId locked = lockedClick(side.mons[side.active]);
        if (!locked.empty() && clicks[i] != locked) clicks[i] = locked;
    }
    for (size_t idx = 0; idx < order.size(); ++idx) {
        if (firstOnly && idx > 0) return next;
        const Turn& turn = order[idx];
        if (turn.action->kind != Action::Move) continue;
        SimSide& atk = turn.us ? next.us : next.them;
        if (turn.action->moveId.empty()) {
            // The recharge turn itself: the list offers nothing else to click.
            SimMon& idle = atk.mons[atk.active];
            if (idle.mustRecharge) idle.lastMove.clear();
            idle.mustRecharge = false;
            continue;
        }
        SimMon& mon = atk.mons[atk.active];
        if (mon.fainted()) continue;  // died before moving: move cancelled
        // Its next move, or an attempt at one, ends these two.
        mon.c.glaiveRush = false;
        const bool bonded = mon.destinyBond;
        mon.destinyBond = false;
        // Turn-loss states that never reach the click: a flinch, a recharge
        // turn, a counted sleep (Sleep Talk still acts while asleep).
        if (mon.flinched) {
            mon.flinched = false;
            mon.lastMove.clear();
            continue;
        }
        if (mon.mustRecharge) {
            mon.mustRecharge = false;
            mon.lastMove.clear();
            continue;
        }
        bool sleepTalkForced = false;
        if (mon.c.status == data::Status::Slp && mon.sleepTurns > 0) {
            const bool wakes = wakesNow(mon);
            mon.sleepTurns = std::max(0, mon.sleepTurns - sleepStep(mon));
            if (wakes) mon.c.status = data::Status::None;
            if (wakes) {
                // it acts this very turn
            } else if (turn.action->moveId == "sleeptalk") {
                sleepTalkForced = true;
            } else {
                mon.lastMove.clear();
                continue;
            }
        }
        if (forced && !turn.click->acts) {
            mon.lastMove.clear();  // the click never happened: no Protect chain
            continue;
        }
        if (protectorSkips[turn.us ? 0 : 1]) {
            mon.lastMove.clear();
            continue;
        }
        // Truant: loafs every other turn on the field (the turn after it
        // acted); a loaf is a lost click that breaks nothing else.
        if (mon.c.ability == "truant") {
            if (mon.truantNext) {
                mon.truantNext = false;
                mon.lastMove.clear();
                continue;
            }
            mon.truantNext = true;
        }
        const data::MoveId click = clicks[turn.us ? 0 : 1];
        if (click == "destinybond") mon.destinyBond = bonded;  // twice in a row fails
        if (click == "focuspunch" && mon.lastHitPercent > 0) {  // lost its focus
            mon.lastMove.clear();
            continue;
        }
        // Sucker Punch / Thunderclap only work if the target's QUEUED action
        // is a damaging move (server: moves.ts suckerpunch onTry) that has not
        // resolved yet. Sleep/freeze are resolved at the TARGET's execution
        // point, long after our +1 priority landed, so they do NOT make it
        // fail — and the sleeper's lost turn is already EV-discounted by
        // actChance, so vetoing here double-counted it and took away the
        // move's best use case (a sleeping setup mon).
        const Action* defAct = turn.us ? &theirs : &ours;
        if (turn.action->moveId == "suckerpunch" || turn.action->moveId == "thunderclap") {
            const data::MoveData* dm =
                defAct->kind == Action::Move ? dex.move(defAct->moveId) : nullptr;
            const bool targetAlreadyMoved = idx > 0 && defAct->kind == Action::Move;
            if (!dm || dm->category == data::MoveCategory::Status || targetAlreadyMoved) {
                mon.lastMove = turn.action->moveId;  // it was still used: Encore repeats it
                if (isChoiceItem(mon.c.heldItem())) mon.choiceLock = mon.lastMove;
                mon.protectCount = 0;
                continue;  // fails
            }
        }
        MoveOpts o;
        o.defenderSwitchedIn = defAct->kind == Action::Switch;
        o.defenderProtectChance = protectP[turn.us ? 1 : 0];
        o.rng = rng;
        o.movesFirst = idx == 0;
        o.intoBeakBlast = idx == 0 && clicks[turn.us ? 1 : 0] == "beakblast";
        if (forced) {
            o.forcedDamagePercent = turn.click->damagePercent;
            o.forceAct = true;
            o.forcedBlocked = turn.click->blocked;
        }
        if (sleepTalkForced || protectorRolled[turn.us ? 0 : 1]) o.forceAct = true;
        o.pivotTarget = turn.action->pivotTo;  // Step 7: the tree's pivot target (-1 = greedy)
        applyMove(next, turn.us, click, dex, o);
        const auto checkBerries = [&next] {
            SimMon& ourMon = next.us.mons[next.us.active];
            SimMon& theirMon = next.them.mons[next.them.active];
            checkBerry(ourMon, theirMon);
            checkBerry(theirMon, ourMon);
        };
        checkBerries();
        // Explosion takes its user first; recoil, Life Orb and Final
        // Gambit take it last.
        {
            const data::MoveData* used = dex.move(click);
            noteFaints(turn.us == (used && used->userFaints && used->name != "Final Gambit"));
        }
        if (danceAlong(next, turn.us, click, rng, dex)) {
            checkBerries();
            noteFaints(!turn.us);
        }
        refreshParadox(next);
        // Stomping Tantrum / Temper Flare: an attempted click that left no
        // lastMove behind failed (server moveLastTurnResult === false).
        mon.c.lastMoveFailed = mon.lastMove.empty();
        // Encore landing on a SLOWER target replaces the move it is about to
        // use this very turn (server: the Encore volatile's onOverrideAction).
        if (idx == 0) {
            SimSide& other = turn.us ? next.them : next.us;
            SimMon& tgt = other.mons[other.active];
            const Action* otherAction = turn.us ? &theirs : &ours;
            if (tgt.encored && tgt.encoreTurns > 0 && otherAction->kind == Action::Move &&
                !tgt.lastMove.empty() && contains(tgt.moves, tgt.lastMove)) {
                clicks[turn.us ? 1 : 0] = tgt.lastMove;
            }
        }
        // Replacements happen at end of turn (replaceFainted below): a KO'd
        // side's queued move stays cancelled, and the survivor's move into a
        // fainted target has no target (server: "but there was no target").
    }

    // Protect chains: a success extends the chain, anything else resets it.
    for (int i = 0; i < 2; ++i) {
        const bool usSide = i == 0;
        const Action& a = usSide ? ours : theirs;
        if (a.kind != Action::Move || !isProtectMove(a.moveId)) continue;
        SimSide& side = usSide ? next.us : next.them;
        SimMon& mon = side.mons[side.active];
        const bool resolved = isProtectMove(mon.lastMove);
        const double p = protectP[i];
        // EV mode counts the click as a success while the chain is still
        // likely (>= 0.5) — the next click then reads 1/3, 1/9, ...
        if (resolved && p >= 0.5)
            mon.protectCount += 1;
        else if (resolved && !rng && !forced && p > 0)
            mon.protectCount += 1;
        else
            mon.protectCount = 0;
    }

    tickWeather(next);  // weather on its last turn ends before it can chip
    endOfTurn(next, true, rng, dex);
    noteFaints(true);
    endOfTurn(next, false, rng, dex);
    noteFaints(true);
    tickField(next);
    refreshParadox(next);
    // Step 7 (deferReplacement): the replacements are the tree's decisions
    // — a fainted active stays in place (replacementPending) and
    // applyReplacement brings the chosen mon in.
    if (!next.deferReplacement) replaceBothFainted(next, dex);
    // Their stay streak, settled AFTER replaceFainted so a post-faint
    // replacement counts as a fresh mon: any change of their active — chosen
    // switch, drag, or replacement — restarts the count at 0.
    next.themStayStreak = (theirs.kind == Action::Switch || next.them.active != s.them.active)
                              ? 0
                              : s.themStayStreak + 1;
    return next;
}

}  // namespace

void changeForme(battle::calc::Combatant& c, const char* species, const data::Dex& dex) {
    const data::Species* from = dex.species(c.species);
    const data::Species* to = dex.species(species);
    if (!from || !to) return;
    const battle::calc::Stats a = battle::calc::estimateRandbatsStats(from->baseStats, c.level);
    const battle::calc::Stats b = battle::calc::estimateRandbatsStats(to->baseStats, c.level);
    if (b.hp != a.hp && c.hpPercent > 0) {
        const int hp = c.hpPercent * c.stats.hp / 100 + b.hp - a.hp;
        c.stats.hp += b.hp - a.hp;
        c.hpPercent = std::clamp(hp * 100 / std::max(1, c.stats.hp), 1, 100);
    }
    c.stats.atk += b.atk - a.atk;
    c.stats.def += b.def - a.def;
    c.stats.spa += b.spa - a.spa;
    c.stats.spd += b.spd - a.spd;
    c.stats.spe += b.spe - a.spe;
    c.types = to->types;
    c.weightKg = to->weightkg;
    c.species = species;
}

void settleFutureSight(SimState& s, const data::Dex& dex) {
    for (const bool onUs : {true, false}) {
        SimSide& from = s.other(onUs);
        if (from.futureSightPending <= 0) continue;
        // Short of a KO: its victim may still leave.
        landFutureSight(s, onUs, nullptr, dex, from.futureSightPending == 1 ? 0.99 : 0.5);
        from.futureSightPending = 0;
    }
}

SimState applyTurnPrelude(const SimState& s, const Action& ours, const Action& theirs,
                          const data::Dex& dex) {
    SimState next = s;
    // In a double switch the faster mon leaves first and its replacement's
    // entry effects run before the slower one moves: a fast Intimidate greets
    // the mon on its way out (server: runSwitch outranks the next switch).
    const bool bothSwitch = ours.kind == Action::Switch && theirs.kind == Action::Switch;
    if (bothSwitch) {
        const double usSpe = battle::calc::effectiveSpeed(
            s.us.mons[s.us.active].c, s.us.cond.tailwind, s.weather, s.terrain);
        const double themSpe = battle::calc::effectiveSpeed(
            s.them.mons[s.them.active].c, s.them.cond.tailwind, s.weather, s.terrain);
        const bool usFirst = s.trickRoomTurns > 0 ? usSpe <= themSpe : usSpe >= themSpe;
        applySwitchAction(next, usFirst, usFirst ? ours : theirs, dex);
        applySwitchAction(next, !usFirst, usFirst ? theirs : ours, dex);
    } else {
        applySwitchAction(next, true, ours, dex);
        applySwitchAction(next, false, theirs, dex);
    }
    // Terastallization happens at turn start, before moves resolve.
    const auto applyTera = [&](SimSide& side, const Action& a) {
        if (a.kind == Action::Move && a.tera && side.teraAvailable && !side.teraUsed) {
            SimMon& m = side.mons[side.active];
            if (m.pendingTeraType != data::Type::None) {
                m.c.teraType = m.pendingTeraType;
                side.teraUsed = true;
                side.teraAvailable = false;
                if (m.c.species == "Terapagos-Terastal") {
                    changeForme(m.c, "Terapagos-Stellar", dex);
                    m.c.ability = "teraformzero";
                    next.weather = data::Weather::None;
                    next.terrain = data::Terrain::None;
                    next.weatherTurns = next.terrainTurns = 0;
                }
                // Embody Aspect: Ogerpon's mask boosts +1 on terastallizing
                // (Teal Spe, Wellspring SpD, Hearthflame Atk, Cornerstone Def).
                const std::string& sp = m.c.species.str();
                if (data::startsWith(sp, "Ogerpon")) {
                    m.c.ability = "embodyaspectteal";  // replaces its own for good
                    auto& b = m.c.boosts;
                    if (data::containsStr(sp, "Wellspring"))
                        b.spd = clampStage(b.spd + 1);
                    else if (data::containsStr(sp, "Hearthflame"))
                        b.atk = clampStage(b.atk + 1);
                    else if (data::containsStr(sp, "Cornerstone"))
                        b.def = clampStage(b.def + 1);
                    else
                        b.spe = clampStage(b.spe + 1);
                }
            }
        }
    };
    applyTera(next.us, ours);
    applyTera(next.them, theirs);
    return next;
}

// --- Step 7: replacement / pivot target as tree decisions (search.h) ---

bool replacementPending(const SimSide& side) {
    if (!side.mons[side.active].fainted() && !side.mustReplace) return false;
    for (size_t i = 0; i < side.mons.size(); ++i) {
        if (i != side.active && !side.mons[i].fainted()) return true;
    }
    return false;
}

size_t greedyReplacement(const SimSide& side, const SimSide& other, const SimState& s,
                         const data::Dex& dex) {
    return bestReplacement(side, other, s, dex);
}

void applyReplacement(SimState& s, bool ours, size_t to, const data::Dex& dex) {
    SimSide& side = s.side(ours);
    if (!side.mons[side.active].fainted() && !side.mustReplace) return;
    side.mustReplace = false;
    bringInReplacement(s, ours, to, dex);
    if (!ours) s.themStayStreak = 0;
}

void applyReplacements(SimState& s, size_t ourTo, size_t theirTo, const data::Dex& dex) {
    s.us.mustReplace = s.them.mustReplace = false;
    bringInBoth(s, ourTo, theirTo, dex);
    s.themStayStreak = 0;
}

void resolvePendingReplacements(SimState& s, const data::Dex& dex) {
    const size_t themBefore = s.them.active;
    replaceBothFainted(s, dex);
    if (s.them.active != themBefore) s.themStayStreak = 0;
}

std::vector<Action> expandPivotTargets(const std::vector<Action>& actions, const SimSide& side) {
    std::vector<Action> out;
    out.reserve(actions.size() + 4);
    for (const Action& a : actions) {
        if (a.kind != Action::Move || a.pivotTo >= 0 || !isPivotMove(a.moveId)) {
            out.push_back(a);
            continue;
        }
        const size_t before = out.size();
        for (size_t i = 0; i < side.mons.size(); ++i) {
            if (i == side.active || side.mons[i].fainted()) continue;
            Action v = a;
            v.pivotTo = static_cast<int>(i);
            out.push_back(v);
        }
        if (out.size() == before) out.push_back(a);  // nobody to pivot to: one greedy row
    }
    return out;
}

SimState simulateTurn(const SimState& s, const Action& ours, const Action& theirs,
                      const data::Dex& dex, std::mt19937* rng) {
    return runTurn(s, ours, theirs, dex, rng, nullptr, nullptr, false);
}

// The turn up to the end of the faster side's click: what the slower one meets.
SimState simulateFirstClick(const SimState& s, const Action& ours, const Action& theirs,
                            const ForcedClick* oursF, const ForcedClick* theirsF,
                            const data::Dex& dex, bool themFirstOnTie) {
    return runTurn(s, ours, theirs, dex, nullptr, oursF, theirsF, themFirstOnTie, true);
}

SimState simulateTurnForced(const SimState& s, const Action& ours, const Action& theirs,
                            const ForcedClick& oursF, const ForcedClick& theirsF,
                            const data::Dex& dex, bool themFirstOnTie) {
    return runTurn(s, ours, theirs, dex, nullptr, &oursF, &theirsF, themFirstOnTie);
}

}  // namespace bot::search
