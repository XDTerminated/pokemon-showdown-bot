#include "bot/smart_agent.h"

#include <algorithm>
#include <cmath>

#include "battle/opponent_model.h"
#include "util/ids.h"

// Heuristic thresholds and weights come from the strategy research:
// poke-env SimpleHeuristicsPlayer (matchup formula, switch/setup/hazard gates),
// poke-engine's evaluator (status/hazard point values), foul-play (0.75
// tie-break band), Smogon randbats guides (hazards-first, status value, HP
// preservation). See docs/ and the commit message for sources.

namespace bot {

namespace {

using battle::calc::Combatant;
using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

constexpr double kSwitchOutThreshold = -2.0;  // poke-env SWITCH_OUT_MATCHUP_THRESHOLD
constexpr double kSpeedTierCoef = 0.1;
constexpr double kHpFractionCoef = 0.4;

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

}  // namespace

SmartAgent::SmartAgent(const data::Dex& dex) : dex_(dex), rng_(std::random_device{}()) {}

Combatant SmartAgent::ourCombatant(const battle::TeamSlot& slot,
                                   const battle::BattleState& state, bool active) const {
    Combatant c;
    c.level = slot.level();
    c.stats = {slot.maxHp(), slot.stats.atk, slot.stats.def,
               slot.stats.spa, slot.stats.spd, slot.stats.spe};
    if (const data::Species* s = dex_.species(slot.speciesName())) c.types = s->types;
    if (slot.terastallized) c.teraType = slot.teraType;
    if (active) c.boosts = state.ourBoosts();
    c.status = slot.statusToken();
    c.hpPercent = slot.maxHp() > 0 ? slot.currentHp() * 100 / slot.maxHp() : 100;
    return c;
}

Combatant SmartAgent::opponentCombatant(const battle::ObservedPokemon& mon,
                                        const battle::BattleState& state) const {
    Combatant c;
    c.level = mon.level();
    if (const data::Species* s = dex_.species(mon.species)) {
        c.types = s->types;
        c.stats = battle::calc::estimateRandbatsStats(s->baseStats, c.level);
    }
    c.teraType = mon.teraType;
    if (mon.active) c.boosts = state.opponentBoosts();
    c.status = mon.status;
    c.hpPercent = mon.hpPercent();
    return c;
}

double SmartAgent::opponentThreat(const battle::ObservedPokemon& opp,
                                  const battle::TeamSlot& target,
                                  const battle::BattleState& state) const {
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    const Combatant attacker = opponentCombatant(opp, state);
    const Combatant defender = ourCombatant(target, state, target.active);

    DamageContext ctx;
    ctx.weather = state.weather();
    const battle::SideConditions ourSide = state.ourConditions();
    ctx.defenderSide = &ourSide;

    double worst = 0;
    for (const auto& moveId : predicted.possibleMoves) {
        const data::MoveData* move = dex_.move(moveId);
        if (!move) continue;
        const DamageEstimate est =
            battle::calc::estimateDamage(attacker, defender, *move, dex_, ctx);
        worst = std::max(worst, est.maxPercent * move->accuracyFraction());
    }
    // Nothing known and nothing predicted: assume a moderate hit.
    if (predicted.possibleMoves.empty()) worst = 30;
    return worst;
}

double SmartAgent::matchupScore(const battle::TeamSlot& slot,
                                const battle::ObservedPokemon& opp,
                                const battle::BattleState& state) const {
    // poke-env estimate_matchup, with real speeds instead of base stats.
    const Combatant us = ourCombatant(slot, state, slot.active);
    const Combatant them = opponentCombatant(opp, state);

    double score = 0;
    double bestOurs = 0, bestTheirs = 0;
    for (const auto& t : us.types) {
        bestOurs = std::max(bestOurs, battle::calc::effectivenessVs(t, them, dex_));
    }
    const std::vector<std::string> theirTypes =
        them.teraType.empty() ? them.types : std::vector<std::string>{them.teraType};
    for (const auto& t : theirTypes) {
        bestTheirs = std::max(bestTheirs, battle::calc::effectivenessVs(t, us, dex_));
    }
    score += bestOurs - bestTheirs;

    const double ourSpe = battle::calc::effectiveSpeed(us, state.ourConditions().tailwind);
    const double theirSpe =
        battle::calc::effectiveSpeed(them, state.opponentConditions().tailwind);
    if (ourSpe > theirSpe) score += kSpeedTierCoef;
    else if (theirSpe > ourSpe) score -= kSpeedTierCoef;

    score += (us.hpPercent / 100.0) * kHpFractionCoef;
    score -= (them.hpPercent / 100.0) * kHpFractionCoef;
    return score;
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
    return cost;
}

std::string SmartAgent::pickSwitch(const battle::Request& req,
                                   const battle::BattleState& state, bool forced) {
    const battle::ObservedPokemon* opp = state.opponentActive();

    double bestScore = -1e9;
    std::vector<size_t> best;
    for (size_t i = 0; i < req.team.size(); ++i) {
        const auto& slot = req.team[i];
        if (slot.active || slot.fainted()) continue;

        const double hazardCost = hazardEntryCost(slot, state);
        const double hpPct = slot.maxHp() > 0 ? slot.currentHp() * 100.0 / slot.maxHp() : 100;
        double score = -hazardCost;
        if (hazardCost >= hpPct) score -= 200;  // never switch into a hazard faint

        if (opp) {
            const double threat = opponentThreat(*opp, slot, state);
            if (threat < hpPct - hazardCost) score += 100;  // survives the worst hit

            // Best damage we deal on the next turn.
            const Combatant cand = ourCombatant(slot, state, false);
            const Combatant oppC = opponentCombatant(*opp, state);
            DamageContext ctx;
            ctx.weather = state.weather();
            const battle::SideConditions oppSide = state.opponentConditions();
            ctx.defenderSide = &oppSide;
            double bestDmg = 0;
            for (const auto& mId : slot.moves) {
                if (const data::MoveData* m = dex_.move(mId)) {
                    bestDmg = std::max(
                        bestDmg, battle::calc::estimateDamage(cand, oppC, *m, dex_, ctx)
                                         .expected() *
                                     m->accuracyFraction());
                }
            }
            score += std::min(bestDmg, 100.0);
            if (battle::calc::effectiveSpeed(cand, state.ourConditions().tailwind) >
                battle::calc::effectiveSpeed(oppC, state.opponentConditions().tailwind)) {
                score += 30;
            }
        }

        if (score > bestScore + 1e-9) {
            bestScore = score;
            best = {i};
        } else if (score > bestScore - 1e-9) {
            best.push_back(i);
        }
    }
    if (best.empty()) return "default";
    turnsSinceSwitch_ = 0;
    size_t pick = best[std::uniform_int_distribution<size_t>(0, best.size() - 1)(rng_)];
    (void)forced;
    return "switch " + std::to_string(pick + 1);
}

std::string SmartAgent::choose(const battle::Request& req, const battle::BattleState& state) {
    if (req.wait) return "";
    if (req.teamPreview) return "default";
    if (req.forceSwitch) return pickSwitch(req, state, true);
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
        return bestScore >= 0 ? "move " + std::to_string(bestIdx + 1) : "default";
    }

    const Combatant us = ourCombatant(*activeSlot, state, true);
    const Combatant them = opponentCombatant(*opp, state);
    const int oppHp = opp->hpPercent();
    const double ourHp = us.hpPercent;

    DamageContext outCtx;
    outCtx.weather = state.weather();
    const battle::SideConditions oppSide = state.opponentConditions();
    outCtx.defenderSide = &oppSide;

    // Evaluate all usable moves.
    std::vector<MoveEval> evals;
    for (size_t i = 0; i < req.moves.size(); ++i) {
        const auto& option = req.moves[i];
        if (option.disabled || option.pp <= 0) continue;
        const data::MoveData* m = dex_.move(option.id);
        if (!m) continue;
        MoveEval e;
        e.index = i;
        e.option = &option;
        e.data = m;
        e.damage = battle::calc::estimateDamage(us, them, *m, dex_, outCtx);
        evals.push_back(e);
    }
    if (evals.empty()) return "default";

    // Opponent's worst-case damage into us this turn (predicted sets).
    const double threat = opponentThreat(*opp, *activeSlot, state);
    const battle::PredictedSet predicted = battle::predictSet(*opp, dex_);

    // Speed comparison; assume a possible Choice Scarf until disproven.
    const double ourSpe = battle::calc::effectiveSpeed(us, state.ourConditions().tailwind);
    const double oppSpe =
        battle::calc::effectiveSpeed(them, state.opponentConditions().tailwind);
    const bool scarfPossible =
        opp->item.empty() && contains(predicted.possibleItems, "choicescarf");
    const bool outspeedSafe = ourSpe > (scarfPossible ? std::floor(oppSpe * 1.5) : oppSpe);
    const bool outspeedMaybe = ourSpe > oppSpe;
    const bool theyCanKOUs = threat >= ourHp;

    const bool teraAvailable = !req.teraType.empty();
    const bool lastMon = countRemaining(req.team) == 1;

    // Tera suffix: converts the chosen move into a KO, or last-mon floor rule.
    auto withTera = [&](const MoveEval& e) {
        std::string choice = "move " + std::to_string(e.index + 1);
        if (!teraAvailable) return choice;
        Combatant teraUs = us;
        teraUs.teraType = req.teraType;
        const DamageEstimate teraDmg =
            battle::calc::estimateDamage(teraUs, them, *e.data, dex_, outCtx);
        const bool killsOnlyWithTera =
            !e.damage.guaranteedKO(oppHp) && teraDmg.guaranteedKO(oppHp);
        if (killsOnlyWithTera || (lastMon && e.data->basePower > 0)) {
            choice += " terastallize";
        }
        return choice;
    };

    // (a) Guaranteed KO while safe -> take it (highest accuracy among them).
    {
        const MoveEval* bestKO = nullptr;
        for (const auto& e : evals) {
            if (!e.damage.guaranteedKO(oppHp)) continue;
            if (!bestKO || e.data->accuracyFraction() > bestKO->data->accuracyFraction()) {
                bestKO = &e;
            }
        }
        if (bestKO && (outspeedSafe || !theyCanKOUs)) return withTera(*bestKO);
    }

    // (b) Slower and about to be KO'd: a priority move that finishes them wins.
    if (!outspeedMaybe && theyCanKOUs) {
        for (const auto& e : evals) {
            if (e.data->priority > 0 && e.damage.guaranteedKO(oppHp)) return withTera(e);
        }
    }

    // (c) Voluntary switch on bad matchup (poke-env gates + anti-loop guards).
    if (!req.trapped && turnsSinceSwitch_ > 1) {
        const auto& b = state.ourBoosts();
        const bool nerfed = b.def <= -3 || b.spd <= -3 ||
                            (b.atk <= -3 && activeSlot->stats.atk >= activeSlot->stats.spa) ||
                            (b.spa <= -3 && activeSlot->stats.spa > activeSlot->stats.atk);
        const double active_mu = matchupScore(*activeSlot, *opp, state);
        if (nerfed || active_mu < kSwitchOutThreshold) {
            // Only if someone on the bench is actually favored AND survives entry.
            for (size_t i = 0; i < req.team.size(); ++i) {
                const auto& slot = req.team[i];
                if (slot.active || slot.fainted()) continue;
                if (matchupScore(slot, *opp, state) <= 0) continue;
                const double hpPct =
                    slot.maxHp() > 0 ? slot.currentHp() * 100.0 / slot.maxHp() : 100;
                if (opponentThreat(*opp, slot, state) + hazardEntryCost(slot, state) < hpPct) {
                    return pickSwitch(req, state, false);
                }
            }
        }
    }

    const int oppRemaining = [&] {
        int fainted = 0;
        for (const auto& mon : state.opponentTeam()) {
            if (mon.fainted) ++fainted;
        }
        return 6 - fainted;
    }();

    const bool safeForUtility = !theyCanKOUs || outspeedSafe;

    // (d) Entry hazards early (poke-env: while they have 3+ mons left).
    if (oppRemaining >= 3 && safeForUtility) {
        const auto& sc = state.opponentConditions();
        for (const auto& e : evals) {
            const std::string& id = e.option->id;
            if ((id == "stealthrock" && !sc.stealthRock) || (id == "spikes" && sc.spikes == 0) ||
                (id == "stickyweb" && !sc.stickyWeb) ||
                (id == "toxicspikes" && sc.toxicSpikes == 0)) {
                return "move " + std::to_string(e.index + 1);
            }
        }
    }

    // (e) Hazard removal when our side is contaminated.
    const auto& ourSc = state.ourConditions();
    if ((ourSc.stealthRock || ourSc.spikes > 0 || ourSc.toxicSpikes > 0 || ourSc.stickyWeb) &&
        countRemaining(req.team) >= 2 && safeForUtility) {
        for (const auto& e : evals) {
            if (e.option->id == "rapidspin" || e.option->id == "defog") {
                return "move " + std::to_string(e.index + 1);
            }
        }
    }

    // (f) Setup at full HP in a favorable matchup, not already boosted.
    if (ourHp >= 100 && threat < 40 &&
        std::max(state.ourBoosts().atk, state.ourBoosts().spa) < 2 &&
        matchupScore(*activeSlot, *opp, state) > 0) {
        for (const auto& e : evals) {
            if (e.data->selfBoostSum >= 2) return "move " + std::to_string(e.index + 1);
        }
    }

    // (g) Recovery when it net-gains and we won't be KO'd first.
    if (ourHp <= 55 && threat < 45 && us.status != "tox" &&
        (outspeedMaybe || !theyCanKOUs)) {
        for (const auto& e : evals) {
            if (e.data->heals) return "move " + std::to_string(e.index + 1);
        }
    }

    // Score attacking moves: % of the opponent's remaining HP, accuracy-weighted,
    // KO bonuses, and a risk discount when we might die before moving.
    double bestAttackScore = 0;
    for (auto& e : evals) {
        if (e.data->category == data::MoveCategory::Status || e.damage.maxPercent <= 0) {
            e.score = 0;
            continue;
        }
        const double dealt = std::min(e.damage.expected(), static_cast<double>(oppHp));
        double score = 100.0 * dealt / std::max(1, oppHp) * e.data->accuracyFraction();
        if (e.damage.guaranteedKO(oppHp)) {
            score += 30;
        } else if (e.damage.possibleKO(oppHp)) {
            const double pKo = (e.damage.maxPercent - oppHp) /
                               std::max(1.0, e.damage.maxPercent - e.damage.minPercent);
            score += 30 * std::clamp(pKo, 0.0, 1.0) * e.data->accuracyFraction();
        }
        if (!outspeedMaybe && theyCanKOUs && e.data->priority <= 0) score *= 0.3;
        e.score = score;
        bestAttackScore = std::max(bestAttackScore, score);
    }

    // (h) Status move when it's worth more than our best attack.
    if (opp->status.empty() && safeForUtility) {
        const std::vector<std::string> defTypes =
            them.teraType.empty() ? them.types : std::vector<std::string>{them.teraType};
        const data::Species* oppSpecies = dex_.species(opp->species);
        const bool oppPhysical =
            oppSpecies && oppSpecies->baseStats.atk >= oppSpecies->baseStats.spa;

        const MoveEval* bestStatus = nullptr;
        double bestStatusValue = 0;
        for (const auto& e : evals) {
            const std::string& st = e.data->inflictsStatus;
            if (st.empty()) continue;
            double value = 0;
            if ((st == "tox" || st == "psn") && !hasType(defTypes, "Poison") &&
                !hasType(defTypes, "Steel")) {
                value = st == "tox" ? 30 : 10;
            } else if (st == "brn" && !hasType(defTypes, "Fire")) {
                value = oppPhysical ? 30 : 8;
            } else if (st == "par" && !hasType(defTypes, "Electric")) {
                value = outspeedMaybe ? 20 : 40;  // breaking their speed edge is huge
            } else if (st == "slp") {
                value = 35;
            }
            value *= e.data->accuracyFraction();
            if (value > bestStatusValue) {
                bestStatusValue = value;
                bestStatus = &e;
            }
        }
        if (bestStatus && bestStatusValue > bestAttackScore) {
            return "move " + std::to_string(bestStatus->index + 1);
        }
    }

    // (i) Best attack, random within 75% of the best (foul-play's band).
    std::vector<const MoveEval*> band;
    for (const auto& e : evals) {
        if (e.score > 0 && e.score >= bestAttackScore * 0.75) band.push_back(&e);
    }
    if (band.empty()) {
        // Nothing damaging: random usable move.
        size_t pick = std::uniform_int_distribution<size_t>(0, evals.size() - 1)(rng_);
        return "move " + std::to_string(evals[pick].index + 1);
    }
    std::vector<double> weights;
    for (const auto* e : band) weights.push_back(e->score);
    std::discrete_distribution<size_t> dist(weights.begin(), weights.end());
    return withTera(*band[dist(rng_)]);
}

}  // namespace bot
