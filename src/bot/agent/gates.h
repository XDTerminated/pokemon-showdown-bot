#pragma once

#include <memory>

#include "bot/search/value_net.h"

namespace bot {

// On/off switches for every heuristic stage of SmartAgent::choose() that
// pre-empts or rewrites the search (docs/gates.md). The defaults ARE the
// shipped behaviour — per docs/gates.md's flag table, not uniformly true;
// the opposite value runs the stage's fall-through (or the feature) instead,
// so a stage can be A/B'd without a code change. Config keys: gate_<name>.
//
// fix36 (2026-09-06) flipped gko, finishRule and finishDiscipline to false
// on the results ledger (docs/gates.md, 60-game pool legs vs fix35):
// gKO off 30-30; finish rules off 27-33 (opp <= 15% conditional 62% vs
// 58%); the combined gKO + finish-rules-off leg 34-26 with every endgame
// conditional leaning the off arm — the search prices what those stages
// asserted. The stage code stays: `true` reproduces the fix35 behaviour.
struct Gates {
    bool gko = false;               // gate_gko: the guaranteed-KO shortcut (stage 2); OFF
                                    // since fix36 (ledger 30-30, combined 34-26)
    bool priorityFinisher = true;   // gate_priority_finisher: stage 3
    bool finishRule = false;        // gate_finish_rule: opp < 15% and a finisher exists ->
                                    // only damaging move rows reach the search; OFF since
                                    // fix36 (ledger 27-33, combined 34-26)
    bool finishDiscipline = false;  // gate_finish_discipline: opp < 15% and safe -> every
                                    // switch row vetoed at the root; OFF since fix36
                                    // (ledger 27-33, combined 34-26)
    bool rootSwitchVeto = true;     // gate_root_switch_veto: die-on-arrival bench mons never
                                    // get a switch row (incl. the survival-margin hold)
    bool scoredSack = true;         // gate_scored_sack: the all-doomed scored-sack branch
                                    // (choose()'s root mirror and pickSwitch())
    bool antiChurn = true;          // gate_anti_churn: a repeat switch needs a clear
                                    // calibrated edge over the best move row (ledger:
                                    // off 31-29 but churn games lost more — KEPT)
    bool teraRewrite = true;        // gate_tera_rewrite: teraDiscipline / sweep denial may
                                    // add or strip the tera the search chose
    bool withdrawBlock = true;      // gate_withdraw_block: never withdraw the only answer to
                                    // a live win-condition
    // gate_belief (Step 7, default FALSE = shipped): sampled worlds draw
    // each revealed mon's (role, item, ability) from the live OpponentBelief
    // (reveals, hazards, damage bands, turn order) instead of uniformly over
    // the compatible roles, and the root's item / ability pins (pessimistic
    // item, single-candidate pin, the Scarf read) come from the belief's
    // support and marginals. Off = every world and pin exactly as before.
    bool belief = false;
    // --- Step 7 search features: default FALSE = the shipped search. ---
    bool treeReplacement = false;  // gate_tree_replacement: a faint's replacement and a
                                   // pivot's target are tree decisions (MCTS forced-choice
                                   // nodes, solver max/min enumeration), not the sim's
                                   // greedy pick
    bool sharedTree = false;       // gate_shared_tree: ONE information-set MCTS tree over
                                   // the K sampled worlds (canonical action keys, RM+ once
                                   // on the pooled root table) instead of K trees
    bool sharedInformed = false;   // gate_shared_informed: the shared tree, with the
                                   // opponent's statistics kept per world (they know
                                   // their own team; we do not)
    bool jointRoot = false;        // gate_joint_root: one root mix solved against all
                                   // sampled worlds at once, not the average of each
                                   // world's own answer
    bool interiorRm = false;       // gate_interior_rm: regret matching at interior nodes
                                   // (shared or per-world tree) once a node's joint table
                                   // is populated; UCB1 / PUCT before that
    // gate_solver_hidden (round 2, default FALSE = shipped): the stochastic
    // endgame solver also runs when an opponent slot is still UNREVEALED,
    // provided the position is endgame-small once the hidden slot(s) are
    // counted (ours <= 2 living, theirs revealed + hidden <= 2). Each
    // sampled world already materializes the hidden slot as a concrete
    // phantom set, so the solver solves every world and the sheets are
    // aggregated exactly as the revealed-only sweep's. The chance-free
    // solver stays hidden-free: its exact 0/1 claims must not rest on a
    // sampled phantom. Off = both solvers require hiddenCount == 0.
    bool solverHidden = false;
    // --- Search first (2026-12; docs/gates.md has the match results). The ones
    // that won their matches default TRUE; handRules() below is the old set. ---
    bool leanEval = true;       // gate_lean_eval: leaves score material, status, hazards and
                                // boosts only; the sweep census, no-progress, setup-race,
                                // free-setup, denial and first-tera terms are skipped
    bool oppTera = false;       // gate_opp_tera: the opponent may terastallize any mon in
                                // EVERY sampled world, not only the active in world 0
    bool uniformPrior = false;  // gate_uniform_prior: opponent nodes select by UCB1 like ours,
                                // without the imitation prior
    // gate_trust_search: the move the search likes is the move played. Drops the
    // hand-written overrides around it: the no-progress / lethal-recoil /
    // repeated-Protect move vetoes, the switch vetoes and sacks, anti-churn,
    // withdraw block, the tera rewrite, the priority finisher and the in-tree
    // heal / boost vetoes. Clicks that provably fail stay filtered.
    bool trustSearch = true;
    bool ourPuct = true;    // gate_our_puct: our side selects by PUCT with a flat prior, so
                            // both sides explore alike (UCB1 for us and PUCT for them prices
                            // our wider exploration into every value as pessimism)
    bool learnedEval = true;   // gate_learned_eval: leaves use the score fitted to finished
                               // self-play games (learned_eval.h); pair with root_centre 0
    double rootCentre = 1.0;   // gate_root_centre: 1 scores leaves relative to the current
                               // position, 0 as the win chance of the position reached
    bool rootExplore = false;  // gate_root_explore: one root visit in four tours our rows in
                               // turn, so the early leader cannot starve the others
    bool sleepOdds = false;    // gate_sleep_odds: after a first lost turn an inflicted sleep
                               // may end on any click (rolled per visit) instead of counting
                               // down a fixed one more turn
    bool teraDear = false;  // gate_tera_dear: spending tera costs 75 eval points, not 25
    bool firmPick = true;   // gate_firm_pick: the root mix only draws among moves holding at
                            // least a 0.30 share (0.10 otherwise)
    bool visitPick = false;  // gate_visit_pick: the root plays by visit share (a draw among rows
                             // within 75% of the best) instead of the regret-matching mix
    bool searchReplacement = true;   // gate_search_replacement: OUR forced switches (a faint,
                                     // our pivot move) are decided by the MCTS, not pickSwitch's
                                     // hand-written score

    // gate_solver_depth: 0 = the endgame solver answers only when it finishes
    // all 24 turns inside its node cap; N > 0 = it deepens step by step for its
    // whole time share and answers from N finished turns on; -1 = no solver.
    int solverDepth = 0;
    // gate_net_eval: file of a value network that scores positions ("" = the
    // fitted linear score).
    std::shared_ptr<const search::ValueNet> net;
    bool planEval = false;   // gate_plan_eval: the learned score also reads who beats whom
                             // across both whole teams
    double puct = 1.25;      // gate_puct: how hard both sides explore
    double fpu = -1.0;       // gate_fpu: < 0 = try every move once first; else an untried move
                             // counts as the node's average minus this
    double ourPrior = 0;     // gate_our_prior: share of the human-move model in where OUR side
                             // looks first (0 = every move alike)
    double theirPrior = 0;   // gate_their_prior: the same share for the opponent (0 = 0.35,
                             // then 0.50 once 15 of their choices are known)
    double leafScale = 1.0;  // gate_leaf_scale: how steeply a score turns into a win chance

    // The bot before 2026-12-22: the hand-weighted evaluator and the rules
    // around the search, which the defaults above now leave to the search.
    static Gates handRules() {
        Gates g;
        g.leanEval = g.learnedEval = g.ourPuct = false;
        g.trustSearch = g.firmPick = g.searchReplacement = false;
        return g;
    }
};

}  // namespace bot
