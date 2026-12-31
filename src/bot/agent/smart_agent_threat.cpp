// SmartAgent: threat sizing, tera discipline, sweep/wall analysis.
// Split from smart_agent.cpp; pure relocation.

#include <algorithm>

#include "bot/agent/smart_agent.h"
#include "bot/agent/smart_agent_internal.h"
#include "bot/search/search.h"
#include "util/ids.h"

namespace bot {

SmartAgent::Threat SmartAgent::opponentThreat(const battle::ObservedPokemon& opp,
                                              const battle::TeamSlot& target,
                                              const battle::BattleState& state,
                                              bool targetSwitchingIn) const {
    const battle::PredictedSet predicted = predictFor(opp);
    const Combatant baseAttacker = opponentCombatant(opp, state, predicted);
    const Combatant defender = ourCombatant(target, state, target.active);

    DamageContext ctx;
    ctx.weather = data::weatherFromName(state.weather());
    ctx.terrain = data::terrainFromName(state.terrain());
    const battle::SideConditions& ourSide = state.ourConditions();
    ctx.defenderSide = &ourSide;
    ctx.defenderSwitchedIn = targetSwitchingIn;              // Stakeout hits switch-ins for 2x
    ctx.attackerFallen = fallenCount(state.opponentTeam());  // Supreme Overlord
    // Worst case on turn order too: their click is the turn's last action
    // when it lands on a switch-in, or whenever we are not faster (ties
    // included) — Analytic / Payback / Avalanche priced boosted.
    {
        const double atkSpe = battle::calc::effectiveSpeed(
            baseAttacker, state.opponentConditions().tailwind,
            data::weatherFromName(state.weather()), data::terrainFromName(state.terrain()));
        const double defSpe = battle::calc::effectiveSpeed(defender, ourSide.tailwind,
                                                           data::weatherFromName(state.weather()),
                                                           data::terrainFromName(state.terrain()));
        const bool weFaster = state.trickRoom() ? defSpe < atkSpe : defSpe > atkSpe;
        ctx.movesLast = targetSwitchingIn || !weFaster;
    }

    // Worst case over the offensive items they might still hold.
    std::vector<std::string> itemCandidates{baseAttacker.item.str()};
    if (baseAttacker.item.empty()) {
        for (const char* offensive : {"lifeorb", "choiceband", "choicespecs"}) {
            if (contains(predicted.possibleItems, offensive)) itemCandidates.push_back(offensive);
        }
    }
    std::vector<std::string> abilityCandidates{baseAttacker.ability.str()};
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
            ? std::min(1.0, std::max(0, 4 - revealedCount) / static_cast<double>(unrevealedUnion))
            : 0.0;

    Threat threat;
    for (const auto& moveId : predicted.possibleMoves) {
        const data::MoveData* move = dex_.move(moveId);
        if (!move || move->delayed) continue;  // Future Sight threatens nobody now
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
        threat.typicalPercent =
            std::max(threat.typicalPercent, typical.expected() * move->accuracyFraction() * weight);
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

DamageEstimate SmartAgent::ourDamage(const Combatant& attacker, const battle::ObservedPokemon& opp,
                                     const battle::BattleState& state,
                                     const data::MoveData& move) const {
    const battle::PredictedSet predicted = predictFor(opp);
    const Combatant baseDefender = opponentCombatant(opp, state, predicted);

    DamageContext ctx;
    ctx.weather = data::weatherFromName(state.weather());
    ctx.terrain = data::terrainFromName(state.terrain());
    const battle::SideConditions& oppSide = state.opponentConditions();
    ctx.defenderSide = &oppSide;

    // Pessimistic over their possible defensive abilities/items, so
    // "guaranteed KO" stays guaranteed.
    std::vector<std::string> abilityCandidates{baseDefender.ability.str()};
    if (baseDefender.ability.empty()) {
        for (const auto& a : predicted.possibleAbilities) abilityCandidates.push_back(a);
    }
    // Focus Sash belongs here: a full-HP possible-Sash target is never a
    // provable OHKO (14 randbats sets carry one; the shortcut walked into it).
    std::vector<std::string> itemCandidates{baseDefender.item.str()};
    if (baseDefender.item.empty()) {
        for (const char* defensive : {"assaultvest", "eviolite", "airballoon", "focussash"}) {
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

double SmartAgent::bestAttackFrom(const battle::TeamSlot& slot, const battle::ObservedPokemon& opp,
                                  const battle::BattleState& state,
                                  const battle::Request* req) const {
    const Combatant attacker = ourCombatant(slot, state, slot.active);
    double best = 0;
    for (const auto& moveId : slot.moves) {
        // The ACTIVE's usable moves come from the request: a disabled /
        // Encored-out / PP-less move cannot be the answer it credits.
        if (slot.active && req) {
            bool usable = false;
            for (const auto& opt : req->moves) {
                if (opt.id == moveId && !opt.disabled && opt.pp != 0) usable = true;
            }
            if (!usable) continue;
        }
        const data::MoveData* move = dex_.move(moveId);
        if (!move) continue;
        const DamageEstimate est = ourDamage(attacker, opp, state, *move);
        best = std::max(best, est.expected() * move->accuracyFraction());
    }
    return best;
}

int SmartAgent::revengeBonus(const battle::TeamSlot& slot, const battle::ObservedPokemon& opp,
                             const battle::BattleState& state) const {
    const int oppHp = opp.hpPercent();
    const battle::PredictedSet predicted = predictFor(opp);
    Combatant cand = ourCombatant(slot, state, slot.active);
    // Revenge candidates are bench mons: they arrive through our hazards.
    if (!slot.active) applyStickyWebOnEntry(cand, state.ourConditions());
    const Combatant oppC = opponentCombatant(opp, state, predicted);
    const bool outspeeds = outspeedsAtRoot(cand, oppC, state);
    const double bestAttack = bestAttackFrom(slot, opp, state);
    if (outspeeds && bestAttack >= oppHp) return 60;
    for (const auto& moveId : slot.moves) {
        const data::MoveData* move = dex_.move(moveId);
        // Sucker Punch fails into a status click — exactly what a setup mon
        // does with a free turn — so it never "covers" a revenge (the gKO and
        // finisher paths exclude it for the same reason).
        if (!move || move->priority <= 0 || moveId == "suckerpunch" ||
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
                                const battle::BattleState& state, int extraOffStages) const {
    const battle::PredictedSet predicted = predictFor(opp);
    const battle::Boosts boosts = opp.active ? state.opponentBoosts() : battle::Boosts{};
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
        if (t.typicalPercent >= hp)
            penalty += stake;
        else if (2 * t.typicalPercent >= hp)
            penalty += 0.45 * stake;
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
        if (mid == "painsplit")
            oppPainSplit = true;
        else
            oppHeals = true;
    }
    // True heal move, else Pain Split proxy, else Leftovers pace.
    const double recovery = oppHeals ? 50.0 : oppPainSplit ? 25.0 : 6.0;
    if (recovery >= ourBest) fee += 0.45 * teamStake * survival;
    return fee;
}

bool SmartAgent::teraFlipsDefenseFor(const battle::ObservedPokemon& opp,
                                     const data::TypeList& ourTypes,
                                     const std::string& teraType) const {
    if (teraType.empty()) return false;
    const battle::PredictedSet predicted = predictFor(opp);
    for (const auto& mid : predicted.possibleMoves) {
        const data::MoveData* md = dex_.move(mid);
        if (!md || md->category == data::MoveCategory::Status) continue;
        if (dex_.effectiveness(md->type, ourTypes) > 1.0 &&
            dex_.effectiveness(md->type, data::TypeList{data::typeFromName(teraType)}) <= 1.0) {
            return true;
        }
    }
    return false;
}

bool SmartAgent::teraSweepDenial(const battle::ObservedPokemon& opp, const battle::Request& req,
                                 const battle::BattleState& state) const {
    if (req.teraType.empty() || !opp.active) return false;
    // Offensive stages, same shape as the sweep census: best of Atk/SpA
    // (Body Press promotes Def when the union carries it), +1 per 2 Spe
    // stages (a DD sweeper is +1 Atk/+1 Spe = 2).
    const battle::Boosts& b = state.opponentBoosts();
    const battle::PredictedSet predicted = predictFor(opp);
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

bool SmartAgent::teraDiscipline(const data::MoveData& md, const battle::calc::DamageEstimate& dmg,
                                const battle::calc::DamageEstimate& teraDmg, int oppHp,
                                bool flipsDefense, bool breaks2HKO, bool sweepDenial,
                                bool gateBlocked) {
    const bool damaging = md.category != data::MoveCategory::Status;
    // Never spend tera on a move that already guarantees the KO — the extra
    // damage is wasted and the resource is gone (audited: tera burned on
    // gKOs that needed nothing). This outranks even sweep denial: killing
    // the boosted sweeper IS the denial.
    if (damaging && dmg.guaranteedKO(oppHp)) {
        readout_.teraClause = "alreadyKO";
        return false;
    }
    // Sweep denial: defensive spend vs a boosted multi-kill sweeper —
    // independent of the damage/2HKO thresholds, the status-move
    // suppression, and the P(win) gate.
    if (sweepDenial) {
        readout_.teraClause = "sweepDenial";
        return true;
    }
    if (gateBlocked) {
        readout_.teraClause = "gate";
        return false;
    }
    if (!damaging) {
        readout_.teraClause = "status";
        return false;
    }
    const bool convertsKO = teraDmg.guaranteedKO(oppHp);
    if (convertsKO || flipsDefense || breaks2HKO) {
        readout_.teraClause = convertsKO     ? "convertsKO"
                              : flipsDefense ? "flipsDefense"
                                             : "breaks2HKO";
        return true;
    }
    readout_.teraClause = "noBenefit";
    return false;
}

double SmartAgent::hazardEntryCost(const battle::TeamSlot& slot,
                                   const battle::BattleState& state) const {
    if (slot.item == "heavydutyboots") return 0;
    const auto& sc = state.ourConditions();
    // The same typing / grounding / damage rules the simulator applies
    // (search_internal.h): a terastallized bench mon is priced by its tera
    // typing, Magic Guard skips the damage hazards only.
    search::SimMon m;
    m.c = ourCombatant(slot, state, slot.active);
    if (m.c.types.empty()) return 0;
    const data::TypeList types = search::effectiveTypes(m.c);
    const bool magicGuard = slot.ability == "magicguard";
    double cost = 0;
    if (sc.stealthRock && !magicGuard) cost += search::stealthRockDamage(m, dex_);
    const bool grounded = search::isGrounded(m);
    if (grounded && sc.spikes > 0 && !magicGuard) cost += search::spikesDamage(sc.spikes);
    // Toxic Spikes: poison on entry (Boots already returned 0 above; a grounded
    // Poison-type absorbs them instead; an already-statused mon is immune).
    if (grounded && sc.toxicSpikes > 0 && !hasType(types, data::Type::Poison) &&
        !hasType(types, data::Type::Steel) && slot.statusToken().empty()) {
        cost += sc.toxicSpikes == 1 ? 20.0 : 45.0;
    }
    // Sticky Web: the -1 Spe on entry isn't HP, but losing the speed tier is
    // worth roughly a Stealth Rock chip to a switch-in.
    if (grounded && sc.stickyWeb) cost += 15.0;
    return cost;
}

bool SmartAgent::sweepCostsPWin(const battle::ObservedPokemon& opp, const battle::Request& req,
                                const battle::BattleState& state, double v) const {
    const double pen = sweepPenalty(opp, req.team, state);
    if (pen <= 0) return false;
    const double deltaP = contextPWin(req, state, v) - contextPWin(req, state, v - pen);
    return deltaP > 0.08;
}

bool SmartAgent::unbreakableWall(const battle::ObservedPokemon& opp, const battle::Request& req,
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
    if (recentTurns_.size() >= 4) {
        const std::string oppId = util::toId(opp.species);
        bool observedWall = true;
        for (size_t i = recentTurns_.size() - 3; i < recentTurns_.size(); ++i) {
            const TurnRecord& r = recentTurns_[i];
            const data::MoveData* md = r.move.empty() ? nullptr : dex_.move(r.move);
            if (!md || md->category == data::MoveCategory::Status || r.oppSpecies != oppId) {
                observedWall = false;
                break;
            }
        }
        // Each record pairs a move with the opp HP observed AFTER it resolved,
        // so the delta of all 3 gated attacks needs the record BEFORE them as
        // the baseline (same mon required) — comparing against the 3rd-last
        // record spanned only 2 resolutions and fired one attack early.
        const TurnRecord& base = recentTurns_[recentTurns_.size() - 4];
        if (observedWall && base.oppSpecies == oppId && recentTurns_.back().oppHp >= base.oppHp) {
            return true;
        }
    }

    const battle::PredictedSet p = predictFor(opp);
    // True recovery only (allowlist): md->heals also flags drain moves and
    // sacrifice heals, which misclassified 45 species as walls. SUSTAINED
    // list: a Wish wall out-heals chip exactly like a Roost wall, one turn
    // offset (Alomomola/Umbreon-class walls were priced at Leftovers pace).
    // Drain moves DO count once the threat carries >=2 offensive stages —
    // a boosted Draining Kiss heals Roost-class amounts every turn.
    const battle::Boosts wallBoosts = opp.active ? state.opponentBoosts() : battle::Boosts{};
    const int wallOffStages = std::max(0, wallBoosts.atk) + std::max(0, wallBoosts.spa);
    bool heal = false, painSplit = false;
    for (const auto& mid : p.possibleMoves) {
        if (search::isDrainSustainedRecovery(dex_.move(mid), wallOffStages)) heal = true;
        if (!search::isSustainedRecoveryId(mid)) continue;
        if (mid == "painsplit")
            painSplit = true;
        else
            heal = true;
    }
    double recovery = 0;
    if (heal) recovery += 50.0;
    if (painSplit) recovery += 25.0;
    if (opp.item == "leftovers" || opp.item == "blacksludge") recovery += 6.0;
    return bestChip - recovery <= 0;
}

}  // namespace bot
