// SmartAgent: switch candidate scoring and selection.
// Split from smart_agent.cpp; pure relocation.

#include "bot/smart_agent.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "bot/endgame.h"
#include "bot/leaf_eval.h"
#include "bot/mcts.h"
#include "bot/policy_prior.h"
#include "bot/search.h"
#include "bot/smart_agent_internal.h"
#include "bot/win_prob.h"
#include "util/ids.h"

namespace bot {

using battle::calc::Combatant;
using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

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

}  // namespace bot
