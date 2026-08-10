#include "bot/search.h"

#include <algorithm>
#include <cmath>
#include <random>

namespace bot::search {

namespace {

using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

bool hasType(const std::vector<std::string>& types, const std::string& t) {
    return std::find(types.begin(), types.end(), t) != types.end();
}

// --- poke-engine evaluator weights (see docs/strategy.md) ---
constexpr double kAlive = 30, kHasItem = 10, kHidden = 140;  // hidden = alive+hp+item
constexpr double kSR = 10, kSpikesLayer = 7, kTSpikes = 7, kWeb = 25;
constexpr double kReflect = 20, kLightScreen = 20, kAuroraVeil = 40, kTailwind = 7;
const double kBoostCurve[7] = {0, 1.0, 2.0, 2.5, 3.0, 3.15, 3.3};

double boostValue(int stage, double weight) {
    const double curve = kBoostCurve[std::min(std::abs(stage), 6)];
    return (stage >= 0 ? 1 : -1) * weight * curve;
}

double statusValue(const SimMon& m) {
    const std::string& st = m.c.status;
    if (st.empty()) return 0;
    const std::string& a = m.c.ability;
    if (st == "frz") return -40;
    if (st == "tox" || st == "psn") {
        if (a == "poisonheal") return 15;  // status abusers WANT their status
        if (a == "guts" || a == "marvelscale" || a == "quickfeet" || a == "toxicboost" ||
            a == "magicguard") {
            return 10;
        }
        return st == "tox" ? -30 : -10;
    }
    if (st == "slp" || st == "par") return -25;
    if (st == "brn") {
        if (a == "guts" || a == "marvelscale" || a == "quickfeet") return 50;
        return m.c.stats.atk >= m.c.stats.spa ? -25 : -12;
    }
    return 0;
}

// SR entry damage as % of max HP; also used by applySwitch so the search's
// switch costs agree with the evaluator.
double stealthRockDamage(const SimMon& m, const data::Dex& dex) {
    if (m.c.item == "heavydutyboots" || m.c.ability == "magicguard") return 0;
    return 12.5 * dex.effectiveness("Rock", m.c.types);
}

bool isGrounded(const SimMon& m) {
    return !hasType(m.c.types, "Flying") && m.c.ability != "levitate" &&
           m.c.item != "airballoon";
}

double sideScore(const SimSide& side, const data::Dex& dex) {
    double score = 0;
    for (size_t i = 0; i < side.mons.size(); ++i) {
        const SimMon& m = side.mons[i];
        if (m.fainted()) continue;

        double monScore = m.c.hpPercent;
        if (!m.c.item.empty()) monScore += kHasItem;
        monScore += statusValue(m);

        // Hazard exposure per living mon.
        if (m.c.item != "heavydutyboots" && m.c.ability != "magicguard") {
            if (side.cond.stealthRock) {
                monScore -= kSR * std::min(4.0, dex.effectiveness("Rock", m.c.types) * 2);
            }
            if (isGrounded(m)) {
                monScore -= kSpikesLayer * side.cond.spikes;
                monScore -= kTSpikes * side.cond.toxicSpikes;
                if (side.cond.stickyWeb) monScore -= kWeb;
            }
        }

        // Clamp before adding kAlive: a badly-statused low-HP mon must never
        // score negative, or the search would prefer NOT finishing it off.
        score += kAlive + std::max(0.0, monScore);

        if (i == side.active) {
            const auto& b = m.c.boosts;
            // Boosts on a mon about to die are mostly phantom value: scale the
            // bonus by survival so a 17%-HP mon's Take Heart isn't worth the
            // same +45 as a healthy sweeper's.
            const double survival = std::min(1.0, std::max(0, m.c.hpPercent) / 50.0);
            score += survival * (boostValue(b.atk, 30) + boostValue(b.spa, 30) +
                                 boostValue(b.spe, 30) + boostValue(b.def, 15) +
                                 boostValue(b.spd, 15));
            if (m.substitute) score += 40;
            if (m.leechSeed) score -= 30;
            if (m.confused) score -= 20;
        }
    }
    if (side.cond.reflect) score += kReflect;
    if (side.cond.lightScreen) score += kLightScreen;
    if (side.cond.auroraVeil) score += kAuroraVeil;
    if (side.cond.tailwind) score += kTailwind;
    // poke-engine USED_TERA: tera is a resource — but 75 pts priced starting a
    // tera row at p=0.28 in the MCTS sigmoid and starved every tera line; 25
    // keeps the resource priced without forbidding it.
    if (side.teraUsed) score -= 25;
    score += side.hiddenCount * kHidden;
    return score;
}

// The target's defensive typing (tera replaces the originals entirely).
std::vector<std::string> effectiveTypes(const battle::calc::Combatant& c) {
    return c.teraType.empty() ? c.types : std::vector<std::string>{c.teraType};
}

// `move` is the move CARRYING the status (the status move itself, or the
// damaging move whose secondary it is): a status move that respects type
// immunity is blanked by the type chart for its OWN type — Thunder Wave is
// Electric and fails into Ground types, tera included (audit: T-Wave clicked
// into a tera-Ground repeatedly).
bool statusImmune(const SimMon& target, const data::MoveData& move,
                  const std::string& st, const data::Dex& dex) {
    const std::vector<std::string> types = effectiveTypes(target.c);
    if (move.respectsTypeImmunity && dex.effectiveness(move.type, types) == 0.0) {
        return true;
    }
    if ((st == "psn" || st == "tox") &&
        (hasType(types, "Poison") || hasType(types, "Steel"))) {
        return true;
    }
    if (st == "brn" && hasType(types, "Fire")) return true;
    if (st == "par" && hasType(types, "Electric")) return true;
    return false;
}

int clampStage(int v) {
    return std::clamp(v, -6, 6);
}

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

bool contains(const std::vector<std::string>& list, const std::string& v) {
    return std::find(list.begin(), list.end(), v) != list.end();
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
               bool forceAct = false) {
    SimMon& attacker = atkSide.mons[atkSide.active];
    SimMon& defender = defSide.mons[defSide.active];
    const data::MoveData* move = dex.move(moveId);
    if (!move || attacker.fainted() || defender.fainted()) return false;
    attacker.lastMove = moveId;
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
        const bool inflictionLands =
            rng ? chance(move->accuracyFraction()) &&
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
        } else if (id == "leechseed" && !defender.substitute &&
                   defenderProtectChance < 0.5 && !hasType(defender.c.types, "Grass")) {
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
        // Phazing: Roar/Whirlwind drag the defender out (blocked by its
        // Substitute), clearing boosts/volatiles/tox ramp and applying entry
        // hazards via the normal switch path. The bot clicked Dragon Dance 7x
        // into a thrice-revealed Roar before the sim modeled this.
        else if ((id == "roar" || id == "whirlwind") && !defender.substitute &&
                 defenderProtectChance < 0.5) {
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
    // Life Orb chips the attacker 10% max HP whenever the move connects
    // (EV-scaled with the act chance, like the damage it accompanies).
    if (attacker.c.item == "lifeorb" && est.expected() > 0 &&
        (rng ? hit : defenderProtectChance < 1.0)) {
        attacker.c.hpPercent -= static_cast<int>(10 * actChance);
    }
    // Contact punishment (Rocky Helmet 1/6, Rough Skin / Iron Barbs 1/8);
    // a sampled miss makes no contact.
    if (move->makesContact && !attacker.fainted() &&
        (rng ? hit : defenderProtectChance < 1.0)) {
        if (defender.c.item == "rockyhelmet") {
            attacker.c.hpPercent -= static_cast<int>(16 * actChance);
        }
        if (defender.c.ability == "roughskin" || defender.c.ability == "ironbarbs") {
            attacker.c.hpPercent -= static_cast<int>(12 * actChance);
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

// Greedy replacement after a faint: best expected damage into their active.
void replaceFainted(SimSide& side, const SimSide& other, const std::string& weather, const std::string& terrain,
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
        side.active = bestIdx;
        side.mons[side.active].c.boosts.reset();
        // Impostor on the replacement too (same copy as applySwitch).
        SimMon& in = side.mons[side.active];
        const SimMon& mirror = other.mons[other.active];
        if (in.c.ability == "imposter" && !mirror.fainted()) {
            const int hpStat = in.c.stats.hp;
            in.c.stats = mirror.c.stats;
            in.c.stats.hp = hpStat;
            in.c.types = mirror.c.types;
            in.c.boosts = mirror.c.boosts;
            in.moves = mirror.moves;
            in.c.ability = mirror.c.ability;
        }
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

double actionPriority(const SimSide& side, const Action& a, const data::Dex& dex) {
    if (a.kind == Action::Switch) return 100;  // switches resolve before moves
    const data::MoveData* m = dex.move(a.moveId);
    return m ? m->priority : 0;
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
    // Impostor: a Ditto entering copies the opposing active on arrival —
    // stats (not HP), types, CURRENT boosts, moves, ability. Without this the
    // search boosted freely with a revealed Ditto waiting to clone the sweep.
    {
        SimMon& in = side.mons[side.active];
        const SimMon& mirror = otherSide.mons[otherSide.active];
        if (in.c.ability == "imposter" && !mirror.fainted()) {
            const int hpStat = in.c.stats.hp;  // Transform keeps the user's HP
            in.c.stats = mirror.c.stats;
            in.c.stats.hp = hpStat;
            in.c.types = mirror.c.types;
            in.c.boosts = mirror.c.boosts;
            in.moves = mirror.moves;
            in.c.ability = mirror.c.ability;
        }
    }
    // Entry hazards chip the incoming mon — same math as the evaluator.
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
    // Intimidate greets the opposing active.
    if (m.c.ability == "intimidate" && !m.fainted()) {
        SimMon& opp = otherSide.mons[otherSide.active];
        if (!opp.fainted() && opp.c.ability != "unaware") {
            opp.c.boosts.atk = std::max(-6, opp.c.boosts.atk - 1);
        }
    }
}

std::vector<Action> legalActions(const SimSide& side, bool allowSwitch,
                                 const data::Dex& dex) {
    std::vector<Action> actions;
    const SimMon& active = side.mons[side.active];
    if (!active.fainted()) {
        for (const auto& mId : active.moves) {
            actions.push_back({Action::Move, mId, 0, false});
            // Terastallizing is a search action for EVERY move: defensive tera
            // alongside a status/utility click is a real line (the old
            // basePower>0 gate hid it from the search entirely).
            if (side.teraAvailable && !side.teraUsed &&
                !active.pendingTeraType.empty()) {
                actions.push_back({Action::Move, mId, 0, true});
            }
        }
    }
    if (allowSwitch) {
        for (size_t i = 0; i < side.mons.size(); ++i) {
            if (i != side.active && !side.mons[i].fainted() &&
                !side.mons[i].rootSwitchVeto) {
                actions.push_back({Action::Switch, "", i, false});
            }
        }
    }
    return actions;
}

// Quick 1-turn heuristic for pruning deeper plies.
double quickScore(const SimState& s, const Action& a, bool ours, const data::Dex& dex) {
    const SimSide& atk = ours ? s.us : s.them;
    const SimSide& def = ours ? s.them : s.us;
    // Keep switches competitive but not dominant. OPPONENT switches are worth
    // more (30): with the sampled bench their pivots are real rows now, and at
    // 20 they were pruned before deeper plies could see the counter-switch.
    if (a.kind == Action::Switch) return ours ? 20 : 30;
    const data::MoveData* m = dex.move(a.moveId);
    if (!m) return 0;
    if (m->category == data::MoveCategory::Status) {
        // Opponent setup must survive depth pruning: a flat 25 let Swords
        // Dance rows get culled, so deeper plies never saw the sweep coming.
        if (!ours && m->selfBoostSum > 0) return 45;
        return 25;
    }
    DamageContext ctx;
    ctx.weather = s.weather;
    ctx.terrain = s.terrain;
    double v = battle::calc::estimateDamage(atk.mons[atk.active].c, def.mons[def.active].c,
                                            *m, dex, ctx)
                   .expected();
    // A Contrary mon's Leaf Storm-class drop is really setup: give the row
    // the same pruning protection a Swords Dance gets.
    if (atk.mons[atk.active].c.ability == "contrary" && m->selfBoostSum < 0) v += 45;
    return v;
}

void pruneActions(std::vector<Action>& actions, const SimState& s, bool ours, size_t keep,
                  const data::Dex& dex) {
    if (actions.size() <= keep) return;
    std::stable_sort(actions.begin(), actions.end(), [&](const Action& a, const Action& b) {
        return quickScore(s, a, ours, dex) > quickScore(s, b, ours, dex);
    });
    actions.resize(keep);
}

double searchValue(const SimState& s, const data::Dex& dex, int depth);

// A move that provably does nothing from this position (Glare on a paralyzed
// target, hazards already up, healing at full...). These pollute the search:
// under maximin their worst case often equals a real move's, so they must be
// filtered out, not out-scored.
bool uselessMove(const SimState& s, bool ours, const std::string& moveId,
                 const data::Dex& dex) {
    const data::MoveData* m = dex.move(moveId);
    if (!m) return false;
    const SimSide& atkSide = ours ? s.us : s.them;
    const SimSide& defSide = ours ? s.them : s.us;
    const SimMon& user = atkSide.mons[atkSide.active];
    const SimMon& target = defSide.mons[defSide.active];

    // Delayed-move re-click while one is pending is a provable -fail (audit:
    // Future Sight clicked twice in a row). Checked before the damage branch —
    // Future Sight is a damaging move.
    if ((moveId == "futuresight" || moveId == "doomdesire") &&
        atkSide.futureSightPending > 0) {
        return true;
    }
    if (moveId == "wish" && atkSide.wishPending > 0) return true;

    // Damaging move that provably does ZERO into the current target (type or
    // revealed-ability immunity): hard-veto. Observed: EQ into a Levitate
    // Weezing ten turns straight because all-lines-lost noise let it win UCB.
    if (m->category != data::MoveCategory::Status) {
        battle::calc::DamageContext ctx;
        ctx.weather = s.weather;
        ctx.terrain = s.terrain;
        return battle::calc::estimateDamage(user.c, target.c, *m, dex, ctx).maxDamage == 0;
    }

    // Once-per-stay moves fail on a repeat during the same stay: the clicks
    // are provable no-ops (No Retreat was clicked 4x — 3 -fails — at v=+174).
    if (isOncePerStayMove(moveId) && contains(user.usedOnceMoves, moveId)) return true;

    // Provable -fails the sim doesn't model (S31 g267: Rest clicked at full
    // HP x7 and Sleep Talk clicked awake x15 inside one 65-turn loss).
    if (moveId == "rest" && user.c.hpPercent >= 100) return true;
    if (moveId == "sleeptalk" && user.c.status != "slp") return true;

    // What incoming damage does the user face this turn? Setup and recovery
    // while losing the race were clicked ~10 times across the audited games.
    double incoming = 0;         // worst case (max roll) — lethal-race checks
    double incomingTypical = 0;  // expected roll — heal-vs-chip arithmetic
    for (const auto& mid : target.moves) {
        if (const data::MoveData* tm = dex.move(mid)) {
            battle::calc::DamageContext ctx;
            ctx.weather = s.weather;
            ctx.terrain = s.terrain;
            const battle::calc::DamageEstimate est =
                battle::calc::estimateDamage(target.c, user.c, *tm, dex, ctx);
            incoming = std::max(incoming, est.maxPercent);
            incomingTypical =
                std::max(incomingTypical, est.expected() * tm->accuracyFraction());
        }
    }

    // Powder moves: Grass-types, Overcoat, and Safety Goggles are immune
    // (audit: Spored a Grass-type twice in one loss).
    if (m->isPowder) {
        const std::vector<std::string> tTypes = effectiveTypes(target.c);
        if (hasType(tTypes, "Grass") || target.c.ability == "overcoat" ||
            target.c.item == "safetygoggles") {
            return true;
        }
    }

    // Foe-targeted status clicks that provably fail: Good as Gold blanks
    // them, Soundproof blocks sound-flag ones, and a Prankster user's status
    // moves fail into Dark types (tera included).
    if (m->targetsFoe) {
        if (battle::calc::defenderImmuneToMove(target.c, *m, m->type)) return true;
        if (user.c.ability == "prankster" &&
            hasType(effectiveTypes(target.c), "Dark")) {
            return true;
        }
    }

    // TODO(drainFraction/wishDelay): twin of the applyMove heal TODOs —
    // flags.heal also covers drain moves (heal is a fraction of DAMAGE DEALT,
    // not a flat 50) and Wish (its heal lands the turn AFTER the click).
    if (m->heals) {
        if (user.c.hpPercent >= 100 || incoming >= user.c.hpPercent + 45) return true;
        // Attrition arithmetic: healing that can't outpace the per-turn chip
        // (toxic ramp + Leech Seed + their expected hit) is a death loop, not
        // recovery (audit: Recover repeated under Toxic until the mon dropped).
        const int healFrac = moveId == "rest" ? 100 : moveId == "strengthsap" ? 40 : 50;
        const double gain =
            std::min(100, user.c.hpPercent + healFrac) - user.c.hpPercent;
        double chip = incomingTypical;
        if (user.c.status == "tox") chip += 6.25 * (user.toxCounter + 1);
        else if (user.c.status == "psn" || user.c.status == "brn") chip += 6;
        if (user.leechSeed) chip += 12;
        if (gain <= chip) return true;
        // Rest's 2-turn self-sleep is a free setup window: never click it while
        // a healthy opponent may carry a boosting move (audit: Rest as a Swords
        // Dance Sawsbuck entered let it reach +6 and sweep four mons).
        if (moveId == "rest" && target.c.hpPercent > 50) {
            if (target.setupThreat) return true;
            for (const auto& mid : target.moves) {
                const data::MoveData* tm = dex.move(mid);
                if (tm && tm->selfBoostSum > 0) return true;
            }
        }
        return false;
    }
    // Near-death boosting is still a losing race (Shiftry SD'd into a ~92% hit).
    if (m->selfBoostSum > 0 && incoming >= 0.85 * user.c.hpPercent) return true;
    if (!m->inflictsStatus.empty()) {
        if (target.substitute) return true;  // status moves fail against a Sub
        // A known Lum Berry cures anything the same turn; Chesto wakes sleep.
        if (target.c.item == "lumberry") return true;
        if (target.c.item == "chestoberry" && m->inflictsStatus == "slp") return true;
        return !target.c.status.empty() ||
               statusImmune(target, *m, m->inflictsStatus, dex);
    }
    if (m->selfBoostSum > 0) {
        // Boost shelf-life vs a phazer: stacking a SECOND-plus stage into a
        // revealed-or-union Roar/Whirlwind/Dragon Tail/Circle Throw donates
        // the whole stack to one phaze click (the bot clicked Dragon Dance 7x
        // into a thrice-revealed Roar). The first stage may still bait the
        // phaze; further stacking is shelf-life illusion.
        {
            bool targetPhazes = target.phazeThreat;
            for (const auto& mid : target.moves) {
                if (isPhazeMove(mid)) targetPhazes = true;
            }
            const auto& ub = user.c.boosts;
            const bool alreadyBoosted = ub.atk > 0 || ub.spa > 0 || ub.def > 0 ||
                                        ub.spd > 0 || ub.spe > 0;
            if (targetPhazes && alreadyBoosted) return true;
        }
        // Offensive boosts are wasted against an Unaware wall.
        if (target.c.ability == "unaware" &&
            (m->selfBoostAtk > 0 || m->selfBoostSpa > 0) && m->selfBoostSpe <= 0) {
            return true;
        }
        const auto& b = user.c.boosts;
        const bool maxed = (m->selfBoostAtk <= 0 || b.atk >= 6) &&
                           (m->selfBoostSpa <= 0 || b.spa >= 6) &&
                           (m->selfBoostDef <= 0 || b.def >= 6) &&
                           (m->selfBoostSpd <= 0 || b.spd >= 6) &&
                           (m->selfBoostSpe <= 0 || b.spe >= 6);
        return maxed;
    }
    if (moveId == "encore") {
        // Locking a mon INTO its setup/status move helps it (audit: Encored a
        // +3 Comfey's Calm Mind); re-Encore and no-last-move are guaranteed fails.
        if (target.encored || target.lastMove.empty()) return true;
        if (const data::MoveData* lm = dex.move(target.lastMove)) {
            if (lm->category == data::MoveCategory::Status || lm->selfBoostSum > 0) {
                return true;
            }
        }
        return false;
    }
    if (moveId == "stealthrock") return defSide.cond.stealthRock;
    if (moveId == "spikes") return defSide.cond.spikes >= 3;
    if (moveId == "toxicspikes") return defSide.cond.toxicSpikes >= 2;
    if (moveId == "stickyweb") return defSide.cond.stickyWeb;
    if (moveId == "substitute") return user.substitute || user.c.hpPercent <= 25;
    if (moveId == "leechseed") {
        return target.leechSeed || target.substitute || hasType(target.c.types, "Grass");
    }
    if (moveId == "reflect") return atkSide.cond.reflect;
    if (moveId == "lightscreen") return atkSide.cond.lightScreen;
    if (moveId == "auroraveil") return atkSide.cond.auroraVeil;
    if (moveId == "tailwind") return atkSide.cond.tailwind;
    if (moveId == "rapidspin" || moveId == "defog") {
        const auto& c = atkSide.cond;
        return !(c.stealthRock || c.spikes > 0 || c.toxicSpikes > 0 || c.stickyWeb);
    }
    return false;
}

void dropUselessMoves(std::vector<Action>& actions, const SimState& s, bool ours,
                      const data::Dex& dex) {
    std::vector<Action> kept;
    for (const auto& a : actions) {
        if (a.kind == Action::Move && uselessMove(s, ours, a.moveId, dex)) continue;
        kept.push_back(a);
    }
    if (!kept.empty()) actions = std::move(kept);
}

// Best expected damage (accuracy-weighted %) attacker's moves can do to
// defender. Extracted from evaluate() so the sweep census is computable
// outside it (root-band tightening, tests).
double bestMoveDamagePct(const SimState& s, const SimMon& attacker,
                         const SimMon& defender,
                         const std::vector<std::string>& moves,
                         const battle::SideConditions* defSide,
                         const data::Dex& dex) {
    double best = 0;
    const std::string effWeather =
        battle::calc::weatherNegated(attacker.c, defender.c) ? std::string()
                                                             : s.weather;
    for (const auto& mid : moves) {
        const data::MoveData* md = dex.move(mid);
        if (!md || md->category == data::MoveCategory::Status) continue;
        DamageContext ctx;
        ctx.weather = s.weather;
        ctx.terrain = s.terrain;
        ctx.defenderSide = defSide;
        best = std::max(best, battle::calc::estimateDamage(attacker.c, defender.c, *md,
                                                           dex, ctx)
                                      .expected() *
                                  battle::calc::moveAccuracy(*md, effWeather));
    }
    return best;
}

// Sweep census (see the long rationale comment at evaluate()'s call site):
// a threat is priced by what it DOES — how many of the victims' living mons
// its best hit OHKOs (full stake) or 2HKOs (45%), scaled by its boosts and
// its own survivability. Extracted from evaluate() so maximin's root band
// and the agent's MCTS band can consult the same number.
double sweepCensusOf(const SimState& s, const SimMon& threat, const SimSide& victims,
                     const data::Dex& dex) {
    int offStages = std::max(threat.c.boosts.atk, threat.c.boosts.spa);
    bool bodyPress = threat.bodyPressThreat;
    for (const auto& mid : threat.moves) {
        if (mid == "bodypress") bodyPress = true;
    }
    if (bodyPress) offStages = std::max(offStages, threat.c.boosts.def);
    // Stored Power / Power Trip scale with EVERY positive stage: a CM +
    // Stored Power Deoxys-D at +2/+2 hits like a +4 attacker while the
    // atk/spa-only read said +2 (audit: defensive-boost sweeps evaded the
    // census scale until unbreakable).
    if (contains(threat.moves, "storedpower") || contains(threat.moves, "powertrip")) {
        const auto& b = threat.c.boosts;
        const int totalPos = std::max(0, b.atk) + std::max(0, b.def) +
                             std::max(0, b.spa) + std::max(0, b.spd) +
                             std::max(0, b.spe);
        offStages = std::max(offStages, totalPos / 2);
    }
    if (threat.c.boosts.spe > 0) {
        offStages += std::max(1, threat.c.boosts.spe / 2);
    }
    std::vector<std::string> moves = threat.moves;
    if (bodyPress &&
        std::find(moves.begin(), moves.end(), "bodypress") == moves.end()) {
        moves.push_back("bodypress");  // union threat, not in the sampled set
    }
    double penalty = 0;
    for (const auto& mon : victims.mons) {
        if (mon.fainted()) continue;
        const double dmg = bestMoveDamagePct(s, threat, mon, moves, &victims.cond, dex);
        // Each victim's fear equals its stake (alive bonus + HP): an OHKO
        // is a whole mon on the ledger, a 2HKO nearly half of one. Bounded
        // by the stake, so the fee can never reward sacking the victim.
        const double stake = kAlive + std::max(0, mon.c.hpPercent);
        if (dmg >= mon.c.hpPercent) penalty += stake;
        else if (2 * dmg >= mon.c.hpPercent) penalty += 0.45 * stake;
    }
    const double scale = std::clamp(0.45 + 0.15 * offStages, 0.45, 1.0);
    const double survival = std::clamp(threat.c.hpPercent / 60.0, 0.15, 1.0);
    return penalty * scale * survival;
}

// Maximin over the action matrix at this depth. At the root, instead of a
// deterministic argmax, sample among near-best rows (foul-play's band) so the
// policy can't be read and exploited by repeat opponents.
SearchResult maximin(const SimState& s, const data::Dex& dex, int depth, bool root) {
    std::vector<Action> ours = legalActions(s.us, true, dex);
    std::vector<Action> theirs = legalActions(s.them, true, dex);
    SearchResult result;
    if (ours.empty()) return result;
    dropUselessMoves(ours, s, true, dex);
    dropUselessMoves(theirs, s, false, dex);
    if (theirs.empty()) theirs.push_back({Action::Move, "", 0, false});

    if (depth > 1) {
        pruneActions(ours, s, true, root ? 10 : 6, dex);
        // NEVER prune the opponent's moves at the root: a coverage move that
        // only punishes our switch-in (Shadow Ball vs our benched Psychic-type)
        // scores low against our CURRENT active and would vanish from the
        // matrix — exactly the blind spot that loses games.
        if (!root) pruneActions(theirs, s, false, 5, dex);
    }

    if (!root) {
        double bestWorst = -1e18;
        for (const auto& a : ours) {
            double worst = 1e18;
            for (const auto& b : theirs) {
                const SimState next = simulateTurn(s, a, b, dex);
                const double v =
                    depth <= 1 ? evaluate(next, dex) : searchValue(next, dex, depth - 1);
                worst = std::min(worst, v);
                if (worst < bestWorst) break;  // alpha cut: row already dominated
            }
            if (worst > bestWorst) {
                bestWorst = worst;
                result.action = a;
                result.value = worst;
            }
        }
        return result;
    }

    // Root: full matrix, then drop "guaranteed" opponent columns — columns the
    // opponent controls regardless of our action (spread ~ 0). Without this,
    // one unavoidable bad outcome flattens every row's worst case and the
    // decision degenerates into arbitrary play (research: pick_safest filter).
    std::vector<std::vector<double>> matrix(ours.size(),
                                            std::vector<double>(theirs.size()));
    for (size_t i = 0; i < ours.size(); ++i) {
        for (size_t j = 0; j < theirs.size(); ++j) {
            const SimState next = simulateTurn(s, ours[i], theirs[j], dex);
            matrix[i][j] =
                depth <= 1 ? evaluate(next, dex) : searchValue(next, dex, depth - 1);
        }
    }
    std::vector<size_t> cols;
    for (size_t j = 0; j < theirs.size(); ++j) {
        double lo = 1e18, hi = -1e18;
        for (size_t i = 0; i < ours.size(); ++i) {
            lo = std::min(lo, matrix[i][j]);
            hi = std::max(hi, matrix[i][j]);
        }
        if (hi - lo > 15.0) cols.push_back(j);  // we can influence this outcome
    }
    if (cols.empty()) {
        for (size_t j = 0; j < theirs.size(); ++j) cols.push_back(j);
    }

    std::vector<double> rowValues(ours.size());
    double bestWorst = -1e18;
    for (size_t i = 0; i < ours.size(); ++i) {
        double worst = 1e18;
        for (size_t j : cols) worst = std::min(worst, matrix[i][j]);
        rowValues[i] = worst;
        if (worst > bestWorst) {
            bestWorst = worst;
            result.action = ours[i];
            result.value = worst;
        }
        // Track the best NON-SWITCH row for the agent's anti-churn tiebreak.
        if (ours[i].kind == Action::Move &&
            (!result.hasBestMove || worst > result.bestMoveValue)) {
            result.hasBestMove = true;
            result.bestMove = ours[i];
            result.bestMoveValue = worst;
        }
    }

    // Narrow anti-exploitation band: near-ties only (8 points), sharply weighted.
    // FRAGILE positions opt out entirely: when the sweep census on their
    // active exceeds 80, an off-best sample is a donated turn to a sweeper —
    // best-only there (the anti-exploitation value of variance is nil in a
    // position we might not survive).
    static thread_local std::mt19937 rng{std::random_device{}()};
    const double census = activeSweepCensus(s, dex);
    std::vector<size_t> band;
    std::vector<double> weights;
    for (size_t i = 0; i < ours.size(); ++i) {
        if (rowValues[i] >= bestWorst - 8.0) {
            band.push_back(i);
            const double d = bestWorst - rowValues[i];
            weights.push_back(1.0 / (1.0 + d));  // best ~5x more likely than -8
        }
    }
    if (band.size() > 1 && census <= 80.0) {
        std::discrete_distribution<size_t> dist(weights.begin(), weights.end());
        const size_t pick = band[dist(rng)];
        result.action = ours[pick];
        result.value = rowValues[pick];
    }
    return result;
}

double searchValue(const SimState& s, const data::Dex& dex, int depth) {
    // Terminal: someone is out of mons. Deeper remaining depth = sooner = better
    // (or worse) — the search prefers faster wins and slower losses.
    const auto alive = [](const SimSide& side) {
        for (const auto& m : side.mons) {
            if (!m.fainted()) return true;
        }
        return false;
    };
    // Capped at +-2500 (not +-10000): simulated "wins" rest on predicted sets
    // and expected rolls, so saturation just destroys move discrimination
    // (a claimed forced win preceded 5 real losses last session).
    if (!alive(s.us)) return -2500 - 25.0 * depth + evaluate(s, dex);
    if (!alive(s.them) && s.them.hiddenCount == 0) {
        return 2500 + 25.0 * depth + evaluate(s, dex);
    }
    return maximin(s, dex, depth, false).value;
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

double evaluate(const SimState& s, const data::Dex& dex) {
    double score = sideScore(s.us, dex) - sideScore(s.them, dex);

    // Best expected damage (accuracy-weighted %) attacker's moves can do.
    const auto bestMoveDamage = [&s, &dex](const SimMon& attacker, const SimMon& defender,
                                           const std::vector<std::string>& moves,
                                           const battle::SideConditions* defSide) {
        return bestMoveDamagePct(s, attacker, defender, moves, defSide, dex);
    };

    // Sweep census: a mon is priced by what it DOES — how many of the other
    // side's living mons its best hit OHKOs or 2HKOs — instead of a flat stage
    // fee (the old -70/stage priced a +2/+2/+2 Shell Smasher at half a mon;
    // its 140-BP Stored Power swept five). The census is CONTINUOUS: it runs
    // even at zero boosts (43% of audited sweeps were UNBOOSTED), charging
    // REAL MATERIAL: an OHKO fees the victim's full stake (alive bonus + HP),
    // a 2HKO 45% of it — the old min(90/40, stake) caps made a team-wide OHKO
    // threat cost less than a single mon. Boosts scale the fee from 45% up to
    // full; NO cap and NO soft-saturation (the 200*raw/(raw+200) form made
    // fees WEAKER than the old cap below raw 340). A survivability gate scales
    // it by the threat's own HP — a 6-16%-HP "sweeper" that dies to any chip
    // must score low. Body Press counts Def stages via the role-union threat
    // flag; any positive Speed counts at least +1 (the old /2 rounded +1 Spe
    // to zero).
    const auto sweepPenalty = [&](const SimMon& threat, const SimSide& victims) {
        return sweepCensusOf(s, threat, victims, dex);
    };
    // MIRRORED: both actives and both benches are priced. The one-sided
    // version charged only us and shifted the turn-1 median eval to -18,
    // biasing every root decision toward panic (target ~0 on symmetric
    // openings). Bench threats count at 0.15 weight, picking the bench mon
    // by its computed fee — the old highest-HP pick priced the wrong mon.
    const auto& oppActive = s.them.mons[s.them.active];
    const auto& ourActive = s.us.mons[s.us.active];
    if (!oppActive.fainted()) score -= sweepPenalty(oppActive, s.us);
    if (!ourActive.fainted()) score += sweepPenalty(ourActive, s.them);
    const auto benchFee = [&](const SimSide& threats, const SimSide& victims) {
        double fee = 0;
        for (size_t i = 0; i < threats.mons.size(); ++i) {
            if (i == threats.active || threats.mons[i].fainted()) continue;
            fee = std::max(fee, sweepPenalty(threats.mons[i], victims));
        }
        return fee;
    };
    score -= 0.15 * benchFee(s.them, s.us);
    score += 0.15 * benchFee(s.us, s.them);

    // No-progress: our active can't out-damage the opposing active's per-turn
    // recovery and can't KO within 3 turns — the position is a stall loss in
    // disguise, so switch/Encore/phaze rows must win over shuffling in place
    // (audit: an Arboliva Sub/Protect/Leech loop and an Illumise Roost loop
    // took 10 mons across 2 games at positive eval).
    if (!ourActive.fainted() && !oppActive.fainted()) {
        const double ourBest =
            bestMoveDamage(ourActive, oppActive, ourActive.moves, &s.them.cond);
        bool oppHeals = oppActive.healThreat;
        // Drain-as-recovery: a >=2-offensive-stage attacker's drain moves
        // sustain it at Roost pace (the +3 SpA Draining Kiss sweep).
        const auto& obNow = oppActive.c.boosts;
        const int oppOffNow = std::max(0, obNow.atk) + std::max(0, obNow.spa);
        for (const auto& mid : oppActive.moves) {
            // Allowlist, not md->heals: drain moves are damage, not recovery
            // (unless boosted — see isDrainSustainedRecovery above).
            // SUSTAINED list: Wish lands a turn late but is Roost-pace for
            // the attrition math here. 50/turn is correct for Wish: all 11
            // randbats Wish carriers also run Protect, and a Wish+Protect
            // cycle is +50 per 2 turns with chip landing once per 2 turns —
            // the same 50%/turn break-even as Roost.
            if (isSustainedRecoveryId(mid) && mid != "painsplit") oppHeals = true;
            if (isDrainSustainedRecovery(dex.move(mid), oppOffNow)) oppHeals = true;
        }
        const double recovery = oppHeals ? 50.0 : 6.0;  // heal move, else Leftovers pace
        // Attrition: residual damage on OUR active (poison, toxic ramp, Leech
        // Seed) is part of the no-progress ledger — out-chipping their
        // Leftovers while bleeding faster than that is still a stall loss.
        double ourResidual = 0;
        if (ourActive.c.status == "psn" || ourActive.c.status == "brn") ourResidual += 6;
        else if (ourActive.c.status == "tox") ourResidual += 6.25 * (ourActive.toxCounter + 1);
        if (ourActive.leechSeed) ourResidual += 12;
        if (ourBest < recovery + ourResidual && 3.0 * ourBest < oppActive.c.hpPercent) {
            score -= 120;
        }

        // Positive OFFENSIVE stages already on their active (Body Press adds
        // Def via the role-union flag) — hoisted: the free-setup penalty
        // below and the race term's union-fallback clamp share it.
        const auto& ob = oppActive.c.boosts;
        bool oppBodyPress = oppActive.bodyPressThreat;
        for (const auto& mid : oppActive.moves) {
            if (mid == "bodypress") oppBodyPress = true;
        }
        int offSum = std::max(0, ob.atk) + std::max(0, ob.spa) + std::max(0, ob.spe);
        if (oppBodyPress) offSum += std::max(0, ob.def);

        // Multi-turn race term: their per-turn recovery — 50 for a union/set
        // heal move, +6 Leftovers-class item, +25 Pain Split proxy — against
        // our active's best per-turn damage. When the net is <= 0 AND they
        // carry setup in the union, every stay-turn donates a boost while our
        // chip evaporates: the race is lost BEFORE the boosts land (audit:
        // Coil+Roost Dunsparce reached +6 during a 13-turn flat-HP loop;
        // Bulk Up vs Moonlight and Pain Split stall lost the same way). The
        // penalty scales with how fast the boosts accrue over a 3-turn
        // horizon and depends on OUR active, so switch rows to a mon that
        // out-damages the recovery escape it.
        {
            double perTurnRecovery = 0;
            if (oppHeals) perTurnRecovery += 50.0;
            bool oppPainSplit = oppActive.painSplitThreat;
            for (const auto& mid : oppActive.moves) {
                if (mid == "painsplit") oppPainSplit = true;
            }
            if (oppPainSplit) perTurnRecovery += 25.0;
            if (oppActive.c.item == "leftovers" || oppActive.c.item == "blacksludge") {
                perTurnRecovery += 6.0;
            }
            bool oppSetsUp = oppActive.setupThreat;
            int stagesPerTurn = 0;
            // Headroom clamp (per-stat, per move): stages cap at +6 per stat,
            // and only the stats a setup move ACTUALLY raises have headroom —
            // a +6 Atk/+6 Def Coil user has zero Coil headroom even though
            // SpA/Spe sit at 0 (the old shared offensive-basket clamp still
            // charged it the full -240 for stages Coil can never reach; same
            // for Swords Dance, whose basket trip needed offSum > 12 — an
            // impossible state for a one-stat move). Each move's 3-turn
            // projection is clamped by ITS OWN remaining headroom; landed
            // stages belong to the free-setup penalty below (without a clamp
            // the two terms plus no-progress stacked -570 on maxed sweepers).
            int projectedStages = 0;
            for (const auto& mid : oppActive.moves) {
                const data::MoveData* md = dex.move(mid);
                if (md && md->selfBoostSum > 0) {
                    oppSetsUp = true;
                    stagesPerTurn = std::max(stagesPerTurn, md->selfBoostSum);
                    int headroom = 0;
                    if (md->selfBoostAtk > 0) headroom += std::max(0, 6 - ob.atk);
                    if (md->selfBoostSpa > 0) headroom += std::max(0, 6 - ob.spa);
                    if (md->selfBoostDef > 0) headroom += std::max(0, 6 - ob.def);
                    if (md->selfBoostSpd > 0) headroom += std::max(0, 6 - ob.spd);
                    if (md->selfBoostSpe > 0) headroom += std::max(0, 6 - ob.spe);
                    projectedStages =
                        std::max(projectedStages,
                                 std::min({9, 3 * md->selfBoostSum, headroom}));
                }
            }
            // Union setup sampled out of this world's set: assume a 2-stage
            // move. Its boosted stats are unknown, so clamp with the shared
            // offensive basket (Def counts only via Body Press) instead of
            // per-stat headroom.
            if (oppSetsUp && stagesPerTurn == 0) {
                stagesPerTurn = 2;
                const int numBoostable = oppBodyPress ? 4 : 3;
                projectedStages = std::min(std::min(9, 3 * stagesPerTurn),
                                           std::max(0, 6 * numBoostable - offSum));
            }
            // perTurnRecovery > 0: the term is about the setup-vs-RECOVERY
            // race specifically. A recovery-less setup mon we can't scratch
            // is the (reverted) anticipatory-fee case — the post-boost
            // penalty BELOW handles it once stages actually land.
            if (perTurnRecovery > 0 && oppSetsUp && ourBest <= perTurnRecovery) {
                score -= 40.0 * projectedStages;
            }
        }

        // Free-setup penalty, post-boost only. Count only POSITIVE offensive
        // stages (drops must not cancel: +2 Atk / -1 Spe is still a sweep in
        // progress), and use a bar that scales with OUR damage — the old
        // ourBest < 0.25*currentHP bar FELL as the sweeper got chipped, so
        // the penalty vanished exactly when the chipped sweeper still had us
        // helpless. If we can't remove half its current HP per turn, every
        // stall turn donates another boost. (offSum/oppBodyPress hoisted
        // above the race term, which shares them for its headroom clamp.)
        if (offSum > 0 && 2.0 * ourBest < oppActive.c.hpPercent) {
            score -= 60 + 25.0 * offSum;
        }
    }

    // Setup denial, priced as AVERTED CENSUS: holding a usable Taunt/Encore/
    // Haze/phaze/status answer against a setup threat is worth exactly the
    // sweep census the NEXT boost stage would add — clamp(sweepPenalty(enemy
    // one stage up) − sweepPenalty(enemy now), 0, 150). The old flat ±25
    // never moved a decision (2 denial clicks in 109 audited games vs the
    // opponents' 26). Mirrored so symmetric openings stay at ~0.
    const auto denialBonus = [&](const SimMon& own, const SimMon& enemy,
                                 const SimSide& ownSide) {
        if (own.fainted() || enemy.fainted()) return 0.0;
        bool enemySetsUp = enemy.setupThreat;
        for (const auto& mid : enemy.moves) {
            const data::MoveData* md = dex.move(mid);
            if (md && md->selfBoostSum > 0) enemySetsUp = true;
        }
        if (!enemySetsUp) return 0.0;
        bool hasAnswer = false;
        for (const auto& mid : own.moves) {
            if (mid == "taunt" || mid == "encore" || mid == "haze" ||
                mid == "clearsmog" || mid == "whirlwind" || mid == "roar" ||
                mid == "dragontail" || mid == "circlethrow") {
                hasAnswer = true;
                break;
            }
            const data::MoveData* md = dex.move(mid);
            if (md && !md->inflictsStatus.empty() && enemy.c.status.empty() &&
                !statusImmune(enemy, *md, md->inflictsStatus, dex) &&
                dex.effectiveness(md->type,
                                  enemy.c.teraType.empty()
                                      ? enemy.c.types
                                      : std::vector<std::string>{enemy.c.teraType}) > 0) {
                hasAnswer = true;
                break;
            }
        }
        if (!hasAnswer) return 0.0;
        // Project the enemy one boost stage up and price the census delta:
        // that's what the answer averts. Offensive stats only (a stage the
        // census's scale and the damage calc both see); Body Press threats
        // also project Def.
        SimMon boosted = enemy;
        boosted.c.boosts.atk = clampStage(boosted.c.boosts.atk + 1);
        boosted.c.boosts.spa = clampStage(boosted.c.boosts.spa + 1);
        bool bodyPress = enemy.bodyPressThreat;
        for (const auto& mid : enemy.moves) {
            if (mid == "bodypress") bodyPress = true;
        }
        if (bodyPress) boosted.c.boosts.def = clampStage(boosted.c.boosts.def + 1);
        return std::clamp(sweepPenalty(boosted, ownSide) - sweepPenalty(enemy, ownSide),
                          0.0, 150.0);
    };
    if (!ourActive.fainted() && !oppActive.fainted()) {
        score += denialBonus(ourActive, oppActive, s.us);
        score -= denialBonus(oppActive, ourActive, s.them);
    }

    // High-ladder tera discipline: "the first one to tera often loses" — being
    // the only side to have spent tera is worth a bit extra beyond USED_TERA.
    if (s.us.teraUsed && !s.them.teraUsed) score -= 15;
    // ...but hoarding tera in a clearly lost position is no virtue: the
    // hold-tera bonus only applies while the game is still close.
    if (s.them.teraUsed && !s.us.teraUsed && score >= -100) score += 15;
    return score;
}

double activeSweepCensus(const SimState& s, const data::Dex& dex) {
    if (s.them.mons.empty()) return 0;
    const SimMon& oppActive = s.them.mons[s.them.active];
    if (oppActive.fainted()) return 0;
    return sweepCensusOf(s, oppActive, s.us, dex);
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
    std::vector<Turn> order{{true, &ours, actionPriority(next.us, ours, dex), ourSpe},
                            {false, &theirs, actionPriority(next.them, theirs, dex), theirSpe}};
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
            if (!dm || dm->category == data::MoveCategory::Status) {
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
        {true, &ours, &oursF, actionPriority(next.us, ours, dex), ourSpe},
        {false, &theirs, &theirsF, actionPriority(next.them, theirs, dex), theirSpe}};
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
            if (!dm || dm->category == data::MoveCategory::Status) continue;
        }
        applyMove(atk, def, turn.action->moveId, next.weather, next.terrain, dex,
                  /*defenderSwitchedIn=*/defAct->kind == Action::Switch,
                  /*defenderProtectChance=*/turn.us ? themProtected : usProtected,
                  /*rng=*/nullptr, turn.forced->damagePercent, /*forceAct=*/true);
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

SearchResult bestAction(const SimState& s, const data::Dex& dex, int depth) {
    return maximin(s, dex, std::max(1, depth), true);
}

std::vector<Action> legalActionsFor(const SimSide& side, bool allowSwitch,
                                    const data::Dex& dex) {
    return legalActions(side, allowSwitch, dex);
}

void filterUselessMoves(std::vector<Action>& actions, const SimState& s, bool ours,
                        const data::Dex& dex) {
    dropUselessMoves(actions, s, ours, dex);
}

}  // namespace bot::search
