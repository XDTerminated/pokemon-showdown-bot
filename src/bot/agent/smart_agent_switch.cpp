// SmartAgent: switch candidate scoring and selection.
// Split from smart_agent.cpp; pure relocation.

#include <algorithm>
#include <map>

#include "bot/agent/smart_agent.h"
#include "bot/agent/smart_agent_internal.h"
#include "bot/search/search.h"
#include "util/ids.h"
#include "util/parallel.h"

namespace bot {

std::string SmartAgent::pickSwitch(const battle::Request& req, const battle::BattleState& state) {
    predictCache_.clear();
    const battle::ObservedPokemon* opp = state.opponentActive();
    readout_.pwin = contextPWin(req, state, 0.0);

    struct Candidate {
        size_t index;
        double score;
        bool doomed;             // expected incoming over the move union kills it on arrival
        double survivalMargin;   // HP left after blended incoming + hazards (<= 0: doomed)
        double chip = 0;         // best expected attack into their active
        int revenge;             // revengeBonus vs their active (>0: preserve, don't sack)
        bool outspeeds = false;  // faster than their active (after Sticky Web)
        bool fourXWeak = false;  // 4x weak to their active's revealed STAB
        double thrTypical = 0;   // incoming threat numbers (decision logging)
        double thrMax = 0;
    };
    // Utility switch-in pricing, hoisted (candidate-independent): the averted
    // census one projected boost stage buys — the same denialBonus arithmetic
    // the evaluator uses.
    bool oppSetsUp = false, oppItemDependent = false;
    double avertedCensus = 0;
    if (opp) {
        const battle::PredictedSet oppPred = predictFor(*opp);
        for (const auto& mid : oppPred.possibleMoves) {
            if (search::isSetupMoveId(mid)) oppSetsUp = true;
        }
        oppItemDependent = !opp->item.empty() || !oppPred.possibleItems.empty();
        if (oppSetsUp || oppItemDependent) {
            avertedCensus = std::clamp(
                sweepPenalty(*opp, req.team, state, 1) - sweepPenalty(*opp, req.team, state), 0.0,
                150.0);
        }
    }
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

            const battle::PredictedSet predicted = predictFor(*opp);
            Combatant cand = ourCombatant(slot, state, false);
            applyStickyWebOnEntry(cand, state.ourConditions());  // it arrives at -1 Spe
            const Combatant oppC = opponentCombatant(*opp, state, predicted);
            if (outspeedsAtRoot(cand, oppC, state)) {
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
            // Hard answer: its best attack removes >=90% of their current HP
            // AND it gets to act (outspeeds, or survives the arrival hit) —
            // the counter must outrank a bigger raw chip that dies first.
            if (chip >= 0.9 * opp->hpPercent() && (outspeeds || survivalMargin > 0)) {
                score += 70;
            }
            // Utility switch-in: denial tools vs a setup threat, or Knock Off
            // vs an item-dependent one, priced as the averted census.
            bool denial = false, knock = false;
            for (const auto& mid : slot.moves) {
                if (search::isDenialMoveId(mid)) denial = true;
                if (mid == "knockoff") knock = true;
            }
            if ((oppSetsUp && denial) || (oppItemDependent && knock)) {
                score += avertedCensus;
            }
        }
        cands.push_back({i, score, doomed, survivalMargin, chipDamage, revenge, outspeeds,
                         fourXWeak, thrTypical, thrMax});
    }
    if (cands.empty()) {
        readout_.stage = Stage::Bailout;
        readout_.reason = "bailout: no switch candidates";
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
    // SACK by the betterSack ordering below (never 4x-weak first, never a
    // fresh >=90%-HP mon first, prefer a chipper that survives to move,
    // lowest HP goes), hard-preserving any revenge killer for the free turn
    // after the sack unless it's the only option.
    // Sack-chain cap: TWO scored sacks already fed to this same enemy species
    // is proof the chip line is not paying (audits: 3-4 mons fed one-per-turn
    // to a single sweeper) — the scored-sack branch closes for the rest of
    // the battle and the survival-margin ranking below holds instead.
    const auto sackIt = opp ? sacksAgainst_.find(util::toId(opp->species)) : sacksAgainst_.end();
    const bool sackCapped = sackIt != sacksAgainst_.end() && sackIt->second >= 2;
    if (gates_.scoredSack && !anySafe && opp && !sackCapped &&
        sweepCostsPWin(*opp, req, state, 0.0)) {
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
            readout_.decide(Stage::SackHold);
            readout_.threatTypical = hold->thrTypical;
            readout_.threatMax = hold->thrMax;
            return "switch " + std::to_string(hold->index + 1);
        }
        // Sack policy (sack.h): a chipper must SURVIVE TO MOVE — outspeed or
        // live the arrival hit; a slow mon that dies before acting chips
        // nothing. Sack memory: after ONE feed to this same enemy mon the next
        // candidate must EARN the turn or the feeding stops (audit: 4
        // consecutive sacks fed 4 mons to one Salazzle).
        std::vector<SackCandidate> sc;
        sc.reserve(cands.size());
        for (const auto& c : cands) {
            sc.push_back(SackCandidate{.index = c.index,
                                       .hp = slotHpPercent(req.team[c.index]),
                                       .chip = c.chip,
                                       .revenge = c.revenge,
                                       .outspeeds = c.outspeeds,
                                       .fourXWeak = c.fourXWeak,
                                       .survivesToMove = c.outspeeds || c.survivalMargin > 0});
        }
        const std::string oppId = util::toId(opp->species);
        const auto sbIt = sacksAgainst_.find(oppId);
        const bool sackedBefore = sbIt != sacksAgainst_.end() && sbIt->second >= 1;
        const SackPick picked = pickSackCandidate(sc, opp->hpPercent(), sackedBefore);
        const Candidate* sack = nullptr;
        for (const auto& c : cands) {
            if (c.index == picked.pick->index) sack = &c;
        }
        turnsSinceSwitch_ = 0;
        if (picked.revengeFallback) {
            // Sack cap reached and nobody earns the feed: the best revenge
            // candidate goes, even if doomed — it at least threatens a KO
            // instead of donating another free turn.
            readout_.decide(Stage::SackRevenge);
        } else {
            ++sacksAgainst_[oppId];
            readout_.decide(Stage::Sack);
        }
        readout_.threatTypical = sack->thrTypical;
        readout_.threatMax = sack->thrMax;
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
        readout_.stage = Stage::Bailout;
        readout_.reason = "bailout: no rankable switch";
        return "default";
    }
    turnsSinceSwitch_ = 0;
    readout_.stage = Stage::SwitchPick;
    readout_.reason = "switch-pick score=" + std::to_string(static_cast<int>(bestScore));
    size_t pick = best[std::uniform_int_distribution<size_t>(0, best.size() - 1)(rng_)];
    for (const auto& c : cands) {
        if (c.index == pick) {
            readout_.threatTypical = c.thrTypical;
            readout_.threatMax = c.thrMax;
        }
    }
    return "switch " + std::to_string(pick + 1);
}

std::string SmartAgent::pickRevive(const battle::Request& req, const battle::BattleState& state) {
    // Ask pickSwitch the same question about the bench as it would come back:
    // fainted mons at half HP, living ones out of the running. The server only
    // sends "0 fnt" for the former, so their max HP is computed (31 IV, 85 EV).
    battle::Request asked = req;
    for (auto& slot : asked.team) {
        if (slot.active) continue;
        if (!slot.fainted()) {
            slot.condition = "0 fnt";
            continue;
        }
        const data::Species* sp = dex_.species(slot.speciesName());
        const int level = slot.level();
        const int maxHp = ((sp ? sp->baseStats.hp : 80) * 2 + 52) * level / 100 + level + 10;
        slot.condition =
            std::to_string(std::max(1, maxHp / 2)) + "/" + std::to_string(std::max(2, maxHp));
    }
    // Nobody leaves the field or is fed to their active by a revive.
    const int turnsSinceSwitch = turnsSinceSwitch_;
    const auto sacks = sacksAgainst_;
    const std::string pick = pickSwitch(asked, state);
    turnsSinceSwitch_ = turnsSinceSwitch;
    sacksAgainst_ = sacks;
    return pick;
}

void SmartAgent::applyGates(search::RootContext& ctx) const {
    ctx.treeReplacement = gates_.treeReplacement;
    ctx.leanEval = gates_.leanEval;
    ctx.uniformPrior = gates_.uniformPrior;
    ctx.trustSearch = gates_.trustSearch;
    ctx.teraDear = gates_.teraDear;
    ctx.ourPuct = gates_.ourPuct;
    ctx.rootExplore = gates_.rootExplore;
    ctx.rootCentre = gates_.rootCentre;
    ctx.learnedEval = gates_.learnedEval;
    ctx.net = gates_.net.get();
    ctx.planEval = gates_.planEval;
    ctx.puct = gates_.puct;
    ctx.fpu = gates_.fpu;
    ctx.leafScale = gates_.leafScale;
    ctx.ourPrior = gates_.ourPrior;
    ctx.theirPrior = gates_.theirPrior;
}

std::string SmartAgent::searchSwitch(const battle::Request& req, const battle::BattleState& state) {
    // Nobody active on their side means theirs fainted too: they pick blind at
    // the same moment, so both replacements go into the tree as one joint turn.
    const auto& theirTeam = state.opponentTeam();
    size_t theirFainted = theirTeam.size();
    if (!state.opponentActive()) {
        // The sim holds six: a seventh record (a mon seen under two names) has
        // no slot there, and pointing `active` at it wrote past the team.
        for (size_t i = 0; i < std::min<size_t>(theirTeam.size(), 6); ++i) {
            if (theirTeam[i].fainted) theirFainted = i;
        }
        if (theirFainted == theirTeam.size()) return "";
    }
    const bool theyReplace = theirFainted < theirTeam.size();
    size_t bench = 0, activeSlots = 0;
    bool activeAlive = false;
    for (const auto& slot : req.team) {
        if (slot.active) {
            ++activeSlots;
            activeAlive = !slot.fainted();
        } else if (!slot.fainted()) {
            ++bench;
        }
    }
    if (bench < 2 || activeSlots != 1) return "";

    std::vector<std::string> moves;
    for (const auto& slot : req.team) {
        if (slot.active) moves = slot.moves;
    }
    search::RootContext ctx;
    search::SimState sim = buildRootSim(req, state, moves, &ctx);
    applyGates(ctx);
    // Any fainted slot stands in for the empty one: only "pending" matters.
    if (theyReplace) sim.them.active = theirFainted;
    if (activeAlive) {
        sim.us.shedTailPending = state.ourLastMove() == "shedtail";
        // Our pivot move asks mid-turn. If they have not acted yet, whoever
        // comes in takes their move: that is a turn in which we switch. If
        // they have, the turn is over and the pick is free.
        search::SimMon& active = sim.us.mons[sim.us.active];
        const auto& log = state.oppActionLog();
        if (theyReplace || (!log.empty() && log.back().turn == state.turn())) {
            sim.us.mustReplace = true;
            ctx.treeReplacement = true;
        } else {
            ctx.themMustMove = true;
            active.moves.clear();
            active.mustRecharge = false;
            active.lockedMoveTurns = 0;
            active.chargingMove.clear();
            active.partialTrapTurns = 0;
        }
    } else {
        ctx.treeReplacement = true;
    }

    std::vector<search::SimState> worlds;
    std::vector<search::RootContext> ctxs;
    worlds.reserve(sampleWorlds_);
    ctxs.reserve(sampleWorlds_);
    for (int w = 0; w < sampleWorlds_; ++w) {
        ctxs.push_back(ctx);
        worlds.push_back(sampleWorld(sim, state, w, &ctxs.back()));
    }
    std::vector<unsigned> seeds(sampleWorlds_);
    for (unsigned& s : seeds) s = static_cast<unsigned>(rng_());
    std::vector<std::vector<mcts::PolicyEntry>> policies(sampleWorlds_);
    std::vector<int> iterations(sampleWorlds_, 0);
    util::parallelFor(sampleWorlds_, util::threadsFor(searchThreads_, sampleWorlds_), [&](int w) {
        mcts::SearchOptions opts;
        opts.timeBudgetMs =
            searchIterations_ > 0 ? 0 : std::max(20, searchTimeMs_ / sampleWorlds_);
        opts.maxIterations = searchIterations_;
        opts.seed = seeds[w];
        policies[w] = mcts::runSearch(worlds[w], dex_, opts, &iterations[w], ctxs[w]);
    });

    std::vector<double> visits(req.team.size(), 0.0), score(req.team.size(), 0.0);
    double rootEval = 0;
    for (int w = 0; w < sampleWorlds_; ++w) {
        rootEval += search::evaluate(worlds[w], dex_, ctxs[w]) / sampleWorlds_;
        for (const auto& e : policies[w]) {
            if (e.action.kind != search::Action::Switch || e.action.switchTo >= visits.size()) {
                continue;
            }
            visits[e.action.switchTo] += e.weight;
            score[e.action.switchTo] += e.weight * e.avgScore;
        }
    }
    const size_t pick = std::max_element(visits.begin(), visits.end()) - visits.begin();
    if (visits[pick] <= 0) return "";
    fillMctsTable(readout_, policies, seeds, iterations, std::vector<double>(sampleWorlds_, 1.0));
    const double value = search::probToEval(gates_.rootCentre * rootEval, score[pick] / visits[pick]);
    readout_.v = value;
    readout_.d = value - rootEval;
    readout_.pwin = contextPWin(req, state, value);
    readout_.stage = Stage::SwitchPick;
    readout_.reason = "search replacement v=" + std::to_string(static_cast<int>(value));
    turnsSinceSwitch_ = 0;
    return "switch " + std::to_string(pick + 1);
}

}  // namespace bot
