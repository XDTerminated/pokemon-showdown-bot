#include "bot/smart_agent.h"

#include <algorithm>
#include <cmath>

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

SmartAgent::SmartAgent(const data::Dex& dex) : dex_(dex), rng_(std::random_device{}()) {}

Combatant SmartAgent::ourCombatant(const battle::TeamSlot& slot,
                                   const battle::BattleState& state, bool active) const {
    Combatant c;
    c.level = slot.level();
    c.stats = {slot.maxHp(), slot.stats.atk, slot.stats.def,
               slot.stats.spa, slot.stats.spd, slot.stats.spe};
    if (const data::Species* s = dex_.species(slot.speciesName())) {
        c.types = s->types;
        c.nfe = s->nfe;
    }
    if (slot.terastallized) c.teraType = slot.teraType;
    if (active) c.boosts = state.ourBoosts();
    c.status = slot.statusToken();
    c.hpPercent = static_cast<int>(slotHpPercent(slot));
    c.ability = slot.ability;
    c.item = slot.item;
    return c;
}

Combatant SmartAgent::opponentCombatant(const battle::ObservedPokemon& mon,
                                        const battle::BattleState& state,
                                        const battle::PredictedSet& predicted) const {
    Combatant c;
    c.level = mon.level();
    if (const data::Species* s = dex_.species(mon.species)) {
        c.types = s->types;
        c.stats = battle::calc::estimateRandbatsStats(s->baseStats, c.level);
        c.nfe = s->nfe;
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
    return c;
}

SmartAgent::Threat SmartAgent::opponentThreat(const battle::ObservedPokemon& opp,
                                              const battle::TeamSlot& target,
                                              const battle::BattleState& state) const {
    const battle::PredictedSet predicted = battle::predictSet(opp, dex_);
    const Combatant baseAttacker = opponentCombatant(opp, state, predicted);
    const Combatant defender = ourCombatant(target, state, target.active);

    DamageContext ctx;
    ctx.weather = state.weather();
    const battle::SideConditions ourSide = state.ourConditions();
    ctx.defenderSide = &ourSide;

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
    }
    if (predicted.possibleMoves.empty()) {
        threat.maxPercent = 30;
        threat.expectedPercent = 25;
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
                                   const battle::BattleState& state) {
    const battle::ObservedPokemon* opp = state.opponentActive();

    double bestScore = -1e9;
    std::vector<size_t> best;
    for (size_t i = 0; i < req.team.size(); ++i) {
        const auto& slot = req.team[i];
        if (slot.active || slot.fainted()) continue;

        const double hazardCost = hazardEntryCost(slot, state);
        const double hpPct = slotHpPercent(slot);
        double score = -hazardCost;
        if (hazardCost >= hpPct) score -= 200;  // never switch into a hazard faint

        if (opp) {
            const Threat threat = opponentThreat(*opp, slot, state);
            if (threat.maxPercent < hpPct - hazardCost) score += 100;  // survives worst hit
            score += std::min(bestAttackFrom(slot, *opp, state), 100.0);

            const battle::PredictedSet predicted = battle::predictSet(*opp, dex_);
            const Combatant cand = ourCombatant(slot, state, false);
            const Combatant oppC = opponentCombatant(*opp, state, predicted);
            if (battle::calc::effectiveSpeed(cand, state.ourConditions().tailwind,
                                             state.weather()) >
                battle::calc::effectiveSpeed(oppC, state.opponentConditions().tailwind,
                                             state.weather())) {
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
        return bestScore >= 0 ? "move " + std::to_string(bestIdx + 1) : "default";
    }

    const battle::PredictedSet predicted = battle::predictSet(*opp, dex_);
    const Combatant us = ourCombatant(*activeSlot, state, true);
    const Combatant them = opponentCombatant(*opp, state, predicted);
    const int oppHp = opp->hpPercent();
    const double ourHp = us.hpPercent;

    // Evaluate all usable moves (pessimistic over their hidden ability/item).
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
        e.damage = ourDamage(us, *opp, state, *m);
        evals.push_back(e);
    }
    if (evals.empty()) return "default";

    const Threat threat = opponentThreat(*opp, *activeSlot, state);

    // Speed comparison; assume a possible Choice Scarf until disproven.
    const double ourSpe =
        battle::calc::effectiveSpeed(us, state.ourConditions().tailwind, state.weather());
    Combatant themScarfed = them;
    if (them.item.empty() && contains(predicted.possibleItems, "choicescarf")) {
        themScarfed.item = "choicescarf";
    }
    const double oppSpe =
        battle::calc::effectiveSpeed(them, state.opponentConditions().tailwind, state.weather());
    const double oppSpeMax = battle::calc::effectiveSpeed(
        themScarfed, state.opponentConditions().tailwind, state.weather());
    const bool outspeedSafe = ourSpe > oppSpeMax;
    const bool outspeedMaybe = ourSpe > oppSpe;
    const bool theyCanKOUs = threat.maxPercent >= ourHp;

    const bool teraAvailable = !req.teraType.empty();
    const bool lastMon = countRemaining(req.team) == 1;

    auto withTera = [&](const MoveEval& e) {
        std::string choice = "move " + std::to_string(e.index + 1);
        if (!teraAvailable) return choice;
        Combatant teraUs = us;
        teraUs.teraType = req.teraType;
        const DamageEstimate teraDmg = ourDamage(teraUs, *opp, state, *e.data);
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

    // --- The KO race: who takes whom down first from here? ---
    double ourBestExpected = 0;
    for (const auto& e : evals) {
        ourBestExpected =
            std::max(ourBestExpected, e.damage.expected() * e.data->accuracyFraction());
    }
    const int ourTurnsToKO = turnsToKO(oppHp, ourBestExpected);
    const int theirTurnsToKO = turnsToKO(ourHp, threat.expectedPercent);
    const bool winRace = ourTurnsToKO < theirTurnsToKO ||
                         (ourTurnsToKO == theirTurnsToKO && outspeedMaybe);

    // (c) Switch out when we lose the exchange (or our stats got gutted) and a
    // teammate clearly wins it after paying the entry costs.
    if (!req.trapped && turnsSinceSwitch_ > 1) {
        const auto& b = state.ourBoosts();
        const bool nerfed = b.def <= -3 || b.spd <= -3 ||
                            (b.atk <= -3 && activeSlot->stats.atk >= activeSlot->stats.spa) ||
                            (b.spa <= -3 && activeSlot->stats.spa > activeSlot->stats.atk);
        if (!winRace || nerfed) {
            for (size_t i = 0; i < req.team.size(); ++i) {
                const auto& slot = req.team[i];
                if (slot.active || slot.fainted()) continue;

                const Threat candThreat = opponentThreat(*opp, slot, state);
                const double entryCost =
                    candThreat.expectedPercent + hazardEntryCost(slot, state);
                const double candHpAfterEntry = slotHpPercent(slot) - entryCost;
                if (candHpAfterEntry <= 15) continue;  // arrives too weak

                const double candBest = bestAttackFrom(slot, *opp, state);
                const int candTurns = turnsToKO(oppHp, candBest);
                const int oppTurnsVsCand =
                    turnsToKO(candHpAfterEntry, candThreat.expectedPercent);

                const Combatant cand = ourCombatant(slot, state, false);
                const bool candFaster =
                    battle::calc::effectiveSpeed(cand, state.ourConditions().tailwind,
                                                 state.weather()) > oppSpeMax;
                const bool candWins = candTurns < oppTurnsVsCand ||
                                      (candTurns == oppTurnsVsCand && candFaster);
                // Clear improvement only: they win the race we're losing.
                if (candWins && candTurns <= ourTurnsToKO) {
                    return pickSwitch(req, state);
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

    // (f) Setup at full HP in a winning race, not already boosted.
    if (ourHp >= 100 && threat.maxPercent < 40 && winRace &&
        std::max(state.ourBoosts().atk, state.ourBoosts().spa) < 2) {
        for (const auto& e : evals) {
            if (e.data->selfBoostSum >= 2) return "move " + std::to_string(e.index + 1);
        }
    }

    // (g) Recovery when it net-gains and we won't be KO'd first.
    if (ourHp <= 55 && threat.expectedPercent < 45 && us.status != "tox" &&
        (outspeedMaybe || !theyCanKOUs)) {
        for (const auto& e : evals) {
            if (e.data->heals) return "move " + std::to_string(e.index + 1);
        }
    }

    // Score attacking moves: % of remaining HP, accuracy-weighted, KO bonus,
    // secondary-effect bonus, recoil/drain adjustment, risk discount.
    const std::vector<std::string> theirDefTypes =
        them.teraType.empty() ? them.types : std::vector<std::string>{them.teraType};
    const data::Species* oppSpecies = dex_.species(opp->species);
    const bool oppPhysical =
        oppSpecies && oppSpecies->baseStats.atk >= oppSpecies->baseStats.spa;

    auto statusValueVs = [&](const std::string& st) -> double {
        if (st.empty() || !opp->status.empty()) return 0;
        if (!opp->ability.empty() && abilityBlocksStatus(opp->ability, st)) return 0;
        double value = 0;
        if ((st == "tox" || st == "psn") && !hasType(theirDefTypes, "Poison") &&
            !hasType(theirDefTypes, "Steel")) {
            value = st == "tox" ? 30 : 10;
        } else if (st == "brn" && !hasType(theirDefTypes, "Fire")) {
            value = oppPhysical ? 30 : 8;
        } else if (st == "par" && !hasType(theirDefTypes, "Electric")) {
            value = outspeedMaybe ? 20 : 40;
        } else if (st == "slp") {
            value = 35;
        }
        // Unrevealed ability might block it.
        if (opp->ability.empty()) {
            for (const auto& a : predicted.possibleAbilities) {
                if (abilityBlocksStatus(a, st)) value *= 0.5;
            }
        }
        return value;
    };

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
        // Secondary effects (e.g. Scald burn, Tbolt para) as expected value.
        if (e.data->secondaryChance > 0) {
            score += e.data->secondaryChance * statusValueVs(e.data->secondaryStatus);
        }
        // Recoil hurts us, drain heals us (scaled to our missing HP).
        score -= e.data->recoilFraction * dealt * 0.7;
        if (ourHp < 100) score += e.data->drainFraction * dealt * 0.5;
        if (!outspeedMaybe && theyCanKOUs && e.data->priority <= 0) score *= 0.3;
        e.score = score;
        bestAttackScore = std::max(bestAttackScore, score);
    }

    // (h) Pure status move when it's worth more than our best attack.
    if (safeForUtility) {
        const MoveEval* bestStatus = nullptr;
        double bestStatusValue = 0;
        for (const auto& e : evals) {
            const double value =
                statusValueVs(e.data->inflictsStatus) * e.data->accuracyFraction();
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
        size_t pick = std::uniform_int_distribution<size_t>(0, evals.size() - 1)(rng_);
        return "move " + std::to_string(evals[pick].index + 1);
    }
    std::vector<double> weights;
    for (const auto* e : band) weights.push_back(e->score);
    std::discrete_distribution<size_t> dist(weights.begin(), weights.end());
    return withTera(*band[dist(rng_)]);
}

}  // namespace bot
