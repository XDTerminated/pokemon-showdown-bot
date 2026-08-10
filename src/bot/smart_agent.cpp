#include "bot/smart_agent.h"

#include <algorithm>
#include <cmath>

#include <map>

#include "bot/endgame.h"
#include "bot/leaf_eval.h"
#include "bot/mcts.h"
#include "bot/policy_prior.h"
#include "bot/search.h"
#include "bot/win_prob.h"
#include "util/ids.h"

// Heuristic thresholds and weights come from the strategy research (see
// docs/strategy.md): poke-env SimpleHeuristicsPlayer, poke-engine's
// evaluator, foul-play, and the Smogon randbats guides.

namespace bot {

namespace {

using battle::calc::Combatant;
using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

bool hasType(const std::vector<std::string>& types, const std::string& t) {
    return std::find(types.begin(), types.end(), t) != types.end();
}

bool contains(const std::vector<std::string>& list, const std::string& v) {
    return std::find(list.begin(), list.end(), v) != list.end();
}

int countRemaining(const std::vector<battle::TeamSlot>& team) {
    int alive = 0;
    for (const auto& s : team) {
        if (!s.fainted()) ++alive;
    }
    return alive;
}

int turnsToKO(double hpPercent, double damagePerTurn) {
    if (damagePerTurn < 1) return 99;
    return static_cast<int>(std::ceil(hpPercent / damagePerTurn));
}

double slotHpPercent(const battle::TeamSlot& slot) {
    return slot.maxHp() > 0 ? slot.currentHp() * 100.0 / slot.maxHp() : 100.0;
}

// Sticky Web takes -1 Spe off a grounded, non-Boots switch-in. The sim
// already models this; agent-side speed comparisons for BENCH mons (revenge
// ranking, switch outspeed bonus) must price it too.
void applyStickyWebOnEntry(Combatant& c, const battle::SideConditions& ourSide) {
    if (ourSide.stickyWeb && battle::calc::isGroundedMon(c) &&
        c.item != "heavydutyboots") {
        c.boosts.spe = std::max(-6, c.boosts.spe - 1);
    }
}

// Protean / Libero incoming worst-case: until the once-per-switch-in type
// change is burned (no live typechange override yet), whichever move the user
// clicks next arrives with fresh STAB — so each candidate move is priced with
// the attacker typed as that move. No-op for other abilities, terastallized
// attackers (tera locks the typing), and typeless moves.
void applyProteanType(Combatant& attacker, const battle::ObservedPokemon& mon,
                      const data::MoveData& move) {
    if (attacker.ability != "protean" && attacker.ability != "libero") return;
    if (!mon.typesOverride.empty() || !attacker.teraType.empty() || move.type.empty()) {
        return;
    }
    attacker.types = {move.type};
}

// Abilities that block a non-volatile status.
bool abilityBlocksStatus(const std::string& ability, const std::string& status) {
    if (ability == "comatose" || ability == "purifyingsalt" || ability == "shieldsdown") {
        return true;
    }
    if (status == "par" && ability == "limber") return true;
    if (status == "brn" && (ability == "waterveil" || ability == "thermalexchange" ||
                            ability == "waterbubble")) {
        return true;
    }
    if ((status == "psn" || status == "tox") &&
        (ability == "immunity" || ability == "poisonheal")) {
        return true;
    }
    if (status == "slp" && (ability == "insomnia" || ability == "vitalspirit" ||
                            ability == "sweetveil")) {
        return true;
    }
    return false;
}

}  // namespace

SmartAgent::SmartAgent(const data::Dex& dex, int searchDepth, bool useMcts,
                       int searchTimeMs, int sampleWorlds, bool leafNet)
    : dex_(dex),
      rng_(std::random_device{}()),
      searchDepth_(searchDepth),
      useMcts_(useMcts),
      searchTimeMs_(searchTimeMs),
      sampleWorlds_(std::max(1, sampleWorlds)),
      leafNet_(leafNet) {}

Combatant SmartAgent::ourCombatant(const battle::TeamSlot& slot,
                                   const battle::BattleState& state, bool active) const {
    Combatant c;
    c.level = slot.level();
    c.species = slot.speciesName();
    c.stats = {slot.maxHp(), slot.stats.atk, slot.stats.def,
               slot.stats.spa, slot.stats.spd, slot.stats.spe};
    if (const data::Species* s = dex_.species(slot.speciesName())) {
        c.types = s->types;
        c.nfe = s->nfe;
        c.weightKg = s->weightkg;
    }
    if (slot.terastallized) c.teraType = slot.teraType;
    if (active) c.boosts = state.ourBoosts();
    c.status = slot.statusToken();
    // Ceil with a floor of 1 while alive: integer truncation turned 2/262 HP
    // into hpPercent 0, which read as "fainted" downstream — the recoil veto
    // then dropped EVERY move and the bot played blind server-picked turns.
    c.hpPercent = slot.fainted()
                      ? 0
                      : std::max(1, static_cast<int>(std::ceil(slotHpPercent(slot))));
    c.ability = slot.ability;
    c.item = slot.item;
    // Our own side is exact: the request lists the item, so empty really is
    // "holding nothing" rather than "not yet known".
    c.itemGone = slot.item.empty();
    // Disguise approximation: any HP loss means the disguise is gone.
    if (slot.maxHp() > 0 && slot.currentHp() < slot.maxHp()) c.disguiseBusted = true;
    return c;
}

Combatant SmartAgent::opponentCombatant(const battle::ObservedPokemon& mon,
                                        const battle::BattleState& state,
                                        const battle::PredictedSet& predicted) const {
    Combatant c;
    c.level = mon.level();
    c.species = mon.species;
    if (const data::Species* s = dex_.species(mon.species)) {
        c.types = s->types;
        c.stats = battle::calc::estimateRandbatsStats(s->baseStats, c.level);
        c.nfe = s->nfe;
        c.weightKg = s->weightkg;
    }
    c.teraType = mon.teraType;
    if (mon.active) c.boosts = state.opponentBoosts();
    c.status = mon.status;
    c.hpPercent = mon.hpPercent();
    // Known for sure, or pinned down to a single possibility.
    c.ability = !mon.ability.empty()
                    ? mon.ability
                    : (predicted.possibleAbilities.size() == 1 ? predicted.possibleAbilities[0]
                                                               : "");
    c.item = !mon.item.empty()
                 ? mon.item
                 : (predicted.possibleItems.size() == 1 ? predicted.possibleItems[0] : "");
    // Only a CONSUMED or knocked-off item proves they are holding nothing; an
    // unknown item is still an item (every randbats set carries one), so an
    // unpinned c.item must not read as "no item" to Knock Off.
    c.itemGone = mon.item.empty() && !mon.lastItem.empty();
    // Disguise approximation: any HP loss means the disguise is gone.
    if (c.hpPercent < 100) c.disguiseBusted = true;
    // Transformed Ditto IS our mon: stats (not HP), types, weight copied at
    // our mon's level; its item stays its own (Scarf) and its boosts are
    // already mirrored by battle_state on |-transform|. Audit: the unmodeled
    // copy cost 2 of 8 worst losses in one session — search read 0.77 into a
    // scarf Ditto wielding our own boosted attacker and fed it 4 mons.
    if (!mon.transformedInto.empty()) {
        if (const data::Species* ts = dex_.species(mon.transformedInto)) {
            const int hpStat = c.stats.hp;  // Transform keeps the user's HP
            c.stats = battle::calc::estimateRandbatsStats(
                ts->baseStats, mon.transformedLevel > 0 ? mon.transformedLevel : c.level);
            c.stats.hp = hpStat;
            c.types = ts->types;
            c.weightKg = ts->weightkg;
            c.ability = "";  // copied ability unknown-safe (it is NOT Imposter)
        }
    }
    // Live typechange (Protean/Libero burn, Soak, ...) overrides everything
    // above — including a Transform copy, since the typechange message
    // arrived after the copy took its types.
    if (!mon.typesOverride.empty()) c.types = mon.typesOverride;
    return c;
}

SmartAgent::Threat SmartAgent::opponentThreat(const battle::ObservedPokemon& opp,
                                              const battle::TeamSlot& target,
                                              const battle::BattleState& state,
                                              bool targetSwitchingIn) const {
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    const Combatant baseAttacker = opponentCombatant(opp, state, predicted);
    const Combatant defender = ourCombatant(target, state, target.active);

    DamageContext ctx;
    ctx.weather = state.weather();
    ctx.terrain = state.terrain();
    const battle::SideConditions ourSide = state.ourConditions();
    ctx.defenderSide = &ourSide;
    ctx.defenderSwitchedIn = targetSwitchingIn;  // Stakeout hits switch-ins for 2x

    // Worst case over the offensive items they might still hold.
    std::vector<std::string> itemCandidates{baseAttacker.item};
    if (baseAttacker.item.empty()) {
        for (const char* offensive : {"lifeorb", "choiceband", "choicespecs"}) {
            if (contains(predicted.possibleItems, offensive)) itemCandidates.push_back(offensive);
        }
    }
    std::vector<std::string> abilityCandidates{baseAttacker.ability};
    if (baseAttacker.ability.empty()) {
        for (const auto& a : predicted.possibleAbilities) abilityCandidates.push_back(a);
    }

    // Inclusion probability of an unrevealed union move in the real 4-move set.
    const int revealedCount = static_cast<int>(opp.moves.size());
    int unrevealedUnion = 0;
    for (const auto& moveId : predicted.possibleMoves) {
        if (!contains(opp.moves, moveId)) ++unrevealedUnion;
    }
    const double pUnrevealed =
        unrevealedUnion > 0
            ? std::min(1.0, std::max(0, 4 - revealedCount) /
                                static_cast<double>(unrevealedUnion))
            : 0.0;

    Threat threat;
    for (const auto& moveId : predicted.possibleMoves) {
        const data::MoveData* move = dex_.move(moveId);
        if (!move) continue;
        for (const auto& item : itemCandidates) {
            for (const auto& ability : abilityCandidates) {
                Combatant attacker = baseAttacker;
                attacker.item = item;
                attacker.ability = ability;
                applyProteanType(attacker, opp, *move);  // fresh STAB worst case
                const DamageEstimate est =
                    battle::calc::estimateDamage(attacker, defender, *move, dex_, ctx);
                const double worst = est.maxPercent * move->accuracyFraction();
                if (worst > threat.maxPercent) {
                    threat.maxPercent = worst;
                    threat.expectedPercent = est.expected() * move->accuracyFraction();
                }
            }
        }
        // Typical damage: expected roll with the base (known-only) config,
        // discounted by the chance they even have the move. A known
        // Protean/Libero still STABs whichever move it clicks.
        Combatant typicalAttacker = baseAttacker;
        applyProteanType(typicalAttacker, opp, *move);
        const DamageEstimate typical =
            battle::calc::estimateDamage(typicalAttacker, defender, *move, dex_, ctx);
        const double weight = contains(opp.moves, moveId) ? 1.0 : pUnrevealed;
        threat.typicalPercent = std::max(
            threat.typicalPercent, typical.expected() * move->accuracyFraction() * weight);
    }
    if (predicted.possibleMoves.empty()) {
        threat.maxPercent = 30;
        threat.expectedPercent = 25;
        threat.typicalPercent = 25;
    }
    // Veto blend: the pure unrevealed-move discount priced OHKOs-on-arrival at
    // ~25% weight, so mons kept being fed to hits that were "unlikely" only
    // because they hadn't been revealed yet. Max-leaning (0.35/0.65): the
    // tail risk of the hidden-set worst case is what actually kills mons.
    threat.vetoPercent = 0.35 * threat.typicalPercent + 0.65 * threat.maxPercent;
    return threat;
}

DamageEstimate SmartAgent::ourDamage(const Combatant& attacker,
                                     const battle::ObservedPokemon& opp,
                                     const battle::BattleState& state,
                                     const data::MoveData& move) const {
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    const Combatant baseDefender = opponentCombatant(opp, state, predicted);

    DamageContext ctx;
    ctx.weather = state.weather();
    ctx.terrain = state.terrain();
    const battle::SideConditions oppSide = state.opponentConditions();
    ctx.defenderSide = &oppSide;

    // Pessimistic over their possible defensive abilities/items, so
    // "guaranteed KO" stays guaranteed.
    std::vector<std::string> abilityCandidates{baseDefender.ability};
    if (baseDefender.ability.empty()) {
        for (const auto& a : predicted.possibleAbilities) abilityCandidates.push_back(a);
    }
    std::vector<std::string> itemCandidates{baseDefender.item};
    if (baseDefender.item.empty()) {
        for (const char* defensive : {"assaultvest", "eviolite", "airballoon"}) {
            if (contains(predicted.possibleItems, defensive)) itemCandidates.push_back(defensive);
        }
    }

    bool first = true;
    DamageEstimate worst;
    for (const auto& ability : abilityCandidates) {
        for (const auto& item : itemCandidates) {
            Combatant defender = baseDefender;
            defender.ability = ability;
            defender.item = item;
            const DamageEstimate est =
                battle::calc::estimateDamage(attacker, defender, move, dex_, ctx);
            if (first || est.maxPercent < worst.maxPercent) {
                worst = est;
                first = false;
            }
        }
    }
    return worst;
}

double SmartAgent::bestAttackFrom(const battle::TeamSlot& slot,
                                  const battle::ObservedPokemon& opp,
                                  const battle::BattleState& state) const {
    const Combatant attacker = ourCombatant(slot, state, slot.active);
    double best = 0;
    for (const auto& moveId : slot.moves) {
        const data::MoveData* move = dex_.move(moveId);
        if (!move) continue;
        const DamageEstimate est = ourDamage(attacker, opp, state, *move);
        best = std::max(best, est.expected() * move->accuracyFraction());
    }
    return best;
}

int SmartAgent::revengeBonus(const battle::TeamSlot& slot,
                             const battle::ObservedPokemon& opp,
                             const battle::BattleState& state) const {
    const int oppHp = opp.hpPercent();
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    Combatant cand = ourCombatant(slot, state, slot.active);
    // Revenge candidates are bench mons: they arrive through our hazards.
    if (!slot.active) applyStickyWebOnEntry(cand, state.ourConditions());
    const Combatant oppC = opponentCombatant(opp, state, predicted);
    const bool outspeeds =
        battle::calc::effectiveSpeed(cand, state.ourConditions().tailwind, state.weather()) >
        battle::calc::effectiveSpeed(oppC, state.opponentConditions().tailwind,
                                     state.weather());
    const double bestAttack = bestAttackFrom(slot, opp, state);
    if (outspeeds && bestAttack >= oppHp) return 60;
    for (const auto& moveId : slot.moves) {
        const data::MoveData* move = dex_.move(moveId);
        if (!move || move->priority <= 0 ||
            move->category == data::MoveCategory::Status) {
            continue;
        }
        const DamageEstimate est = ourDamage(cand, opp, state, *move);
        if (est.expected() * move->accuracyFraction() >= oppHp) return 45;
    }
    // Bulk revenge: no speed tier needed — it takes the typical incoming hit,
    // survives with margin (after hazards), and its best attack still covers
    // their current HP. A tanky answer beats feeding something faster.
    if (bestAttack >= oppHp) {
        const Threat t = opponentThreat(opp, slot, state, /*targetSwitchingIn=*/!slot.active);
        const double hazards = slot.active ? 0.0 : hazardEntryCost(slot, state);
        if (slotHpPercent(slot) - t.typicalPercent - hazards > 5) return 35;
    }
    return 0;
}

// Mirrors the evaluator's sweep census (search.cpp) on live-battle data: per
// living teammate, an OHKO on typical damage costs its FULL stake (30 + HP),
// a 2HKO 45% of it; boosts scale the total (0.45 floor so unboosted sweepers
// are priced, +0.15 per offensive stage, capped 1.0) and a survivability gate
// scales it by the threat's own HP (a 6-16%-HP "sweeper" dies to any chip).
// No cap, no soft-saturation: sweeps are charged against real material.
double SmartAgent::sweepPenalty(const battle::ObservedPokemon& opp,
                                const std::vector<battle::TeamSlot>& team,
                                const battle::BattleState& state,
                                int extraOffStages) const {
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    const battle::Boosts boosts =
        opp.active ? state.opponentBoosts() : battle::Boosts{};
    int offStages = std::max(boosts.atk, boosts.spa);
    if (contains(predicted.possibleMoves, "bodypress")) {
        offStages = std::max(offStages, boosts.def);
    }
    if (boosts.spe > 0) offStages += std::max(1, boosts.spe / 2);
    offStages += extraOffStages;  // averted-census projection (denial pricing)

    double penalty = 0;
    double teamStake = 0;
    double ourBest = 0;
    for (const auto& slot : team) {
        if (slot.fainted()) continue;
        const Threat t = opponentThreat(opp, slot, state);
        const double hp = slotHpPercent(slot);
        const double stake = 30.0 + hp;  // the evaluator's kAlive + HP
        teamStake += stake;
        ourBest = std::max(ourBest, bestAttackFrom(slot, opp, state));
        if (t.typicalPercent >= hp) penalty += stake;
        else if (2 * t.typicalPercent >= hp) penalty += 0.45 * stake;
    }
    const double scale = std::clamp(0.45 + 0.15 * offStages, 0.45, 1.0);
    const double survival = std::clamp(opp.hpPercent() / 60.0, 0.15, 1.0);
    double fee = penalty * scale * survival;
    // Stall win-cons: when the mon's expected recovery/turn covers our best
    // attack from ANY living mon, it deletes us by attrition even at zero
    // census — charge 0.45x the living team stake (a Cosmic Power Deoxys
    // registered zero census in a 6-0).
    bool oppHeals = false, oppPainSplit = false;
    const int drainOffStages = std::max(0, boosts.atk) + std::max(0, boosts.spa);
    for (const auto& mid : predicted.possibleMoves) {
        // Allowlist, not md->heals: drain moves are damage, not recovery —
        // EXCEPT at >=2 offensive stages, where a drain hit heals Roost-class
        // amounts every turn (the +3 SpA Draining Kiss sweep).
        if (search::isDrainSustainedRecovery(dex_.move(mid), drainOffStages)) {
            oppHeals = true;
        }
        if (!search::isSustainedRecoveryId(mid)) continue;
        if (mid == "painsplit") oppPainSplit = true;
        else oppHeals = true;
    }
    // True heal move, else Pain Split proxy, else Leftovers pace.
    const double recovery = oppHeals ? 50.0 : oppPainSplit ? 25.0 : 6.0;
    if (recovery >= ourBest) fee += 0.45 * teamStake * survival;
    return fee;
}

bool SmartAgent::teraFlipsDefenseFor(const battle::ObservedPokemon& opp,
                                     const std::vector<std::string>& ourTypes,
                                     const std::string& teraType) const {
    if (teraType.empty()) return false;
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    for (const auto& mid : predicted.possibleMoves) {
        const data::MoveData* md = dex_.move(mid);
        if (!md || md->category == data::MoveCategory::Status) continue;
        if (dex_.effectiveness(md->type, ourTypes) > 1.0 &&
            dex_.effectiveness(md->type, {teraType}) <= 1.0) {
            return true;
        }
    }
    return false;
}

bool SmartAgent::teraSweepDenial(const battle::ObservedPokemon& opp,
                                 const battle::Request& req,
                                 const battle::BattleState& state) const {
    if (req.teraType.empty() || !opp.active) return false;
    // Offensive stages, same shape as the sweep census: best of Atk/SpA
    // (Body Press promotes Def when the union carries it), +1 per 2 Spe
    // stages (a DD sweeper is +1 Atk/+1 Spe = 2).
    const battle::Boosts& b = state.opponentBoosts();
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    int offStages = std::max(b.atk, b.spa);
    if (contains(predicted.possibleMoves, "bodypress")) {
        offStages = std::max(offStages, b.def);
    }
    if (b.spe > 0) offStages += std::max(1, b.spe / 2);
    if (offStages < 2) return false;
    // Sweep census: how many of our remaining mons does it beat (2HKO on
    // typical damage or better)?
    int beaten = 0;
    for (const auto& slot : req.team) {
        if (slot.fainted()) continue;
        const Threat t = opponentThreat(opp, slot, state);
        if (2.0 * t.typicalPercent >= slotHpPercent(slot)) ++beaten;
    }
    return beaten >= 2;
}

bool SmartAgent::teraDiscipline(const data::MoveData& md,
                                const battle::calc::DamageEstimate& dmg,
                                const battle::calc::DamageEstimate& teraDmg,
                                int oppHp, bool flipsDefense, bool breaks2HKO,
                                bool sweepDenial, bool gateBlocked) {
    const bool damaging = md.category != data::MoveCategory::Status;
    // Never spend tera on a move that already guarantees the KO — the extra
    // damage is wasted and the resource is gone (audited: tera burned on
    // gKOs that needed nothing). This outranks even sweep denial: killing
    // the boosted sweeper IS the denial.
    if (damaging && dmg.guaranteedKO(oppHp)) {
        lastTeraClause_ = "alreadyKO";
        return false;
    }
    // Sweep denial: defensive spend vs a boosted multi-kill sweeper —
    // independent of the damage/2HKO thresholds, the status-move
    // suppression, and the P(win) gate.
    if (sweepDenial) {
        lastTeraClause_ = "sweepDenial";
        return true;
    }
    if (gateBlocked) {
        lastTeraClause_ = "gate";
        return false;
    }
    if (!damaging) {
        lastTeraClause_ = "status";
        return false;
    }
    const bool convertsKO = teraDmg.guaranteedKO(oppHp);
    if (convertsKO || flipsDefense || breaks2HKO) {
        lastTeraClause_ = convertsKO      ? "convertsKO"
                          : flipsDefense  ? "flipsDefense"
                                          : "breaks2HKO";
        return true;
    }
    lastTeraClause_ = "noBenefit";
    return false;
}

double SmartAgent::hazardEntryCost(const battle::TeamSlot& slot,
                                   const battle::BattleState& state) const {
    if (slot.item == "heavydutyboots" || slot.ability == "magicguard") return 0;
    const auto& sc = state.ourConditions();
    const data::Species* s = dex_.species(slot.speciesName());
    if (!s) return 0;

    double cost = 0;
    if (sc.stealthRock) cost += 12.5 * dex_.effectiveness("Rock", s->types);
    const bool grounded =
        !hasType(s->types, "Flying") && slot.ability != "levitate" && slot.item != "airballoon";
    if (grounded && sc.spikes > 0) {
        cost += sc.spikes == 1 ? 12.5 : sc.spikes == 2 ? 16.7 : 25.0;
    }
    // Toxic Spikes: poison on entry (Boots already returned 0 above; a grounded
    // Poison-type absorbs them instead).
    if (grounded && sc.toxicSpikes > 0 && !hasType(s->types, "Poison") &&
        !hasType(s->types, "Steel")) {
        cost += sc.toxicSpikes == 1 ? 20.0 : 45.0;
    }
    // Sticky Web: the -1 Spe on entry isn't HP, but losing the speed tier is
    // worth roughly a Stealth Rock chip to a switch-in.
    if (grounded && sc.stickyWeb) cost += 15.0;
    return cost;
}

// The logistic calibration, kept for COUNTERFACTUAL deltas: gates that
// compare P(win|v) against P(win|v - penalty) need a curve that responds
// smoothly and monotonically to v alone. The net spreads its weight across
// 17 features, so a pure v-shift barely moves it — swapping it into the
// delta gates silently disarmed the sack/churn/sweep thresholds (14 agent
// checks caught it). Absolute reads use the net (contextPWin below).
double SmartAgent::contextPWinLogistic(const battle::Request& req,
                                       const battle::BattleState& state,
                                       double v) const {
    int ourAlive = 0;
    double ourHp = 0;
    for (const auto& slot : req.team) {
        if (!slot.fainted()) ++ourAlive;
        if (slot.active && !slot.fainted()) ourHp = slotHpPercent(slot);
    }
    const int hidden = std::max(0, 6 - static_cast<int>(state.opponentTeam().size()));
    int oppAlive = hidden;
    for (const auto& mon : state.opponentTeam()) {
        if (!mon.fainted) ++oppAlive;
    }
    const battle::ObservedPokemon* opp = state.opponentActive();
    const double oppHp = opp ? opp->hpPercent() : 100.0;
    return winProbability(v, ourAlive, oppAlive, ourHp, oppHp, state.turn(), hidden,
                          hazardScore(state.ourConditions()),
                          hazardScore(state.opponentConditions()));
}

double SmartAgent::contextPWin(const battle::Request& req,
                               const battle::BattleState& state, double v) const {
    // Value-head v1 REVERTED (2026-08-04): its headline win over the logistic
    // (AUC 0.741 vs 0.624) was an artifact — pre-S21 rows never logged pwin,
    // so the baseline feature defaulted to 0.5 on ~15k of 26.6k rows. With
    // pwin_old recomputed from the fitted formula, the logistic scores 0.774
    // (old era) / 0.796 (session 25) and the net never beats it. The net
    // (win_prob_net.h) stays out of the decision path until a candidate beats
    // the RECOMPUTED baseline on grouped held-out data.
    return contextPWinLogistic(req, state, v);
}

bool SmartAgent::sweepCostsPWin(const battle::ObservedPokemon& opp,
                                const battle::Request& req,
                                const battle::BattleState& state, double v) const {
    const double pen = sweepPenalty(opp, req.team, state);
    if (pen <= 0) return false;
    const double deltaP = contextPWinLogistic(req, state, v) -
                          contextPWinLogistic(req, state, v - pen);
    return deltaP > 0.08;
}

bool SmartAgent::unbreakableWall(const battle::ObservedPokemon& opp,
                                 const battle::Request& req,
                                 const battle::BattleState& state) const {
    double bestChip = 0;
    for (const auto& slot : req.team) {
        if (slot.fainted()) continue;
        bestChip = std::max(bestChip, bestAttackFrom(slot, opp, state));
    }
    // A wall must actually survive the hit: a 30%-HP Roost-carrier that dies
    // to one attack is not a wall, whatever its recovery says.
    if (bestChip >= opp.hpPercent()) return false;

    // Observed trigger, no moveset enumeration needed: their active's HP has
    // not net-decreased over our last 3 ATTACKING turns against this same
    // mon — whatever sustains it (Poison Heal, drain, Regenerator cycling,
    // an unrevealed heal), it IS out-healing us. The enumerated path below
    // covered only 1 of 12 audited stall loops.
    if (recentTurns_.size() >= 3) {
        const std::string oppId = util::toId(opp.species);
        bool observedWall = true;
        for (size_t i = recentTurns_.size() - 3; i < recentTurns_.size(); ++i) {
            const TurnRecord& r = recentTurns_[i];
            const data::MoveData* md = r.move.empty() ? nullptr : dex_.move(r.move);
            if (!md || md->category == data::MoveCategory::Status ||
                r.oppSpecies != oppId) {
                observedWall = false;
                break;
            }
        }
        if (observedWall &&
            recentTurns_.back().oppHp >=
                recentTurns_[recentTurns_.size() - 3].oppHp) {
            return true;
        }
    }

    const battle::PredictedSet p = battle::predictSet(opp, dex_);
    // True recovery only (allowlist): md->heals also flags drain moves and
    // sacrifice heals, which misclassified 45 species as walls. SUSTAINED
    // list: a Wish wall out-heals chip exactly like a Roost wall, one turn
    // offset (Alomomola/Umbreon-class walls were priced at Leftovers pace).
    // Drain moves DO count once the threat carries >=2 offensive stages —
    // a boosted Draining Kiss heals Roost-class amounts every turn.
    const battle::Boosts wallBoosts =
        opp.active ? state.opponentBoosts() : battle::Boosts{};
    const int wallOffStages =
        std::max(0, wallBoosts.atk) + std::max(0, wallBoosts.spa);
    bool heal = false, painSplit = false;
    for (const auto& mid : p.possibleMoves) {
        if (search::isDrainSustainedRecovery(dex_.move(mid), wallOffStages)) heal = true;
        if (!search::isSustainedRecoveryId(mid)) continue;
        if (mid == "painsplit") painSplit = true;
        else heal = true;
    }
    double recovery = 0;
    if (heal) recovery += 50.0;
    if (painSplit) recovery += 25.0;
    if (opp.item == "leftovers" || opp.item == "blacksludge") recovery += 6.0;
    return bestChip - recovery <= 0;
}

std::string SmartAgent::pickSwitch(const battle::Request& req,
                                   const battle::BattleState& state) {
    const battle::ObservedPokemon* opp = state.opponentActive();
    lastPWin_ = contextPWin(req, state, 0.0);

    struct Candidate {
        size_t index;
        double score;
        bool doomed;            // expected incoming over the move union kills it on arrival
        double survivalMargin;  // HP left after blended incoming + hazards (<= 0: doomed)
        double stake;           // HP% + revenge + chip: what sacking it throws away
        double chip = 0;        // best expected attack into their active
        int revenge;            // revengeBonus vs their active (>0: preserve, don't sack)
        bool outspeeds = false; // faster than their active (after Sticky Web)
        bool fourXWeak = false; // 4x weak to their active's revealed STAB
        double thrTypical = 0;  // incoming threat numbers (decision logging)
        double thrMax = 0;
    };
    // Utility switch-in pricing, hoisted (candidate-independent): the averted
    // census one projected boost stage buys — the same denialBonus arithmetic
    // the evaluator uses.
    bool oppSetsUp = false, oppItemDependent = false;
    double avertedCensus = 0;
    if (opp) {
        const battle::PredictedSet oppPred = battle::predictSet(*opp, dex_);
        for (const auto& mid : oppPred.possibleMoves) {
            const data::MoveData* md = dex_.move(mid);
            if (md && md->selfBoostSum > 0) oppSetsUp = true;
        }
        oppItemDependent = !opp->item.empty() || !oppPred.possibleItems.empty();
        if (oppSetsUp || oppItemDependent) {
            avertedCensus = std::clamp(sweepPenalty(*opp, req.team, state, 1) -
                                           sweepPenalty(*opp, req.team, state),
                                       0.0, 150.0);
        }
    }
    const auto isDenialMove = [](const std::string& id) {
        return id == "encore" || id == "taunt" || id == "haze" || id == "clearsmog" ||
               id == "spore" || search::isPhazeMove(id);
    };
    std::vector<Candidate> cands;
    for (size_t i = 0; i < req.team.size(); ++i) {
        const auto& slot = req.team[i];
        if (slot.active || slot.fainted()) continue;

        const double hazardCost = hazardEntryCost(slot, state);
        const double hpPct = slotHpPercent(slot);
        double score = -hazardCost;
        double survivalMargin = hpPct - hazardCost;
        bool doomed = survivalMargin <= 0;
        if (doomed) score -= 200;  // never switch into a hazard faint

        double stake = hpPct;
        double chipDamage = 0;
        int revenge = 0;
        bool outspeeds = false;
        bool fourXWeak = false;
        double thrTypical = 0, thrMax = 0;
        if (opp) {
            const Threat threat = opponentThreat(*opp, slot, state, /*targetSwitchingIn=*/true);
            thrTypical = threat.typicalPercent;
            thrMax = threat.maxPercent;
            // Continuous survivability: expected chunk taken on arrival, plus a
            // hard penalty when the BLENDED (typical/max) hit kills outright.
            // (Worst-casing over the whole move/item union here marked
            // everything doomed vs any boosted opponent and self-disabled the
            // veto below; the pure typical blend fed mons to OHKOs-on-arrival.)
            score -= 1.5 * threat.expectedPercent;
            survivalMargin -= threat.vetoPercent;
            if (survivalMargin <= 0) {
                score -= 150;
                doomed = true;
            }
            const double chip = std::min(bestAttackFrom(slot, *opp, state), 100.0);
            chipDamage = chip;
            score += chip;

            const battle::PredictedSet predicted = battle::predictSet(*opp, dex_);
            Combatant cand = ourCombatant(slot, state, false);
            applyStickyWebOnEntry(cand, state.ourConditions());  // it arrives at -1 Spe
            const Combatant oppC = opponentCombatant(*opp, state, predicted);
            if (battle::calc::effectiveSpeed(cand, state.ourConditions().tailwind,
                                             state.weather()) >
                battle::calc::effectiveSpeed(oppC, state.opponentConditions().tailwind,
                                             state.weather())) {
                score += 30;
                outspeeds = true;
            }
            // 4x weak to a revealed STAB of their active: feeding it is a pure
            // donation, tracked for the sack ordering below.
            for (const auto& mid : opp->moves) {
                const data::MoveData* md = dex_.move(mid);
                if (!md || md->category == data::MoveCategory::Status) continue;
                if (!hasType(oppC.types, md->type)) continue;  // STAB only
                if (dex_.effectiveness(md->type, cand.types) >= 4.0) fourXWeak = true;
            }
            // Revenge capability stacks ON TOP of the chip+speed score (the
            // reverted round REPLACED the score with it, which threw away the
            // chip signal and was part of why it got backed out).
            revenge = revengeBonus(slot, *opp, state);
            score += revenge;
            stake += revenge + chip;
            // Hard answer: its best attack removes >=90% of their current HP
            // AND it gets to act (outspeeds, or survives the arrival hit) —
            // the counter must outrank a bigger raw chip that dies first.
            if (chip >= 0.9 * opp->hpPercent() &&
                (outspeeds || survivalMargin > 0)) {
                score += 70;
            }
            // Utility switch-in: denial tools vs a setup threat, or Knock Off
            // vs an item-dependent one, priced as the averted census.
            bool denial = false, knock = false;
            for (const auto& mid : slot.moves) {
                if (isDenialMove(mid)) denial = true;
                if (mid == "knockoff") knock = true;
            }
            if ((oppSetsUp && denial) || (oppItemDependent && knock)) {
                score += avertedCensus;
            }
        }
        cands.push_back({i, score, doomed, survivalMargin, stake, chipDamage, revenge,
                         outspeeds, fourXWeak, thrTypical, thrMax});
    }
    if (cands.empty()) {
        lastDecision_ = "bailout: no switch candidates";
        return "default";
    }

    // Hard veto: drop candidates that die on arrival. If EVERY option is
    // doomed (forced switch = no "stay in" alternative here), don't give up on
    // the veto: rank by survival margin and keep only the best-surviving
    // one(s) — feeding the sturdiest mon beats feeding a full-HP sweeper.
    bool anySafe = false;
    for (const auto& c : cands) anySafe = anySafe || !c.doomed;
    // ...unless their active's census-implied P(win) cost exceeds 0.08 (the
    // calibrated form of the old raw sweepPenalty > 80: it deletes most of
    // the team regardless — the census's survivability gate means a nearly
    // dead "sweeper" no longer qualifies): survival margin is noise then —
    // SACK the lowest stake (HP + revenge + chip) instead, hard-preserving
    // any revenge killer for the free turn after the sack unless it's the
    // only option, and never feeding a full-HP mon while a chipped
    // non-revenge candidate exists.
    // Sack-chain cap: TWO scored sacks already fed to this same enemy species
    // is proof the chip line is not paying (audits: 3-4 mons fed one-per-turn
    // to a single sweeper) — the scored-sack branch closes for the rest of
    // the battle and the survival-margin ranking below holds instead.
    const bool sackCapped = opp && sacksAgainst_[util::toId(opp->species)] >= 2;
    if (!anySafe && opp && !sackCapped && sweepCostsPWin(*opp, req, state, 0.0)) {
        // Breakability gate: when no living mon's best chip per turn beats the
        // threat's per-turn recovery, every sack is pure donation into an
        // unbreakable wall — hold the line with the best survival-margin
        // candidate instead of feeding the sack ordering.
        if (unbreakableWall(*opp, req, state)) {
            const Candidate* hold = nullptr;
            for (const auto& c : cands) {
                if (!hold || c.survivalMargin > hold->survivalMargin) hold = &c;
            }
            turnsSinceSwitch_ = 0;
            lastDecision_ = "hold vs unbreakable";
            lastThreatTypical_ = hold->thrTypical;
            lastThreatMax_ = hold->thrMax;
            return "switch " + std::to_string(hold->index + 1);
        }
        // Sack policy: the LOWEST-HP mon that still chips goes; a chipper must
        // SURVIVE TO MOVE (outspeed or live the arrival hit) — a slow mon that
        // dies before acting chips nothing; never a >=90%-HP mon while any
        // alternative exists; never a mon 4x weak to their revealed STAB while
        // an alternative exists; revenge killers are preserved for the free
        // turn after the sack (unless forced).
        const auto hp = [&](const Candidate& c) { return slotHpPercent(req.team[c.index]); };
        const auto survivesToMove = [](const Candidate& c) {
            return c.outspeeds || c.survivalMargin > 0;
        };
        const auto betterSack = [&](const Candidate& a, const Candidate& b) {
            if (a.fourXWeak != b.fourXWeak) return !a.fourXWeak;  // never feed 4x-weak first
            const bool aFresh = hp(a) >= 90, bFresh = hp(b) >= 90;
            if (aFresh != bFresh) return !aFresh;  // never sack a healthy mon first
            const bool aChips = a.chip > 0 && survivesToMove(a);
            const bool bChips = b.chip > 0 && survivesToMove(b);
            if (aChips != bChips) return aChips;   // prefer a sack that still chips
            return hp(a) < hp(b);                  // lowest HP goes
        };
        // Never sack the ONLY mon whose best attack covers >=90% of the
        // win-condition's HP: it is the answer, everything else is fodder.
        const double oppHpNow = opp->hpPercent();
        int answers = 0;
        for (const auto& c : cands) {
            if (c.chip >= 0.9 * oppHpNow) ++answers;
        }
        const auto isOnlyAnswer = [&](const Candidate& c) {
            return answers == 1 && c.chip >= 0.9 * oppHpNow;
        };
        // Sack memory: after ONE feed to this same enemy mon, the next
        // candidate must EARN the turn — chip >= 15% or outspeed-and-
        // threaten — or the feeding stops (audit: 4 consecutive sacks fed
        // 4 mons to one Salazzle).
        const std::string oppId = util::toId(opp->species);
        const bool sackedBefore = sacksAgainst_[oppId] >= 1;
        const auto earns = [](const Candidate& c) {
            return c.chip >= 15.0 || (c.outspeeds && c.chip > 0);
        };
        const Candidate* sack = nullptr;
        for (const auto& c : cands) {
            if (c.revenge > 0) continue;  // preserve: it can KO them later
            if (cands.size() > 1 && isOnlyAnswer(c)) continue;  // preserve the answer
            if (sackedBefore && !earns(c)) continue;
            if (!sack || betterSack(c, *sack)) sack = &c;
        }
        if (!sack && !sackedBefore) {  // every candidate revenges: least valuable one goes
            for (const auto& c : cands) {
                if (cands.size() > 1 && isOnlyAnswer(c)) continue;
                if (!sack || betterSack(c, *sack)) sack = &c;
            }
        }
        if (!sack) {
            // Sack cap reached and nobody earns the feed: the best revenge
            // candidate goes, even if doomed — it at least threatens a KO
            // instead of donating another free turn.
            const Candidate* rev = nullptr;
            for (const auto& c : cands) {
                if (!rev || c.revenge > rev->revenge ||
                    (c.revenge == rev->revenge && c.chip > rev->chip)) {
                    rev = &c;
                }
            }
            turnsSinceSwitch_ = 0;
            lastDecision_ = "switch-revenge after sack cap";
            lastThreatTypical_ = rev->thrTypical;
            lastThreatMax_ = rev->thrMax;
            return "switch " + std::to_string(rev->index + 1);
        }
        ++sacksAgainst_[oppId];
        turnsSinceSwitch_ = 0;
        lastDecision_ = "switch-sack lowest-hp chipper vs sweeper";
        lastThreatTypical_ = sack->thrTypical;
        lastThreatMax_ = sack->thrMax;
        return "switch " + std::to_string(sack->index + 1);
    }
    double bestMargin = -1e9;
    for (const auto& c : cands) bestMargin = std::max(bestMargin, c.survivalMargin);
    double bestScore = -1e9;
    std::vector<size_t> best;
    for (const auto& c : cands) {
        if (anySafe && c.doomed) continue;
        if (!anySafe && c.survivalMargin < bestMargin - 5.0) continue;
        if (c.score > bestScore + 1e-9) {
            bestScore = c.score;
            best = {c.index};
        } else if (c.score > bestScore - 1e-9) {
            best.push_back(c.index);
        }
    }
    if (best.empty()) {
        lastDecision_ = "bailout: no rankable switch";
        return "default";
    }
    turnsSinceSwitch_ = 0;
    lastDecision_ = "switch-pick score=" + std::to_string(static_cast<int>(bestScore));
    size_t pick = best[std::uniform_int_distribution<size_t>(0, best.size() - 1)(rng_)];
    for (const auto& c : cands) {
        if (c.index == pick) {
            lastThreatTypical_ = c.thrTypical;
            lastThreatMax_ = c.thrMax;
        }
    }
    return "switch " + std::to_string(pick + 1);
}

search::SimState SmartAgent::sampleWorld(const search::SimState& sim,
                                         const battle::BattleState& state, int w) {
    search::SimState world = sim;
    for (size_t i = 0; i < world.them.mons.size() && i < state.opponentTeam().size();
         ++i) {
        const auto& obs = state.opponentTeam()[i];
        // A transformed mon (Imposter Ditto) IS our copied mon: the root sim
        // already carries the copied moveset, stats and item override.
        // Resampling from its own randbats role here — Ditto's sole pool is
        // {Transform} — replaced that override in EVERY searched world, so the
        // whole search read a full-stats copy of our own sweeper as harmless
        // and stayed in losing matchups. Leave the root override untouched.
        if (!obs.transformedInto.empty()) continue;
        const battle::PredictedSet p = battle::predictSet(obs, dex_);
        auto& mon = world.them.mons[i];
        if (obs.item.empty() && !p.possibleItems.empty()) {
            mon.c.item = p.possibleItems[std::uniform_int_distribution<size_t>(
                0, p.possibleItems.size() - 1)(rng_)];
        }
        if (obs.ability.empty() && !p.possibleAbilities.empty()) {
            mon.c.ability = p.possibleAbilities[std::uniform_int_distribution<size_t>(
                0, p.possibleAbilities.size() - 1)(rng_)];
        }
        // Concrete 4-move set drawn from ONE compatible role's pool,
        // seeded with the revealed moves. Filling from the cross-role
        // union built sets no real mon runs, and pinning the whole
        // pool of >4-move roles made every sampled world identical.
        const std::vector<std::string> moves = battle::sampleMoveset(obs, dex_, rng_);
        if (!moves.empty()) mon.moves = moves;  // PP-filtered at the source

        // Opponent tera: model their un-spent tera in AT MOST one of
        // the K sampled worlds, on the active mon only, so their real
        // current typing dominates the aggregated policy (audit: a
        // speculative defensive tera flipped our move choice twice).
        if (w == 0 && !world.them.teraUsed && i == world.them.active &&
            obs.teraType.empty() && !p.possibleTeraTypes.empty()) {
            mon.pendingTeraType = p.possibleTeraTypes[std::uniform_int_distribution<size_t>(
                0, p.possibleTeraTypes.size() - 1)(rng_)];
            world.them.teraAvailable = true;
        }
    }
    // Zoroark Illusion (minimum viable): while their team still has
    // unrevealed slots and no Zoroark form has been revealed, ONE
    // sampled world models "the active" as that Zoroark — otherwise
    // Illusion is a permanent blind spot and gKOs walk into the
    // wrong typing.
    if (w == 1 && sim.them.hiddenCount > 0 && !world.them.mons.empty() &&
        !world.them.mons[world.them.active].fainted()) {
        const char* zoroId = nullptr;
        for (const char* z : {"zoroarkhisui", "zoroark"}) {
            if (!dex_.randbats(z)) continue;
            bool revealed = false;
            for (const auto& obs : state.opponentTeam()) {
                if (util::toId(obs.species) == z) revealed = true;
            }
            if (!revealed) {
                zoroId = z;
                break;
            }
        }
        const data::Species* zs = zoroId ? dex_.species(zoroId) : nullptr;
        const data::RandbatsSet* zset = zoroId ? dex_.randbats(zoroId) : nullptr;
        if (zs && zset) {
            auto& active = world.them.mons[world.them.active];
            search::SimMon zoro;
            zoro.c.level = zset->level;
            zoro.c.species = zs->name;
            zoro.c.types = zs->types;
            zoro.c.stats = battle::calc::estimateRandbatsStats(zs->baseStats, zset->level);
            zoro.c.ability = "illusion";
            zoro.c.hpPercent = active.c.hpPercent;  // what the fake shows
            zoro.c.boosts = active.c.boosts;
            zoro.c.status = active.c.status;
            zoro.moves = zset->allMoves();
            world.them.mons[world.them.active] = std::move(zoro);
        }
    }
    // Phantom bench (round 2): give each world a CONCRETE sampled bench
    // for the opponent's unrevealed slots — species/role/tera/moves/
    // ability/item drawn per docs/randbats-generation-rules.md — so
    // their switch rows are real search actions instead of a flat
    // hiddenCount*140 eval term. hiddenCount drops to 0 in the world:
    // the material now stands on the field, and the flat kHidden
    // placeholder is never consulted in a sampled world.
    if (world.them.hiddenCount > 0) {
        const std::vector<battle::SampledOpponent> hidden = battle::sampleHiddenTeam(
            state.opponentTeam(), world.them.hiddenCount, dex_, rng_);
        for (const auto& hm : hidden) {
            search::SimMon m;
            m.c.level = hm.level;
            m.c.species = hm.species;
            if (const data::Species* sp = dex_.species(hm.species)) {
                m.c.types = sp->types;
                m.c.stats = battle::calc::estimateRandbatsStats(sp->baseStats, hm.level);
                m.c.nfe = sp->nfe;
                m.c.weightKg = sp->weightkg;
            }
            m.c.ability = hm.ability;
            m.c.item = hm.item;
            m.pendingTeraType = hm.teraType;
            m.moves = hm.moves;
            for (const auto& mid : m.moves) {
                if (mid == "bodypress") m.bodyPressThreat = true;
                if (search::isPhazeMove(mid)) m.phazeThreat = true;
                if (mid == "painsplit") m.painSplitThreat = true;
                // Allowlist (sustained: Wish counts), not md->heals: drain
                // moves aren't recovery.
                if (search::isSustainedRecoveryId(mid) && mid != "painsplit") {
                    m.healThreat = true;
                }
                const data::MoveData* md = dex_.move(mid);
                if (!md) continue;
                if (md->selfBoostSum > 0) m.setupThreat = true;
            }
            world.them.mons.push_back(std::move(m));
        }
        world.them.hiddenCount -= static_cast<int>(hidden.size());
    }
    return world;
}

int SmartAgent::pickEndgameRow(const std::vector<std::pair<search::Action, double>>& rows,
                               const search::SimState& sim, const data::Dex& dex,
                               bool onlyMoves) {
    // The opponent's reply is not what separates tied rows — what OUR action
    // leaves behind is — so the tie eval runs our row against their no-action
    // filler (the same one the maximin uses for a side with no usable action).
    const search::Action noop{search::Action::Move, "", 0, false};
    int best = -1;
    double bestTie = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (onlyMoves && rows[i].first.kind == search::Action::Switch) continue;
        if (best >= 0 && rows[i].second < rows[best].second) continue;
        const double tie =
            search::evaluate(search::simulateTurn(sim, rows[i].first, noop, dex), dex);
        if (best < 0 || rows[i].second > rows[best].second || tie > bestTie) {
            best = static_cast<int>(i);
            bestTie = tie;
        }
    }
    return best;
}

std::string SmartAgent::choose(const battle::Request& req, const battle::BattleState& state) {
    lastSearchValue_ = 0;
    lastSearchDelta_ = 0;
    lastTeraProposed_ = false;
    lastTeraClause_.clear();
    lastThreatTypical_ = -1;
    lastThreatMax_ = -1;
    lastPWin_ = -1;
    if (req.wait) {
        lastDecision_ = "bailout: wait";
        return "";
    }
    if (req.teamPreview) {
        lastDecision_ = "bailout: team preview";
        return "default";
    }
    if (req.forceSwitch) return pickSwitch(req, state);
    if (req.moves.empty()) {
        lastDecision_ = "bailout: no moves in request";
        return "default";
    }

    // Hyper Beam-class recharge turns offer a single pseudo-move "recharge"
    // with no dex entry: it is a known no-op — pick it directly instead of
    // dropping through every filter to a blind "default".
    for (size_t i = 0; i < req.moves.size(); ++i) {
        if (req.moves[i].id == "recharge" && !req.moves[i].disabled) {
            lastDecision_ = "bailout: recharge turn";
            // Forced turn, but log a real pwin instead of the -1 sentinel
            // (it polluted the training rows and every pwin-trace audit).
            lastPWin_ = contextPWin(req, state, 0.0);
            return "move " + std::to_string(i + 1);
        }
    }

    ++turnsSinceSwitch_;

    const battle::TeamSlot* activeSlot = nullptr;
    for (const auto& slot : req.team) {
        if (slot.active) activeSlot = &slot;
    }
    const battle::ObservedPokemon* opp = state.opponentActive();
    // Provisional P(win) at v=0 so shortcut decisions (guaranteed KO, priority
    // finisher, opening) log a calibrated pwin too; the search path overwrites
    // it with P at the chosen action's value.
    lastPWin_ = contextPWin(req, state, 0.0);

    // Opponent unknown (first request of the game): strongest STAB by power.
    if (!activeSlot || !opp) {
        double bestScore = -1;
        size_t bestIdx = 0;
        for (size_t i = 0; i < req.moves.size(); ++i) {
            const auto& option = req.moves[i];
            if (option.disabled || option.pp <= 0) continue;
            const data::MoveData* m = dex_.move(option.id);
            if (!m || m->category == data::MoveCategory::Status) continue;
            double score = m->basePower * m->accuracyFraction();
            if (activeSlot) {
                if (const data::Species* s = dex_.species(activeSlot->speciesName())) {
                    if (hasType(s->types, m->type)) score *= 1.5;
                }
            }
            if (score > bestScore) {
                bestScore = score;
                bestIdx = i;
            }
        }
        if (bestScore >= 0) {
            lastDecision_ = "opening: strongest STAB";
            return "move " + std::to_string(bestIdx + 1);
        }
        lastDecision_ = "bailout: opening with no damaging move";
        return "default";
    }

    const battle::PredictedSet predicted = battle::predictSet(*opp, dex_);
    const Combatant us = ourCombatant(*activeSlot, state, true);
    const Combatant them = opponentCombatant(*opp, state, predicted);
    const int oppHp = opp->hpPercent();
    const double ourHp = us.hpPercent;

    // Once-per-stay bookkeeping (No Retreat class): a fresh switch-in clears
    // the set; otherwise the last move joins it (the bot clicked No Retreat
    // 4x — 3 -fails — in one audited game).
    if (state.ourActiveTurnsOnField() <= 1) {
        usedOnceThisStay_.clear();
    } else if (search::isOncePerStayMove(state.ourLastMove())) {
        usedOnceThisStay_.insert(state.ourLastMove());
    }

    // No-progress detector: record {our last move, opp HP, our HP, opp
    // positive boost stages, opp species} each decision. Three-plus turns of
    // the same move while opp HP didn't fall = churning in place when EITHER
    // our HP fell (the original bleed loop) OR — same opp mon on the field —
    // their boosts rose or their HP rose: a "we chip, they Roost it all back,
    // we take zero damage" loop is invisible to the ourHp-only test (a
    // Magnezone clicked the same move 13 flat-HP turns while a Dunsparce
    // Coiled to +6). Drop that row and re-open the switch rows this turn.
    // Also note when their active out-healed our damage last turn (a 9-HP
    // Moltres Roosted to 236 while switches stayed vetoed).
    const bool oppOutHealedUs = !recentTurns_.empty() && oppHp > recentTurns_.back().oppHp;
    const battle::Boosts& oppBoostsNow = state.opponentBoosts();
    const int oppBoostSum = std::max(0, oppBoostsNow.atk) + std::max(0, oppBoostsNow.def) +
                            std::max(0, oppBoostsNow.spa) + std::max(0, oppBoostsNow.spd) +
                            std::max(0, oppBoostsNow.spe);
    recentTurns_.push_back({state.ourLastMove(), oppHp, static_cast<int>(ourHp),
                            oppBoostSum, util::toId(opp->species)});
    while (recentTurns_.size() > 4) recentTurns_.pop_front();
    bool noProgress = false;
    std::string stuckMove;
    if (recentTurns_.size() >= 3) {
        const TurnRecord& oldest = recentTurns_[recentTurns_.size() - 3];
        const TurnRecord& middle = recentTurns_[recentTurns_.size() - 2];
        const TurnRecord& newest = recentTurns_.back();
        if (!newest.move.empty() && newest.move == middle.move &&
            middle.move == oldest.move && newest.oppHp >= oldest.oppHp) {
            const bool weBleed = newest.ourHp < oldest.ourHp;
            const bool sameOppMon = newest.oppSpecies == oldest.oppSpecies &&
                                    newest.oppSpecies == middle.oppSpecies;
            const bool theyGain = sameOppMon && (newest.oppBoosts > oldest.oppBoosts ||
                                                 newest.oppHp > oldest.oppHp);
            // Net-zero stalemate: the same DAMAGING move three times into the
            // same mon whose HP never net-dropped is no progress even when
            // nobody is bleeding — the out-heal loop the gain/bleed tests
            // can't see (audit: 8 turns of EQ into Morning Sun, pwin bled
            // 0.53->0.05 with no single-turn alarm while our HP stayed full).
            // Status clicks are excluded: repeating setup is not a stall.
            const data::MoveData* clickMd = dex_.move(newest.move);
            const bool stalemate = sameOppMon && clickMd &&
                                   clickMd->category != data::MoveCategory::Status;
            if (weBleed || theyGain || stalemate) {
                noProgress = true;
                stuckMove = newest.move;
            }
        }
    }

    // Failed-move evidence: our last click produced |-fail| or |-immune| —
    // instant no-progress evidence (no 3-turn wait), and the SECOND fail of
    // the same row drops it for the rest of the battle. Rows whose failure is
    // CONDITIONAL on the target are tracked per target species ("id|species"),
    // so a new target starts clean while two fails vs the SAME one still veto
    // it there: Sucker Punch (status click, no attack queued) and every
    // |-immune| (a type/ability immunity belongs to the mon in front of us,
    // not to the move — two mispredicted Earthquakes into Flying switch-ins
    // used to kill Earthquake battle-wide, grounded targets included).
    if (state.ourLastMoveFailed() && !state.ourLastMove().empty()) {
        // The target the verdict was recorded AGAINST, captured at |-fail| /
        // |-immune| time. Their active at THIS request is a different mon
        // whenever anything pivoted in between (U-turn, Eject Button,
        // post-faint replacement), and charging the immunity to the arrival —
        // typically the grounded mon our Earthquake OHKOs — is exactly the
        // misattribution the per-target key exists to prevent.
        const bool perTarget =
            state.ourLastMove() == "suckerpunch" || state.ourLastMoveImmune();
        const auto keyFor = [&](const std::string& species) {
            return perTarget ? state.ourLastMove() + "|" + util::toId(species)
                             : state.ourLastMove();
        };
        const std::string& failTarget = state.ourLastMoveFailTarget();
        // An EMPTY capture means nobody was standing there at |-fail| time —
        // their active fainted mid-turn before our slower Sucker Punch
        // resolved — so a target-conditional verdict has no target to name.
        // Falling back to their CURRENT active charged the failure to the
        // replacement, a mon that had nothing to do with it: exactly what the
        // per-target key exists to prevent. Count nothing instead. The bare
        // (unconditional) key is unaffected — it names only the move.
        const bool countable = !perTarget || !failTarget.empty();
        if (countable && state.turn() != lastFailCountedTurn_) {
            lastFailCountedTurn_ = state.turn();
            ++moveFailCounts_[keyFor(failTarget)];
        }
        noProgress = true;  // the click provably did nothing
        // ...but the row counts as STUCK only where the veto actually applies:
        // a target-conditional verdict recorded against a mon that has since
        // pivoted out says nothing about the one in front of us now, and
        // stuckMove drops the row from the eval list outright.
        const auto live = moveFailCounts_.find(keyFor(opp->species));
        if (live != moveFailCounts_.end() && live->second >= 2) {
            stuckMove = state.ourLastMove();
        }
    }

    // Evaluate all usable moves (pessimistic over their hidden ability/item).
    const battle::SideConditions oppCond = state.opponentConditions();
    std::vector<MoveEval> evals;
    for (size_t i = 0; i < req.moves.size(); ++i) {
        const auto& option = req.moves[i];
        if (option.disabled || option.pp <= 0) continue;
        // First-turn-only moves are wasted turns after that.
        if ((option.id == "fakeout" || option.id == "firstimpression") &&
            state.ourActiveTurnsOnField() > 1) {
            continue;
        }
        // Consecutive Protect very likely fails; a pending Wish makes a second
        // Wish fail outright (observed -fail losing a mon).
        if ((option.id == "protect" || option.id == "wish") &&
            state.ourLastMove() == option.id) {
            continue;
        }
        // Hard no-op filters: clicks that provably do nothing from this
        // position (the sim vetoes them too, but the agent's non-search paths
        // must never see them as options at all).
        if (option.id == "leechseed" && opp->leechSeed) continue;
        if (option.id == "stealthrock" && oppCond.stealthRock) continue;
        if (option.id == "spikes" && oppCond.spikes >= 3) continue;
        if (option.id == "toxicspikes" && oppCond.toxicSpikes >= 2) continue;
        if (option.id == "substitute" && state.ourSubstitute()) continue;
        // Once-per-stay moves fail on a repeat during the same stay (No
        // Retreat / Belly Drum / Fillet Away / Clangorous Soul).
        if (search::isOncePerStayMove(option.id) && usedOnceThisStay_.count(option.id)) {
            continue;
        }
        // Evidence-driven drop: this row -failed/-immuned twice. Both keys are
        // consulted — the bare id for unconditional fails and "id|species" for
        // the target-conditional ones (Sucker Punch, immunities), so an
        // immunity only vetoes the row against the mon that was immune. The
        // evals-empty fallback below re-admits everything if this vetoes the
        // whole set.
        {
            const auto vetoed = [&](const std::string& key) {
                const auto fit = moveFailCounts_.find(key);
                return fit != moveFailCounts_.end() && fit->second >= 2;
            };
            if (vetoed(option.id) ||
                vetoed(option.id + "|" + util::toId(opp->species))) {
                continue;
            }
        }
        const data::MoveData* m = dex_.move(option.id);
        if (!m) continue;
        MoveEval e;
        e.index = i;
        e.option = &option;
        e.data = m;
        e.damage = ourDamage(us, *opp, state, *m);
        // Recoil/crash hard-veto: never pick a move whose expected self-damage
        // is lethal from our current HP — unless the move guarantees the KO
        // (trading the last sliver for a kill is fine; suiciding into a
        // survivor is not).
        if (!e.damage.guaranteedKO(oppHp)) {
            double selfPct = 0;
            if (m->recoilFraction > 0) {
                const double oppMaxHp = std::max(1, them.stats.hp);
                const double expectedRaw =
                    std::min((e.damage.minDamage + e.damage.maxDamage) / 2.0,
                             oppMaxHp * oppHp / 100.0);
                selfPct = expectedRaw * m->recoilFraction * 100.0 /
                          std::max(1, us.stats.hp);
            } else if (m->hasCrashDamage) {
                selfPct = (1.0 - m->accuracyFraction()) * 50.0;  // miss = half max HP
            }
            // selfPct > 0 guard: a zero-recoil estimate must never veto (the
            // old hpPercent-truncation bug made 0 >= 0 drop EVERY move).
            if (selfPct > 0 && selfPct >= ourHp) continue;
        }
        evals.push_back(e);
    }
    if (evals.empty()) {
        // Every move was vetoed (lethal recoil from a sliver of HP, all clicks
        // no-ops...). A blind "default" hands the server the pick and logs
        // nothing — re-admit every usable move and decide among them instead.
        for (size_t i = 0; i < req.moves.size(); ++i) {
            const auto& option = req.moves[i];
            if (option.disabled || option.pp <= 0) continue;
            const data::MoveData* m = dex_.move(option.id);
            if (!m) continue;
            MoveEval e;
            e.index = i;
            e.option = &option;
            e.data = m;
            e.damage = ourDamage(us, *opp, state, *m);
            evals.push_back(e);
        }
    }
    if (evals.empty()) {
        lastDecision_ = "bailout: no usable moves";
        return "default";
    }

    // No-progress: drop the churned row — three turns of it moved nothing
    // while we bled (or they healed/boosted through it) — as long as any
    // other option remains.
    if (noProgress && evals.size() > 1) {
        std::vector<MoveEval> kept;
        for (const auto& e : evals) {
            if (e.option->id != stuckMove) kept.push_back(e);
        }
        if (!kept.empty()) evals = std::move(kept);
    }

    // Finish rule for MOVES (the switch veto below already covers switches):
    // their active is nearly dead and a damaging move's expected*accuracy
    // already covers its HP — veto every zero-damage click outright, even if
    // they threaten a KO back (audit: Toxic Spikes into a 12.9% Drifblim that
    // then swept 6-0; "opp <= 20% + zero-damage move" stuck at 16.9%).
    if (oppHp < 15) {
        bool haveFinisher = false;
        for (const auto& e : evals) {
            if (e.damage.expected() * e.data->accuracyFraction() >= oppHp) {
                haveFinisher = true;
                break;
            }
        }
        if (haveFinisher) {
            std::vector<MoveEval> damaging;
            for (const auto& e : evals) {
                if (e.damage.expected() * e.data->accuracyFraction() > 0) {
                    damaging.push_back(e);
                }
            }
            if (!damaging.empty()) evals = std::move(damaging);
        }
    }

    const Threat threat = opponentThreat(*opp, *activeSlot, state);

    // Speed comparison. `them` carries their CURRENT boosts and any revealed
    // tera type, so a +1 Spe or tera'd attacker is priced as such.
    const double ourSpe =
        battle::calc::effectiveSpeed(us, state.ourConditions().tailwind, state.weather());
    const double oppSpe =
        battle::calc::effectiveSpeed(them, state.opponentConditions().tailwind, state.weather());
    const bool outspeedMaybe = ourSpe > oppSpe;
    const bool theyCanKOUs = threat.maxPercent >= ourHp;

    // A possible priority move that KOs us moves first regardless of speed, so
    // it must void the "we outspeed" safety of the guaranteed-KO shortcut.
    bool theyCanPriorityKOUs = false;
    {
        DamageContext prioCtx;
        prioCtx.weather = state.weather();
        prioCtx.terrain = state.terrain();
        const battle::SideConditions ourSide = state.ourConditions();
        prioCtx.defenderSide = &ourSide;
        for (const auto& moveId : predicted.possibleMoves) {
            const data::MoveData* pm = dex_.move(moveId);
            if (!pm || pm->priority <= 0 || pm->category == data::MoveCategory::Status) {
                continue;
            }
            Combatant prioAttacker = them;
            applyProteanType(prioAttacker, *opp, *pm);  // priority click STABs too
            const DamageEstimate est =
                battle::calc::estimateDamage(prioAttacker, us, *pm, dex_, prioCtx);
            if (est.maxPercent * pm->accuracyFraction() >= ourHp) {
                theyCanPriorityKOUs = true;
                break;
            }
        }
    }

    const bool teraAvailable = !req.teraType.empty();
    const bool lastMon = countRemaining(req.team) == 1;

    // Tera discipline: tera pays when it converts a non-KO into a KO or flips
    // a possible incoming super-effective hit to neutral-or-better. The flip
    // check runs over the possible-move UNION — the revealed-only version was
    // satisfiable on 9% of turns (vs 39%) — and the old "opens a worse
    // weakness" sub-clause is gone (measured blocking 0/105: pure dead code
    // that only cost cycles).
    const bool teraFlipsDefense =
        teraAvailable && teraFlipsDefenseFor(*opp, us.types, req.teraType);

    // Defensive tera spend: converting their best incoming 2HKO (over the
    // possible-move union) into a 3HKO-or-worse is worth the resource even
    // without a KO conversion — tera went unused in 72% of audited games.
    bool teraBreaks2HKO = false;
    if (teraAvailable) {
        DamageContext inCtx;
        inCtx.weather = state.weather();
        inCtx.terrain = state.terrain();
        const battle::SideConditions ourSide = state.ourConditions();
        inCtx.defenderSide = &ourSide;
        Combatant teraUs = us;
        teraUs.teraType = req.teraType;
        double incNow = 0, incTera = 0;
        for (const auto& mid : predicted.possibleMoves) {
            const data::MoveData* md = dex_.move(mid);
            if (!md || md->category == data::MoveCategory::Status) continue;
            Combatant inAttacker = them;
            applyProteanType(inAttacker, *opp, *md);  // incoming click STABs too
            incNow = std::max(incNow,
                              battle::calc::estimateDamage(inAttacker, us, *md, dex_, inCtx)
                                      .expected() *
                                  md->accuracyFraction());
            incTera = std::max(
                incTera, battle::calc::estimateDamage(inAttacker, teraUs, *md, dex_, inCtx)
                                 .expected() *
                             md->accuracyFraction());
        }
        teraBreaks2HKO = 2.0 * incNow >= ourHp && 3.0 * incTera < ourHp;
    }

    // Sweep denial (clause "sweepDenial"): their active is >=2 offensive
    // stages up AND the census says it beats >=2 of our remaining mons — a
    // defensive tera is allowed independent of every other threshold.
    const bool sweepDenial = teraAvailable && teraSweepDenial(*opp, req, state);

    auto withTera = [&](const MoveEval& e) {
        std::string choice = "move " + std::to_string(e.index + 1);
        if (!teraAvailable) return choice;
        Combatant teraUs = us;
        teraUs.teraType = req.teraType;
        const DamageEstimate teraDmg = ourDamage(teraUs, *opp, state, *e.data);
        if (teraDiscipline(*e.data, e.damage, teraDmg, oppHp, teraFlipsDefense,
                           teraBreaks2HKO, sweepDenial, /*gateBlocked=*/false)) {
            lastTeraProposed_ = true;
            choice += " terastallize";
        }
        return choice;
    };

    // While asleep/frozen we only act 45%/20% of the time: nothing is
    // "guaranteed" — route those turns through the search, whose act-chance
    // scaling prices the likely whiff (122 phantom turns audited; a Smeargle
    // reached +4 during our "guaranteed KO" sleep turns).
    const bool mayNotAct = us.status == "slp" || us.status == "frz";

    // A Ditto is a transformed copy of one of OUR mons by the time we can hit
    // it: its predicted stats/moves are the pre-transform blob and every
    // "guaranteed" number about it is fiction — never shortcut into it, let
    // the search price the mirror (11% of audited gKO firings were wrong;
    // Ditto whiffs were a recurring class).
    const bool dittoTarget = util::toId(opp->species) == "ditto";

    // (a) Guaranteed KO while safe -> take it (highest accuracy among them).
    if (!mayNotAct && !dittoTarget) {
        // Possible Triage gives their drain moves priority: they can heal back
        // above our KO range before we act, so only a KO with a wide margin
        // still counts as guaranteed (audit: healed through a "guaranteed" KO).
        const bool triagePossible =
            them.ability == "triage" ||
            (them.ability.empty() && contains(predicted.possibleAbilities, "triage"));
        const bool triageHeal =
            triagePossible && (contains(predicted.possibleMoves, "drainingkiss") ||
                               contains(predicted.possibleMoves, "drainpunch") ||
                               contains(predicted.possibleMoves, "gigadrain"));

        // All-recovery extension of the Triage guard: ANY recovery move in
        // the possible-move union can land before our hit when we don't
        // clearly outspeed, and the "guaranteed" KO evaporates mid-heal —
        // require the KO to hold THROUGH the heal (oppHp + healFrac). Pain
        // Split is priced at a 25-point proxy, the true heals at 50.
        // IMMEDIATE list only: Wish heals the turn AFTER the click, so it
        // can never beat this turn's KO and must not disarm the shortcut.
        int unionHealPct = 0;
        for (const auto& mid : predicted.possibleMoves) {
            if (search::isImmediateRecoveryId(mid)) {
                unionHealPct = std::max(unionHealPct, mid == "painsplit" ? 25 : 50);
            }
        }

        // Defensive-tera realism: only an un-tera'd opponent side can still
        // flip the target's typing out from under our KO move.
        bool oppTeraSpent = false;
        for (const auto& mon : state.opponentTeam()) {
            if (!mon.teraType.empty()) oppTeraSpent = true;
        }
        const bool oppCanTera = opp->teraType.empty() && !oppTeraSpent;

        // Locking into an Outrage-class move hands the rest of their team free
        // setup turns (audit: a locked Outrage gave a Lapras a free Dragon
        // Dance and the game). Unrevealed mons count as possible setup.
        const auto isLockMove = [](const std::string& id) {
            return id == "outrage" || id == "ragingfury" || id == "thrash" ||
                   id == "petaldance";
        };
        int oppAlive = 6;
        bool benchSetupRisk = state.opponentTeam().size() < 6;
        for (const auto& mon : state.opponentTeam()) {
            if (mon.fainted) --oppAlive;
            if (mon.fainted || &mon == opp || benchSetupRisk) continue;
            const battle::PredictedSet bp = battle::predictSet(mon, dex_);
            for (const auto& mid : bp.possibleMoves) {
                const data::MoveData* md = dex_.move(mid);
                if (md && md->selfBoostSum > 0) {
                    benchSetupRisk = true;
                    break;
                }
            }
        }

        struct KOPick {
            const MoveEval* e = nullptr;
            bool lockRisky = false;    // Outrage-class lock while setup lurks
            bool teraSafe = true;      // SE/neutral across their possible teras
            bool teraBlanked = false;  // some plausible tera makes it immune
        };
        KOPick bestKO;
        for (const auto& e : evals) {
            if (e.option->id == "suckerpunch") continue;  // conditional: never "guaranteed"
            // Confused + lock-in: confusion self-hits use the (boosted) Atk and
            // the lock keeps offering them (audit: +4 Outrage killed our own mon).
            if (state.ourConfused() && isLockMove(e.option->id)) continue;
            if (!e.damage.guaranteedKO(oppHp) || e.damage.maxDamage <= 0) continue;
            if (triageHeal && e.data->priority <= 0 &&
                !e.damage.guaranteedKO(std::min(100, oppHp + 40))) {
                continue;  // they heal first; the "KO" evaporates
            }
            // Union recovery + they plausibly move first (we don't clearly
            // outspeed, and this isn't a priority move): the KO must hold
            // through the heal (b15-class whiffs: Roost turned a "guaranteed"
            // KO into a free turn for them).
            if (unionHealPct > 0 && !outspeedMaybe && e.data->priority <= 0 &&
                !e.damage.guaranteedKO(std::min(100, oppHp + unionHealPct))) {
                continue;
            }
            if (e.data->accuracyFraction() < 0.95) continue;  // a miss = a dead mon
            // When they can KO us back, a whiff IS the game: only a true
            // 100%-accuracy move counts as guaranteed (audit: 90%-acc
            // "guaranteed" KOs missed and died on the counter-hit).
            if (theyCanKOUs && e.data->accuracyFraction() < 1.0) continue;
            if (e.data->recoilFraction > 0 && ourHp < 40) continue;  // recoil suicide
            // Life Orb recoil (10% max HP) self-KOs on the "free" turn too.
            if (us.item == "lifeorb" && ourHp <= 10) continue;

            KOPick cand;
            cand.e = &e;
            cand.lockRisky = isLockMove(e.option->id) && oppAlive >= 2 && benchSetupRisk;
            if (oppCanTera) {
                // Tera-blank veto (re-added): RECOMPUTE the KO against every
                // defensive tera they might pick; if the worst case no longer
                // guarantees it, this is not a free KO turn — fall through to
                // the search, which prices the tera branch properly.
                DamageContext teraCtx;
                teraCtx.weather = state.weather();
                teraCtx.terrain = state.terrain();
                teraCtx.defenderSide = &oppCond;
                for (const auto& t : predicted.possibleTeraTypes) {
                    const double eff = dex_.effectiveness(e.data->type, {t});
                    if (eff < 1.0) cand.teraSafe = false;
                    Combatant teraDef = them;
                    teraDef.teraType = t;
                    if (!battle::calc::estimateDamage(us, teraDef, *e.data, dex_, teraCtx)
                             .guaranteedKO(oppHp)) {
                        cand.teraBlanked = true;
                    }
                }
            }
            // Prefer: not lock-risky > robust to defensive tera > accuracy.
            const auto better = [](const KOPick& a, const KOPick& b) {
                if (a.lockRisky != b.lockRisky) return !a.lockRisky;
                if (a.teraSafe != b.teraSafe) return a.teraSafe;
                return a.e->data->accuracyFraction() > b.e->data->accuracyFraction();
            };
            if (!bestKO.e || better(cand, bestKO)) bestKO = cand;
        }
        // A lock-risky pick, or a KO a plausible defensive tera blanks, goes
        // through the search instead (3 of 21 gKO firings were
        // tera-falsified, each losing the pivotal mon).
        if (bestKO.e && bestKO.lockRisky) bestKO.e = nullptr;
        if (bestKO.e && bestKO.teraBlanked) bestKO.e = nullptr;
        // A revealed teammate that's immune to the chosen move (by type, or by
        // an ability that is its only possibility) can turn the "free" KO turn
        // into a free switch-in for them — but only abandon the shortcut when
        // that would leave us HELPLESS: none of our other moves touches the
        // immune mon either. If we do have an answer, take the free KO; if
        // they switch the immune mon in instead, we just use the other move
        // next turn (audit: the blanket version suppressed real KOs).
        bool immuneSwitchIn = false;
        if (bestKO.e) {
            DamageContext benchCtx;
            benchCtx.weather = state.weather();
            benchCtx.terrain = state.terrain();
            for (const auto& mon : state.opponentTeam()) {
                if (mon.fainted || mon.active) continue;
                const battle::PredictedSet benchPredicted = battle::predictSet(mon, dex_);
                const Combatant bench = opponentCombatant(mon, state, benchPredicted);
                if (battle::calc::estimateDamage(us, bench, *bestKO.e->data, dex_, benchCtx)
                        .maxDamage != 0) {
                    continue;  // the KO move itself threatens this bench mon
                }
                bool haveAnswer = false;
                for (const auto& e : evals) {
                    if (battle::calc::estimateDamage(us, bench, *e.data, dex_, benchCtx)
                            .maxDamage > 0) {
                        haveAnswer = true;
                        break;
                    }
                }
                if (!haveAnswer) {
                    immuneSwitchIn = true;
                    break;
                }
            }
        }
        // Relaxed KO-race gate: even when they can KO us back and we might be
        // slower, still take the KO — a 1-for-1 trade beats dying for free
        // (audit: the old possible-Scarf worst-casing refused the KO, clicked
        // something else, and the bot died anyway). A possible priority KO on
        // us still blocks — they act first regardless of speed — and the
        // guards above (immunity, tera-blank, Triage heal, Outrage lock,
        // accuracy, recoil) are unchanged.
        // Slower + KO-able back is a 0-for-1 donation, not a trade: our move
        // never executes. Only shortcut when we plausibly move first or they
        // can't kill us — and "can't kill us" needs 15% HEADROOM when we're
        // slower, because the threat number is an estimate: a +2 Fillet Away
        // tera Veluza it under-read OHKO'd the "safe" clicker first (S25
        // seq230). Being wrong while slower is a free death.
        if (bestKO.e && !immuneSwitchIn &&
            ((outspeedMaybe && !theyCanPriorityKOUs) ||
             threat.maxPercent < ourHp - 15)) {
            lastDecision_ = "guaranteed KO";
            return withTera(*bestKO.e);
        }
    }

    // (b) Slower and about to be KO'd: a priority move that finishes them wins.
    // Same Ditto exclusion as (a): its Transformed stats/moves make any
    // "guaranteed" number about it fiction — let the search price the mirror.
    if (!outspeedMaybe && theyCanKOUs && !dittoTarget) {
        for (const auto& e : evals) {
            // Sucker Punch is NEVER a guaranteed finisher: it fails outright
            // if the target picks a status move — which is exactly what a
            // setup mon does with its free turn (S25 seq233: seven straight
            // fast-path Sucker Punches, two -fails, a Nasty Plot Gengar set
            // up on them and swept 4). The search models that failure mode;
            // let it price the click instead.
            if (e.option->id == "suckerpunch") continue;
            if (e.data->priority > 0 && e.damage.guaranteedKO(oppHp)) {
                lastDecision_ = "priority finisher";
                return withTera(e);
            }
        }
    }

    // --- Deep decision: depth-N maximin over simulated turns ---
    search::SimState sim;
    sim.turn = state.turn();
    sim.weather = state.weather();
    sim.terrain = state.terrain();
    sim.us.cond = state.ourConditions();
    sim.them.cond = state.opponentConditions();

    // Our side: the full team; the active mon only gets its currently-usable moves.
    size_t activeIdx = 0;
    for (size_t i = 0; i < req.team.size(); ++i) {
        const auto& slot = req.team[i];
        search::SimMon m;
        m.c = ourCombatant(slot, state, slot.active);
        if (slot.fainted()) m.c.hpPercent = 0;
        m.pendingTeraType = slot.teraType;
        if (slot.active) {
            activeIdx = i;
            for (const auto& e : evals) m.moves.push_back(e.option->id);
            // Once-per-stay moves already spent this stay fail in the sim too.
            for (const auto& usedOnce : usedOnceThisStay_) {
                m.usedOnceMoves.push_back(usedOnce);
            }
            m.substitute = state.ourSubstitute();
            m.leechSeed = state.ourLeechSeed();
            m.confused = state.ourConfused();
            m.encored = state.ourEncored();
            m.lastMove = state.ourLastMove();
        } else {
            m.moves = slot.moves;
        }
        if (slot.terastallized) sim.us.teraUsed = true;
        sim.us.mons.push_back(std::move(m));
    }
    sim.us.active = activeIdx;
    sim.us.teraAvailable = teraAvailable && !sim.us.teraUsed;
    // Delayed-move locks observed from the protocol: the sim's uselessMove
    // veto drops the illegal re-click at the root, not just in lookahead.
    sim.us.futureSightPending = state.ourFutureSightPending();
    sim.us.wishPending = state.ourWishPending();

    // Root switch veto: never generate a switch into a bench mon the opponent's
    // EXPECTED best hit kills on arrival. If every candidate is doomed and
    // staying in doesn't survive either, rank by survival margin and keep only
    // the best-surviving bench mon(s) — the veto must never fully disable
    // (audit: 4 full-HP mons fed on arrival once every candidate failed the
    // old worst-case test vs a boosted opponent).
    {
        struct Doomed {
            size_t index;
            double margin;
        };
        std::vector<Doomed> doomed;
        // Staying in counts as a candidate: judge it by the same expected bar.
        bool anySafe = threat.typicalPercent < ourHp;
        for (size_t i = 0; i < req.team.size(); ++i) {
            const auto& slot = req.team[i];
            if (slot.active || slot.fainted()) continue;
            const Threat t = opponentThreat(*opp, slot, state, /*targetSwitchingIn=*/true);
            // Blended veto bar (0.35*typical + 0.65*max): the pure typical
            // discount priced OHKOs-on-arrival at ~25% weight.
            const double margin =
                slotHpPercent(slot) - t.vetoPercent - hazardEntryCost(slot, state);
            if (margin <= 0) {
                doomed.push_back({i, margin});
            } else {
                anySafe = true;
            }
        }
        // Sack-chain cap (mirrors pickSwitch): TWO scored sacks already fed
        // to this same enemy species close the scored-sack branch for the
        // rest of the battle — the survival-margin else below holds instead
        // of opening another donation row.
        const bool sackCapped = sacksAgainst_[util::toId(opp->species)] >= 2;
        if (anySafe) {
            for (const auto& d : doomed) sim.us.mons[d.index].rootSwitchVeto = true;
        } else if (!doomed.empty() && !sackCapped &&
                   sweepCostsPWin(*opp, req, state, 0.0) &&
                   !unbreakableWall(*opp, req, state)) {
            // (The unbreakable-wall case — no living mon out-chips the
            // threat's per-turn recovery — skips this scored-sack branch
            // entirely and takes the survival-margin else below: feeding the
            // wall is pure donation, so hold with the sturdiest option. The
            // no-progress veto-clear further down exempts the wall case, so
            // this hold survives a detected stall loop.)
            // All-doomed vs a census-confirmed sweeper — census-implied
            // P(win) cost > 0.08, the calibrated form of the old raw
            // sweepPenalty > 80 (mirrors pickSwitch's
            // sack policy): the LOWEST-HP mon that still chips goes; never a
            // >=90%-HP mon while any alternative exists; revenge killers are
            // preserved for the free turn after the sack. The CURRENT ACTIVE
            // is a candidate too — when it is the best answer, stay and
            // attack: every switch row is vetoed instead of feeding a bench
            // mon.
            struct SackCand {
                size_t index;
                bool isActive;
                double hp;
                double chip;      // best expected attack into their active
                int revenge;
                bool outspeeds;
                bool fourXWeak = false;  // 4x weak to their revealed STAB
            };
            const Combatant oppNow = opponentCombatant(*opp, state, predicted);
            const double oppSpeed = battle::calc::effectiveSpeed(
                oppNow, state.opponentConditions().tailwind, state.weather());
            const auto outspeedsOpp = [&](const battle::TeamSlot& slot) {
                Combatant c = ourCombatant(slot, state, slot.active);
                if (!slot.active) applyStickyWebOnEntry(c, state.ourConditions());
                return battle::calc::effectiveSpeed(c, state.ourConditions().tailwind,
                                                    state.weather()) > oppSpeed;
            };
            const auto fourXWeakTo = [&](const battle::TeamSlot& slot) {
                const Combatant c = ourCombatant(slot, state, slot.active);
                for (const auto& mid : opp->moves) {
                    const data::MoveData* md = dex_.move(mid);
                    if (!md || md->category == data::MoveCategory::Status) continue;
                    if (!hasType(oppNow.types, md->type)) continue;  // STAB only
                    if (dex_.effectiveness(md->type, c.types) >= 4.0) return true;
                }
                return false;
            };
            std::vector<SackCand> sc;
            sc.push_back({activeIdx, true, ourHp,
                          bestAttackFrom(*activeSlot, *opp, state),
                          revengeBonus(*activeSlot, *opp, state),
                          outspeedsOpp(*activeSlot), fourXWeakTo(*activeSlot)});
            for (const auto& d : doomed) {
                const auto& slot = req.team[d.index];
                sc.push_back({d.index, false, slotHpPercent(slot),
                              bestAttackFrom(slot, *opp, state),
                              revengeBonus(slot, *opp, state), outspeedsOpp(slot),
                              fourXWeakTo(slot)});
            }
            // Mirrors pickSwitch's sack ordering: never feed a 4x-weak mon or
            // a healthy one while an alternative exists; a chipper must
            // survive to move (here every candidate is doomed on arrival, so
            // that means outspeeding); lowest HP goes.
            const auto betterSack = [](const SackCand& a, const SackCand& b) {
                if (a.fourXWeak != b.fourXWeak) return !a.fourXWeak;
                const bool aFresh = a.hp >= 90, bFresh = b.hp >= 90;
                if (aFresh != bFresh) return !aFresh;  // never sack a healthy mon first
                const bool aChips = a.chip > 0 && a.outspeeds;
                const bool bChips = b.chip > 0 && b.outspeeds;
                if (aChips != bChips) return aChips;  // prefer one that still chips
                return a.hp < b.hp;                   // lowest HP goes
            };
            // Sack memory (mirrors pickSwitch): after ONE feed to this enemy
            // mon the next candidate must earn the turn (chip >= 15% or
            // outspeed-and-threaten); otherwise the best revenge candidate's
            // row stays open instead of another donation.
            const std::string oppId = util::toId(opp->species);
            const bool sackedBefore = sacksAgainst_[oppId] >= 1;
            const auto earns = [](const SackCand& c) {
                return c.chip >= 15.0 || (c.outspeeds && c.chip > 0);
            };
            // Never sack the ONLY mon whose best attack covers >=90% of the
            // win-condition's HP.
            int answers = 0;
            for (const auto& c : sc) {
                if (c.chip >= 0.9 * oppHp) ++answers;
            }
            const auto isOnlyAnswer = [&](const SackCand& c) {
                return answers == 1 && c.chip >= 0.9 * oppHp;
            };
            const SackCand* pick = nullptr;
            for (const bool preserveRevenge : {true, false}) {
                for (const auto& c : sc) {
                    if (preserveRevenge && c.revenge > 0) continue;
                    if (sc.size() > 1 && isOnlyAnswer(c)) continue;
                    if (sackedBefore && !earns(c)) continue;
                    if (!pick || betterSack(c, *pick)) pick = &c;
                }
                if (pick) break;  // only fall back to revenge killers if forced
            }
            if (!pick && sackedBefore) {  // nobody earns it: best revenge goes
                for (const auto& c : sc) {
                    if (!pick || c.revenge > pick->revenge ||
                        (c.revenge == pick->revenge && c.chip > pick->chip)) {
                        pick = &c;
                    }
                }
            }
            for (const auto& d : doomed) {
                if (!pick || pick->isActive || d.index != pick->index) {
                    sim.us.mons[d.index].rootSwitchVeto = true;
                }
            }
            // Do not bump sacksAgainst_ here: this path only sets veto flags;
            // the search may not actually pick the sack. pickSwitch() counts
            // real sacks at emission.
        } else {
            double bestMargin = -1e9;
            for (const auto& d : doomed) bestMargin = std::max(bestMargin, d.margin);
            for (const auto& d : doomed) {
                if (d.margin < bestMargin - 5.0) sim.us.mons[d.index].rootSwitchVeto = true;
            }
        }
    }

    // Finish discipline: their active is nearly dead — hard-veto every switch
    // row unless staying in is lethal (six audited losses turned on refusing
    // to finish off a sub-5%-HP mon). Suppressed when their active healed
    // back more than we damaged it last turn: "nearly dead" is a mirage then
    // (a 9-HP Moltres Roosted to 236 while every switch stayed vetoed).
    if (oppHp < 15 && !theyCanKOUs && !oppOutHealedUs) {
        for (size_t i = 0; i < sim.us.mons.size(); ++i) {
            if (i != activeIdx) sim.us.mons[i].rootSwitchVeto = true;
        }
    }

    // No-progress: churning in place — every switch row reopens this turn
    // (the die-on-arrival and finish-discipline vetoes were exactly what kept
    // forcing the repeated move). EXCEPT vs an unbreakable wall: there the
    // vetoes ARE the hold that stops feeding mons into it — clearing them
    // would re-open the exact donation the wall contract just closed (the
    // stuck-move loop vs a wall is a stall, not a churn to escape by sacking).
    if (noProgress && !unbreakableWall(*opp, req, state)) {
        for (auto& m : sim.us.mons) m.rootSwitchVeto = false;
    }

    // Their side: revealed mons with predicted movesets; hidden ones count in eval.
    size_t oppIdx = 0;
    for (size_t i = 0; i < state.opponentTeam().size(); ++i) {
        const auto& mon = state.opponentTeam()[i];
        const battle::PredictedSet p = battle::predictSet(mon, dex_);
        search::SimMon m;
        m.c = opponentCombatant(mon, state, p);
        if (mon.fainted) m.c.hpPercent = 0;
        // A live typechange means the once-per-stay Protean/Libero change is
        // already burned this stay — the sim must not fire it again.
        m.proteanUsed = !mon.typesOverride.empty();
        // ...and the retype ENDS when its user leaves the field, so the search
        // needs the pre-retype typing to put back. applyMove only fills
        // baseTypes for retypes it fires ITSELF; a mon that entered the search
        // already retyped has none, and without this the phantom single typing
        // followed it onto the bench for the rest of the search (Stealth Rock
        // multiplier, Spikes grounding, Toxic Spikes absorption all read it).
        if (!mon.typesOverride.empty() && !mon.species.empty()) {
            if (const data::Species* base = dex_.species(mon.species);
                base && !base->types.empty()) {
                m.baseTypes = base->types;
            }
        }
        // Pessimism: give an unknown-item attacker its scariest possible item.
        if (m.c.item.empty()) {
            for (const char* offensive : {"choiceband", "choicespecs", "lifeorb"}) {
                if (contains(p.possibleItems, offensive)) {
                    m.c.item = offensive;
                    break;
                }
            }
        }
        m.moves = p.possibleMoves;  // PP-filtered at the source (predictSet)
        // A transformed Ditto's real moves are OUR copied mon's moves, not
        // its predicted set ({transform}). Matched by species off our team.
        if (!mon.transformedInto.empty()) {
            for (const auto& slot : req.team) {
                const std::string slotSpecies =
                    slot.details.substr(0, slot.details.find(','));
                if (slotSpecies == mon.transformedInto) {
                    m.moves = slot.moves;
                    break;
                }
            }
        }
        // From the possible-move UNION: survives world sampling replacing m.moves
        // with a concrete 4-move set (evaluate() fears Def stages either way).
        m.bodyPressThreat = contains(p.possibleMoves, "bodypress");
        // Drain-as-recovery: their ACTIVE's live boosts make union drain
        // moves Roost-pace recovery (the evaluator re-checks concrete sets
        // per sim state; this flag covers worlds that sample the drain out).
        const battle::Boosts liveBoosts =
            mon.active ? state.opponentBoosts() : battle::Boosts{};
        const int liveOffStages =
            std::max(0, liveBoosts.atk) + std::max(0, liveBoosts.spa);
        for (const auto& mid : p.possibleMoves) {
            if (search::isPhazeMove(mid)) m.phazeThreat = true;  // boost stacking stays vetoed
            if (mid == "painsplit") m.painSplitThreat = true;  // race term's 25-pt proxy
            // No-progress term sees union recovery — allowlist (sustained:
            // Wish counts), not md->heals (drain moves are damage, not
            // recovery) — plus drain moves once the user is >=2 stages up.
            if (search::isSustainedRecoveryId(mid) && mid != "painsplit") {
                m.healThreat = true;
            }
            if (search::isDrainSustainedRecovery(dex_.move(mid), liveOffStages)) {
                m.healThreat = true;
            }
            const data::MoveData* md = dex_.move(mid);
            if (!md) continue;
            if (md->selfBoostSum > 0) m.setupThreat = true;  // Rest stays vetoed everywhere
        }
        m.substitute = mon.substitute;
        m.leechSeed = mon.leechSeed;
        m.confused = mon.confused;
        m.encored = mon.encored;
        m.lastMove = mon.lastMove;
        if (!mon.teraType.empty()) sim.them.teraUsed = true;
        if (&mon == opp) oppIdx = i;
        sim.them.mons.push_back(std::move(m));
    }
    sim.them.active = oppIdx;
    sim.them.hiddenCount = static_cast<int>(6 - state.opponentTeam().size());
    // Frozen root-information features for the leaf net: sampled worlds
    // materialize hidden mons (hiddenCount drops to 0 there), but the net was
    // trained on root-observed rows where `hidden` measured what we did NOT
    // know. leafNet itself gates the net at MCTS leaves (config leaf_net).
    sim.rootHidden = sim.them.hiddenCount;
    sim.leafNet = leafNet_;

    // Live opponent profile: their logged decisions -> tendency rates the
    // policy prior reweights toward (how THIS opponent actually plays, not
    // the population average). Post-faint switches are rule-forced, never a
    // read. Setup and status are exclusive classes (Swords Dance is setup,
    // not status — matching the prior's reweight classification). Under 5
    // decisions the profile stays at its -1 unknowns: too few observations.
    {
        const auto& log = state.oppActionLog();
        // Decisions = records where someone CHOSE something. A called record
        // (Sleep Talk callee, locked continuation, Struggle) is not one:
        // counting them doubled the denominator on Rest-Talk turns and
        // depressed pivotRate ~20% against such teams.
        int decisions = 0;
        for (const auto& rec : log) {
            if (!rec.called) ++decisions;
        }
        // Stay streak: trailing run of non-switch records, counted as DISTINCT
        // TURNS — a Rest-Talk turn emits two |move| lines but is one stay (the
        // double-count marched a resting mon to the 0.31 deep-commit
        // multiplier in half the real turns). Called records DO count here:
        // a locked Outrage continuation is still a turn they held the field.
        // A switch record (voluntary OR post-faint) restarts the run. Unlike
        // the rates below this is a POPULATION regularity, not an estimate of
        // this opponent — no minimum evidence needed.
        {
            int streak = 0;
            int prevTurn = -1;
            for (auto it = log.rbegin(); it != log.rend(); ++it) {
                if (it->isSwitch) break;
                if (it->turn != prevTurn) {
                    ++streak;
                    prevTurn = it->turn;
                }
            }
            sim.themStayStreak = streak;
        }
        if (decisions >= 5) {
            int voluntarySwitches = 0, moveCount = 0, setupMoves = 0, statusMoves = 0;
            int threatDecisions = 0, threatPivots = 0;
            for (const auto& rec : log) {
                if (rec.called) continue;  // stays, not decisions: rates skip them
                // Conditional context: was THEIR active type-threatened by
                // ours when they decided? Both species must have been known
                // (post-faint replacements log no outgoing active). Same
                // speciesThreatens definition the prior's threatened-context
                // check uses — type pressure only, HP was never logged.
                if (!rec.ourActiveSpecies.empty() && !rec.theirActiveSpecies.empty() &&
                    policy::speciesThreatens(rec.ourActiveSpecies,
                                             rec.theirActiveSpecies, dex_)) {
                    ++threatDecisions;
                    if (rec.isSwitch && !rec.afterOwnFaint) ++threatPivots;
                }
                if (rec.isSwitch) {
                    if (!rec.afterOwnFaint) ++voluntarySwitches;
                    continue;
                }
                ++moveCount;
                const data::MoveData* md = dex_.move(rec.moveId);
                if (!md) continue;
                if (md->selfBoostSum > 0) ++setupMoves;
                else if (md->category == data::MoveCategory::Status) ++statusMoves;
            }
            sim.themProfile.decisions = decisions;
            sim.themProfile.pivotRate = voluntarySwitches / double(std::max(1, decisions));
            sim.themProfile.setupRate = setupMoves / double(std::max(1, moveCount));
            sim.themProfile.statusRate = statusMoves / double(std::max(1, moveCount));
            // The conditional rate needs its own evidence bar: 3 threatened
            // decisions before the prior may condition on it.
            if (threatDecisions >= 3) {
                sim.themProfile.threatDecisions = threatDecisions;
                sim.themProfile.threatPivotRate =
                    threatPivots / double(threatDecisions);
            }
        }
    }

    lastRootSim_ = sim;  // instrumentation: see SmartAgent::lastRootSim

    // Root eval BEFORE acting: log values as deltas so they're calibrated
    // (maximin's worst-casing gives absolute values a pessimistic offset).
    // For MCTS the root eval is computed PER SAMPLED WORLD, never on the
    // unsampled sim: there, hidden opponents are flat kHidden placeholders
    // while the uncapped census taxes our real mons — that skewed turn-1
    // root evals to a −111 median (monotone −168-point drift by hidden
    // count) and starved the tera gate. Root and leaves must price the same
    // phantom-populated worlds.
    double rootEval = 0;
    search::SearchResult best;

    // --- Exact endgame solve, BEFORE the MCTS path: both sides down to <= 2
    // living mons and every opponent mon revealed — the game tree under a
    // sampled world is small enough for exact simultaneous-move maximin,
    // which is where the audited blown leads live (1v1/2v2 heal-races
    // misjudged, speed-order errors). Each solved world contributes its
    // per-action WORST-CASE values; the best cross-world average wins. A row
    // a world's useless-filter dropped counts 0 there (it provably does
    // nothing in that world — that IS its worst case). Falls through to MCTS
    // unchanged when the position doesn't qualify or a solve blows its
    // budget. ---
    bool endgameDecided = false;
    if (useMcts_) {
        int ourAliveCount = 0, oppAliveCount = 0;
        for (const auto& slot : req.team) {
            if (!slot.fainted()) ++ourAliveCount;
        }
        for (const auto& mon : state.opponentTeam()) {
            if (!mon.fainted) ++oppAliveCount;
        }
        // TRUE 1v1, everything revealed: the stochastic solver owns this
        // outright. Its values are honest win probabilities (chance is
        // enumerated, not refused), so unlike the chance-free sheet below it
        // may act on a LOSING sheet too — the maximin row is the best
        // available gamble, and falling back to MCTS sampling noise from an
        // exactly-solved position can only be worse. Measured motivation:
        // 13.2% of games end 1v1 and the bot won 35.8% of them (S33-S36).
        if (ourAliveCount == 1 && oppAliveCount == 1 && sim.them.hiddenCount == 0) {
            struct EgAgg {
                double sum = 0;
                search::Action action;
            };
            std::map<std::string, EgAgg> agg;
            double rootEvalSum = 0;
            int solvedWorlds = 0;
            const int worlds = std::min(sampleWorlds_, 4);
            const int egBudgetMs = std::max(150, searchTimeMs_ / 3 / worlds);
            for (int w = 0; w < worlds; ++w) {
                const search::SimState world = sampleWorld(sim, state, w);
                const search::EndgameResult res =
                    search::endgameSolve1v1(world, dex_, /*maxDepth=*/24, egBudgetMs);
                if (!res.solved) continue;
                ++solvedWorlds;
                rootEvalSum += search::evaluate(world, dex_);
                for (const auto& e : res.entries) {
                    const std::string key =
                        e.action.kind == search::Action::Switch
                            ? "s" + std::to_string(e.action.switchTo)
                            : "m" + e.action.moveId + (e.action.tera ? "T" : "");
                    auto& slot = agg[key];
                    slot.sum += e.value;
                    slot.action = e.action;
                }
            }
            if (solvedWorlds > 0 && !agg.empty()) {
                rootEval = rootEvalSum / solvedWorlds;
                std::vector<std::pair<search::Action, double>> rows;
                rows.reserve(agg.size());
                for (const auto& [k, v] : agg) rows.push_back({v.action, v.sum});
                const int pick = pickEndgameRow(rows, sim, dex_, /*onlyMoves=*/false);
                const int movePick = pickEndgameRow(rows, sim, dex_, /*onlyMoves=*/true);
                if (pick >= 0) {
                    best.action = rows[pick].first;
                    best.value =
                        rootEval + (rows[pick].second / solvedWorlds - 0.5) * 400.0;
                    if (movePick >= 0) {
                        best.hasBestMove = true;
                        best.bestMove = rows[movePick].first;
                        best.bestMoveValue =
                            rootEval + (rows[movePick].second / solvedWorlds - 0.5) * 400.0;
                    }
                    endgameDecided = true;
                }
            }
        } else if (ourAliveCount <= 2 && oppAliveCount <= 2 && sim.them.hiddenCount == 0) {
            struct EgAgg {
                double sum = 0;
                search::Action action;
            };
            std::map<std::string, EgAgg> agg;
            double rootEvalSum = 0;
            int solvedWorlds = 0;
            const int worlds = std::min(sampleWorlds_, 4);
            // Wall-clock share of this decision. The sweep is a BONUS pass —
            // whenever the sheet declines to preempt, the MCTS below still runs
            // its full budget on top — so it may only spend a fraction of the
            // decision, split across the worlds. The floor keeps the small
            // positions the solver exists for solvable at test-scale budgets.
            const int egBudgetMs = std::max(100, searchTimeMs_ / 4 / worlds);
            for (int w = 0; w < worlds; ++w) {
                const search::SimState world = sampleWorld(sim, state, w);
                const search::EndgameResult res =
                    search::endgameSolve(world, dex_, /*maxDepth=*/14, egBudgetMs);
                if (!res.solved) continue;
                ++solvedWorlds;
                rootEvalSum += search::evaluate(world, dex_);
                for (const auto& e : res.entries) {
                    const std::string key =
                        e.action.kind == search::Action::Switch
                            ? "s" + std::to_string(e.action.switchTo)
                            : "m" + e.action.moveId + (e.action.tera ? "T" : "");
                    auto& slot = agg[key];
                    slot.sum += e.value;
                    slot.action = e.action;
                }
            }
            if (solvedWorlds > 0 && !agg.empty()) {
                rootEval = rootEvalSum / solvedWorlds;
                std::vector<std::pair<search::Action, double>> rows;
                rows.reserve(agg.size());
                for (const auto& [k, v] : agg) rows.push_back({v.action, v.sum});
                const int pick = pickEndgameRow(rows, sim, dex_, /*onlyMoves=*/false);
                const int movePick = pickEndgameRow(rows, sim, dex_, /*onlyMoves=*/true);
                // A solve may PREEMPT the MCTS only when it found a winning or
                // holding line. An exact-looking LOSS is far more often an
                // EV-smearing artifact than a real forced loss (the chance-free
                // gate in endgame.cpp catches most of it, not all of it), and
                // playing the solver's move there hands the game away with no
                // search at all — fall through to MCTS instead.
                if (pick >= 0 && rows[pick].second / solvedWorlds >= 0.5) {
                    // Same [0,1] -> eval-scale mapping the MCTS path uses (200
                    // pts ~ certain), so the pwin/tera/anti-churn plumbing below
                    // reads endgame values like any search value.
                    best.action = rows[pick].first;
                    best.value = rootEval + (rows[pick].second / solvedWorlds - 0.5) * 400.0;
                    if (movePick >= 0) {
                        best.hasBestMove = true;
                        best.bestMove = rows[movePick].first;
                        best.bestMoveValue =
                            rootEval + (rows[movePick].second / solvedWorlds - 0.5) * 400.0;
                    }
                    endgameDecided = true;
                }
            }
        }
    }

    if (endgameDecided) {
        // Decision already made above; the emission path below applies the
        // usual anti-churn/tera discipline and labels it "endgame solve".
    } else if (!useMcts_) {
        rootEval = search::evaluate(sim, dex_);
        best = search::bestAction(sim, dex_, searchDepth_);
    } else {
        // K sampled opponent worlds -> aggregate root POLICIES (never values).
        struct Agg {
            double weight = 0, scoreSum = 0;
            search::Action action;
        };
        std::map<std::string, Agg> agg;
        const int budget = std::max(200, searchTimeMs_ / sampleWorlds_);
        double rootEvalSum = 0;
        for (int w = 0; w < sampleWorlds_; ++w) {
            const search::SimState world = sampleWorld(sim, state, w);
            // MUST match the evaluator runSearch centers its sigmoid on: the
            // avg below is sigmoid-of-(leaf - THAT root), so mapping it back
            // through a rootEval from a DIFFERENT evaluator mis-centers every
            // downstream eval-unit consumer (pwin, tera gates, anti-churn) by
            // the two evaluators' disagreement — the fix10 scale-mixing, one
            // call site over from where the leafEval helper guards it.
            rootEvalSum += world.leafNet ? leafeval::leafNetValue(world, dex_)
                                         : search::evaluate(world, dex_);
            for (const auto& e : mcts::runSearch(world, dex_, budget)) {
                const std::string key =
                    e.action.kind == search::Action::Switch
                        ? "s" + std::to_string(e.action.switchTo)
                        : "m" + e.action.moveId + (e.action.tera ? "T" : "");
                auto& slot = agg[key];
                slot.weight += e.weight;
                slot.scoreSum += e.avgScore * e.weight;
                slot.action = e.action;
            }
        }
        rootEval = rootEvalSum / sampleWorlds_;
        double bestW = 0;
        for (const auto& [k, v] : agg) bestW = std::max(bestW, v.weight);
        std::vector<const Agg*> band;
        std::vector<double> ws;
        for (const auto& [k, v] : agg) {
            if (v.weight >= 0.75 * bestW) {
                band.push_back(&v);
                ws.push_back(v.weight);
            }
        }
        // Empty agg (no world completed a single sim — starved budget, or every
        // root action filtered) leaves the band empty: the census branch would
        // dereference a null pick and the sampling branch would read band[0]
        // out of bounds. Degrade to the deterministic maximin instead, which
        // always yields an action, rather than crashing mid-battle.
        if (band.empty()) {
            rootEval = search::evaluate(sim, dex_);
            best = search::bestAction(sim, dex_, searchDepth_);
        } else {
        // Fragile position (sweep census on their active > 80): an off-best
        // sample is a donated turn to a sweeper — collapse the band to the
        // top-weight row, no randomization.
        const Agg* pick = nullptr;
        if (search::activeSweepCensus(sim, dex_) > 80.0) {
            for (const Agg* a : band) {
                if (!pick || a->weight > pick->weight) pick = a;
            }
        } else {
            std::discrete_distribution<size_t> dist(ws.begin(), ws.end());
            pick = band[dist(rng_)];
        }
        best.action = pick->action;
        // Map [0,1] win-prob back onto the eval scale (200 pts ~ certain).
        const double avg = pick->weight > 0 ? pick->scoreSum / pick->weight : 0.5;
        best.value = rootEval + (avg - 0.5) * 400.0;
        // Best non-switch entry for the anti-churn tiebreak below.
        const Agg* bestMovePick = nullptr;
        for (const auto& [k, v] : agg) {
            if (v.action.kind == search::Action::Switch) continue;
            if (!bestMovePick || v.weight > bestMovePick->weight) bestMovePick = &v;
        }
        if (bestMovePick) {
            best.hasBestMove = true;
            best.bestMove = bestMovePick->action;
            const double mAvg = bestMovePick->weight > 0
                                    ? bestMovePick->scoreSum / bestMovePick->weight
                                    : 0.5;
            best.bestMoveValue = rootEval + (mAvg - 0.5) * 400.0;
        }
        }  // band non-empty
    }
    lastSearchValue_ = best.value;
    lastSearchDelta_ = best.value - rootEval;
    lastPWin_ = contextPWin(req, state, best.value);
    const std::string decisionTag = endgameDecided ? "endgame solve" : "search";
    std::string fallbackReason = "search empty";
    if (best.action.kind == search::Action::Switch) {
        // Anti-churn tiebreak: a repeat switch (turnsSinceSwitch_ <= 1) is
        // still allowed when the search rates it clearly above the best move
        // row — a calibrated P(win) improvement of more than 0.04 (the old
        // raw-value margin was > 40 points) — or when staying in is lethal;
        // the old blanket veto blocked 18% of chosen switches and fed mons in
        // 2 audited losses. A detected no-progress loop also unblocks it: the
        // loop IS the churn.
        const bool clearEdge =
            best.hasBestMove &&
            contextPWinLogistic(req, state, best.value) -
                    contextPWinLogistic(req, state, best.bestMoveValue) >
                0.04;
        const bool stayingLethal = threat.maxPercent >= ourHp;
        // Never voluntarily withdraw the ONLY mon whose best attack covers
        // >=90% of a live enemy win-condition's HP — unless staying is lethal
        // (losing the answer to a KO helps nobody).
        bool withdrawBlocked = false;
        if (!stayingLethal && bestAttackFrom(*activeSlot, *opp, state) >= 0.9 * oppHp &&
            sweepCostsPWin(*opp, req, state, rootEval)) {
            bool otherAnswer = false;
            for (const auto& slot : req.team) {
                if (slot.active || slot.fainted()) continue;
                if (bestAttackFrom(slot, *opp, state) >= 0.9 * oppHp) otherAnswer = true;
            }
            if (!otherAnswer) withdrawBlocked = true;
        }
        if (!req.trapped && !withdrawBlocked &&
            (turnsSinceSwitch_ > 1 || clearEdge || stayingLethal || noProgress)) {
            turnsSinceSwitch_ = 0;
            lastDecision_ = decisionTag + " switch v=" +
                            std::to_string(static_cast<int>(best.value)) +
                            " d=" + std::to_string(static_cast<int>(best.value - rootEval));
            if (best.action.switchTo < req.team.size()) {
                const Threat swThreat = opponentThreat(
                    *opp, req.team[best.action.switchTo], state, /*targetSwitchingIn=*/true);
                lastThreatTypical_ = swThreat.typicalPercent;
                lastThreatMax_ = swThreat.maxPercent;
            }
            return "switch " + std::to_string(best.action.switchTo + 1);
        }
        // Blocked: play the search's best NON-SWITCH row instead of the raw
        // max-damage fallback (they disagree exactly when it matters).
        fallbackReason = req.trapped        ? "switch while trapped"
                         : withdrawBlocked  ? "switch would give up the only answer"
                                            : "switch churn";
        if (best.hasBestMove) {
            best.action = best.bestMove;
            best.value = best.bestMoveValue;
            lastPWin_ = contextPWin(req, state, best.value);
        } else {
            best.action = search::Action{};
        }
    }
    if (best.action.kind == search::Action::Move && !best.action.moveId.empty()) {
        const int delta = static_cast<int>(best.value - rootEval);
        fallbackReason = "root move not usable";
        for (const auto& e : evals) {
            if (e.option->id == best.action.moveId) {
                // The search decides tera, then the unified discipline chain
                // (teraDiscipline) rules on the spend: alreadyKO > sweep
                // denial (bypasses gate/status/thresholds) > the calibrated
                // P(win) gate (< 0.10 = nearly lost, or nothing revealed) >
                // status > convertsKO/flipsDefense/breaks2HKO > noBenefit.
                // Each decision records WHICH clause decided it for the log.
                // Sweep denial also FORCES the proposal onto a move row the
                // search left un-tera'd: the audited games with a 4+-kill
                // sweeper ended with tera unspent because no row proposed it.
                bool tera = (best.action.tera || sweepDenial) && teraAvailable;
                if (tera) lastTeraProposed_ = true;
                if (tera) {
                    const bool gateBlocked =
                        teraGateBlocks(contextPWin(req, state, best.value),
                                       state.opponentTeam().size(), lastMon);
                    Combatant teraUs = us;
                    teraUs.teraType = req.teraType;
                    const DamageEstimate teraDmg =
                        ourDamage(teraUs, *opp, state, *e.data);
                    tera = teraDiscipline(*e.data, e.damage, teraDmg, oppHp,
                                          teraFlipsDefense, teraBreaks2HKO,
                                          sweepDenial, gateBlocked);
                }
                std::string choice = "move " + std::to_string(e.index + 1);
                if (tera) choice += " terastallize";
                lastDecision_ = decisionTag + " v=" +
                                std::to_string(static_cast<int>(best.value)) +
                                " d=" + std::to_string(delta) + (tera ? " +tera" : "");
                return choice;
            }
        }
    }

    // Fallback: highest expected damage. e.damage was computed from `us`, whose
    // boosts are the live stat stages, so a -2 SpA Draco Meteor already ranks
    // below a neutral Hurricane here.
    const MoveEval* fallback = &evals[0];
    for (const auto& e : evals) {
        if (e.damage.expected() * e.data->accuracyFraction() >
            fallback->damage.expected() * fallback->data->accuracyFraction()) {
            fallback = &e;
        }
    }
    lastDecision_ = "fallback (" + fallbackReason + "): best expected damage";
    return withTera(*fallback);
}

}  // namespace bot


