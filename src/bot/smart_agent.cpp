#include "bot/smart_agent.h"

#include <algorithm>
#include <cmath>

#include <map>

#include "bot/mcts.h"
#include "bot/search.h"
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
                       int searchTimeMs, int sampleWorlds)
    : dex_(dex),
      rng_(std::random_device{}()),
      searchDepth_(searchDepth),
      useMcts_(useMcts),
      searchTimeMs_(searchTimeMs),
      sampleWorlds_(std::max(1, sampleWorlds)) {}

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
    c.hpPercent = static_cast<int>(slotHpPercent(slot));
    c.ability = slot.ability;
    c.item = slot.item;
    // Disguise approximation: any HP loss means the disguise is gone.
    if (c.hpPercent < 100) c.disguiseBusted = true;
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
    // Disguise approximation: any HP loss means the disguise is gone.
    if (c.hpPercent < 100) c.disguiseBusted = true;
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
        // discounted by the chance they even have the move.
        const DamageEstimate typical =
            battle::calc::estimateDamage(baseAttacker, defender, *move, dex_, ctx);
        const double weight = contains(opp.moves, moveId) ? 1.0 : pUnrevealed;
        threat.typicalPercent = std::max(
            threat.typicalPercent, typical.expected() * move->accuracyFraction() * weight);
    }
    if (predicted.possibleMoves.empty()) {
        threat.maxPercent = 30;
        threat.expectedPercent = 25;
        threat.typicalPercent = 25;
    }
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
    if (outspeeds && bestAttackFrom(slot, opp, state) >= oppHp) return 60;
    for (const auto& moveId : slot.moves) {
        const data::MoveData* move = dex_.move(moveId);
        if (!move || move->priority <= 0 ||
            move->category == data::MoveCategory::Status) {
            continue;
        }
        const DamageEstimate est = ourDamage(cand, opp, state, *move);
        if (est.expected() * move->accuracyFraction() >= oppHp) return 45;
    }
    return 0;
}

// Mirrors the evaluator's sweep census (search.cpp) on live-battle data: per
// living teammate, an OHKO on typical damage costs its stake (min(90,
// 30+HP)), a 2HKO min(40, ...); boosts scale the total (0.30 floor, +0.15 per
// offensive stage, capped 1.0), a survivability gate scales it by the
// threat's own HP (a 6-16%-HP "sweeper" dies to any chip), and the result
// soft-saturates (200*raw/(raw+200)) instead of hard-capping.
double SmartAgent::sweepPenalty(const battle::ObservedPokemon& opp,
                                const std::vector<battle::TeamSlot>& team,
                                const battle::BattleState& state) const {
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    const battle::Boosts boosts =
        opp.active ? state.opponentBoosts() : battle::Boosts{};
    int offStages = std::max(boosts.atk, boosts.spa);
    if (contains(predicted.possibleMoves, "bodypress")) {
        offStages = std::max(offStages, boosts.def);
    }
    if (boosts.spe > 0) offStages += std::max(1, boosts.spe / 2);

    double penalty = 0;
    for (const auto& slot : team) {
        if (slot.fainted()) continue;
        const Threat t = opponentThreat(opp, slot, state);
        const double hp = slotHpPercent(slot);
        const double stake = 30.0 + hp;  // the evaluator's kAlive + HP
        if (t.typicalPercent >= hp) penalty += std::min(90.0, stake);
        else if (2 * t.typicalPercent >= hp) penalty += std::min(40.0, stake);
    }
    const double scale = std::clamp(0.30 + 0.15 * offStages, 0.30, 1.0);
    const double survival = std::clamp(opp.hpPercent() / 60.0, 0.15, 1.0);
    const double raw = penalty * scale * survival;
    return 200.0 * raw / (raw + 200.0);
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

std::string SmartAgent::pickSwitch(const battle::Request& req,
                                   const battle::BattleState& state) {
    const battle::ObservedPokemon* opp = state.opponentActive();

    struct Candidate {
        size_t index;
        double score;
        bool doomed;            // expected incoming over the move union kills it on arrival
        double survivalMargin;  // HP left after typical incoming + hazards (<= 0: doomed)
        double stake;           // HP% + revenge + chip: what sacking it throws away
        int revenge;            // revengeBonus vs their active (>0: preserve, don't sack)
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
        int revenge = 0;
        if (opp) {
            const Threat threat = opponentThreat(*opp, slot, state, /*targetSwitchingIn=*/true);
            // Continuous survivability: expected chunk taken on arrival, plus a
            // hard penalty when the EXPECTED hit kills outright. (Worst-casing
            // over the whole move/item union here marked everything doomed vs
            // any boosted opponent and self-disabled the veto below.)
            score -= 1.5 * threat.expectedPercent;
            survivalMargin -= threat.typicalPercent;
            if (survivalMargin <= 0) {
                score -= 150;
                doomed = true;
            }
            const double chip = std::min(bestAttackFrom(slot, *opp, state), 100.0);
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
            }
            // Revenge capability stacks ON TOP of the chip+speed score (the
            // reverted round REPLACED the score with it, which threw away the
            // chip signal and was part of why it got backed out).
            revenge = revengeBonus(slot, *opp, state);
            score += revenge;
            stake += revenge + chip;
        }
        cands.push_back({i, score, doomed, survivalMargin, stake, revenge});
    }
    if (cands.empty()) return "default";

    // Hard veto: drop candidates that die on arrival. If EVERY option is
    // doomed (forced switch = no "stay in" alternative here), don't give up on
    // the veto: rank by survival margin and keep only the best-surviving
    // one(s) — feeding the sturdiest mon beats feeding a full-HP sweeper.
    bool anySafe = false;
    for (const auto& c : cands) anySafe = anySafe || !c.doomed;
    // ...unless their active trips the sweep census (> 80: it deletes most of
    // the team regardless — the census's survivability gate means a nearly
    // dead "sweeper" no longer qualifies): survival margin is noise then —
    // SACK the lowest stake (HP + revenge + chip) instead, hard-preserving
    // any revenge killer for the free turn after the sack unless it's the
    // only option, and never feeding a full-HP mon while a chipped
    // non-revenge candidate exists.
    if (!anySafe && opp && sweepPenalty(*opp, req.team, state) > 80.0) {
        const auto chipped = [&](const Candidate& c) {
            return slotHpPercent(req.team[c.index]) < 99.5;
        };
        const auto betterSack = [&](const Candidate& a, const Candidate& b) {
            if (chipped(a) != chipped(b)) return chipped(a);  // chipped mons go first
            return a.stake < b.stake;
        };
        const Candidate* sack = nullptr;
        for (const auto& c : cands) {
            if (c.revenge > 0) continue;  // preserve: it can KO them later
            if (!sack || betterSack(c, *sack)) sack = &c;
        }
        if (!sack) {  // every candidate revenges: least valuable one goes
            for (const auto& c : cands) {
                if (!sack || betterSack(c, *sack)) sack = &c;
            }
        }
        turnsSinceSwitch_ = 0;
        lastDecision_ = "switch-sack lowest stake vs sweeper";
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
    if (best.empty()) return "default";
    turnsSinceSwitch_ = 0;
    lastDecision_ = "switch-pick score=" + std::to_string(static_cast<int>(bestScore));
    size_t pick = best[std::uniform_int_distribution<size_t>(0, best.size() - 1)(rng_)];
    return "switch " + std::to_string(pick + 1);
}

std::string SmartAgent::choose(const battle::Request& req, const battle::BattleState& state) {
    if (req.wait) return "";
    if (req.teamPreview) return "default";
    if (req.forceSwitch) return pickSwitch(req, state);
    if (req.moves.empty()) return "default";

    ++turnsSinceSwitch_;

    const battle::TeamSlot* activeSlot = nullptr;
    for (const auto& slot : req.team) {
        if (slot.active) activeSlot = &slot;
    }
    const battle::ObservedPokemon* opp = state.opponentActive();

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
        lastDecision_ = "opening: strongest STAB";
        return bestScore >= 0 ? "move " + std::to_string(bestIdx + 1) : "default";
    }

    const battle::PredictedSet predicted = battle::predictSet(*opp, dex_);
    const Combatant us = ourCombatant(*activeSlot, state, true);
    const Combatant them = opponentCombatant(*opp, state, predicted);
    const int oppHp = opp->hpPercent();
    const double ourHp = us.hpPercent;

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
            if (selfPct >= ourHp) continue;
        }
        evals.push_back(e);
    }
    if (evals.empty()) return "default";

    const Threat threat = opponentThreat(*opp, *activeSlot, state);

    // Speed comparison; assume a possible Choice Scarf (or Booster Energy,
    // same 1.5x) until disproven. `them` carries their CURRENT boosts and any
    // revealed tera type, so a +1 Spe or tera'd attacker is priced as such.
    const double ourSpe =
        battle::calc::effectiveSpeed(us, state.ourConditions().tailwind, state.weather());
    Combatant themScarfed = them;
    if (them.item.empty()) {
        if (contains(predicted.possibleItems, "choicescarf")) {
            themScarfed.item = "choicescarf";
        } else if (contains(predicted.possibleItems, "boosterenergy")) {
            themScarfed.item = "boosterenergy";
        }
    }
    const double oppSpe =
        battle::calc::effectiveSpeed(them, state.opponentConditions().tailwind, state.weather());
    const double oppSpeMax = battle::calc::effectiveSpeed(
        themScarfed, state.opponentConditions().tailwind, state.weather());
    const bool outspeedSafe = ourSpe > oppSpeMax;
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
            const DamageEstimate est =
                battle::calc::estimateDamage(them, us, *pm, dex_, prioCtx);
            if (est.maxPercent * pm->accuracyFraction() >= ourHp) {
                theyCanPriorityKOUs = true;
                break;
            }
        }
    }

    const bool teraAvailable = !req.teraType.empty();
    const bool lastMon = countRemaining(req.team) == 1;

    // Tera discipline: tera only pays on a damaging move, and only when it
    // either converts a non-KO into a KO or flips a REVEALED incoming
    // super-effective hit to neutral-or-better (audit: tera'd a fully-para'd
    // mon; tera'd turn 2 for a non-KO).
    bool teraFlipsDefense = false;
    if (teraAvailable) {
        for (const auto& mid : opp->moves) {
            const data::MoveData* md = dex_.move(mid);
            if (!md || md->category == data::MoveCategory::Status) continue;
            if (dex_.effectiveness(md->type, us.types) > 1.0 &&
                dex_.effectiveness(md->type, {req.teraType}) <= 1.0) {
                teraFlipsDefense = true;
                break;
            }
        }
        // ...but a defensive tera that opens a WORSE weakness against the
        // rest of their revealed team's possible moves trades one hole for a
        // bigger one: compare the max effectiveness anything they might
        // carry has into our current typing vs into the tera type.
        if (teraFlipsDefense) {
            double beforeMax = 0, afterMax = 0;
            for (const auto& mon : state.opponentTeam()) {
                if (mon.fainted) continue;
                const battle::PredictedSet mp = battle::predictSet(mon, dex_);
                for (const auto& mid : mp.possibleMoves) {
                    const data::MoveData* md = dex_.move(mid);
                    if (!md || md->category == data::MoveCategory::Status) continue;
                    beforeMax = std::max(beforeMax, dex_.effectiveness(md->type, us.types));
                    afterMax =
                        std::max(afterMax, dex_.effectiveness(md->type, {req.teraType}));
                }
            }
            if (afterMax > beforeMax) teraFlipsDefense = false;
        }
    }

    auto withTera = [&](const MoveEval& e) {
        std::string choice = "move " + std::to_string(e.index + 1);
        if (!teraAvailable) return choice;
        if (e.data->category == data::MoveCategory::Status) return choice;
        // Never spend tera on a move that already guarantees the KO — the
        // extra damage is wasted and the resource is gone (audited: tera
        // burned on gKOs that needed nothing).
        if (e.damage.guaranteedKO(oppHp)) return choice;
        Combatant teraUs = us;
        teraUs.teraType = req.teraType;
        const DamageEstimate teraDmg = ourDamage(teraUs, *opp, state, *e.data);
        const bool killsOnlyWithTera = teraDmg.guaranteedKO(oppHp);
        if (killsOnlyWithTera || teraFlipsDefense) choice += " terastallize";
        return choice;
    };

    // (a) Guaranteed KO while safe -> take it (highest accuracy among them).
    {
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
            if (e.data->accuracyFraction() < 0.95) continue;  // a miss = a dead mon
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
        if (bestKO.e && !immuneSwitchIn &&
            ((outspeedSafe && !theyCanPriorityKOUs) || !theyCanKOUs)) {
            lastDecision_ = "guaranteed KO";
            return withTera(*bestKO.e);
        }
    }

    // (b) Slower and about to be KO'd: a priority move that finishes them wins.
    if (!outspeedMaybe && theyCanKOUs) {
        for (const auto& e : evals) {
            if (e.data->priority > 0 && e.damage.guaranteedKO(oppHp)) {
                lastDecision_ = "priority finisher";
                return withTera(e);
            }
        }
    }

    // --- Deep decision: depth-N maximin over simulated turns ---
    search::SimState sim;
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
            const double margin =
                slotHpPercent(slot) - t.typicalPercent - hazardEntryCost(slot, state);
            if (margin <= 0) {
                doomed.push_back({i, margin});
            } else {
                anySafe = true;
            }
        }
        if (anySafe) {
            for (const auto& d : doomed) sim.us.mons[d.index].rootSwitchVeto = true;
        } else if (!doomed.empty() && sweepPenalty(*opp, req.team, state) > 80.0) {
            // All-doomed vs a census-confirmed sweeper (mirrors pickSwitch):
            // survival margin is noise — allow only the lowest-stake sack
            // (HP + revenge + chip), preserve revenge killers for the free
            // turn after it drops (unless one is the only option), and prefer
            // a chipped mon over any full-HP one.
            const auto stakeOf = [&](size_t idx) {
                const auto& slot = req.team[idx];
                return slotHpPercent(slot) + revengeBonus(slot, *opp, state) +
                       std::min(bestAttackFrom(slot, *opp, state), 100.0);
            };
            bool found = false;
            bool sackChipped = false;
            size_t sackIdx = 0;
            double sackStake = 0;
            for (const bool preserveRevenge : {true, false}) {
                for (const auto& d : doomed) {
                    if (preserveRevenge &&
                        revengeBonus(req.team[d.index], *opp, state) > 0) {
                        continue;
                    }
                    const double stake = stakeOf(d.index);
                    const bool isChipped = slotHpPercent(req.team[d.index]) < 99.5;
                    const bool better = !found ||
                                        (isChipped != sackChipped ? isChipped
                                                                  : stake < sackStake);
                    if (better) {
                        found = true;
                        sackIdx = d.index;
                        sackStake = stake;
                        sackChipped = isChipped;
                    }
                }
                if (found) break;  // only fall back to revenge killers if forced
            }
            for (const auto& d : doomed) {
                if (d.index != sackIdx) sim.us.mons[d.index].rootSwitchVeto = true;
            }
        } else {
            double bestMargin = -1e9;
            for (const auto& d : doomed) bestMargin = std::max(bestMargin, d.margin);
            for (const auto& d : doomed) {
                if (d.margin < bestMargin - 5.0) sim.us.mons[d.index].rootSwitchVeto = true;
            }
        }
    }

    // Their side: revealed mons with predicted movesets; hidden ones count in eval.
    size_t oppIdx = 0;
    for (size_t i = 0; i < state.opponentTeam().size(); ++i) {
        const auto& mon = state.opponentTeam()[i];
        const battle::PredictedSet p = battle::predictSet(mon, dex_);
        search::SimMon m;
        m.c = opponentCombatant(mon, state, p);
        if (mon.fainted) m.c.hpPercent = 0;
        // Pessimism: give an unknown-item attacker its scariest possible item.
        if (m.c.item.empty()) {
            for (const char* offensive : {"choiceband", "choicespecs", "lifeorb"}) {
                if (contains(p.possibleItems, offensive)) {
                    m.c.item = offensive;
                    break;
                }
            }
        }
        m.moves = p.possibleMoves;
        // From the possible-move UNION: survives world sampling replacing m.moves
        // with a concrete 4-move set (evaluate() fears Def stages either way).
        m.bodyPressThreat = contains(p.possibleMoves, "bodypress");
        for (const auto& mid : p.possibleMoves) {
            const data::MoveData* md = dex_.move(mid);
            if (!md) continue;
            if (md->selfBoostSum > 0) m.setupThreat = true;  // Rest stays vetoed everywhere
            if (md->heals) m.healThreat = true;  // no-progress term sees union recovery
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

    // Root eval BEFORE acting: log values as deltas so they're calibrated
    // (maximin's worst-casing gives absolute values a pessimistic offset).
    const double rootEval = search::evaluate(sim, dex_);
    search::SearchResult best;
    if (!useMcts_) {
        best = search::bestAction(sim, dex_, searchDepth_);
    } else {
        // K sampled opponent worlds -> aggregate root POLICIES (never values).
        struct Agg {
            double weight = 0, scoreSum = 0;
            search::Action action;
        };
        std::map<std::string, Agg> agg;
        const int budget = std::max(200, searchTimeMs_ / sampleWorlds_);
        for (int w = 0; w < sampleWorlds_; ++w) {
            search::SimState world = sim;
            for (size_t i = 0;
                 i < world.them.mons.size() && i < state.opponentTeam().size(); ++i) {
                const auto& obs = state.opponentTeam()[i];
                const battle::PredictedSet p = battle::predictSet(obs, dex_);
                auto& mon = world.them.mons[i];
                if (obs.item.empty() && !p.possibleItems.empty()) {
                    mon.c.item = p.possibleItems[std::uniform_int_distribution<size_t>(
                        0, p.possibleItems.size() - 1)(rng_)];
                }
                if (obs.ability.empty() && !p.possibleAbilities.empty()) {
                    mon.c.ability =
                        p.possibleAbilities[std::uniform_int_distribution<size_t>(
                            0, p.possibleAbilities.size() - 1)(rng_)];
                }
                // Concrete 4-move set drawn from ONE compatible role's pool,
                // seeded with the revealed moves. Filling from the cross-role
                // union built sets no real mon runs, and pinning the whole
                // pool of >4-move roles made every sampled world identical.
                const std::vector<std::string> moves =
                    battle::sampleMoveset(obs, dex_, rng_);
                if (!moves.empty()) mon.moves = moves;

                // Opponent tera: model their un-spent tera in AT MOST one of
                // the K sampled worlds, on the active mon only, so their real
                // current typing dominates the aggregated policy (audit: a
                // speculative defensive tera flipped our move choice twice).
                if (w == 0 && !world.them.teraUsed && i == world.them.active &&
                    obs.teraType.empty() && !p.possibleTeraTypes.empty()) {
                    mon.pendingTeraType =
                        p.possibleTeraTypes[std::uniform_int_distribution<size_t>(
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
                    zoro.c.stats =
                        battle::calc::estimateRandbatsStats(zs->baseStats, zset->level);
                    zoro.c.ability = "illusion";
                    zoro.c.hpPercent = active.c.hpPercent;  // what the fake shows
                    zoro.c.boosts = active.c.boosts;
                    zoro.c.status = active.c.status;
                    zoro.moves = zset->allMoves();
                    world.them.mons[world.them.active] = std::move(zoro);
                }
            }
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
        std::discrete_distribution<size_t> dist(ws.begin(), ws.end());
        const Agg* pick = band[dist(rng_)];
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
    }
    std::string fallbackReason = "search empty";
    if (best.action.kind == search::Action::Switch) {
        // Anti-churn tiebreak: a repeat switch (turnsSinceSwitch_ <= 1) is
        // still allowed when the search rates it clearly above the best move
        // row, or when staying in is lethal — the old blanket veto blocked
        // 18% of chosen switches and fed mons in 2 audited losses.
        const bool clearEdge =
            best.hasBestMove && best.value - best.bestMoveValue > 40.0;
        const bool stayingLethal = threat.maxPercent >= ourHp;
        if (!req.trapped && (turnsSinceSwitch_ > 1 || clearEdge || stayingLethal)) {
            turnsSinceSwitch_ = 0;
            lastDecision_ = "search switch v=" + std::to_string(static_cast<int>(best.value)) +
                            " d=" + std::to_string(static_cast<int>(best.value - rootEval));
            return "switch " + std::to_string(best.action.switchTo + 1);
        }
        // Blocked: play the search's best NON-SWITCH row instead of the raw
        // max-damage fallback (they disagree exactly when it matters).
        fallbackReason = req.trapped ? "switch while trapped" : "switch churn";
        if (best.hasBestMove) {
            best.action = best.bestMove;
            best.value = best.bestMoveValue;
        } else {
            best.action = search::Action{};
        }
    }
    if (best.action.kind == search::Action::Move && !best.action.moveId.empty()) {
        const int delta = static_cast<int>(best.value - rootEval);
        fallbackReason = "root move not usable";
        for (const auto& e : evals) {
            if (e.option->id == best.action.moveId) {
                // The search decides tera, but with discipline gates on top:
                // never burn it while clearly losing, and not before the
                // opponent has shown anything -- unless we're the last mon.
                bool tera = best.action.tera && teraAvailable;
                if (tera && !lastMon &&
                    (best.value < -150 || state.opponentTeam().size() < 2)) {
                    tera = false;
                }
                // Tera discipline (mirrors withTera): damaging move that
                // converts a non-KO into a KO or flips a revealed SE hit —
                // and never on a move that already KOs without it.
                if (tera) {
                    if (e.data->category == data::MoveCategory::Status ||
                        e.damage.guaranteedKO(oppHp)) {
                        tera = false;
                    } else {
                        Combatant teraUs = us;
                        teraUs.teraType = req.teraType;
                        const DamageEstimate teraDmg = ourDamage(teraUs, *opp, state, *e.data);
                        const bool convertsKO = teraDmg.guaranteedKO(oppHp);
                        if (!convertsKO && !teraFlipsDefense) tera = false;
                    }
                }
                std::string choice = "move " + std::to_string(e.index + 1);
                if (tera) choice += " terastallize";
                lastDecision_ = "search v=" + std::to_string(static_cast<int>(best.value)) +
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
