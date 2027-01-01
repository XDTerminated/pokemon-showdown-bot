#pragma once

#include <algorithm>
#include <random>
#include <string>
#include <type_traits>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "data/dex.h"

namespace bot::search {

// Phaze moves: drag the defender out (Roar/Whirlwind as pure status,
// Dragon Tail/Circle Throw after their damage). Shared by the sim's
// applyMove, the useless-move filter, and the agent's utility pricing.
inline bool isPhazeMove(data::MoveId id) {
    return id == "roar" || id == "whirlwind" || id == "dragontail" || id == "circlethrow";
}

// Once-per-switch-in moves: they FAIL on a repeat click during the same stay
// (audit: No Retreat clicked 4x, 3 -fails, at v=+174). Belly Drum / Fillet
// Away / Clangorous Soul are NOT in this class: they fail on HP (<= 50% /
// <= 50% / <= 33%) or maxed stages, which uselessMove checks directly.
inline bool isOncePerStayMove(data::MoveId id) {
    return id == "noretreat";
}

// Protect-class moves: one shared stall counter (1, 1/3, 1/9 ... on
// consecutive successes) and the same block.
inline bool isProtectMove(data::MoveId id) {
    return id == "protect" || id == "detect" || id == "spikyshield" || id == "banefulbunker" ||
           id == "silktrap" || id == "burningbulwark" || id == "kingsshield" || id == "obstruct";
}

// Pivot moves: the user switches out after the move resolves. Baton Pass
// carries boosts + Substitute, Shed Tail a fresh Substitute; the rest carry
// nothing. Chilly Reception also sets snow.
inline bool isPivotMove(data::MoveId id) {
    return id == "uturn" || id == "voltswitch" || id == "flipturn" || id == "partingshot" ||
           id == "teleport" || id == "batonpass" || id == "shedtail" || id == "chillyreception";
}

inline bool isChoiceItem(data::ItemId item) {
    return item == "choiceband" || item == "choicespecs" || item == "choicescarf";
}

// The generator's SETUP list (data/random-battles/gen9/sets): what a "Setup"
// role is guaranteed to carry, and the one definition of "setup move" every
// setup-threat flag, profile rate and prior class shares. NOT md->selfBoostSum
// > 0: since the dex folds guaranteed self-boost secondaries into that sum,
// Rapid Spin (+1 Spe) would otherwise read as setup.
// Aligned to the generator's SETUP constant verbatim (Step 3: meteorbeam /
// geomancy / amnesia / filletaway were never in it; meditate is).
inline bool isSetupMoveId(data::MoveId id) {
    return id == "acidarmor" || id == "agility" || id == "autotomize" || id == "bellydrum" ||
           id == "bulkup" || id == "calmmind" || id == "clangoroussoul" || id == "coil" ||
           id == "cosmicpower" || id == "curse" || id == "dragondance" || id == "flamecharge" ||
           id == "growth" || id == "honeclaws" || id == "howl" || id == "irondefense" ||
           id == "meditate" || id == "nastyplot" || id == "noretreat" || id == "poweruppunch" ||
           id == "quiverdance" || id == "rockpolish" || id == "shellsmash" || id == "shelter" ||
           id == "shiftgear" || id == "swordsdance" || id == "tailglow" || id == "takeheart" ||
           id == "tidyup" || id == "trailblaze" || id == "workup" || id == "victorydance";
}

// The generator's RECOVERY list: what a "Bulky" role is guaranteed to carry
// (Rest, Wish and Pain Split are NOT in it).
inline bool isGeneratorRecoveryId(data::MoveId id) {
    return id == "healorder" || id == "milkdrink" || id == "moonlight" || id == "morningsun" ||
           id == "recover" || id == "roost" || id == "shoreup" || id == "slackoff" ||
           id == "softboiled" || id == "strengthsap" || id == "synthesis";
}

// Setup-denial tools: what the evaluator's denial bonus and the agent's
// utility switch-in pricing both count as an answer to a boosting threat.
inline bool isDenialMoveId(data::MoveId id) {
    return id == "taunt" || id == "encore" || id == "haze" || id == "clearsmog" || id == "spore" ||
           isPhazeMove(id);
}

// True self-recovery moves whose heal lands the SAME turn as the click, for
// OPPONENT recovery modeling (the gKO heal-through guard's allowlist,
// hoisted). NOTE: md->heals (flags.heal) also covers drain moves (Drain
// Punch, Giga Drain, ...) and sacrifice heals, which are NOT per-turn
// recovery — never infer opponent recovery from md->heals. Pain Split is in
// the list; callers price it at a 25-point proxy and the true heals at 50.
inline bool isImmediateRecoveryId(data::MoveId id) {
    return id == "recover" || id == "roost" || id == "moonlight" || id == "morningsun" ||
           id == "slackoff" || id == "softboiled" || id == "synthesis" || id == "shoreup" ||
           id == "milkdrink" || id == "healorder" || id == "lifedew" || id == "junglehealing" ||
           id == "lunarblessing" || id == "rest" || id == "painsplit" || id == "strengthsap";
}

// Sustained recovery: immediate plus Wish, whose heal lands the turn AFTER
// the click — too slow to beat a KO this turn (the gKO guard must use the
// immediate list), but exactly Roost-pace per turn for everything that
// prices attrition: unbreakableWall, the race term, the no-progress/stall
// recovery bars, and the healThreat union flags (11 randbats species carry
// Wish — Alomomola/Umbreon/Jirachi/Sylveon-class walls priced at Leftovers
// pace when only the immediate list was consulted).
inline bool isSustainedRecoveryId(data::MoveId id) {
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
// SimMon::partialTrapBy of a mon that trapped itself (No Retreat).
inline constexpr int kTrappedSelf = -2;

struct SimMon {
    battle::calc::Combatant c;  // stats/types/tera/status/hp/boosts/ability/item
    data::MoveList moves;       // usable move ids (ours: real; theirs: predicted / root union)
    data::Type pendingTeraType = data::Type::None;  // what this mon would tera into
    bool substitute = false;  // active-mon volatiles (poke-engine: +40/-30/-20)
    bool leechSeed = false;
    bool confused = false;
    int toxCounter = 0;     // badly-poisoned turns served: next tick is
                            // 6.25% x (counter+1); reset on switch-out
    bool encored = false;   // locked into lastMove (Encore legality)
    data::MoveId lastMove;  // last move id used (Encore targeting)
    // Once-per-stay moves already used during the current stay (No Retreat /
    // Belly Drum / Fillet Away / Clangorous Soul fail on a repeat); cleared
    // when the mon switches out.
    data::MoveList4 usedOnceMoves;
    // Protean/Libero "already fired this stay" lives in c.proteanUsed (the
    // calc reads it for STAB); the sim sets it on the retype and clears it
    // when the mon switches out.
    // Typing this mon had before Protean/Libero retyped it, captured by the
    // retype itself (so no construction site has to fill it in and no dex
    // lookup is needed). applySwitch restores it: the retype ENDS when its
    // user leaves the field, and bench typing is live inside a search.
    // Empty whenever no retype is in force.
    data::TypeList baseTypes;
    // "trace" while c.ability is a traced copy; leaveField puts it back.
    data::AbilityId baseAbility;
    // Root-only: c.item is the root builder's damage-pessimism GUESS (Band /
    // Specs / Life Orb), not an observation. sampleWorld re-draws it from the
    // sampled role, so the guess never fixes every world's item (S1).
    bool itemPessimistic = false;
    // --- Turn-counted state (audit 2026-08-26). 0 = none / unknown. ---
    // Failing sleep attempts left: Rest sets 2, an inflicted sleep 1-3
    // (sampled) or 2 (EV/solver); the mon wakes when it reaches 0. A
    // root-observed sleep with no counter keeps the legacy 0.45 act chance
    // and wakes the moment it acts.
    int sleepTurns = 0;
    // Root-only: |cant|slp turns an inflicted sleep has served (-1 = not one,
    // or its length is known); sampleWorld draws the rest of it.
    int sleepServed = -1;
    int protectCount = 0;       // consecutive successful Protects (1/3^n next)
    data::MoveId choiceLock;    // move a Choice item has locked (cleared on switch)
    bool mustRecharge = false;  // Hyper Beam class: the next click is lost
    // The server's activeTurns: 0 on the turn it switched in, 1 on its first
    // turn to act (a lead or a replacement starts there).
    int turnsOnField = 0;
    int encoreTurns = 0;        // > 0: only lastMove is legal
    int tauntTurns = 0;         // > 0: status moves are illegal
    int confusedTurns = 0;      // > 0 with `confused`: ends at 0 (0 = unknown length)
    int yawnTurns = 0;          // Yawn: falls asleep when this reaches 0
    bool saltCure = false;      // 1/8 (1/4 Water/Steel) per turn until switch-out
    bool flinched = false;      // this turn's click is cancelled (set by a faster hit)
    // Roost strips Flying for the rest of the turn; the pre-Roost typing
    // comes back at end of turn.
    data::TypeList roostTypes;
    // Accumulated damage-roll slack from EV-smeared hits (half the roll span
    // per hit): the chance-free solver may only call a KO / survive exact
    // when the bounds clear the HP by this much.
    double hpUncertainty = 0;
    // Dauntless Shield / Intrepid Sword already fired: ONCE per battle (gen
    // 9), not per entry. Seeded at the root from the announced |-ability|.
    bool swordShieldFired = false;
    // Truant: the mon acted last turn, so this turn it loafs. Toggles every
    // turn on the field; a fresh switch-in acts first. Seeded at the root
    // from the parity of the turns already served.
    bool truantNext = false;
    // Slow Start: turns left of the halved Atk/Spe (5 from entry, ticking at
    // end of turn like Speed Boost); c.slowStartDone once it reaches 0.
    int slowStartTurns = 0;
    // OUR active's complete, still-clickable move list (S17). `moves` at the
    // root is the agent's filtered candidate list (useless-move vetoes, the
    // Choice lock, Encore); a switch-out-and-back-in restores this one in
    // leaveField, so the search can value "switch to reset the lock" and a
    // re-entering Fake Out user has its Fake Out. Empty = nothing to restore.
    data::MoveList4 fullMoves;
    // --- Step 3 (S2/M8): the Substitute's own HP pool, % of max HP. A fresh
    // sub has 25; every hit into it is CAPPED at what is left (the server
    // clips sub damage — nothing overflows to real HP) and breaks it at 0.
    // Only meaningful while `substitute` is true; a root-observed sub of
    // unknown health imports 25 (subHp()). ---
    int subHpLeft = 0;
    int subHp() const { return !substitute ? 0 : subHpLeft > 0 ? subHpLeft : 25; }
    // --- Step 3 volatiles (all on the encoreTurns template: > 0 = active,
    // ticked in endOfTurn, cleared by leaveField). ---
    // Heal Block (Psychic Noise: 2): heal-flagged moves are unselectable and
    // fail, and NO healing lands on this mon (server onTryHeal: drain,
    // Leftovers, Grassy Terrain, Wish, Leech Seed's drain, Ice Body ...).
    int healBlockTurns = 0;
    // Throat Chop (2): sound moves are unselectable and fail.
    int throatChopTurns = 0;
    // Outrage class: turns of forced repetition LEFT after this one (the
    // server locks 2-3 clicks total: 1-2 more after the first). While > 0
    // the only legal click is `lockedMove` and the mon cannot switch; when
    // the lock runs out the user is confused (fatigue) unless asleep.
    int lockedMoveTurns = 0;
    data::MoveId lockedMove;
    // Partial trapping (Fire Spin / Whirlpool / Infestation / Sand Tomb /
    // Magma Storm): residual 1/8 (Binding Band 1/6) for 5-6 turns and no
    // switching (Ghost-types and Shed Shell exempt) while the trapper
    // (`partialTrapBy`, the other side's mon index) stays on the field.
    int partialTrapTurns = 0;
    int partialTrapDivisor = 8;
    int partialTrapBy = -1;
    // Two-turn move in progress (Meteor Beam / Solar Beam / Skull Bash ...
    // without Power Herb): the next click is forced to be this move and
    // fires. Semi-invulnerable turns (Fly / Dig / Dive / Bounce / Phantom
    // Force) are NOT modeled as invulnerability — the user just spends the
    // turn.
    data::MoveId chargingMove;
    // --- S21: an Imposter transform is a STAY-scoped overwrite of stats /
    // types / moves / ability. entryEffects snapshots the originals here and
    // leaveField puts them back, so a re-entering Ditto copies whatever is
    // in front of it THEN (the old sim kept the first copy forever and the
    // copied ability then blocked every later transform). ---
    bool statsRaisedThisTurn = false;  // Alluring Voice confuses it
    bool transformed = false;
    battle::calc::Stats preTransformStats;
    data::TypeList preTransformTypes;
    data::MoveList4 preTransformMoves;
    data::AbilityId preTransformAbility;
    // Battle Bond fired (once per battle): +1 Atk / SpA / Spe on a KO.
    bool bondTriggered = false;
    // The berry this mon consumed (Harvest re-issues it: certain in sun,
    // 50% otherwise). Empty when no berry was eaten.
    data::ItemId consumedBerry;
    // Damage (% of THIS mon's max HP) the last move that hit it this turn
    // dealt, and whether that move was physical — Counter / Mirror Coat /
    // Metal Burst read it; cleared at end of turn.
    int lastHitPercent = 0;
    bool lastHitPhysical = false;
    bool destinyBond = false;   // up until its next move: whoever KOs it faints too
    data::MoveId disabledMove;  // Cursed Body: unselectable for disabledTurns
    int disabledTurns = 0;
    int magnetRiseTurns = 0;  // counts c.magnetRise down
    int gulp = 0;             // Cramorant after Surf: 1 Arrokuda, 2 Pikachu
    int cudTurns = 0;         // Cud Chew: eats its Sitrus again at 0
    bool fainted() const { return c.hpPercent <= 0; }
};

// Root import helper: derive the turn-parity / countdown state of an ACTIVE
// mon from the turns it has already served (`turnsOnField`, set first).
// Truant acts on its first turn and loafs on every second one; Slow Start's
// counter of 5 ticks at the end of every turn it was there for.
inline void seedFieldCounters(SimMon& m) {
    if (m.c.ability == "truant") m.truantNext = m.turnsOnField > 0 && m.turnsOnField % 2 == 0;
    if (m.c.ability == "slowstart") {
        m.slowStartTurns = std::clamp(6 - m.turnsOnField, 0, 5);
        m.c.slowStartDone = m.slowStartTurns == 0;
    }
}

class ValueNet;

struct SimSide {
    data::FixedVec<SimMon, 6> mons;  // [active] is the one on the field
    size_t active = 0;
    battle::SideConditions cond;
    int hiddenCount = 0;         // opponent mons not yet revealed (count into the eval)
    bool teraAvailable = false;  // may still terastallize (generates tera actions)
    bool teraUsed = false;       // -75 eval once spent (poke-engine USED_TERA)
    // Delayed-move locks: re-clicking Future Sight / Doom Desire / Wish while
    // one is pending FAILS in the real game. Counters are turns until the
    // click becomes legal again (FS: 3, Wish: 2), decremented in endOfTurn;
    // Future Sight hits the other side's active when its counter reaches 0.
    // uselessMove vetoes the re-click while > 0. Side-scoped: Future Sight
    // stays pending across the user switching out.
    int futureSightPending = 0;
    int futureSightBy = -1;  // index of the mon that used it (-1 = unknown: no hit)
    data::MoveId futureSightMove;
    int wishPending = 0;
    int wishHeal = 0;  // raw HP the pending Wish restores (0 = unknown: half the receiver's)
    // Remaining turns of the side conditions (decremented at end of turn,
    // the condition ends at 0). 0 with the flag set = unknown remaining
    // (root-observed): treated as not expiring within the search.
    int tailwindTurns = 0;
    int reflectTurns = 0;
    int lightScreenTurns = 0;
    int auroraVeilTurns = 0;
    // Healing Wish / Lunar Dance: the next mon to enter is fully healed.
    bool healingWishPending = false;
    // Shed Tail at the root: the next mon to enter stands behind a Substitute.
    bool shedTailPending = false;
    // A living active owes a replacement (our own pivot move, asked at the
    // root): the side's next decision is who comes in, like after a faint.
    bool mustReplace = false;
};

// Live behavior profile of THIS opponent, derived by the agent from
// BattleState::oppActionLog(): observed rates of voluntary switching, setup
// clicks and status clicks over their logged decisions. -1 = unknown (too few
// observations) — the policy prior applies no reweight then. Only consumed by
// opponentActionPriors' tendency reweight.
struct OpponentProfile {
    double pivotRate = -1;   // voluntary switches / decisions
    double setupRate = -1;   // setup moves (isSetupMoveId) / move decisions
    double statusRate = -1;  // Status-category non-setup moves / move decisions
    int decisions = 0;       // logged decisions backing pivotRate
    int moveDecisions = 0;   // move decisions backing setupRate / statusRate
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
    // Which side of the board (Q-long-tail): replaces the `ours ? us : them`
    // idiom at every call site that takes a bool.
    enum class Side { Us, Them };
    static Side sideOf(bool ours) { return ours ? Side::Us : Side::Them; }
    SimSide us, them;
    SimSide& side(bool ours) { return ours ? us : them; }
    const SimSide& side(bool ours) const { return ours ? us : them; }
    SimSide& other(bool ours) { return ours ? them : us; }
    const SimSide& other(bool ours) const { return ours ? them : us; }
    SimSide& side(Side w) { return w == Side::Us ? us : them; }
    const SimSide& side(Side w) const { return w == Side::Us ? us : them; }
    data::Weather weather = data::Weather::None;
    data::Terrain terrain = data::Terrain::None;
    // Remaining turns (0 = unknown / not expiring within the search).
    int weatherTurns = 0;
    int terrainTurns = 0;
    int trickRoomTurns = 0;  // > 0: slower moves first
    // Step 7 search hook (see "replacement / pivot target as tree decisions"
    // below Action): true = simulateTurn leaves a fainted active in place
    // for the tree to replace instead of the greedy pick. Never set at the
    // root by the agent; the search sets it on its own root copy.
    bool deferReplacement = false;
    // Battle turn number: set from BattleState at the root, +1 per simulated
    // turn. Only consumed by the imitation policy prior's turn feature.
    int turn = 0;
    // Who fainted last this turn (1 us, 2 them, 0 nobody). When both sides
    // lose their last mon together, that side wins (server checkWin).
    int lastFainted = 0;
    double doubleKoValue() const { return lastFainted == 1 ? 1.0 : lastFainted == 2 ? 0.0 : 0.5; }
    // Consecutive decision turns THEIR active has stayed in since it entered
    // the field (0 = it just arrived, or it switched last turn). Set at the
    // root from BattleState::oppActionLog(), reset to 0 whenever their active
    // changes during simulation. Only consumed by the policy prior's switch
    // reweight: P(they switch) varies 7x across this streak (S33, 8052
    // opponent decisions) and no net feature captures it.
    int themStayStreak = 0;
    // Their live profile: set at the root when enough decisions are logged,
    // copied unchanged through sampling/simulation.
    OpponentProfile themProfile;
};
// The search state is plain data (Step 6 / architecture review F1): copying
// a SimState is one memcpy, no allocation. A std::string / std::vector
// member added anywhere below Combatant trips this.
static_assert(std::is_trivially_copyable_v<SimState>, "SimState must stay plain data");

// What the agent knows at the root about THEIR mons beyond the concrete set
// a world sampled: the role-narrowed possible-move UNION. Body Press keeps
// Def boosts scary, a setup move keeps Rest's sleep window vetoed, recovery
// / Pain Split feed the no-progress and race terms, a phaze keeps boost
// stacking vetoed — in every world, including the ones that sampled the
// move out. Every consumer ORs these with a scan of the mon's concrete moves.
struct ThreatFlags {
    bool bodyPress = false;
    bool setup = false;
    bool heal = false;
    bool painSplit = false;
    bool phaze = false;
};

// Root-only facts the agent hands the search alongside a SimState (they used
// to be smuggled inside SimMon, so a hand-built test state ran a different
// evaluator than production). Indexed like the side's `mons`; a missing
// index means "nothing known" / "switch allowed". Never mutated by the
// search: one RootContext per sampled world, shared by every node under it.
struct RootContext {
    std::vector<ThreatFlags> themFlags;  // per THEIR mon
    // Likelihood weight of the sampled world this context belongs to
    // (product of the revealed mons' draw likelihoods, SampledRevealed::
    // likelihood); the root averages the per-world mixes by it. 1 = unweighted.
    double worldWeight = 1.0;
    std::vector<bool> usSwitchVeto;  // per OUR mon: dies on arrival — never
                                     // generate the switch row (any depth)
    // Step 7 (gate_tree_replacement): MCTS and both endgame solvers make a
    // faint's replacement and a pivot's target explicit decisions (forced-
    // choice nodes / a max-min enumeration) instead of the sim's greedy
    // pick. False = the shipped physics.
    bool treeReplacement = false;
    bool leanEval = false;      // gate_lean_eval
    bool uniformPrior = false;  // gate_uniform_prior
    // gate_trust_search: only clicks that provably fail are kept out of the
    // tree; the judgement calls (heal, boost, Rest, stall odds) are searched.
    bool trustSearch = false;
    // Mid-turn pivot: their move is already chosen, so at the root they may
    // not switch.
    bool themMustMove = false;
    // The request says we are trapped: no switching this turn. Later turns
    // follow the trap the state knows about.
    bool trappedNow = false;
    bool ourPuct = false;   // gate_our_puct: OUR tree picks explore as tightly as theirs
    // gate_root_centre: how much of the root's own eval a leaf is measured
    // against. 1 = every root starts near 0.5 however lost or won it is;
    // 0 = a leaf is the win chance of the position itself.
    double rootCentre = 1.0;
    // gate_net_eval: positions are scored by this network (value_net.h). Not owned.
    const ValueNet* net = nullptr;
    bool learnedEval = false;  // gate_learned_eval: weights fitted to finished games
    bool planEval = false;     // gate_plan_eval: ... plus who beats whom on both benches
    double puct = 1.25;        // gate_puct: exploration constant of both sides
    // gate_fpu: < 0 = every legal row is tried once before any is repeated;
    // otherwise an untried row counts as the node's mean minus this, so rows the
    // bonus does not favour can stay untried and the visits go deeper.
    double fpu = -1.0;
    double ourPrior = 0;       // gate_our_prior: imitation-prior share for OUR side's PUCT
    double theirPrior = 0;     // gate_their_prior: replaces its 0.35 / 0.50 share for theirs
    double leafScale = 1.0;    // gate_leaf_scale: steepness of score -> win chance
    bool rootExplore = false;  // gate_root_explore: a quarter of root visits tour our rows
    bool teraDear = false;  // gate_tera_dear: a spent tera costs kTeraDear at a leaf
    const ThreatFlags& them(size_t i) const {
        static const ThreatFlags none;
        return i < themFlags.size() ? themFlags[i] : none;
    }
    bool switchVetoed(size_t i) const { return i < usSwitchVeto.size() && usSwitchVeto[i]; }
};
inline const RootContext kNoRoot{};
inline const ThreatFlags kNoFlags{};

// The scale-coupled constants: every number that only makes sense relative
// to the eval scale (~200 points = a near-certain win) lives here, so a
// re-scaling of the evaluator moves them together.
struct EvalScale {
    // The one squash every [0,1]-valued consumer shares (MCTS leaves, both
    // endgame solvers' depth-capped leaves): sigmoid(kLeafSigmoid * delta).
    static constexpr double kLeafSigmoid = 0.0125;
    // Its inverse for the agent: a root probability p maps back to
    // rootEval + (p - 0.5) * kProbToEval eval units (probToEval below).
    static constexpr double kProbToEval = 400.0;
    // Sweep census on their active above which the root randomization
    // bands (maximin near-tie band, MCTS visit band / mix) collapse to the
    // best row: variance in a fragile position donates a turn to a sweeper.
    static constexpr double kFragileCensus = 80.0;
    // MCTS root: regret-matching mix rows under kMixFloor are dropped; only
    // when no row clears the floor do rows within kVisitBand of the top
    // visit count form a visit-weighted fallback band.
    static constexpr double kVisitBand = 0.75;
    static constexpr double kMixFloor = 0.10;
    // Tera pricing: the spent-resource fee (poke-engine USED_TERA; 75
    // starved every tera line) and the first-to-tera discipline bonus.
    static constexpr double kTeraUsed = 25;
    static constexpr double kTeraDear = 75;  // gate_tera_dear (poke-engine's price)
    static constexpr double kTeraFirst = 15;
    // Stake of one unrevealed opponent mon (alive + hp + item).
    static constexpr double kHidden = 140;
};
inline double probToEval(double rootEval, double p) {
    return rootEval + (p - 0.5) * EvalScale::kProbToEval;
}

struct Action {
    enum Kind { Move, Switch } kind = Move;
    data::MoveId moveId;  // Move
    size_t switchTo = 0;  // Switch: index into side.mons
    bool tera = false;    // Move only: terastallize while using it
    // Move only, Step 7 (gate_tree_replacement): the bench index a pivot
    // move (U-turn class) brings in, chosen by the tree instead of the
    // sim's greedy pick; -1 = greedy (the shipped path). Only
    // expandPivotTargets() sets it; the agent's action keys ignore it, so
    // the root rows of one pivot move's targets aggregate into one row.
    int pivotTo = -1;

    // Named constructors (still an aggregate: brace-init keeps working).
    // noop() is the empty Move every "no legal click" path uses: the sim
    // treats an empty moveId as doing nothing this turn.
    static Action noop() { return {Move, "", 0, false}; }
    static Action move(data::MoveId id, bool withTera = false) { return {Move, id, 0, withTera}; }
    static Action switchIn(size_t index) { return {Switch, "", index, false}; }
};

// --- Step 7: replacement / pivot target as tree decisions -------------------
// Shipped physics: a faint's replacement and a pivot's incoming mon are the
// greedy bestReplacement() inside the simulator. With SimState::
// deferReplacement set (the search sets it on its root copy when
// RootContext::treeReplacement is on), simulateTurn leaves a fainted active
// IN PLACE — the side has a pending replacement (replacementPending) — and
// the tree expands a forced-choice node whose transition is
// applyReplacement(). simulateTurn on a state that is still pending resolves
// it greedily first (defensive: the physics never run with a fainted active).

// True when the side's active has fainted while the side still has a living
// bench mon: the tree owes it a replacement decision.
[[nodiscard]] bool replacementPending(const SimSide& side);
// The sim's greedy pick (best expected damage into the other side's active);
// returns side.active when nobody is left to bring in.
[[nodiscard]] size_t greedyReplacement(const SimSide& side, const SimSide& other, const SimState& s,
                                       const data::Dex& dex);
// Bring bench mon `to` in for a fainted active: the death ends the stay,
// the arrival pays entry (hazards, Imposter/Intimidate). No-op when `to` is
// not a living bench mon. Their side's stay streak restarts at 0.
void applyReplacement(SimState& s, bool ours, size_t to, const data::Dex& dex);
// Both sides at once (a double KO): both stand on the field before either's
// entry ability fires.
void applyReplacements(SimState& s, size_t ourTo, size_t theirTo, const data::Dex& dex);
// Resolve every pending replacement greedily (what the shipped physics do
// at the end of every turn).
void resolvePendingReplacements(SimState& s, const data::Dex& dex);
// Price a pending Future Sight for a leaf: the hit lands on the active it is
// aimed at (half of it while there is still time to switch) and is cleared.
void settleFutureSight(SimState& s, const data::Dex& dex);

// `c` takes the species `species` (Palafin-Hero, Terapagos-Stellar ...): types,
// weight and the stat difference between the two formes.
void changeForme(battle::calc::Combatant& c, const char* species, const data::Dex& dex);

// Expand each pivot-move row (U-turn class, tera or not) into one row per
// living bench mon with Action::pivotTo set; a pivot with no bench stays a
// single greedy row. Non-pivot rows pass through unchanged, in order.
[[nodiscard]] std::vector<Action> expandPivotTargets(const std::vector<Action>& actions,
                                                     const SimSide& side);

// Static position evaluation, our-side minus their-side, using the
// poke-engine weights from the strategy research (docs/internal/archive/strategy.md). `ctx`
// carries the root's union threat flags (production passes the sampled
// world's; kNoRoot = nothing known beyond the concrete sets).
[[nodiscard]] double evaluate(const SimState& s, const data::Dex& dex,
                              const RootContext& ctx = kNoRoot);

// Sweep census of THEIR active vs OUR side (the same fee evaluate() charges).
// > EvalScale::kFragileCensus marks a fragile position: the root
// randomization bands (maximin ±8, MCTS visit band / mix) collapse to
// best-only there — variance in fragile positions handed setup sweepers
// free turns.
[[nodiscard]] double activeSweepCensus(const SimState& s, const data::Dex& dex,
                                       const RootContext& ctx = kNoRoot);

// Simultaneous-turn resolution: switches first, then moves by priority/speed.
// Faints trigger a greedy replacement. With rng == nullptr, chance events are
// EV-smeared (expected damage roll x accuracy, fractional act chances) — the
// mode the deterministic maximin and every threat-sizing helper want. With an
// rng, chance events are SAMPLED (hit/miss, damage roll, full turn loss,
// confusion self-hit, Protect): the MCTS playout mode, where averaging over
// visits prices risk correctly. EV mode read an 80%-accurate lethal hit as a
// guaranteed sub-lethal one (~46% "expected") — the bot burn-stalled a last-mon
// endgame it was 80% to lose on the spot instead of racing.
[[nodiscard]] SimState simulateTurn(const SimState& s, const Action& ours, const Action& theirs,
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
[[nodiscard]] SimState simulateFirstClick(const SimState& s, const Action& ours, const Action& theirs,
                            const ForcedClick* oursF, const ForcedClick* theirsF,
                            const data::Dex& dex, bool themFirstOnTie);
SimState simulateTurnForced(const SimState& s, const Action& ours,
                                          const Action& theirs, const ForcedClick& oursF,
                                          const ForcedClick& theirsF, const data::Dex& dex,
                                          bool themFirstOnTie = false);

// The part of a turn that resolves BEFORE any move does: both sides' switches
// (entry hazards, ability/item entry effects, the volatile/boost reset) and
// both terastallizations. simulateTurn opens with exactly this. Exposed
// because the endgame solver's chance-free gate must judge a click against the
// state the move will actually resolve INTO — a hit read at the target's
// pre-turn 100% HP can straddle the KO boundary at its real post-hazard 75%,
// and a tera retypes the target before the damage is dealt.
[[nodiscard]] SimState applyTurnPrelude(const SimState& s, const Action& ours, const Action& theirs,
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
// `rng` draws the root's anti-exploitation band pick; nullptr = a thread-local
// generator seeded from random_device (unseeded live play).
[[nodiscard]] SearchResult bestAction(const SimState& s, const data::Dex& dex, int depth,
                                      std::mt19937* rng = nullptr,
                                      const RootContext& ctx = kNoRoot);

// Shared with the MCTS engine and the endgame solvers. `switchVeto` (OUR
// side only: &ctx.usSwitchVeto) drops the vetoed bench rows; `trapper` is
// the OTHER side's active, whose trapping ability (Shadow Tag / Arena Trap
// / Magnet Pull) removes every switch row (search_internal.h isTrappedBy).
[[nodiscard]] std::vector<Action> legalActionsFor(const SimSide& side, bool allowSwitch,
                                                  const data::Dex& dex,
                                                  const std::vector<bool>* switchVeto = nullptr,
                                                  const SimMon* trapper = nullptr);
void filterUselessMoves(std::vector<Action>& actions, const SimState& s, bool ours,
                        const data::Dex& dex, const RootContext& ctx = kNoRoot);

}  // namespace bot::search
