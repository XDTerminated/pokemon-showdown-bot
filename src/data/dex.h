#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "data/ids.h"

namespace data {

struct BaseStats {
    int hp = 0, atk = 0, def = 0, spa = 0, spd = 0, spe = 0;
};

struct Species {
    std::string name;  // display name, e.g. "Great Tusk"
    TypeList types;
    BaseStats baseStats;
    double weightkg = 0;  // Grass Knot / Low Kick / Heavy Slam / Heat Crash power
    bool nfe = false;     // not fully evolved (Eviolite works)
};

enum class MoveCategory { Physical, Special, Status };

struct MoveData {
    std::string name;  // display name, e.g. "Thunderbolt"
    MoveId id;         // Showdown id ("thunderbolt"): what the sim dispatches on
    Type type = Type::None;
    MoveCategory category = MoveCategory::Status;
    int basePower = 0;
    int accuracy = -1;  // -1 = always hits ("accuracy": true)
    int pp = 0;         // BASE pp; randbats sets carry max pp (see maxPp)
    // Randbats hands every move maximum PP (3 PP Ups): floor(base * 8 / 5).
    int maxPp() const { return pp > 0 ? pp * 8 / 5 : 0; }
    int priority = 0;
    int selfBoostSum = 0;  // net stat stages a self-targeted move grants (+2 for SD)
    int selfBoostAtk = 0, selfBoostSpa = 0, selfBoostDef = 0, selfBoostSpd = 0,
        selfBoostSpe = 0;                   // per-stat breakdown of the above
    Status inflictsStatus = Status::None;   // Brn (Will-O-Wisp), Par, Tox, Slp, ...
    bool heals = false;                     // Recover/Roost/etc (flags.heal)
    double secondaryChance = 0;             // 0..1: chance of the (first) secondary effect
    Status secondaryStatus = Status::None;  // status the secondary can inflict (Par for Tbolt)
    double flinchChance = 0;                // 0..1 (Iron Head, Air Slash, ...)
    double targetDropChance = 0;            // 0..1 chance of dropping a target stat (Moonblast)
    // Per-stat target stage changes: secondary ones at targetDropChance
    // (Moonblast -1 SpA at 30%, Icy Wind -1 Spe at 100%) and the guaranteed
    // ones of foe-targeted status moves (Charm -2 Atk, Parting Shot -1/-1,
    // Strength Sap -1 Atk).
    int secondaryTargetAtk = 0, secondaryTargetDef = 0, secondaryTargetSpa = 0,
        secondaryTargetSpd = 0, secondaryTargetSpe = 0;
    int targetBoostAtk = 0, targetBoostDef = 0, targetBoostSpa = 0, targetBoostSpd = 0,
        targetBoostSpe = 0;
    double recoilFraction = 0;      // fraction of damage dealt taken as recoil
    bool hasCrashDamage = false;    // High Jump Kick class: 50% max HP on a miss
    double drainFraction = 0;       // fraction of damage dealt healed back
    int fixedDamage = 0;            // flat-damage moves ("damage": 40 for Dragon Rage)
    bool damageIsLevel = false;     // "damage": "level" (Seismic Toss, Night Shade)
    double expectedHits = 1;        // 3.1667 for 2-5 multihit moves
    bool variableMultihit = false;  // 2-5-hit move: Loaded Dice / Skill Link change the count
    bool makesContact = false;      // Rocky Helmet / Rough Skin punishment
    bool isBite = false, isPunch = false, isSlicing = false, isPulse = false;
    bool isPowder = false;    // flags.powder: blocked by Grass / Overcoat / Goggles
    bool isBullet = false;    // flags.bullet: blocked by Bulletproof
    bool isSound = false;     // flags.sound: blocked by Soundproof
    bool targetsFoe = false;  // targets an opposing mon (not self/side/field)
    // Aimed only at the user / its own side (Roost, Swords Dance, Reflect):
    // the one class of move an opposing Pressure does NOT double-charge.
    // Hazards (foeSide), weather (all) and every attack DO get charged.
    bool targetsSelfOrAlly = false;
    // Status move that RESPECTS type immunity ("ignoreImmunity": false —
    // Thunder Wave is Electric and can't touch Ground types). Status moves
    // otherwise ignore the type chart (Glare paralyzes Ghosts).
    bool respectsTypeImmunity = false;
    // Any "secondary"/"secondaries" entry at all (confusion, self-boosts,
    // ... included): what Sheer Force deletes for its 1.3x. The three chance
    // fields above only cover the effects the sim models.
    bool hasSecondaries = false;
    bool willCrit = false;       // Wicked Blow / Surging Strikes / Flower Trick: always crits
    bool multiaccuracy = false;  // each hit rolls accuracy; the move stops on a miss
    bool userFaints = false;     // Explosion class ("selfdestruct": always / ifHit)
    bool needsRecharge = false;  // Hyper Beam class (flags.recharge)
    bool isWind = false;         // flags.wind: Wind Rider immunity
    bool isDance = false;        // flags.dance: Dancer copies it
    int critRatio = 1;           // 2 = Stone Edge class (1/8 instead of 1/24)
    bool failEncore = false;     // flags.failencore: Encore cannot repeat it
    bool delayed = false;        // Future Sight / Doom Desire: hits two turns later
    // Aimed at a whole side / the field ("foeSide" hazards, "allySide"
    // screens, "all" weather/terrain): resolves even when the foe's active
    // has fainted (audit S22 — a free hazard turn after their self-KO).
    bool targetsSide = false;
    // flags.protect: Protect-class moves intercept it. Roar / Whirlwind /
    // hazards / weather lack it and go through a Protect.
    bool protectable = false;
    bool cantUseTwice = false;  // flags.cantusetwice: Gigaton Hammer / Blood Moon
    bool defrost = false;       // flags.defrost: thaws a frozen USER
    bool thawsTarget = false;   // "thawsTarget": Scald class thaws the TARGET
    // --- Step 3 loader flags (the sim reads these instead of hand id-lists
    // wherever a MoveData is at hand; the id helpers in search.h stay for
    // dex-free callers and agree with them by construction of the data). ---
    bool reflectable = false;      // flags.reflectable: Magic Bounce sends it back
    bool bypassSub = false;        // flags.bypasssub: hits through a Substitute
    bool ignoreDefensive = false;  // Sacred Sword class: target's Def stages ignored
    bool ignoreAbility = false;    // Sunsteel Strike class: breakable abilities off
    bool selfSwitch = false;    // U-turn class ("selfSwitch": true / "copyvolatile" / "shedtail")
    bool stallingMove = false;  // Protect class: the shared stall counter
    bool forceSwitch = false;   // Roar / Whirlwind / Dragon Tail / Circle Throw
    bool charge = false;        // two-turn move (Meteor Beam, Solar Beam ...)
    bool locksUser = false;     // self.volatileStatus lockedmove (Outrage class)
    bool partialTrap = false;   // volatileStatus partiallytrapped (Fire Spin class)
    // Chance (0..1) the self boosts above actually land on a HIT: Fiery Dance
    // 0.5, Meteor Mash 0.2, Diamond Storm 0.5 (self.chance). 0 = guaranteed
    // (or no self boost at all). EV mode gates at >= 0.5 like every boolean
    // secondary; sampled mode rolls it.
    double selfBoostChance = 0;
    double confusionChance = 0;  // secondary volatileStatus confusion (Hurricane 0.3)
    // A secondary that inflicts ONE of several statuses at random (Dire Claw
    // psn/par/slp at 0.5, Tri Attack brn/par/frz at 0.2): secondaryStatus
    // stays empty, secondaryChance carries the overall chance.
    FixedVec<Status, 3> secondaryStatusPool;
    bool hasSecondaryEffect() const {
        return secondaryChance > 0 || flinchChance > 0 || targetDropChance > 0;
    }

    double accuracyFraction() const { return accuracy < 0 ? 1.0 : accuracy / 100.0; }
};

struct ItemData {
    std::string name;  // "Leftovers"
};

struct AbilityData {
    std::string name;  // "Intimidate"
    // flags.breakable: Mold Breaker / Teravolt / Turboblaze and ignoreAbility
    // moves (Sunsteel Strike class) suppress ONLY these. The Ruin auras,
    // Shadow Shield, Prism Armor and Full Metal Body are not breakable.
    bool breakable = false;
    bool noTrace = false;  // flags.notrace: Trace cannot copy it
};

// Per-stat EV / IV spread of a role. The generator hands every set 85 EVs and
// 31 IVs in every stat EXCEPT: 0 Atk EV+IV on sets without a physical attack
// (Foul Play / confusion self-hit damage), 0 Spe EV+IV on Trick Room sets,
// and the HP step-down (a few sets, +/-1-2 HP) — the data carries each role's
// deviations under "evs" / "ivs" and the defaults fill the rest.
struct StatSpread {
    int hp = 85, atk = 85, def = 85, spa = 85, spd = 85, spe = 85;
};
struct IvSpread {
    int hp = 31, atk = 31, def = 31, spa = 31, spd = 31, spe = 31;
};

struct RandbatsRole {
    std::string name;                // "Fast Attacker", "Bulky Setup", ...
    std::vector<std::string> moves;  // move ids
    std::vector<std::string> teraTypes;
    std::vector<std::string> abilities;  // display names
    // Parallel to `abilities` when data/gen9_role_abilities.json has this
    // species-role (the generator's empirical per-role marginal, sampled by
    // tools/js/gen_sample.js); empty = uniform.
    std::vector<double> abilityWeights;
    std::vector<std::string> items;  // display names
    StatSpread evs;
    IvSpread ivs;
};

// Everything a species can run in gen9randombattle.
struct RandbatsSet {
    int level = 0;
    std::vector<RandbatsRole> roles;

    // Union of all role move ids — "what could this thing throw at us".
    std::vector<std::string> allMoves() const;
};

// Loads and indexes the static game data in data/: pokedex, moves,
// type chart, and the current gen9randombattle sets. Everything is
// keyed by Showdown id (util::toId), lookups return nullptr if unknown.
class Dex {
public:
    // Throws std::runtime_error naming the file on any load failure. One
    // loader per data file (below, private); load() runs them in order.
    static Dex load(const std::string& dataDir);

    const Species* species(const std::string& nameOrId) const;
    const Species* species(const char* nameOrId) const { return species(std::string(nameOrId)); }
    // By symbol: the display name's and the id's hashes resolve (typeless
    // formes to their typed base, as species() does); an unknown hash takes
    // the string path (prefix walk) through the interned spelling.
    const Species* species(SpeciesId id) const {
        const auto it = speciesBySym_.find(id.h);
        return it != speciesBySym_.end() ? it->second : (id.empty() ? nullptr : species(id.str()));
    }
    const MoveData* move(const std::string& nameOrId) const;
    const MoveData* move(const char* nameOrId) const { return move(std::string(nameOrId)); }
    // By interned symbol (the sim's path): the id's hash and the display
    // name's hash both resolve; anything else falls back to the string path.
    const MoveData* move(MoveId id) const {
        const auto it = movesBySym_.find(id.h);
        return it != movesBySym_.end() ? it->second : (id.empty() ? nullptr : move(id.str()));
    }
    const RandbatsSet* randbats(const std::string& nameOrId) const;
    // Full randbats table, keyed by species id: the hidden-team world sampler
    // draws uniformly over every species the format can generate.
    const std::unordered_map<std::string, RandbatsSet>& allRandbats() const { return randbats_; }
    const ItemData* item(const std::string& nameOrId) const;
    const ItemData* item(const char* nameOrId) const { return item(std::string(nameOrId)); }
    const ItemData* item(ItemId id) const {
        const auto it = itemsBySym_.find(id.h);
        return it != itemsBySym_.end() ? it->second : (id.empty() ? nullptr : item(id.str()));
    }
    const AbilityData* ability(const std::string& nameOrId) const;
    const AbilityData* ability(const char* nameOrId) const {
        return ability(std::string(nameOrId));
    }
    const AbilityData* ability(AbilityId id) const {
        const auto it = abilitiesBySym_.find(id.h);
        return it != abilitiesBySym_.end() ? it->second
                                           : (id.empty() ? nullptr : ability(id.str()));
    }

    // Combined multiplier of attackType into a defender's type list
    // (0, 0.25, 0.5, 1, 2, or 4). Unknown types count as neutral.
    double effectiveness(Type attackType, const TypeList& defenderTypes) const {
        double mult = 1.0;
        for (const Type t : defenderTypes) {
            mult *= typeChart_[static_cast<int>(attackType)][static_cast<int>(t)];
        }
        return mult;
    }
    double effectiveness(const std::string& attackType,
                         const std::vector<std::string>& defenderTypes) const {
        return effectiveness(typeFromName(attackType), TypeList(defenderTypes));
    }
    double effectiveness(const std::string& attackType, const TypeList& defenderTypes) const {
        return effectiveness(typeFromName(attackType), defenderTypes);
    }

    size_t speciesCount() const { return species_.size(); }
    size_t moveCount() const { return moves_.size(); }
    size_t randbatsCount() const { return randbats_.size(); }
    size_t itemCount() const { return items_.size(); }
    size_t abilityCount() const { return abilities_.size(); }
    // Cosmetic-forme entries (no types in the client dex) whose base species
    // was resolved once at load (architecture review F1: the prefix walk used
    // to re-run on every lookup of such a forme).
    size_t speciesAliasCount() const { return speciesBase_.size(); }

private:
    // One loader per data file, in load()'s order.
    void loadPokedex(const std::string& dataDir);
    void loadMoves(const std::string& dataDir);
    void loadRandbats(const std::string& dataDir);  // + gen9_role_abilities.json
    void loadItems(const std::string& dataDir);
    void loadAbilities(const std::string& dataDir);
    void loadTypeChart(const std::string& dataDir);
    void indexFormeBases();  // speciesBase_ (F1 memo), after loadPokedex
    void indexSymbols();     // the *BySym_ hash indexes, after every loader
    // The longest typed base-species prefix of `id` (species_.end() if none).
    std::unordered_map<std::string, Species>::const_iterator walkToTypedBase(
        const std::string& id) const;
    // The species() prefix walk for a typeless entry, memoized at load:
    // typeless forme id -> id of the longest typed base-species prefix. Only
    // formes that HAVE such a base appear here; a typeless entry without one
    // is returned as-is by species(), exactly as before.
    std::unordered_map<std::string, std::string> speciesBase_;
    std::unordered_map<std::string, Species> species_;
    std::unordered_map<std::string, MoveData> moves_;
    std::unordered_map<uint32_t, const MoveData*> movesBySym_;  // id + name hashes
    std::unordered_map<uint32_t, const Species*> speciesBySym_;
    std::unordered_map<uint32_t, const ItemData*> itemsBySym_;
    std::unordered_map<uint32_t, const AbilityData*> abilitiesBySym_;
    std::unordered_map<std::string, RandbatsSet> randbats_;
    std::unordered_map<std::string, ItemData> items_;
    std::unordered_map<std::string, AbilityData> abilities_;
    // [attacker][defender]; every cell starts neutral, so the sentinel types
    // (None / Stellar / Unknown) are neutral both ways.
    double typeChart_[kTypeCount][kTypeCount];
};

}  // namespace data
