#pragma once

#include <cstddef>
#include <deque>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/opponent_model.h"
#include "battle/request.h"
#include "bot/agent/gates.h"
#include "bot/search/search.h"
#include "data/dex.h"

namespace bot {

// The decision agent: the per-turn pipeline CLAUDE.md documents (forced
// situations -> guaranteed-KO shortcut -> priority finisher -> sack logic
// -> stochastic endgame solver -> chance-free solver -> MCTS over sampled
// opponent worlds -> emission discipline), built on the randbats strategy
// research (poke-env SimpleHeuristicsPlayer gates, poke-engine evaluator
// weights, foul-play's set inference, Smogon randbats guides).
//
// Forced switches (pickSwitch) score candidates by the KO race: incoming
// threat over their still-possible sets, items and abilities, entry hazards,
// chip, speed, revenge capability and denial utility.
// Everything that configures a SmartAgent (config.json keys in brackets).
struct SmartAgentOptions {
    int searchDepth = 2;      // [search_depth] maximin plies ("smart" agent)
    bool useMcts = false;     // [agent == "mcts"] MCTS over sampled worlds
    int searchTimeMs = 2500;  // [search_time_ms] wall clock per decision
    int sampleWorlds = 4;     // [sample_worlds]
    // [search_iterations] > 0: every MCTS world runs exactly this many
    // iterations and the endgame solvers get no wall clock (node budget
    // only) — the decision becomes a pure function of the position and the
    // seed. Golden replays and the serial-vs-parallel identity test.
    int searchIterations = 0;
    // [search_threads] threads the K sampled worlds (MCTS and the endgame
    // solvers) run on; 0 = the machine's logical CPUs. Each world keeps its
    // own per-world budget, so wall clock drops with the thread count;
    // results are aggregated in world order, so the root table is
    // bit-identical to a serial run under the same seed.
    int searchThreads = 0;
    // [gate_*] the heuristic stages' on/off switches (gates.h).
    Gates gates;
    // [seed] 0 = seed from random_device; otherwise the agent's generator
    // starts here. World sampling, the per-world search seeds and the root
    // band picks all draw from it, so a seeded agent is reproducible.
    unsigned seed = 0;
};

class SmartAgent {
public:
    SmartAgent(const data::Dex& dex, const SmartAgentOptions& opts);
    // Test convenience: useMcts = MCTS over sampled opponent worlds (the
    // production engine); otherwise depth-limited maximin.
    SmartAgent(const data::Dex& dex, int searchDepth, bool useMcts = false, int searchTimeMs = 2500,
               int sampleWorlds = 4);

    // Reseed the agent's RNG: world sampling, the per-world MCTS seeds, the
    // maximin root band and the MCTS mix pick all draw from it, so the next
    // decision is reproducible (with searchIterations > 0, exactly so).
    void seed(unsigned value) { rng_.seed(value); }

    // Same contract as the other agents: "/choose" payload, "" for wait.
    std::string choose(const battle::Request& req, const battle::BattleState& state);

    // One-line rationale for the most recent choice (for decision logging).
    const std::string& lastDecision() const { return lastDecision_; }
    // The search's root value and its delta vs the root eval for the most
    // recent choice (0 when a shortcut answered before the search ran).
    // Deltas are the calibrated quantity — maximin's worst-casing gives
    // absolute values a pessimistic offset.
    double lastSearchValue() const { return lastSearchValue_; }
    double lastSearchDelta() const { return lastSearchDelta_; }
    // Tera instrumentation for the decision log: whether any path proposed
    // spending tera this turn, and which clause decided the spend/suppression
    // (gate / status / alreadyKO / convertsKO / flipsDefense / breaks2HKO /
    // noBenefit). Empty when tera never came up.
    bool lastTeraProposed() const { return lastTeraProposed_; }
    const std::string& lastTeraClause() const { return lastTeraClause_; }
    // Threat numbers behind the most recent SWITCH decision (typical/max
    // incoming % into the chosen switch-in); -1 when the choice wasn't a
    // switch.
    double lastThreatTypical() const { return lastThreatTypical_; }
    double lastThreatMax() const { return lastThreatMax_; }
    // Calibrated P(win) at the most recent decision's context (win_prob.h,
    // v = the search's best value, or 0 when a shortcut answered before the
    // search ran); -1 when no battle context was available (wait/preview).
    double lastPWin() const { return lastPWin_; }
    // MCTS root: the regret-matching mix picked a non-visit-best row (the
    // "search mix" decision tag; audited at 5-15% of decisions).
    bool lastMixedPick() const { return lastMixedPick_; }

    // The search-root import (public for tests): live observations turned
    // into search-side state — our full team with the active's usable moves
    // (every non-disabled request move here; choose() passes its filtered
    // list), their revealed mons with predicted sets, pessimistic items and
    // Choice locks, the hidden count, and the live opponent profile. The
    // agent's root switch vetoes are NOT part of it (choose() applies them
    // on top). Parts of the import are invisible from the outside otherwise
    // — the base typing a live Protean retype reverts to on switch-out, for
    // one.
    // `ctx`, when given, receives the root's RootContext: their union threat
    // flags (switch vetoes stay cleared — choose() sets those).
    search::SimState buildRootSim(const battle::Request& req, const battle::BattleState& state,
                                  search::RootContext* ctx = nullptr) const;

    // One sampled opponent world from the root sim (public for tests):
    // concrete item/ability/moveset draws for revealed mons, their pending
    // tera in at most one world (w==0), a Zoroark-Illusion world (w==1), and
    // a phantom bench filling every hidden slot. The returned world's
    // hiddenCount is 0: the flat kHidden placeholder is never consulted in
    // sampled worlds — root and leaf evals price the same material.
    // `ctx`, when given, starts as the root's context and becomes the
    // world's: the Zoroark world's active and the phantom bench get their
    // union flags from their sampled moves.
    search::SimState sampleWorld(const search::SimState& sim, const battle::BattleState& state,
                                 int worldIndex, search::RootContext* ctx = nullptr);

    // Tera spend gate on a search-chosen tera (public for tests): block only
    // when the calibrated P(win) at the current context (win_prob.h, v = the
    // search's best value) says the game is nearly lost (< 0.10), or before
    // ANY opponent mon has been revealed; never for our last mon. Replaces
    // the raw-delta gate (delta < -60), which was an uncalibrated proxy for
    // the same "don't burn the resource in a lost game" intent.
    static bool teraGateBlocks(double pwin, size_t opponentsRevealed, bool lastMon) {
        return !lastMon && (pwin < 0.10 || opponentsRevealed < 1);
    }

    // The server's `maybeTrapped` hint, as far as it can mean anything to us
    // (public for tests; S15): it is never a switch veto — the switch is
    // tried and a refusal re-requests with trapped:true — and it is ignored
    // outright for a Ghost-type active, which Shadow Tag / Arena Trap /
    // Magnet Pull cannot hold (the server hints Ghosts too because it hides
    // the trapper's ability). Only the decision log reads it today.
    static bool maybeTrappedApplies(const battle::Request& req, const data::Dex& dex) {
        if (!req.maybeTrapped) return false;
        for (const auto& slot : req.team) {
            if (!slot.active) continue;
            if (slot.terastallized) return slot.teraType != "Ghost";  // tera typing rules
            const data::Species* s = dex.species(slot.speciesName());
            if (!s) return true;
            for (const auto& t : s->types) {
                if (t == "Ghost") return false;
            }
            return true;
        }
        return true;
    }

    // Endgame sheet row pick (public for tests): `rows` is the per-action
    // worst-case value summed across the solved worlds, in aggregation-map
    // order. Highest sum wins; TIES are broken by the heuristic eval of the
    // position the row leads to, never by that map order — its keys are
    // "m<move>" / "s<index>" and "m" sorts first, so on an all-equal sheet
    // (an all-0.0 one especially) a move silently always beat a switch.
    // `onlyMoves` restricts the pick to non-switch rows (the anti-churn
    // tiebreak's best-move row). Returns -1 when nothing qualifies.
    static int pickEndgameRow(const std::vector<std::pair<search::Action, double>>& rows,
                              const search::SimState& sim, const data::Dex& dex, bool onlyMoves,
                              const search::RootContext& ctx = search::kNoRoot);

    // Revenge-kill capability of `slot` vs the opponent's active: +60 when it
    // outspeeds and its best expected attack covers their current HP, +45 when
    // a priority damaging move does, +35 (bulk revenge) when it survives the
    // typical incoming hit with >5% margin after hazards AND its best attack
    // still covers their HP. ADDED to the normal switch score (chip + speed),
    // never replacing it. Public for tests.
    int revengeBonus(const battle::TeamSlot& slot, const battle::ObservedPokemon& opp,
                     const battle::BattleState& state) const;
    // Agent-side mirror of the evaluator's sweep census: OHKO fees each living
    // teammate's full stake (30 + HP), a 2HKO 45% of it; boosts scale the
    // total (0.45 floor, +0.15 per offensive stage, capped 1.0) and a
    // survivability gate scales it by the threat's own HP (HP/60, floor 0.15).
    // No cap and no soft-saturation — sweeps are charged against real
    // material. The single definition of "sweeper" for the all-doomed scored-
    // sack branches (> 80 fires them). Public for tests.
    // extraOffStages projects the threat N offensive stages up (the averted-
    // census pricing for denial/utility switch-ins reuses this). Also widened
    // for stall win-cons: when the opponent's expected recovery/turn covers
    // our best attack from ANY living mon, 0.45x the living team stake is
    // added (a Cosmic Power Deoxys registered zero census in a 6-0).
    double sweepPenalty(const battle::ObservedPokemon& opp,
                        const std::vector<battle::TeamSlot>& team, const battle::BattleState& state,
                        int extraOffStages = 0) const;

    // Defensive tera check over the opponent's possible-move UNION (public for
    // tests): some union move is super-effective into `ourTypes` and
    // neutral-or-resisted into `teraType`. The old revealed-moves-only version
    // was satisfiable on 9% of turns vs 39% for the union.
    bool teraFlipsDefenseFor(const battle::ObservedPokemon& opp,
                             const std::vector<std::string>& ourTypes,
                             const std::string& teraType) const;

    // Tera sweep-denial (public for tests): the opponent's ACTIVE carries >=2
    // offensive boost stages AND the sweep census says it beats (2HKOs on
    // typical damage) at least 2 of our remaining mons. A defensive tera
    // spend is then allowed INDEPENDENT of the damage/2HKO clauses and the
    // P(win) gate — 3 of 4 audited games against a 4+-kill sweeper ended
    // with our tera unspent. Logged as clause "sweepDenial".
    bool teraSweepDenial(const battle::ObservedPokemon& opp, const battle::Request& req,
                         const battle::BattleState& state) const;

    // The tera discipline clause chain, unified for the search path and the
    // fallback path (public for tests): decides whether a proposed tera is
    // actually spent and records lastTeraClause_. `dmg`/`teraDmg` are the
    // chosen move's damage without/with tera; `gateBlocked` is
    // teraGateBlocks(...) at the current context (false on the fallback
    // path, which has no gate). Precedence: alreadyKO (never burn tera on a
    // move that KOs without it) > sweepDenial (which bypasses the gate, the
    // status-move suppression, and the benefit thresholds) > gate > status >
    // convertsKO/flipsDefense/breaks2HKO > noBenefit.
    bool teraDiscipline(const data::MoveData& md, const battle::calc::DamageEstimate& dmg,
                        const battle::calc::DamageEstimate& teraDmg, int oppHp, bool flipsDefense,
                        bool breaks2HKO, bool sweepDenial, bool gateBlocked);

    // Breakability gate for the sack branches (public for tests): best
    // expected chip per turn from ANY living mon vs `opp` minus its per-turn
    // recovery (50 for a union SUSTAINED recovery move incl. Wish — and incl.
    // drain moves once the threat carries >=2 offensive stages — +25 Pain
    // Split proxy, +6 Leftovers-class item) is <= 0, OR the OBSERVED trigger
    // fires: their active's HP has not net-decreased over our last 3
    // attacking turns (covers Poison Heal / drain / Regenerator loops the
    // moveset enumeration can't see — it caught 1 of 12 audited stall
    // loops). The threat is an unbreakable wall: every sack into it is pure
    // donation. pickSwitch() holds outright with the best survival-margin
    // candidate; choose()'s all-doomed branch skips the scored sack, vetoes
    // all but the best-surviving row(s), and keeps those vetoes through the
    // no-progress veto-clear.
    bool unbreakableWall(const battle::ObservedPokemon& opp, const battle::Request& req,
                         const battle::BattleState& state) const;

private:
    struct MoveEval {
        size_t index = 0;
        const battle::MoveOption* option = nullptr;
        const data::MoveData* data = nullptr;
        battle::calc::DamageEstimate damage;  // worst case over their possible abilities/items
    };

    // Damage the opponent's active can do to `target` this turn.
    struct Threat {
        double maxPercent = 0;       // worst case over possible sets/items/abilities
        double expectedPercent = 0;  // expected roll of that worst-case config
        // Blend for the die-on-arrival vetoes: 0.35*typical + 0.65*max. The
        // pure unrevealed-move discount priced OHKOs-on-arrival at ~25%
        // weight; the max-leaning blend prices the tail risk closer to its
        // real cost.
        double vetoPercent = 0;
        // Probability-weighted expected damage over the possible-move union:
        // revealed moves count in full, unrevealed union moves are discounted
        // by the chance they're actually in the 4-move set. This is the
        // "will it die on arrival" number — worst-casing over the whole union
        // marked EVERY candidate doomed vs boosted opponents, which used to
        // disable the switch veto entirely.
        double typicalPercent = 0;
    };

    battle::calc::Combatant ourCombatant(const battle::TeamSlot& slot,
                                         const battle::BattleState& state, bool active) const;
    battle::calc::Combatant opponentCombatant(const battle::ObservedPokemon& mon,
                                              const battle::BattleState& state,
                                              const battle::PredictedSet& predicted) const;
    // targetSwitchingIn: the hit lands on a switch-in (Stakeout doubles it).
    Threat opponentThreat(const battle::ObservedPokemon& opp, const battle::TeamSlot& target,
                          const battle::BattleState& state, bool targetSwitchingIn = false) const;
    // Our damage with `move`, pessimistic over the defender's possible abilities/items.
    battle::calc::DamageEstimate ourDamage(const battle::calc::Combatant& attacker,
                                           const battle::ObservedPokemon& opp,
                                           const battle::BattleState& state,
                                           const data::MoveData& move) const;
    // Expected % (of target max HP) of the best accuracy-weighted attack from
    // `slot`. With `req`, the ACTIVE slot only counts moves the request lets
    // it click (disabled / Encored-out / PP-less moves are no answer).
    double bestAttackFrom(const battle::TeamSlot& slot, const battle::ObservedPokemon& opp,
                          const battle::BattleState& state,
                          const battle::Request* req = nullptr) const;
    double hazardEntryCost(const battle::TeamSlot& slot, const battle::BattleState& state) const;
    search::SimState buildRootSim(const battle::Request& req, const battle::BattleState& state,
                                  const std::vector<std::string>& activeMoves,
                                  search::RootContext* ctx) const;
    // predictSet, computed once per opponent mon per decision (the cache is
    // cleared at every choose()/pickSwitch entry and validated on the mon's
    // reveals): the union/roles feed every threat helper, the root import
    // and every sampled world.
    const battle::PredictedSet& predictFor(const battle::ObservedPokemon& mon) const;
    std::string pickSwitch(const battle::Request& req, const battle::BattleState& state);
    // Calibrated P(win) (win_prob.h) at the CURRENT decision context — alive
    // counts (opponent side includes hidden slots), both actives' HP %, turn,
    // hidden count, hazard scores — with search value v.
    double contextPWin(const battle::Request& req, const battle::BattleState& state,
                       double v) const;
    // The logistic calibration, kept for counterfactual DELTAS (sack/churn
    // gates compare P(v) vs P(v - pen); the value-head net barely responds
    // to a pure v-shift, which silently disarmed those gates).
    double contextPWinLogistic(const battle::Request& req, const battle::BattleState& state,
                               double v) const;
    // Census-implied P(win) cost of the opponent's active sweeping:
    // P(v) - P(v - sweepPenalty) at the current context. > 0.08 replaces the
    // old raw sweepPenalty > 80 trigger for the sack/withdraw branches.
    bool sweepCostsPWin(const battle::ObservedPokemon& opp, const battle::Request& req,
                        const battle::BattleState& state, double v) const;
    const data::Dex& dex_;
    std::mt19937 rng_;
    int searchDepth_;
    bool useMcts_;
    int searchTimeMs_;
    int sampleWorlds_;
    int searchIterations_;  // > 0: fixed iterations per world, no clocks
    int searchThreads_;     // 0 = hardware concurrency
    Gates gates_;
    int turnsSinceSwitch_ = 99;
    std::string lastDecision_;
    double lastSearchValue_ = 0;
    double lastSearchDelta_ = 0;
    bool lastTeraProposed_ = false;
    bool lastMixedPick_ = false;  // MCTS root: mix picked a non-visit-best row (audit)
    std::string lastTeraClause_;
    double lastThreatTypical_ = -1;
    double lastThreatMax_ = -1;
    double lastPWin_ = -1;
    struct PredictCacheEntry {
        const battle::ObservedPokemon* key;
        battle::ObservedPokemon reveals;
        battle::PredictedSet set;
    };
    mutable std::vector<PredictCacheEntry> predictCache_;
    // No-progress detector: the last few decisions' {our last move, opp HP,
    // our HP, opp positive boost stages, opp species}. When the last 3+ turns
    // repeated the same move while opp HP didn't fall and EITHER ours did OR
    // (same opp mon) their boosts rose / their HP rose — a "we chip, they
    // Roost it all back" loop is invisible to the ourHp-only test (Magnezone
    // clicked the same move 13 turns while a Dunsparce Coiled to +6) — that
    // move row is dropped and the switch vetoes (anti-churn, sub-15% finish
    // discipline) are skipped for a turn.
    struct TurnRecord {
        std::string move;
        int oppHp = 0;
        int ourHp = 0;
        int oppBoosts = 0;       // sum of their active's POSITIVE stat stages
        std::string oppSpecies;  // their active's species id at decision time
    };
    std::deque<TurnRecord> recentTurns_;
    // Once-per-stay moves (No Retreat class) our active has already used this
    // stay, tracked from ourLastMove(); cleared on every fresh switch-in.
    std::set<std::string> usedOnceThisStay_;
    // Failed-move evidence (|-fail|/|-immune| on our own clicks, observed via
    // BattleState::ourLastMoveFailed): one fail is instant no-progress
    // evidence; the SECOND permanently drops the row for this battle. Keyed
    // by move id — except Sucker Punch, keyed "suckerpunch|<species>": its
    // fails are conditional on the target, so a new target starts clean.
    std::map<std::string, int> moveFailCounts_;
    int lastFailCountedTurn_ = -1;  // one count per battle turn
    // Sack memory: bench feeds already made against each enemy mon (species
    // id). After ONE sack vs the same mon, the next candidate must earn the
    // feed (chip >= 15% or outspeed-and-threaten) or the best revenge
    // candidate goes instead — 4 consecutive sacks fed 4 mons to one
    // Salazzle in the audit (30/34 sack firings were in losses). After TWO
    // sacks vs the same mon, the scored-sack branch is disabled outright for
    // the rest of the battle (both pickSwitch and choose's root-veto mirror)
    // and the hold/survival-margin logic takes over — the earn bar alone
    // still fed 3-4 mons to one sweeper (S25 seq242, S26 g71).
    std::map<std::string, int> sacksAgainst_;
};

}  // namespace bot
