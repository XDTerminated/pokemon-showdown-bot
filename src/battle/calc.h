#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "data/dex.h"

namespace battle::calc {

struct Stats {
    int hp = 0, atk = 0, def = 0, spa = 0, spd = 0, spe = 0;
};

// Randbats spreads are 85 EVs / 31 IVs everywhere, neutral nature — except
// the per-role deviations the data carries (0 Atk EV+IV on sets without a
// physical attack: 31% of sets, Blissey Atk 66 -> 22 for Foul Play / the
// confusion self-hit; 0 Spe EV+IV on Trick Room sets). The role-less overload
// is the neutral estimate; pass the role whenever it is known. The set
// overload applies a deviation only when EVERY role of the species agrees on
// it (the root builder knows the species, not the role).
Stats estimateRandbatsStats(const data::BaseStats& base, int level);
Stats estimateRandbatsStats(const data::BaseStats& base, int level, const data::RandbatsRole& role);
Stats estimateRandbatsStats(const data::BaseStats& base, int level, const data::RandbatsSet& set);

// Stat stage multiplier: +1 -> 1.5, +2 -> 2.0, -1 -> 2/3, ...
double boostMultiplier(int stage);

struct Combatant;
// The stat (1-5) Protosynthesis / Quark Drive raises if it activates now: the
// highest one with its stages counted. 0 when nothing activates it.
int paradoxPick(const Combatant& mon, data::Weather weather, data::Terrain terrain);

// One side of a damage calculation.
struct Combatant {
    int level = 100;
    data::SpeciesId species;                 // display name; form-dependent move types (Ivy Cudgel)
    Stats stats;                             // exact (ours) or estimated (theirs)
    data::TypeList types;                    // original typing
    data::Type teraType = data::Type::None;  // set once terastallized
    Boosts boosts;
    data::Status status = data::Status::None;  // Brn halves physical attack damage
    int hpPercent = 100;                       // current HP as % of max
    data::AbilityId ability;                   // ability id, empty if unknown
    data::ItemId item;                         // item id, empty if none/unknown
    // An empty `item` is AMBIGUOUS on the opponent's side: it means "none OR
    // not yet pinned down", and in randbats every set carries one. This says
    // we positively KNOW the mon is holding nothing — its item was consumed or
    // knocked off (ours: the request shows no item). Anything keyed on "has an
    // item" must test this, not item.empty().
    bool itemGone = false;
    // The item this mon is HOLDING: `item` unless it is gone. Every sim
    // consumer of a held item (Band / Specs / Scarf, Balloon, Sash, WP,
    // Sitrus, Lum / Chesto, Life Orb, Helmet, Cloak, Throat Spray, Boots,
    // Booster, Goggles, Leftovers / Sludge, the orbs, Light Clay, the
    // weather rocks, White Herb, Power Herb, Binding Band, Shed Shell) reads
    // this, so a knocked-off item never keeps acting because a root builder
    // left its NAME in `item`.
    data::ItemId heldItem() const { return itemGone ? data::ItemId() : item; }
    // Booster Energy already consumed on entry: the Protosynthesis / Quark
    // Drive boost persists until the mon leaves even though the item is gone.
    bool boosterActivated = false;
    // The stat Protosynthesis / Quark Drive raised, fixed when it activated:
    // 1-5 = atk, def, spa, spd, spe; 0 = dormant, or not known.
    int paradoxStat = 0;
    bool nfe = false;     // Eviolite eligibility
    double weightKg = 0;  // species weight (Grass Knot / Heavy Slam classes)
    // Mimikyu: Disguise already broken. While intact, the first hit only
    // busts the disguise (1/8 max HP); the sim flips this after the first hit.
    // Eiscue: Ice Face already broken — while intact the first PHYSICAL hit
    // deals nothing (special hits land and leave it intact).
    bool disguiseBusted = false;
    // Slow Start's 5 turns are over: the ability no longer halves Atk / Spe.
    // The sim ticks it (SimMon::slowStartTurns); the root seeds it from the
    // turns already served.
    bool slowStartDone = false;
    // Protean / Libero already fired this stay (gen 9: once per switch-in).
    // While false, a Protean user's next move gets fresh STAB in the calc
    // (its typing becomes the move's type as it uses it). The sim flips this
    // when it retypes; the root reads it off the observed typechange.
    bool proteanUsed = false;
    // --- Step 3 history callbacks (Combatant so the calc can price them). ---
    // Times this mon was damaged by a move this battle (Rage Fist: 50 + 50
    // per hit, cap 350). Root: BattleState counts |-damage| lines without a
    // [from] tag on each side; the sim counts every damaging hit that
    // reached real HP (a Substitute taking it does not count).
    int timesAttacked = 0;
    // The mon's last click FAILED (Stomping Tantrum / Temper Flare double).
    bool lastMoveFailed = false;
    // One of its stats was lowered this turn (Lash Out doubles).
    bool statsLoweredThisTurn = false;
    // --- Volatiles the calc prices; they end with the stay. ---
    bool flashFire = false;   // absorbed a Fire move: its own Fire moves 1.5x
    bool charged = false;     // Electromorphosis / Charge: next Electric move 2x
    bool glaiveRush = false;  // used Glaive Rush: takes 2x until it moves again
    bool magnetRise = false;  // off the ground
};

struct DamageContext {
    data::Weather weather = data::Weather::None;
    data::Terrain terrain = data::Terrain::None;
    const SideConditions* defenderSide = nullptr;  // screens on the defender's side
    bool defenderSwitchedIn = false;               // Stakeout doubles into switch-ins
    // The attacker's move is the last action of the turn (the defender has
    // already moved or switched): Analytic 1.3x; Payback / Avalanche double
    // (those two only when the defender did NOT switch in this turn).
    bool movesLast = false;
    // Fainted mons on the attacker's own side (Supreme Overlord: 1 + 0.1 per
    // fallen, capped at 5).
    int attackerFallen = 0;
    bool crit = false;  // this hit is a critical one
};

// Chance that a hit of `move` is critical: 1/24, 1/8, 1/2 or 1 by stage. 0 for
// always-crit moves (estimateDamage already prices those) and for targets that
// cannot be crit.
double critChance(const Combatant& attacker, const Combatant& defender,
                  const data::MoveData& move);

// Not Flying-type / Levitate / Air Balloon (terrain and grounded-hazard checks).
bool isGroundedMon(const Combatant& mon);

struct DamageEstimate {
    int minDamage = 0;      // raw HP, low roll (exact sim math)
    int maxDamage = 0;      // raw HP, high roll
    double minPercent = 0;  // damage as % of defender's max HP
    double maxPercent = 0;
    int effectivenessSteps = 0;  // +1 per 2x, -1 per 0.5x (Weakness Policy, Expert Belt)
    double expected() const { return (minPercent + maxPercent) / 2.0; }
    bool guaranteedKO(int defenderHpPercent) const { return minPercent >= defenderHpPercent; }
    bool possibleKO(int defenderHpPercent) const { return maxPercent >= defenderHpPercent; }
};

// Estimated damage of `move` from attacker into defender, as % of the
// defender's max HP. Accounts for stats+boosts, STAB (incl. tera and
// Adaptability), type effectiveness (Freeze-Dry, Scrappy, tera Stellar),
// weather, burn, screens (Infiltrator), always-crit moves, multi-hit counts
// (Loaded Dice / Skill Link / per-hit accuracy), form/weather/plate-typed
// moves, the common power callbacks (weight, speed, HP, boost and status
// based), and the abilities/items listed in calc.cpp's modifier chains
// (Choice items, Life Orb, Expert Belt, type items, Guts, Huge Power,
// Technician, Sheer Force, Tinted Lens, Mold Breaker, Unaware, Multiscale,
// Filter, Thick Fat, Fluffy, Ice Scales, Sturdy / Focus Sash, Disguise,
// Protosynthesis / Quark Drive, the Ruin auras, Punk Rock, Analytic and
// Payback / Avalanche via ctx.movesLast, Supreme Overlord via
// ctx.attackerFallen, Protean / Libero STAB via Combatant::proteanUsed, Ice
// Face, Sacred Sword's stage bypass, the ignoreAbility moves). Not modeled:
// random crits, Lash Out / Rage Fist class history callbacks.
// Air Lock / Cloud Nine on either combatant suppresses every weather effect
// (damage mods, sand SpD / snow Def, Weather Ball's type and power).
DamageEstimate estimateDamage(const Combatant& attacker, const Combatant& defender,
                              const data::MoveData& move, const data::Dex& dex,
                              const DamageContext& ctx = {});

// The largest expected() over `moves` (0 when none does damage), answered from
// one memo entry per matchup: the search ranks whole benches with it.
double bestExpectedDamage(const Combatant& attacker, const Combatant& defender,
                          const data::MoveList& moves, const data::Dex& dex,
                          const DamageContext& ctx = {});

// Damage-memo instrumentation (thread-local, cumulative on this thread):
// total estimateDamage calls and how many were answered from the memo.
// Readers (CALC_PROFILE in bot/mcts.cpp) diff around a search; the counters
// themselves are always on — two increments are noise next to the calc.
uint64_t estimateDamageCalls();
uint64_t estimateDamageMemoHits();
// Drop this thread's memoized damage entries. Called once per search
// (runSearch / endgameSolve); a size cap also bounds the map, so skipping
// this only costs memory, never correctness — the key covers every input.
void clearDamageMemo();

// True when either active's ability negates weather (Air Lock / Cloud Nine).
bool weatherNegated(const Combatant& a, const Combatant& b);

// The sim refuses to remove this mon's item (Sticky Hold, Arceus plates,
// Ogerpon masks, the Origin-forme orbs, the Rusted weapons, Booster Energy):
// Knock Off deals no bonus and removes nothing; Trick fails.
bool itemUnremovable(const Combatant& mon);

// Accuracy fraction after weather: Thunder/Hurricane can't miss in rain and
// drop to 50% in sun; Blizzard can't miss in snow. Pass the effective
// weather ("" when an Air Lock / Cloud Nine active is suppressing it).
double moveAccuracy(const data::MoveData& move, data::Weather weather);
// ... plus the attacker's own modifiers: No Guard, Compound Eyes 1.3x,
// Victory Star 1.1x, Hustle 0.8x on physical moves, Wide Lens 1.1x.
double moveAccuracy(const data::MoveData& move, data::Weather weather, const Combatant& attacker);
// ... against this target: nothing misses a mon that just used Glaive Rush.
double moveAccuracy(const data::MoveData& move, data::Weather weather, const Combatant& attacker,
                    const Combatant& defender);

// Effective speed after boosts, item (Choice Scarf), weather abilities
// (Swift Swim etc.), Protosynthesis / Quark Drive when Speed is their pick
// (sun / Electric Terrain / Booster Energy), Unburden (item gone), tailwind,
// and paralysis — the server's order: one rounded modifier chain, THEN the
// paralysis halving (conditions.ts par: finalModify then floor(spe/2)).
double effectiveSpeed(const Combatant& mon, bool tailwind,
                      data::Weather weather = data::Weather::None,
                      data::Terrain terrain = data::Terrain::None);

// Defender ability/item grants full immunity to this move: type absorbers
// (Levitate/Earth Eater/Volt Absorb...), Bulletproof (ballistic flag),
// Soundproof (sound flag), and Good as Gold (foe-targeted status moves).
// estimateDamage consults it for damaging moves; the sim's status-move path
// must call it directly (estimateDamage returns early on Status category).
// The type `move` really has when `attacker` uses it (Tera Blast, Ivy Cudgel,
// -ate abilities ...).
data::Type effectiveMoveType(const data::MoveData& move, const Combatant& attacker,
                             data::Weather weather);
// Mimikyu-Busted / Eiscue-Noice: only a hit breaks the shield, and the server
// changes the forme when it does. Lost HP alone says nothing.
bool shieldBroken(const Combatant& mon);
bool defenderImmuneToMove(const Combatant& defender, const data::MoveData& move,
                          data::Type moveType);

}  // namespace battle::calc
