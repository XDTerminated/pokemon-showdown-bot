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
    c.species = mon.species;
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
    return cost;
}

std::string SmartAgent::pickSwitch(const battle::Request& req,
                                   const battle::BattleState& state) {
    const battle::ObservedPokemon* opp = state.opponentActive();

    struct Candidate {
        size_t index;
        double score;
        bool doomed;  // max incoming over the possible-move union kills it on arrival
    };
    std::vector<Candidate> cands;
    for (size_t i = 0; i < req.team.size(); ++i) {
        const auto& slot = req.team[i];
        if (slot.active || slot.fainted()) continue;

        const double hazardCost = hazardEntryCost(slot, state);
        const double hpPct = slotHpPercent(slot);
        double score = -hazardCost;
        bool doomed = hazardCost >= hpPct;
        if (doomed) score -= 200;  // never switch into a hazard faint

        if (opp) {
            const Threat threat = opponentThreat(*opp, slot, state, /*targetSwitchingIn=*/true);
            // Continuous survivability: expected chunk taken on arrival, plus a
            // hard penalty if the worst case kills outright (the old binary
            // step sent full-HP mons into guaranteed OHKOs).
            score -= 1.5 * threat.expectedPercent;
            if (threat.maxPercent + hazardCost >= hpPct) {
                score -= 150;
                doomed = true;
            }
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
        cands.push_back({i, score, doomed});
    }
    if (cands.empty()) return "default";

    // Hard veto: drop candidates that die on arrival, unless every option does
    // (forced switch = no "stay in" alternative here).
    bool anySafe = false;
    for (const auto& c : cands) anySafe = anySafe || !c.doomed;
    double bestScore = -1e9;
    std::vector<size_t> best;
    for (const auto& c : cands) {
        if (anySafe && c.doomed) continue;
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
            if (e.option->id == "suckerpunch") continue;  // conditional: never "guaranteed"
            // Confused + lock-in: confusion self-hits use the (boosted) Atk and
            // the lock keeps offering them (audit: +4 Outrage killed our own mon).
            if (state.ourConfused() &&
                (e.option->id == "outrage" || e.option->id == "ragingfury" ||
                 e.option->id == "thrash" || e.option->id == "petaldance")) {
                continue;
            }
            if (!e.damage.guaranteedKO(oppHp) || e.damage.maxDamage <= 0) continue;
            if (e.data->accuracyFraction() < 0.95) continue;  // a miss = a dead mon
            if (e.data->recoilFraction > 0 && ourHp < 40) continue;  // recoil suicide
            if (!bestKO || e.data->accuracyFraction() > bestKO->data->accuracyFraction()) {
                bestKO = &e;
            }
        }
        if (bestKO && (outspeedSafe || !theyCanKOUs)) {
            lastDecision_ = "guaranteed KO";
            return withTera(*bestKO);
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
    // possible-move union kills on arrival — unless every candidate (staying in
    // included) fails that test.
    {
        std::vector<size_t> doomed;
        bool anySafe = !theyCanKOUs;  // staying in counts as a candidate
        for (size_t i = 0; i < req.team.size(); ++i) {
            const auto& slot = req.team[i];
            if (slot.active || slot.fainted()) continue;
            const Threat t = opponentThreat(*opp, slot, state, /*targetSwitchingIn=*/true);
            if (t.maxPercent + hazardEntryCost(slot, state) >= slotHpPercent(slot)) {
                doomed.push_back(i);
            } else {
                anySafe = true;
            }
        }
        if (anySafe) {
            for (size_t i : doomed) sim.us.mons[i].rootSwitchVeto = true;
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
                // Concrete 4-move set: revealed moves stay, random fill from pool.
                std::vector<std::string> moves = obs.moves;
                std::vector<std::string> pool;
                for (const auto& m : p.possibleMoves) {
                    if (std::find(moves.begin(), moves.end(), m) == moves.end()) {
                        pool.push_back(m);
                    }
                }
                std::shuffle(pool.begin(), pool.end(), rng_);
                for (const auto& m : pool) {
                    if (moves.size() >= 4) break;
                    moves.push_back(m);
                }
                if (!moves.empty()) mon.moves = moves;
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
    }
    const int delta = static_cast<int>(best.value - rootEval);

    std::string fallbackReason = "search empty";
    if (best.action.kind == search::Action::Switch) {
        if (!req.trapped && turnsSinceSwitch_ > 1) {
            turnsSinceSwitch_ = 0;
            lastDecision_ = "search switch v=" + std::to_string(static_cast<int>(best.value)) +
                            " d=" + std::to_string(delta);
            return "switch " + std::to_string(best.action.switchTo + 1);
        }
        // Trapped or just switched: fall through to the best attacking move.
        fallbackReason = req.trapped ? "switch while trapped" : "switch churn";
    } else if (!best.action.moveId.empty()) {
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
