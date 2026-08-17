// The turn simulator: how one joint action pair becomes the next SimState.
// Split from search.cpp (which keeps evaluation, action generation/filtering
// and maximin). applyMove and friends stay in this TU's anonymous namespace -
// the only public entry points are applyTurnPrelude, simulateTurn and
// simulateTurnForced (declared in bot/search.h).

#include <algorithm>
#include <cmath>
#include <random>

#include "bot/search/search.h"
#include "bot/search/search_internal.h"

namespace bot::search {

namespace {

using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

void applySwitch(SimSide& side, SimSide& otherSide, const Action& a, const data::Dex& dex);

// Phazing (Roar/Whirlwind/Dragon Tail/Circle Throw): drag the active out to
// the lowest-index living bench mon (the server picks randomly; lowest index
// keeps the sim deterministic). applySwitch does the bookkeeping the audit
// found missing — boosts/volatiles/tox ramp cleared, entry hazards applied.
void phazeOut(SimSide& side, SimSide& otherSide, const data::Dex& dex) {
    for (size_t i = 0; i < side.mons.size(); ++i) {
        if (i == side.active || side.mons[i].fainted()) continue;
        Action drag;
        drag.kind = Action::Switch;
        drag.switchTo = i;
        applySwitch(side, otherSide, drag, dex);
        return;
    }
}

// Apply one side's move to the state. Returns true if the defender fainted.
// defenderProtectChance: probability the defender's Protect blocks this move
// (1.0 fresh, 1/3 consecutive) — damage is EV-scaled, target effects gated.
// rng: non-null switches chance events from EV-smearing to sampling (see the
// simulateTurn contract in search.h).
// forcedDamagePercent >= 0: the stochastic 1v1 solver has already decided this
// click's dice — deal exactly that much, skipping the accuracy/act-chance/
// confusion/Protect EV scaling (the solver enumerates those as branches).
// forceAct: bypass the act-chance machinery entirely (the solver's "acts"
// branch of a statused attacker).
bool applyMove(SimSide& atkSide, SimSide& defSide, const std::string& moveId,
               const std::string& weather, const std::string& terrain, const data::Dex& dex,
               bool defenderSwitchedIn = false, double defenderProtectChance = 0.0,
               std::mt19937* rng = nullptr, int forcedDamagePercent = -1,
               bool forceAct = false, bool forcedBlocked = false) {
    SimMon& attacker = atkSide.mons[atkSide.active];
    SimMon& defender = defSide.mons[defSide.active];
    const data::MoveData* move = dex.move(moveId);
    if (!move || attacker.fainted() || defender.fainted()) return false;
    // lastMove feeds the consecutive-Protect chance and Encore targeting, so
    // it is recorded only once the click actually resolves into an attempt
    // (below) — a full-turn sleep or a cancelled click breaks a Protect chain.
    attacker.lastMove.clear();
    const auto chance = [&](double p) {
        return std::uniform_real_distribution<double>(0.0, 1.0)(*rng) < p;
    };

    // Delayed-move locks: a Future Sight / Doom Desire / Wish click while one
    // is already pending FAILS outright (audit: Future Sight clicked twice in
    // a row — the second click did nothing). uselessMove vetoes the re-click
    // at action generation; this is the backstop for callers that bypass it.
    // The hit/heal itself stays immediate in the sim (TODO: true delay).
    if (moveId == "futuresight" || moveId == "doomdesire") {
        if (atkSide.futureSightPending > 0) return false;
        atkSide.futureSightPending = 3;  // legal again on the 3rd turn after
    } else if (moveId == "wish") {
        if (atkSide.wishPending > 0) return false;
        atkSide.wishPending = 2;  // heals end of next turn; re-click then legal
    }

    // Turn-loss modeling: a statused attacker only acts part of the time —
    // slp 0.45 (0.65 with Early Bird), frz 0.20, par 0.75. Damage and side
    // effects are EV-scaled by the act chance; 122 phantom sim turns were
    // audited in one session (a Smeargle reached +4 during "our" sleep turns).
    double actChance = 1.0;
    if (attacker.c.status == "slp") {
        actChance = attacker.c.ability == "earlybird" ? 0.65 : 0.45;
    } else if (attacker.c.status == "frz") {
        actChance = 0.20;
    } else if (attacker.c.status == "par") {
        actChance = 0.75;
    }
    if (forceAct) actChance = 1.0;  // the solver already took the acts branch
    // Sampled mode: the status either eats the whole turn or it doesn't —
    // no phantom fractional turns.
    if (rng && actChance < 1.0) {
        if (!chance(actChance)) return false;
        actChance = 1.0;
    }

    // Confusion as expected value (no RNG): 33% of turns are a 40-BP typeless
    // self-hit with the user's own (boosted) Atk into its own Def.
    if (attacker.confused) {
        const double atk =
            attacker.c.stats.atk * battle::calc::boostMultiplier(attacker.c.boosts.atk);
        const double def = std::max(
            1.0, attacker.c.stats.def * battle::calc::boostMultiplier(attacker.c.boosts.def));
        const double selfHit =
            std::floor(std::floor(std::floor(2.0 * attacker.c.level / 5.0 + 2.0) * 40.0 *
                                  atk / def) /
                       50.0) +
            2.0;
        if (rng) {
            // Sampled: 33% the mon whacks itself for the FULL self-hit and the
            // move is cancelled; otherwise it acts cleanly.
            if (chance(0.33)) {
                attacker.c.hpPercent -= static_cast<int>(
                    selfHit * 100.0 / std::max(1, attacker.c.stats.hp));
                return false;
            }
        } else {
            attacker.c.hpPercent -=
                static_cast<int>(0.33 * selfHit * 100.0 / std::max(1, attacker.c.stats.hp));
        }
        if (attacker.fainted()) return false;
    }
    attacker.lastMove = moveId;
    // The solver's Protect-block arm: the click was an attempt (lastMove
    // stands, Protect chains and Encore see it) but Protect swallowed it —
    // no damage, no effects, no Protean retype.
    if (forcedBlocked) return false;

    // Protean / Libero: the user BECOMES the move's type as it uses it — the
    // changed move gets fresh STAB and the user's DEFENSIVE typing is the new
    // single type until switch-out — but only ONCE per switch-in (gen 9);
    // later moves keep the first change's typing. Status moves change it too.
    // Tera locks the typing, so a terastallized user never fires it.
    if ((attacker.c.ability == "protean" || attacker.c.ability == "libero") &&
        !attacker.proteanUsed && attacker.c.teraType.empty() && !move->type.empty()) {
        attacker.baseTypes = attacker.c.types;  // applySwitch puts it back
        attacker.c.types = {move->type};
        attacker.proteanUsed = true;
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
        // Foe-targeted status moves are blanked outright by Good as Gold and
        // by Soundproof (sound flag); Prankster-boosted status fails into
        // Dark types (tera included). Self/side/field effects are unaffected.
        if (move->targetsFoe) {
            if (battle::calc::defenderImmuneToMove(defender.c, *move, move->type)) {
                return false;
            }
            if (attacker.c.ability == "prankster" &&
                hasType(effectiveTypes(defender.c), "Dark")) {
                return false;
            }
        }
        // Once-per-stay moves fail on a repeat during the same stay (No
        // Retreat clicked 4x in one audited game: 3 -fails at v=+174).
        if (isOncePerStayMove(moveId)) {
            if (contains(attacker.usedOnceMoves, moveId)) return false;
            attacker.usedOnceMoves.push_back(moveId);
        }
        // Self boosts.
        auto& b = attacker.c.boosts;
        b.atk = clampStage(b.atk + selfBoostDir * move->selfBoostAtk);
        b.spa = clampStage(b.spa + selfBoostDir * move->selfBoostSpa);
        b.def = clampStage(b.def + selfBoostDir * move->selfBoostDef);
        b.spd = clampStage(b.spd + selfBoostDir * move->selfBoostSpd);
        b.spe = clampStage(b.spe + selfBoostDir * move->selfBoostSpe);
        // Healing: per-move fraction (Rest is a full heal plus its 2-turn
        // sleep, priced by statusValue; Strength Sap approximated as 40).
        // TODO(drainFraction): flags.heal also covers drain moves (Drain
        // Punch, Giga Drain, ...), which this branch heals a flat 50% for —
        // they should heal move->drainFraction of the DAMAGE DEALT instead.
        // TODO(wishDelay): flags.heal also covers Wish, healed a flat 50%
        // on the click turn here — the real heal lands the turn AFTER.
        if (move->heals) {
            int heal = 50;
            if (moveId == "rest") {
                heal = 100;
                attacker.c.status = "slp";
                attacker.toxCounter = 0;  // Rest replaces tox: the ramp is gone
            } else if (moveId == "strengthsap") {
                heal = 40;  // defender-Atk-stat proxy
            }
            attacker.c.hpPercent = std::min(
                100, attacker.c.hpPercent + static_cast<int>(heal * actChance));
        }
        // Status infliction. EV mode: apply if likely (>=70% accuracy, no
        // coin-flip Protect). Sampled mode: roll the accuracy and the Protect
        // for real — a Will-O-Wisp is a live 15% whiff, not a certainty.
        // Forced mode: the 1v1 solver already priced accuracy into its
        // "landed" branch (pLand), so re-gating here double-counts it and a
        // Hypnosis-class (<70%) landed branch would never inflict.
        const bool inflictionLands =
            forceAct ? defenderProtectChance < 0.5
            : rng    ? chance(move->accuracyFraction()) &&
                        !(defenderProtectChance > 0 && chance(defenderProtectChance))
                     : move->accuracyFraction() >= 0.7 && defenderProtectChance < 0.5;
        if (!move->inflictsStatus.empty() && defender.c.status.empty() &&
            !defender.substitute && inflictionLands &&
            !statusImmune(defender, *move, move->inflictsStatus, dex)) {
            defender.c.status = move->inflictsStatus;
        }
        // Hazards / removal / screens / key volatiles.
        const std::string& id = moveId;
        if (id == "substitute" && !attacker.substitute && attacker.c.hpPercent > 25) {
            attacker.substitute = true;
            attacker.c.hpPercent -= 25;
        } else if (id == "leechseed" && !defender.substitute && inflictionLands &&
                   !hasType(effectiveTypes(defender.c), "Grass")) {
            // inflictionLands carries the 90% accuracy (rolled in sampled
            // mode) and the Protect gate; Grass immunity reads the CURRENT
            // typing — tera-Grass is immune, tera'd off Grass is not.
            defender.leechSeed = true;
        }
        if (id == "stealthrock") defSide.cond.stealthRock = true;
        else if (id == "spikes") defSide.cond.spikes = std::min(defSide.cond.spikes + 1, 3);
        else if (id == "toxicspikes") {
            defSide.cond.toxicSpikes = std::min(defSide.cond.toxicSpikes + 1, 2);
        } else if (id == "stickyweb") defSide.cond.stickyWeb = true;
        else if (id == "rapidspin" || id == "defog") {
            atkSide.cond.stealthRock = false;
            atkSide.cond.spikes = atkSide.cond.toxicSpikes = 0;
            atkSide.cond.stickyWeb = false;
            if (id == "defog") {
                defSide.cond.stealthRock = false;
                defSide.cond.spikes = defSide.cond.toxicSpikes = 0;
                defSide.cond.stickyWeb = false;
            }
        } else if (id == "reflect") atkSide.cond.reflect = true;
        else if (id == "lightscreen") atkSide.cond.lightScreen = true;
        else if (id == "auroraveil") atkSide.cond.auroraVeil = true;
        else if (id == "tailwind") atkSide.cond.tailwind = true;
        // Phazing: Roar/Whirlwind drag the defender out, clearing
        // boosts/volatiles/tox ramp and applying entry hazards via the normal
        // switch path. Both BYPASS a Substitute (Roar is sound, Whirlwind has
        // bypasssub) — only the damaging phazes are sub-blocked. The bot
        // clicked Dragon Dance 7x into a thrice-revealed Roar before the sim
        // modeled phazing at all.
        else if ((id == "roar" || id == "whirlwind") && defenderProtectChance < 0.5) {
            phazeOut(defSide, atkSide, dex);
        }
        // Haze resets every stat stage on the field (both actives).
        else if (id == "haze") {
            attacker.c.boosts.reset();
            defender.c.boosts.reset();
        }
        return false;
    }

    DamageContext ctx;
    ctx.weather = weather;
    ctx.terrain = terrain;
    ctx.defenderSide = &defSide.cond;
    ctx.defenderSwitchedIn = defenderSwitchedIn;  // Stakeout doubling
    const DamageEstimate est =
        battle::calc::estimateDamage(attacker.c, defender.c, *move, dex, ctx);
    // Weather-dependent accuracy (Thunder/Hurricane in rain, Blizzard in
    // snow), suppressed when an Air Lock / Cloud Nine active negates weather.
    const std::string effWeather =
        battle::calc::weatherNegated(attacker.c, defender.c) ? std::string() : weather;
    const double acc = battle::calc::moveAccuracy(*move, effWeather);
    // `hit` is the sampled connect verdict (accuracy roll, then Protect roll);
    // EV mode keeps it true and smears the probabilities into `dealt` instead.
    bool hit = true;
    double dealt;
    if (forcedDamagePercent >= 0) {
        // The 1v1 solver decided this branch's dice: exact damage, no
        // accuracy/act/confusion/Protect scaling (those are its branches).
        dealt = forcedDamagePercent;
    } else if (rng) {
        hit = chance(acc);
        if (hit && defenderProtectChance > 0 && chance(defenderProtectChance)) hit = false;
        dealt = hit ? std::uniform_real_distribution<double>(est.minPercent,
                                                             est.maxPercent)(*rng)
                    : 0.0;
    } else {
        dealt = est.expected() * acc;
        dealt *= actChance;                    // slp/frz/par: the move may not happen
        if (attacker.confused) dealt *= 0.67;  // the self-hit chance above
        // Protect: a fresh Protect blanks the hit outright; a consecutive one
        // only succeeds 1/3 of the time, so EV-scale instead of skipping.
        if (defenderProtectChance > 0) dealt *= 1.0 - defenderProtectChance;
    }
    // Substitute eats the hit before real HP (its body is 25% of max HP).
    const bool hadSub = defender.substitute;
    if (hadSub && dealt > 0) {
        const double absorbed = std::min(dealt, 25.0);
        if (dealt >= 25.0) defender.substitute = false;
        dealt -= absorbed;
    }
    defender.c.hpPercent = static_cast<int>(defender.c.hpPercent - dealt);
    // First real hit busts Mimikyu's Disguise: later sim turns deal full damage.
    if (dealt > 0) defender.c.disguiseBusted = true;

    // Recoil/drain are fractions of damage dealt in real HP; convert across HP pools.
    const double hpRatio =
        defender.c.stats.hp > 0 && attacker.c.stats.hp > 0
            ? static_cast<double>(defender.c.stats.hp) / attacker.c.stats.hp
            : 1.0;
    if (move->recoilFraction > 0) {
        attacker.c.hpPercent =
            static_cast<int>(attacker.c.hpPercent - dealt * move->recoilFraction * hpRatio);
    }
    if (move->drainFraction > 0) {
        attacker.c.hpPercent = std::min(
            100,
            static_cast<int>(attacker.c.hpPercent + dealt * move->drainFraction * hpRatio));
    }
    // Connect-gated chip (Life Orb, contact punishment) is EV-scaled by the
    // same accuracy/Protect fraction as the damage it accompanies — a 70%
    // move pays 70% of the expected helmet chip, matching sampled mode. In
    // forced mode the branch's dice already decided connect.
    const double evConnect =
        forcedDamagePercent >= 0 ? (forcedDamagePercent > 0 ? 1.0 : 0.0)
        : rng                    ? 1.0
                                 : acc * (1.0 - defenderProtectChance);
    // Life Orb chips the attacker 10% max HP whenever the move connects.
    if (attacker.c.item == "lifeorb" && est.expected() > 0 &&
        (rng ? hit : evConnect > 0)) {
        attacker.c.hpPercent -= static_cast<int>(10 * actChance * evConnect);
    }
    // Contact punishment (Rocky Helmet 1/6, Rough Skin / Iron Barbs 1/8);
    // a sampled miss makes no contact.
    if (move->makesContact && !attacker.fainted() &&
        (rng ? hit : evConnect > 0)) {
        if (defender.c.item == "rockyhelmet") {
            attacker.c.hpPercent -= static_cast<int>(16 * actChance * evConnect);
        }
        if (defender.c.ability == "roughskin" || defender.c.ability == "ironbarbs") {
            attacker.c.hpPercent -= static_cast<int>(12 * actChance * evConnect);
        }
    }
    // High-probability secondary statuses stick in the simulation (blocked by
    // a Substitute, even one this hit just broke, and by a successful Protect;
    // the act chance discounts them like everything else the move does).
    // est.maxDamage > 0: a move the target is outright immune to (Nuzzle into
    // a Ground type) delivers no secondary either.
    const bool secondaryProcs =
        rng ? hit && chance(move->secondaryChance)
            : move->secondaryChance * actChance >= 0.5 && defenderProtectChance < 0.5;
    if (!move->secondaryStatus.empty() && secondaryProcs && est.maxDamage > 0 &&
        !hadSub && defender.c.status.empty() &&
        !statusImmune(defender, *move, move->secondaryStatus, dex)) {
        defender.c.status = move->secondaryStatus;
    }
    // Phazing hits: Dragon Tail / Circle Throw drag the survivor out (blocked
    // by a Substitute, even one this hit just broke); Clear Smog resets the
    // target's boosts. Both are gated like other boolean effects.
    if (!defender.fainted() &&
        (rng ? hit : actChance >= 0.5 && defenderProtectChance < 0.5)) {
        if ((moveId == "dragontail" || moveId == "circlethrow") && !hadSub &&
            !defender.substitute) {
            phazeOut(defSide, atkSide, dex);
        } else if (moveId == "clearsmog" && !hadSub) {
            defender.c.boosts.reset();
        }
    }
    // Self stat changes of damaging moves (Leaf Storm -2 SpA, Superpower
    // -1 Atk/-1 Def...), inverted into free setup by Contrary above. Gated on
    // the act chance: a mostly-immobilized attacker mostly doesn't get them.
    if (!attacker.fainted() && actChance >= 0.5 &&
        (move->selfBoostAtk != 0 || move->selfBoostSpa != 0 || move->selfBoostDef != 0 ||
         move->selfBoostSpd != 0 || move->selfBoostSpe != 0)) {
        auto& b = attacker.c.boosts;
        b.atk = clampStage(b.atk + selfBoostDir * move->selfBoostAtk);
        b.spa = clampStage(b.spa + selfBoostDir * move->selfBoostSpa);
        b.def = clampStage(b.def + selfBoostDir * move->selfBoostDef);
        b.spd = clampStage(b.spd + selfBoostDir * move->selfBoostSpd);
        b.spe = clampStage(b.spe + selfBoostDir * move->selfBoostSpe);
    }
    // KO-triggered snowball abilities: Moxie / Chilling Neigh +1 Atk, Grim
    // Neigh +1 SpA, Beast Boost +1 to the best raw stat (4 of 10 audited
    // losses were snowballs the sim priced at zero).
    if (defender.fainted() && !attacker.fainted()) {
        const std::string& ab = attacker.c.ability;
        auto& b = attacker.c.boosts;
        if (ab == "moxie" || ab == "chillingneigh" || ab == "asoneglastrier") {
            b.atk = clampStage(b.atk + 1);
        } else if (ab == "grimneigh" || ab == "asonespectrier") {
            b.spa = clampStage(b.spa + 1);
        } else if (ab == "beastboost") {
            const auto& st = attacker.c.stats;
            int* best = &b.atk;
            int bestStat = st.atk;
            if (st.def > bestStat) { bestStat = st.def; best = &b.def; }
            if (st.spa > bestStat) { bestStat = st.spa; best = &b.spa; }
            if (st.spd > bestStat) { bestStat = st.spd; best = &b.spd; }
            if (st.spe > bestStat) { bestStat = st.spe; best = &b.spe; }
            *best = clampStage(*best + 1);
        }
    }
    return defender.fainted();
}

// Everything that greets a mon on entry, in server order: hazards first,
// then ability triggers (Imposter transform, Intimidate) — so hazard chip and
// Toxic Spikes grounding read the mon's OWN typing, not a copied one. Shared
// by applySwitch and replaceFainted so post-KO replacements pay hazards too.
void entryEffects(SimSide& side, SimSide& otherSide, const data::Dex& dex) {
    SimMon& m = side.mons[side.active];
    if (side.cond.stealthRock) {
        m.c.hpPercent -= static_cast<int>(stealthRockDamage(m, dex));
    }
    if (m.c.item != "heavydutyboots" && m.c.ability != "magicguard" && isGrounded(m) &&
        side.cond.spikes > 0) {
        m.c.hpPercent -= side.cond.spikes == 1 ? 12 : side.cond.spikes == 2 ? 16 : 25;
    }
    // Sticky Web: grounded switch-ins arrive at -1 Spe (not damage, so Magic
    // Guard doesn't help; Boots do).
    if (side.cond.stickyWeb && isGrounded(m) && m.c.item != "heavydutyboots") {
        m.c.boosts.spe = std::max(-6, m.c.boosts.spe - 1);
    }
    // Toxic Spikes: a grounded Poison-type absorbs the layers; other grounded
    // non-Steel mons without Boots are poisoned (badly at 2 layers).
    if (side.cond.toxicSpikes > 0 && isGrounded(m)) {
        if (hasType(m.c.types, "Poison")) {
            side.cond.toxicSpikes = 0;
        } else if (!hasType(m.c.types, "Steel") && m.c.item != "heavydutyboots" &&
                   m.c.status.empty()) {
            m.c.status = side.cond.toxicSpikes >= 2 ? "tox" : "psn";
        }
    }
    if (m.fainted()) return;  // hazards can finish the switch-in
    // Impostor: a Ditto entering copies the opposing active on arrival —
    // stats (not HP), types, CURRENT boosts, moves, ability. Without this the
    // search boosted freely with a revealed Ditto waiting to clone the sweep.
    const SimMon& mirror = otherSide.mons[otherSide.active];
    if (m.c.ability == "imposter" && !mirror.fainted()) {
        const int hpStat = m.c.stats.hp;  // Transform keeps the user's HP
        m.c.stats = mirror.c.stats;
        m.c.stats.hp = hpStat;
        m.c.types = mirror.c.types;
        m.c.boosts = mirror.c.boosts;
        m.moves = mirror.moves;
        m.c.ability = mirror.c.ability;
    }
    // Intimidate greets the opposing active.
    if (m.c.ability == "intimidate") {
        SimMon& opp = otherSide.mons[otherSide.active];
        if (!opp.fainted() && opp.c.ability != "unaware") {
            opp.c.boosts.atk = std::max(-6, opp.c.boosts.atk - 1);
        }
    }
}

// Greedy replacement after a faint: best expected damage into their active.
void replaceFainted(SimSide& side, SimSide& other, const std::string& weather, const std::string& terrain,
                    const data::Dex& dex) {
    if (!side.mons[side.active].fainted()) return;
    double best = -1;
    size_t bestIdx = side.active;
    for (size_t i = 0; i < side.mons.size(); ++i) {
        if (i == side.active || side.mons[i].fainted()) continue;
        double score = 0;
        const SimMon& oppActive = other.mons[other.active];
        for (const auto& mId : side.mons[i].moves) {
            if (const data::MoveData* m = dex.move(mId)) {
                DamageContext ctx;
                ctx.weather = weather;
                ctx.terrain = terrain;
                score = std::max(score,
                                 battle::calc::estimateDamage(side.mons[i].c, oppActive.c,
                                                              *m, dex, ctx)
                                     .expected());
            }
        }
        if (score > best) {
            best = score;
            bestIdx = i;
        }
    }
    if (bestIdx != side.active) {
        // The faint is a switch-out too, so the Protean/Libero retype ends here
        // exactly as it does in applySwitch. This path swaps the active
        // directly and used to skip the restore, leaving the fainted mon its
        // phantom single typing on the bench — and Revival Blessing can put
        // that mon back on the field, where the phantom typing feeds the
        // hazard math (Stealth Rock effectiveness, Spikes grounding).
        SimMon& gone = side.mons[side.active];
        if (!gone.baseTypes.empty()) {
            gone.c.types = gone.baseTypes;
            gone.baseTypes.clear();
        }
        gone.proteanUsed = false;  // Protean/Libero re-arms for the next stay
        // Death ends the volatiles too — Revival Blessing can put this mon
        // back in, and it must not return with its death-stay substitute,
        // seed, tox ramp, or once-per-stay history.
        gone.substitute = gone.leechSeed = gone.confused = gone.encored = false;
        gone.toxCounter = 0;
        gone.lastMove.clear();
        gone.usedOnceMoves.clear();
        side.active = bestIdx;
        side.mons[side.active].c.boosts.reset();
        // The replacement pays entry like any switch-in: hazards, then
        // Imposter/Intimidate — a post-KO switch-in does NOT arrive clean.
        entryEffects(side, other, dex);
    }
}

void endOfTurn(SimSide& side, SimSide& other) {
    // Delayed-move locks tick down whether or not the active survived.
    if (side.futureSightPending > 0) --side.futureSightPending;
    if (side.wishPending > 0) --side.wishPending;
    SimMon& m = side.mons[side.active];
    if (m.fainted()) return;
    // Magic Guard takes no residual damage at all (status, Leech Seed);
    // Poison Heal turns its poison into 12.5%/turn RECOVERY — the audited
    // sign error charged a tox'd Poison Heal mon residual damage instead and
    // the sim fed it kills all game (a 6-0).
    const bool magicGuard = m.c.ability == "magicguard";
    const bool poisonHeal =
        m.c.ability == "poisonheal" && (m.c.status == "psn" || m.c.status == "tox");
    if (poisonHeal) {
        m.c.hpPercent = std::min(100, m.c.hpPercent + 12);
        if (m.c.status == "tox") ++m.toxCounter;  // the ramp still ticks silently
    } else {
        if ((m.c.status == "brn" || m.c.status == "psn") && !magicGuard) {
            m.c.hpPercent -= 6;
        }
        if (m.c.status == "tox") {
            // Real toxic ramp: 6.25% x turns served. Switching out resets the
            // counter, so the sim can discover switching as a cure.
            ++m.toxCounter;
            if (!magicGuard) m.c.hpPercent -= static_cast<int>(6.25 * m.toxCounter);
        }
    }
    if (m.leechSeed && !magicGuard) {
        m.c.hpPercent -= 12;
        // The seed drain feeds the other side's active (audit: ignoring the
        // heal made Leech Seed stall look beatable by staying in).
        SimMon& seeder = other.mons[other.active];
        if (!seeder.fainted()) seeder.c.hpPercent = std::min(100, seeder.c.hpPercent + 12);
    }
    if (m.c.item == "leftovers" || m.c.item == "blacksludge") {
        m.c.hpPercent = std::min(100, m.c.hpPercent + 6);
    }
    // Speed Boost: +1 Spe at every end of turn (capped +6). The sim priced
    // Blaziken/Yanmega-class sweepers at their base speed tier forever.
    if (m.c.ability == "speedboost") {
        m.c.boosts.spe = std::min(6, m.c.boosts.spe + 1);
    }
}

double actionPriority(const SimSide& side, const Action& a, const data::Dex& dex,
                      const std::string& terrain) {
    if (a.kind == Action::Switch) return 100;  // switches resolve before moves
    const data::MoveData* m = dex.move(a.moveId);
    if (!m) return 0;
    return movePriorityOf(side.mons[side.active], *m, a.moveId, terrain);
}

void applySwitch(SimSide& side, SimSide& otherSide, const Action& a, const data::Dex& dex) {
    if (a.kind != Action::Switch || a.switchTo >= side.mons.size()) return;
    if (side.mons[a.switchTo].fainted()) return;
    SimMon& out = side.mons[side.active];
    out.substitute = out.leechSeed = out.confused = out.encored = false;  // volatiles end
    out.toxCounter = 0;  // the toxic ramp restarts after a switch
    out.lastMove.clear();
    out.usedOnceMoves.clear();  // No Retreat-class moves work again next stay
    // Protean/Libero: the retype ENDS when its user leaves the field (gen 9),
    // so the pre-retype typing comes back. Without this the bench mon kept the
    // phantom single type for the rest of the search — and bench typing is
    // live (Stealth Rock 2x vs 0.5x, Spikes grounding, Toxic Spikes
    // absorption all read off it the moment the mon comes back in).
    if (!out.baseTypes.empty()) {
        out.c.types = out.baseTypes;
        out.baseTypes.clear();
    }
    out.proteanUsed = false;    // Protean/Libero re-arms for the next stay
    // Stat stages don't follow a mon to the bench: without this reset the
    // bench sweep census read phantom +N stages off previously-active mons.
    out.c.boosts.reset();
    if (out.c.ability == "regenerator" && !out.fainted()) {
        out.c.hpPercent = std::min(100, out.c.hpPercent + 33);
    }
    side.active = a.switchTo;
    side.mons[side.active].c.boosts.reset();
    // Hazards first, then Imposter/Intimidate (server order — the copied
    // typing must not decide Spikes grounding or SR effectiveness).
    entryEffects(side, otherSide, dex);
}

}  // namespace

SimState applyTurnPrelude(const SimState& s, const Action& ours, const Action& theirs,
                          const data::Dex& dex) {
    SimState next = s;
    applySwitch(next.us, next.them, ours, dex);
    applySwitch(next.them, next.us, theirs, dex);
    // Terastallization happens at turn start, before moves resolve.
    const auto applyTera = [](SimSide& side, const Action& a) {
        if (a.kind == Action::Move && a.tera && side.teraAvailable && !side.teraUsed) {
            SimMon& m = side.mons[side.active];
            if (!m.pendingTeraType.empty()) {
                m.c.teraType = m.pendingTeraType;
                side.teraUsed = true;
                side.teraAvailable = false;
            }
        }
    };
    applyTera(next.us, ours);
    applyTera(next.them, theirs);
    return next;
}

SimState simulateTurn(const SimState& s, const Action& ours, const Action& theirs,
                      const data::Dex& dex, std::mt19937* rng) {
    SimState next = applyTurnPrelude(s, ours, theirs, dex);
    next.turn = s.turn + 1;  // policy prior's turn feature tracks sim depth

    struct Turn {
        bool us;
        const Action* action;
        double priority;
        double speed;
    };
    const double ourSpe = battle::calc::effectiveSpeed(next.us.mons[next.us.active].c,
                                                       next.us.cond.tailwind, next.weather);
    const double theirSpe = battle::calc::effectiveSpeed(
        next.them.mons[next.them.active].c, next.them.cond.tailwind, next.weather);
    std::vector<Turn> order{
        {true, &ours, actionPriority(next.us, ours, dex, next.terrain), ourSpe},
        {false, &theirs, actionPriority(next.them, theirs, dex, next.terrain), theirSpe}};
    std::stable_sort(order.begin(), order.end(), [](const Turn& a, const Turn& b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        return a.speed > b.speed;
    });

    // Protect blocks moves aimed at its user this turn. Success probability is
    // decided by the PRE-turn lastMove (a consecutive Protect succeeds 1/3);
    // it must be captured before applyMove overwrites lastMove below.
    const auto protectChanceOf = [](const SimSide& side, const Action& a) {
        if (a.kind != Action::Move || a.moveId != "protect") return 0.0;
        return side.mons[side.active].lastMove == "protect" ? 1.0 / 3.0 : 1.0;
    };
    const double usProtected = protectChanceOf(next.us, ours);
    const double themProtected = protectChanceOf(next.them, theirs);

    for (const auto& turn : order) {
        if (turn.action->kind != Action::Move || turn.action->moveId.empty()) continue;
        SimSide& atk = turn.us ? next.us : next.them;
        SimSide& def = turn.us ? next.them : next.us;
        if (atk.mons[atk.active].fainted()) continue;  // died before moving: move cancelled
        // Sucker Punch only works if the target's QUEUED action is a damaging
        // move (server: moves.ts suckerpunch onTry). Sleep/freeze are resolved
        // at the TARGET's execution point, long after our +1 priority landed,
        // so they do NOT make it fail — and the sleeper's lost turn is already
        // EV-discounted by actChance, so vetoing here double-counted it and
        // took away the move's best use case (a sleeping setup mon).
        const Action* defAct = turn.us ? &theirs : &ours;
        if (turn.action->moveId == "suckerpunch") {
            const data::MoveData* dm =
                defAct->kind == Action::Move ? dex.move(defAct->moveId) : nullptr;
            // Also fails when the target already took its turn slot (server
            // onTry: the target must still be ABOUT to use a damaging move).
            const bool targetAlreadyMoved =
                &turn != &order[0] && defAct->kind == Action::Move;
            if (!dm || dm->category == data::MoveCategory::Status || targetAlreadyMoved) {
                continue;  // fails
            }
        }
        applyMove(atk, def, turn.action->moveId, next.weather, next.terrain, dex,
                  /*defenderSwitchedIn=*/defAct->kind == Action::Switch,
                  /*defenderProtectChance=*/turn.us ? themProtected : usProtected, rng);
        // Replacements happen at end of turn (replaceFainted below), so a
        // KO'd side's queued move stays cancelled.
    }

    endOfTurn(next.us, next.them);
    endOfTurn(next.them, next.us);
    replaceFainted(next.us, next.them, next.weather, next.terrain, dex);
    replaceFainted(next.them, next.us, next.weather, next.terrain, dex);
    // Their stay streak, settled AFTER replaceFainted so a post-faint
    // replacement counts as a fresh mon: any change of their active — chosen
    // switch, drag, or replacement — restarts the count at 0.
    next.themStayStreak =
        (theirs.kind == Action::Switch || next.them.active != s.them.active)
            ? 0
            : s.themStayStreak + 1;
    return next;
}

SimState simulateTurnForced(const SimState& s, const Action& ours, const Action& theirs,
                            const ForcedClick& oursF, const ForcedClick& theirsF,
                            const data::Dex& dex, bool themFirstOnTie) {
    // Mirrors simulateTurn's sequencing exactly (prelude -> ordered clicks ->
    // end-of-turn -> replacements); differences are confined to the dice:
    // a side whose ForcedClick says acts=false simply never moves, and a
    // forced damagePercent flows into applyMove unscaled.
    SimState next = applyTurnPrelude(s, ours, theirs, dex);
    next.turn = s.turn + 1;

    struct Turn {
        bool us;
        const Action* action;
        const ForcedClick* forced;
        double priority;
        double speed;
    };
    const double ourSpe = battle::calc::effectiveSpeed(next.us.mons[next.us.active].c,
                                                       next.us.cond.tailwind, next.weather);
    const double theirSpe = battle::calc::effectiveSpeed(
        next.them.mons[next.them.active].c, next.them.cond.tailwind, next.weather);
    std::vector<Turn> order{
        {true, &ours, &oursF, actionPriority(next.us, ours, dex, next.terrain), ourSpe},
        {false, &theirs, &theirsF, actionPriority(next.them, theirs, dex, next.terrain),
         theirSpe}};
    // The solver branches speed ties itself; stable_sort's insertion order is
    // the deterministic us-first arm, this swap is the them-first arm.
    if (themFirstOnTie) std::swap(order[0], order[1]);
    std::stable_sort(order.begin(), order.end(), [](const Turn& a, const Turn& b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        return a.speed > b.speed;
    });

    const auto protectChanceOf = [](const SimSide& side, const Action& a) {
        if (a.kind != Action::Move || a.moveId != "protect") return 0.0;
        return side.mons[side.active].lastMove == "protect" ? 1.0 / 3.0 : 1.0;
    };
    const double usProtected = protectChanceOf(next.us, ours);
    const double themProtected = protectChanceOf(next.them, theirs);

    for (const auto& turn : order) {
        if (turn.action->kind != Action::Move || turn.action->moveId.empty()) continue;
        if (!turn.forced->acts) continue;  // this branch: the click never happens
        SimSide& atk = turn.us ? next.us : next.them;
        SimSide& def = turn.us ? next.them : next.us;
        if (atk.mons[atk.active].fainted()) continue;
        const Action* defAct = turn.us ? &theirs : &ours;
        if (turn.action->moveId == "suckerpunch") {
            const data::MoveData* dm =
                defAct->kind == Action::Move ? dex.move(defAct->moveId) : nullptr;
            const bool targetAlreadyMoved =
                &turn != &order[0] && defAct->kind == Action::Move;
            if (!dm || dm->category == data::MoveCategory::Status || targetAlreadyMoved) {
                continue;
            }
        }
        applyMove(atk, def, turn.action->moveId, next.weather, next.terrain, dex,
                  /*defenderSwitchedIn=*/defAct->kind == Action::Switch,
                  /*defenderProtectChance=*/turn.us ? themProtected : usProtected,
                  /*rng=*/nullptr, turn.forced->damagePercent, /*forceAct=*/true,
                  /*forcedBlocked=*/turn.forced->blocked);
    }

    endOfTurn(next.us, next.them);
    endOfTurn(next.them, next.us);
    replaceFainted(next.us, next.them, next.weather, next.terrain, dex);
    replaceFainted(next.them, next.us, next.weather, next.terrain, dex);
    next.themStayStreak =
        (theirs.kind == Action::Switch || next.them.active != s.them.active)
            ? 0
            : s.themStayStreak + 1;
    return next;
}

}  // namespace bot::search
