#pragma once

#include <random>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "data/dex.h"

namespace bot::search {

// Phaze moves: drag the defender out (Roar/Whirlwind as pure status,
// Dragon Tail/Circle Throw after their damage). Shared by the sim's
// applyMove, the useless-move filter, and the agent's utility pricing.
inline bool isPhazeMove(const std::string& id) {
    return id == "roar" || id == "whirlwind" || id == "dragontail" ||
           id == "circlethrow";
}

// Once-per-switch-in moves: they FAIL on a repeat click during the same stay
// (audit: No Retreat clicked 4x, 3 -fails, at v=+174).
inline bool isOncePerStayMove(const std::string& id) {
    return id == "noretreat" || id == "bellydrum" || id == "filletaway" ||
           id == "clangoroussoul";
}

// True self-recovery moves whose heal lands the SAME turn as the click, for
// OPPONENT recovery modeling (the gKO heal-through guard's allowlist,
// hoisted). NOTE: md->heals (flags.heal) also covers drain moves (Drain
// Punch, Giga Drain, ...) and sacrifice heals, which are NOT per-turn
// recovery — never infer opponent recovery from md->heals. Pain Split is in
// the list; callers price it at a 25-point proxy and the true heals at 50.
inline bool isImmediateRecoveryId(const std::string& id) {
    return id == "recover" || id == "roost" || id == "moonlight" ||
           id == "morningsun" || id == "slackoff" || id == "softboiled" ||
           id == "synthesis" || id == "shoreup" || id == "milkdrink" ||
           id == "healorder" || id == "lifedew" || id == "junglehealing" ||
           id == "lunarblessing" || id == "rest" || id == "painsplit" ||
           id == "strengthsap";
}

// Sustained recovery: immediate plus Wish, whose heal lands the turn AFTER
// the click — too slow to beat a KO this turn (the gKO guard must use the
// immediate list), but exactly Roost-pace per turn for everything that
// prices attrition: unbreakableWall, the race term, the no-progress/stall
// recovery bars, and the healThreat union flags (11 randbats species carry
// Wish — Alomomola/Umbreon/Jirachi/Sylveon-class walls priced at Leftovers
// pace when only the immediate list was consulted).
inline bool isSustainedRecoveryId(const std::string& id) {
    return id == "wish" || isImmediateRecoveryId(id);
}

// Drain moves become sustained recovery once their user is meaningfully
// boosted: at >=2 offensive stages a STAB drain hit heals Roost-class amounts
// every single turn while also dealing damage (audit: a +3 SpA Draining Kiss
// Eviolite Misdreavus swept 5 mons from pwin 0.90 because every recovery bar
// priced it at Leftovers pace). Below 2 stages drain stays what the allowlists
// say it is: damage, not recovery. offensiveStages = positive Atk + SpA stages.
inline bool isDrainSustainedRecovery(const data::MoveData* md, int offensiveStages) {
    return md != nullptr && md->drainFraction > 0 && offensiveStages >= 2;
}

// One Pokémon inside the simulated battle.
struct SimMon {
    battle::calc::Combatant c;       // stats/types/tera/status/hp/boosts/ability/item
    std::vector<std::string> moves;  // usable move ids (ours: real; theirs: predicted)
    std::string pendingTeraType;     // what this mon would tera into
    bool substitute = false;         // active-mon volatiles (poke-engine: +40/-30/-20)
    bool leechSeed = false;
    bool confused = false;
    int toxCounter = 0;              // badly-poisoned turns served: next tick is
                                     // 6.25% x (counter+1); reset on switch-out
    bool encored = false;            // locked into lastMove (Encore legality)
    std::string lastMove;            // last move id used (Encore targeting)
    // Body Press in the role-narrowed possible-move UNION, not just the
    // (sampled) concrete set: Def boosts stay scary in every MCTS world.
    bool bodyPressThreat = false;
    // A setup move in the possible-move UNION (same rationale): Rest's sleep
    // window stays vetoed even in sampled worlds that lack the setup move.
    bool setupThreat = false;
    // A recovery move in the possible-move UNION: the no-progress evaluator
    // term prices this mon's healing even in worlds that sampled it out.
    bool healThreat = false;
    // Pain Split in the possible-move UNION (no flags.heal, so healThreat
    // misses it): the race term prices it at a 25%/turn recovery proxy.
    bool painSplitThreat = false;
    // A phaze move (Roar class) in the possible-move UNION: boost stacking
    // stays vetoed even in sampled worlds that lack the phaze itself.
    bool phazeThreat = false;
    // Once-per-stay moves already used during the current stay (No Retreat /
    // Belly Drum / Fillet Away / Clangorous Soul fail on a repeat); cleared
    // when the mon switches out.
    std::vector<std::string> usedOnceMoves;
    // Protean/Libero already fired this stay: the type change is ONCE per
    // switch-in (gen 9), so later moves do NOT re-change the typing. Cleared
    // when the mon switches out.
    bool proteanUsed = false;
    // Typing this mon had before Protean/Libero retyped it, captured by the
    // retype itself (so no construction site has to fill it in and no dex
    // lookup is needed). applySwitch restores it: the retype ENDS when its
    // user leaves the field, and bench typing is live inside a search.
    // Empty whenever no retype is in force.
    std::vector<std::string> baseTypes;
    // Root-only hard veto set by the agent: this bench mon dies on arrival to
    // the opponent's possible-move union, so never generate the switch.
    bool rootSwitchVeto = false;
    bool fainted() const { return c.hpPercent <= 0; }
};

struct SimSide {
    std::vector<SimMon> mons;  // [active] is the one on the field
    size_t active = 0;
    battle::SideConditions cond;
    int hiddenCount = 0;       // opponent mons not yet revealed (count into the eval)
    bool teraAvailable = false;  // may still terastallize (generates tera actions)
    bool teraUsed = false;       // -75 eval once spent (poke-engine USED_TERA)
    // Delayed-move locks: re-clicking Future Sight / Doom Desire / Wish while
    // one is pending FAILS in the real game. Counters are turns until the
    // click becomes legal again (FS: 3, Wish: 2), decremented in endOfTurn;
    // uselessMove vetoes the re-click while > 0. Side-scoped: Future Sight
    // stays pending across the user switching out.
    int futureSightPending = 0;
    int wishPending = 0;
};

// Live behavior profile of THIS opponent, derived by the agent from
// BattleState::oppActionLog(): observed rates of voluntary switching, setup
// clicks and status clicks over their logged decisions. -1 = unknown (too few
// observations) — the policy prior applies no reweight then. Only consumed by
// opponentActionPriors' tendency reweight.
struct OpponentProfile {
    double pivotRate = -1;   // voluntary switches / decisions
    double setupRate = -1;   // selfBoostSum>0 moves / moves
    double statusRate = -1;  // Status-category non-setup moves / moves
    int decisions = 0;       // logged decisions backing the rates
    // CONDITIONAL pivot rate: voluntary switches among decisions made while
    // their active was type-threatened by ours (policy::speciesThreatens —
    // our pool holds a >=2x damaging move into their typing; HP ignored, the
    // log never recorded it). The context-free pivotRate let a stayer keep
    // its switch mass — we insured against pivots they never make (Mudsdale
    // vs a staying Magnezone clicked coverage into thin air all game).
    // -1 until >= 3 threatened decisions are logged.
    double threatPivotRate = -1;
    int threatDecisions = 0;  // threatened decisions backing threatPivotRate
};

struct SimState {
    SimSide us, them;
    std::string weather;
    std::string terrain;  // "psychicterrain", "" for none
    // Battle turn number: set from BattleState at the root, +1 per simulated
    // turn. Only consumed by the imitation policy prior's turn feature.
    int turn = 0;
    // Consecutive decision turns THEIR active has stayed in since it entered
    // the field (0 = it just arrived, or it switched last turn). Set at the
    // root from BattleState::oppActionLog(), reset to 0 whenever their active
    // changes during simulation. Only consumed by the policy prior's switch
    // reweight: P(they switch) varies 7x across this streak (S33, 8052
    // opponent decisions) and no net feature captures it.
    int themStayStreak = 0;
    // Their unrevealed-mon count AS OBSERVED AT THE ROOT, frozen: sampled
    // worlds materialize hidden mons (them.hiddenCount becomes 0), but the
    // leaf net was trained on root-observed rows where `hidden` measured
    // information, not phantoms. Copied unchanged through simulation.
    int rootHidden = 0;
    // Use the distilled leaf net (bot/leaf_eval.h) instead of raw evaluate()
    // for MCTS leaf values. Set from config at the root; copied through.
    bool leafNet = false;
    // Their live profile: set at the root when enough decisions are logged,
    // copied unchanged through sampling/simulation.
    OpponentProfile themProfile;
};

struct Action {
    enum Kind { Move, Switch } kind = Move;
    std::string moveId;   // Move
    size_t switchTo = 0;  // Switch: index into side.mons
    bool tera = false;    // Move only: terastallize while using it
};

// Static position evaluation, our-side minus their-side, using the
// poke-engine weights from the strategy research (docs/strategy.md).
double evaluate(const SimState& s, const data::Dex& dex);

// Sweep census of THEIR active vs OUR side (the same fee evaluate() charges).
// > ~80 marks a fragile position: the root randomization bands (maximin ±8,
// MCTS 0.75*bestWeight) collapse to best-only there — variance in fragile
// positions handed setup sweepers free turns.
double activeSweepCensus(const SimState& s, const data::Dex& dex);

// Simultaneous-turn resolution: switches first, then moves by priority/speed.
// Faints trigger a greedy replacement. With rng == nullptr, chance events are
// EV-smeared (expected damage roll x accuracy, fractional act chances) — the
// mode the deterministic maximin and every threat-sizing helper want. With an
// rng, chance events are SAMPLED (hit/miss, damage roll, full turn loss,
// confusion self-hit, Protect): the MCTS playout mode, where averaging over
// visits prices risk correctly. EV mode read an 80%-accurate lethal hit as a
// guaranteed sub-lethal one (~46% "expected") — the bot burn-stalled a last-mon
// endgame it was 80% to lose on the spot instead of racing.
SimState simulateTurn(const SimState& s, const Action& ours, const Action& theirs,
                      const data::Dex& dex, std::mt19937* rng = nullptr);

// One click's PRE-DECIDED dice, for the stochastic 1v1 endgame solver: the
// solver enumerates act-chance, accuracy and KO-straddle branches itself with
// exact probabilities, so the turn must execute a chosen branch instead of
// smearing (EV mode) or rolling (sampled mode).
struct ForcedClick {
    bool acts = true;        // false: the click does not happen at all
                             // (full-para / sleep / freeze / miss branch)
    int damagePercent = -1;  // >= 0: a damaging move deals exactly this much
                             // (the solver passes the branch's conditional
                             // damage; -1 keeps the EV path)
    bool blocked = false;    // the defender's Protect intercepted this click:
                             // it resolves as an attempt (lastMove set) with
                             // no damage and no effects
};

// simulateTurn with both clicks' dice pre-decided. Chance dimensions the
// solver does NOT enumerate (secondaries, confusion self-hits) stay
// EV-smeared; Protect success IS enumerated via ForcedClick::blocked.
// themFirstOnTie flips the deterministic speed-tie order so the solver can
// branch the tie itself.
SimState simulateTurnForced(const SimState& s, const Action& ours, const Action& theirs,
                            const ForcedClick& oursF, const ForcedClick& theirsF,
                            const data::Dex& dex, bool themFirstOnTie = false);

// The part of a turn that resolves BEFORE any move does: both sides' switches
// (entry hazards, ability/item entry effects, the volatile/boost reset) and
// both terastallizations. simulateTurn opens with exactly this. Exposed
// because the endgame solver's chance-free gate must judge a click against the
// state the move will actually resolve INTO — a hit read at the target's
// pre-turn 100% HP can straddle the KO boundary at its real post-hazard 75%,
// and a tera retypes the target before the damage is dealt.
SimState applyTurnPrelude(const SimState& s, const Action& ours, const Action& theirs,
                          const data::Dex& dex);

// Depth-limited maximin: our action maximizing the worst case over their
// actions, recursing `depth` simulated turns. Prunes to the top candidate
// actions per side beyond depth 1. Returns the best action and its value.
struct SearchResult {
    Action action;
    double value = 0;
    // Best NON-SWITCH root row: the agent's anti-churn tiebreak compares the
    // chosen switch against this and falls back to it when the switch is
    // blocked (playing the raw max-damage move instead cost games).
    Action bestMove;
    double bestMoveValue = 0;
    bool hasBestMove = false;
};
SearchResult bestAction(const SimState& s, const data::Dex& dex, int depth);

// Shared with the MCTS engine (bot/mcts.cpp).
std::vector<Action> legalActionsFor(const SimSide& side, bool allowSwitch,
                                    const data::Dex& dex);
void filterUselessMoves(std::vector<Action>& actions, const SimState& s, bool ours,
                        const data::Dex& dex);

}  // namespace bot::search
