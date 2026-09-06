#pragma once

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
};

}  // namespace bot
