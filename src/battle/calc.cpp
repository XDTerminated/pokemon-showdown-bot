#include "battle/calc.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

// Mirrors Showdown's sim exactly (sim/battle-actions.ts getDamage/modifyDamage,
// sim/battle.ts modify/randomizer, sim/pokemon.ts calculateStat). Two rounding
// modes exist and must not be mixed up:
//   - plain floor: base damage steps, stat boosts, crit, the random roll,
//     type effectiveness (repeated floor-halving)
//   - pokeRound (round half DOWN): "modifier"-class multipliers that are
//     exact in binary — weather 1.5/0.5, STAB 1.5/2.0/2.25
//   - 4096 fixed point (chainMod + modify4096): everything the sim runs
//     through chainModify — base-power, stat and final-damage modifiers,
//     where 1.3x is really 5324/4096 or 5325/4096 and the chain rounds once
//     at the end. Double math with 1.3 differs from the sim at exact ties.

namespace battle::calc {

namespace {

double tr(double x) {
    return std::floor(x);
}

double pokeRound(double x) {
    return std::ceil(x - 0.5);  // 91.5 -> 91, 91.6 -> 92
}

// sim/battle.ts chainModify: accumulate a modifier in 4096 units (half up).
int chainMod(int previous, int next) {
    return static_cast<int>((static_cast<long long>(previous) * next + 2048) >> 12);
}

// sim/battle.ts modify: apply an accumulated 4096-unit modifier (half DOWN).
int modify4096(int value, int modifier) {
    return static_cast<int>((static_cast<long long>(value) * modifier + 2047) >> 12);
}

// floor(stat * num/den) with the exact stage fractions from the boost table.
int boostedStat(int stat, int stage) {
    if (stage > 6) stage = 6;
    if (stage < -6) stage = -6;
    return stage >= 0 ? (stat * (2 + stage)) / 2 : (stat * 2) / (2 - stage);
}

bool hasType(const data::TypeList& types, data::Type t) {
    return types.has(t);
}

constexpr int kImmune = -100;

// The 4096-unit modifier chain (sim/battle.ts chainModify): every multiplier
// the damage formula applies is one of these integers, chained with
// chainMod and applied once with modify4096. 5325 is the generic 1.3x
// (rounded half up); Life Orb is the one 1.3x the sim writes as 5324.
constexpr int kUnit = 4096;
constexpr int kMod0p5 = 2048;
constexpr int kMod0p75 = 3072;
constexpr int kMod1p1 = 4506;
constexpr int kMod1p2 = 4915;
constexpr int kMod1p25 = 5120;
constexpr int kMod1p3 = 5325;
constexpr int kModLifeOrb = 5324;
constexpr int kMod1p33 = 5461;
constexpr int kMod1p4 = 5734;
constexpr int kMod1p5 = 6144;
constexpr int kMod2 = 8192;

// --- Damage memo (thread-local; see calc.h) ---
//
// estimateDamage is pure in its inputs, and the searches (MCTS playouts, the
// endgame solver, maximin) recompute the same matchups thousands of times per
// decision. The memo keys on EVERYTHING the function reads:
//   - both Combatants, every field: level, species, stats, types, teraType,
//     boosts, status, ability, item, itemGone, boosterActivated, nfe,
//     weightKg, disguiseBusted, proteanUsed — and hpPercent as the bucket
//     the calc actually reads (see damageKey: exact only for the five
//     HP-scaled moves, else the <= 33 / >= 100 thresholds)
//     (hashing the whole struct is cheaper than proving per-field relevance
//     and can never go stale when the calc grows a new field READER — only a
//     new Combatant FIELD needs a hasher update, flagged below)
//   - the move's identity and every field the calc consults: name (drives all
//     the name-special-cased moves), type, category, basePower, priority,
//     fixedDamage, damageIsLevel, expectedHits, variableMultihit, contact/
//     bite/punch/slicing/pulse/bullet/sound flags, targetsFoe, the
//     secondary-effect chances (Sheer Force's hasSecondaryEffect()),
//     willCrit / multiaccuracy / ignoreDefensive / ignoreAbility /
//     hasSecondaries / isWind / hasCrashDamage / recoil-bearing, accuracy
//     (multi-accuracy hit counts)
//   - ctx: weather, terrain, defenderSwitchedIn, movesLast, attackerFallen,
//     and the three screen booleans actually read off defenderSide
// Deliberately EXCLUDED (documented, not oversight):
//   - the selfBoost*/inflictsStatus/heals/drain fields: estimateDamage
//     never reads them (side effects are applied by the callers)
//   - the Dex: one dex per process; type chart and species data are static
//   - SideConditions beyond reflect/lightScreen/auroraVeil: hazards never
//     enter the damage formula
// 64-bit keys; collisions are astronomically unlikely and accepted.
//
// The table is direct-mapped: a colliding slot is overwritten and recomputed,
// so eviction costs time and never changes a result.
struct DamageMemo {
    static constexpr size_t kSlots = 1u << 15;
    struct Slot {
        uint64_t key = 0;
        DamageEstimate est;
    };
    std::vector<Slot> slots{kSlots};
    // Matchup level: bestExpectedDamage of a whole move list.
    struct BestSlot {
        uint64_t key = 0;
        double best = 0;
    };
    std::vector<BestSlot> bestSlots{kSlots};
    uint64_t calls = 0;
    uint64_t hits = 0;
};
DamageMemo& damageMemo() {
    static thread_local DamageMemo memo;
    return memo;
}

// Two words per step through a 64x64 -> 128 multiply folded back to 64 bits
// (the wyhash construction). The compiler without a 128-bit type takes two
// multiply-xorshift rounds instead.
struct KeyMixer {
    uint64_t h = 1469598103934665603ull;
    static uint64_t round(uint64_t x) {
        x *= 0x9E3779B97F4A7C15ull;
        x ^= x >> 29;
        x *= 0xBF58476D1CE4E5B9ull;
        return x ^ (x >> 32);
    }
    void pair(uint64_t a, uint64_t b) {
        a ^= 0xA0761D6478BD642Full;
        b ^= 0xE7037ED1A0B428DBull;
#ifdef __SIZEOF_INT128__
        __extension__ using Wide = unsigned __int128;
        const Wide m = static_cast<Wide>(a ^ h) * (b ^ (h >> 32 | h << 32));
        h = static_cast<uint64_t>(m) ^ static_cast<uint64_t>(m >> 64) ^ (a + b);
#else
        h = round(round(h ^ a) ^ b);
#endif
    }
};

// `v` in the low `bits` bits of the word being built.
uint64_t field(int64_t v, int bits, int shift) {
    return (static_cast<uint64_t>(v) & ((1ull << bits) - 1)) << shift;
}
uint64_t realBits(double v) {
    uint64_t w;
    std::memcpy(&w, &v, sizeof w);
    return w;
}

// NOTE: update when Combatant grows a field (see the memo contract above).
// `hpWord` is the caller's HP-dependent word (damageKey below): the exact
// percent only when this move reads it, else the threshold bucket.
void hashCombatant(KeyMixer& k, const Combatant& c, int hpWord) {
    static_assert(sizeof(data::Type) == 1);
    const uint64_t types = c.types.n | field(c.types.n > 0 ? static_cast<int>(c.types.v[0]) : 0, 8, 8) |
                           field(c.types.n > 1 ? static_cast<int>(c.types.v[1]) : 0, 8, 16) |
                           field(static_cast<int>(c.teraType), 8, 24);
    const uint64_t flags = field(c.itemGone, 1, 0) | field(c.boosterActivated, 1, 1) |
                           field(c.nfe, 1, 2) | field(c.disguiseBusted, 1, 3) |
                           field(c.proteanUsed, 1, 4) | field(c.lastMoveFailed, 1, 5) |
                           field(c.statsLoweredThisTurn, 1, 6) | field(c.slowStartDone, 1, 7) |
                           field(c.flashFire, 1, 8) | field(c.charged, 1, 9) |
                           field(c.glaiveRush, 1, 10) | field(c.magnetRise, 1, 11) |
                           field(c.paradoxStat, 3, 12);
    k.pair(field(c.species.h, 32, 0) | field(c.item.h, 32, 32),
           field(c.ability.h, 32, 0) | types << 32);
    k.pair(field(c.stats.hp, 32, 0) | field(c.stats.atk, 32, 32),
           field(c.stats.def, 32, 0) | field(c.stats.spa, 32, 32));
    k.pair(field(c.stats.spd, 32, 0) | field(c.stats.spe, 32, 32), realBits(c.weightKg));
    k.pair(field(c.boosts.atk, 8, 0) | field(c.boosts.def, 8, 8) | field(c.boosts.spa, 8, 16) |
               field(c.boosts.spd, 8, 24) | field(c.boosts.spe, 8, 32) |
               field(static_cast<int>(c.status), 8, 40) | flags << 48,
           field(hpWord, 16, 0) | field(c.level, 16, 16) | field(c.timesAttacked, 32, 32));
}

// The moves whose damage scales with an exact HP percent (see damageKey).
bool readsAttackerHp(data::MoveId id) {
    return id == "eruption" || id == "waterspout" || id == "dragonenergy";
}
bool readsDefenderHp(data::MoveId id) {
    return id == "superfang" || id == "ruination";
}

uint64_t damageKey(const Combatant& attacker, const Combatant& defender, const data::MoveData& move,
                   const DamageContext& ctx) {
    KeyMixer k;
    // HP enters the calc at exactly these points (computeDamage): the
    // attacker's percent scales Eruption / Water Spout / Dragon Energy and
    // gates the pinch abilities at <= 33; the defender's percent is halved
    // by Super Fang / Ruination and gates Tera Shell, Multiscale / Shadow
    // Shield and Sturdy / Focus Sash at 100. Everything else is HP-blind,
    // so keying the raw percent made every 1% chip a memo miss.
    const bool attackerHpExact = readsAttackerHp(move.id);
    const bool defenderHpExact = readsDefenderHp(move.id);
    hashCombatant(k, attacker, attackerHpExact ? attacker.hpPercent : (attacker.hpPercent <= 33));
    hashCombatant(k, defender, defenderHpExact ? defender.hpPercent : (defender.hpPercent >= 100));
    // The calc dispatches its special cases on move.name. The dex derives id
    // and name together, so the id stands for it; a hand-built copy with its
    // name changed is told apart by the name's length and first bytes. The
    // per-move flags the calc reads are keyed explicitly below so a synthetic
    // MoveData sharing an id (Beat Up's power copy) cannot alias one that
    // differs only by a flag.
    const uint32_t identity = move.id.empty() ? data::symHash(move.name) : move.id.h;
    uint64_t nameHead = 0;
    std::memcpy(&nameHead, move.name.data(), std::min<size_t>(7, move.name.size()));
    nameHead |= field(static_cast<int64_t>(move.name.size()), 8, 56);
    const bool reflect = ctx.defenderSide && ctx.defenderSide->reflect;
    const bool lightScreen = ctx.defenderSide && ctx.defenderSide->lightScreen;
    const bool auroraVeil = ctx.defenderSide && ctx.defenderSide->auroraVeil;
    k.pair(field(identity, 32, 0) | field(move.basePower, 32, 32),
           field(static_cast<int>(move.type), 8, 0) | field(static_cast<int>(move.category), 8, 8) |
               field(move.priority, 8, 16) | field(move.damageIsLevel, 1, 24) |
               field(ctx.movesLast, 1, 25) | field(ctx.defenderSwitchedIn, 1, 26) |
               field(reflect, 1, 27) | field(lightScreen, 1, 28) | field(auroraVeil, 1, 29) |
               field(move.id.empty(), 1, 30) | field(ctx.crit, 1, 31) |
               field(move.fixedDamage, 32, 32));
    k.pair(field(move.variableMultihit, 1, 0) | field(move.makesContact, 1, 1) |
               field(move.isBite, 1, 2) | field(move.isPunch, 1, 3) | field(move.isSlicing, 1, 4) |
               field(move.isPulse, 1, 5) | field(move.isBullet, 1, 6) | field(move.isSound, 1, 7) |
               field(move.targetsFoe, 1, 8) | field(move.willCrit, 1, 9) |
               field(move.multiaccuracy, 1, 10) | field(move.ignoreDefensive, 1, 11) |
               field(move.ignoreAbility, 1, 12) | field(move.hasSecondaries, 1, 13) |
               field(move.isWind, 1, 14) | field(move.hasCrashDamage, 1, 15) |
               field(move.recoilFraction > 0, 1, 16) | field(static_cast<int>(ctx.weather), 8, 20) |
               field(static_cast<int>(ctx.terrain), 8, 28) | field(ctx.attackerFallen, 8, 36) |
               field(move.accuracy, 16, 44),
           realBits(move.expectedHits));
    k.pair(realBits(move.secondaryChance), realBits(move.flinchChance));
    k.pair(realBits(move.targetDropChance), nameHead);
    return k.h;
}

// Type effectiveness as doubling steps: +1 per 2x, -1 per 0.5x, immune sentinel.
// Struggle is typeless (neutral into everything, Ghost included); Freeze-Dry
// is super effective on Water; Scrappy / Mind's Eye let Normal and Fighting
// hit Ghosts; tera Stellar keeps the original defensive typing.
int typeModSteps(data::Type moveType, const data::MoveData& move, const Combatant& attacker,
                 const Combatant& defender, const data::Dex& dex) {
    if (moveType == data::Type::None) return 0;  // typeless (Struggle)
    if (moveType == data::Type::Stellar) return defender.teraType != data::Type::None ? 1 : 0;
    const bool useTera =
        defender.teraType != data::Type::None && defender.teraType != data::Type::Stellar;
    const data::TypeList defTypes = useTera ? data::TypeList{defender.teraType} : defender.types;
    const bool ghostHitter = attacker.ability == "scrappy" || attacker.ability == "mindseye";
    int steps = 0;
    for (const data::Type t : defTypes) {
        if (move.name == "Freeze-Dry" && t == data::Type::Water) {
            ++steps;
            continue;
        }
        double eff = dex.effectiveness(moveType, data::TypeList{t});
        if (eff == 0.0 && ghostHitter && t == data::Type::Ghost &&
            (moveType == data::Type::Normal || moveType == data::Type::Fighting)) {
            eff = 1.0;
        }
        if (eff == 0.0) return kImmune;
        if (eff == 2.0) ++steps;
        if (eff == 0.5) --steps;
    }
    return steps;
}

// Which non-HP stat Protosynthesis / Quark Drive boosts, or "" when the
// ability is dormant. Active under sun (Proto) / Electric Terrain (Quark) or
// while holding Booster Energy (consumed on entry; the boost persists until
// the mon switches out, so an unconsumed Booster Energy reads as active —
// only Paradox mons hold it, so an unknown ability with the item counts).
// The item a Combatant is HOLDING: empty once itemGone (consumed / knocked
// off), whatever string `item` still carries. Every item effect below reads
// this, never `item` directly — the agent used to re-pin a knocked-off Scarf
// as held and the consumers could not tell (S6).
data::ItemId heldItem(const Combatant& c) {
    return c.itemGone ? data::ItemId() : c.item;
}

// `paradoxStat` when the activation was seen, else the pick it would make now.
std::string paradoxBoostedStat(const Combatant& mon, data::Weather weather, data::Terrain terrain) {
    const int pick = paradoxPick(mon, weather, terrain);
    if (pick == 0) return "";
    static const char* const kNames[5] = {"atk", "def", "spa", "spd", "spe"};
    return kNames[(mon.paradoxStat > 0 ? mon.paradoxStat : pick) - 1];
}

}  // namespace

int paradoxPick(const Combatant& mon, data::Weather weather, data::Terrain terrain) {
    const bool booster =
        (heldItem(mon) == "boosterenergy" || mon.boosterActivated) &&
        (mon.ability.empty() || mon.ability == "protosynthesis" || mon.ability == "quarkdrive");
    const bool proto = mon.ability == "protosynthesis" && weather == data::Weather::SunnyDay;
    const bool quark = mon.ability == "quarkdrive" && terrain == data::Terrain::Electric;
    if (!booster && !proto && !quark) return 0;
    const int raw[5] = {mon.stats.atk, mon.stats.def, mon.stats.spa, mon.stats.spd, mon.stats.spe};
    const int stages[5] = {mon.boosts.atk, mon.boosts.def, mon.boosts.spa, mon.boosts.spd,
                           mon.boosts.spe};
    int best = 0;
    int bestValue = 0;
    // First in this order on ties (server getBestStat, strict >).
    for (int i = 0; i < 5; ++i) {
        const int value = static_cast<int>(raw[i] * boostMultiplier(stages[i]));
        if (value > bestValue) {
            best = i;
            bestValue = value;
        }
    }
    return best + 1;
}

Stats estimateRandbatsStats(const data::BaseStats& base, int level) {
    return estimateRandbatsStats(base, level, data::RandbatsRole{});
}

Stats estimateRandbatsStats(const data::BaseStats& base, int level,
                            const data::RandbatsRole& role) {
    // Neutral nature, per-stat EV / IV (the default 85 / 31 gives the old
    // 2B + 52 core: 31 + floor(85/4) = 52):
    //   non-HP = floor((2B + IV + floor(EV/4)) * L / 100) + 5
    //   HP     = floor((2B + IV + floor(EV/4)) * L / 100) + L + 10
    auto statOf = [level](int b, int ev, int iv, bool isHp) {
        int core = (2 * b + iv + ev / 4) * level / 100;
        return isHp ? core + level + 10 : core + 5;
    };
    Stats s;
    s.hp = statOf(base.hp, role.evs.hp, role.ivs.hp, true);
    s.atk = statOf(base.atk, role.evs.atk, role.ivs.atk, false);
    s.def = statOf(base.def, role.evs.def, role.ivs.def, false);
    s.spa = statOf(base.spa, role.evs.spa, role.ivs.spa, false);
    s.spd = statOf(base.spd, role.evs.spd, role.ivs.spd, false);
    s.spe = statOf(base.spe, role.evs.spe, role.ivs.spe, false);
    return s;
}

Stats estimateRandbatsStats(const data::BaseStats& base, int level, const data::RandbatsSet& set) {
    // A deviation shared by every role is a fact about the species (Blissey
    // always runs 0 Atk); one that only some roles carry stays neutral.
    data::RandbatsRole agreed;
    if (!set.roles.empty()) {
        agreed = set.roles.front();
        for (const auto& r : set.roles) {
            const auto keep = [](int& a, int b, int neutral) {
                if (a != b) a = neutral;
            };
            keep(agreed.evs.hp, r.evs.hp, 85);
            keep(agreed.evs.atk, r.evs.atk, 85);
            keep(agreed.evs.def, r.evs.def, 85);
            keep(agreed.evs.spa, r.evs.spa, 85);
            keep(agreed.evs.spd, r.evs.spd, 85);
            keep(agreed.evs.spe, r.evs.spe, 85);
            keep(agreed.ivs.hp, r.ivs.hp, 31);
            keep(agreed.ivs.atk, r.ivs.atk, 31);
            keep(agreed.ivs.def, r.ivs.def, 31);
            keep(agreed.ivs.spa, r.ivs.spa, 31);
            keep(agreed.ivs.spd, r.ivs.spd, 31);
            keep(agreed.ivs.spe, r.ivs.spe, 31);
        }
    }
    return estimateRandbatsStats(base, level, agreed);
}

double boostMultiplier(int stage) {
    return stage >= 0 ? (2.0 + stage) / 2.0 : 2.0 / (2.0 - stage);
}

bool isGroundedMon(const Combatant& mon) {
    if (mon.teraType != data::Type::None) {
        if (mon.teraType == data::Type::Flying) return false;
    } else {
        for (const data::Type t : mon.types) {
            if (t == data::Type::Flying) return false;
        }
    }
    return mon.ability != "levitate" && !mon.magnetRise && heldItem(mon) != "airballoon";
}

namespace {

// STAB: 1.5 for original types; tera doubles it to 2.0 only when the tera type
// matches an original type; tera into a new type gives that type 1.5 while
// original types keep their 1.5. Adaptability raises 1.5 -> 2.0 and 2.0 ->
// 2.25, judged on the CURRENT typing (a tera-Water Crawdaunt's Knock Off is
// plain 1.5). Struggle is typeless: never STAB. Tera Stellar: original STAB.
double stabMultiplier(const Combatant& attacker, const data::MoveData& move, data::Type moveType) {
    if (moveType == data::Type::None || move.name == "Struggle") return 1.0;
    // Protean / Libero: the user BECOMES the move's type as it uses it, so an
    // unfired (once-per-stay) change gives this move plain 1.5 STAB whatever
    // the current typing. Tera locks the typing (the ability never fires).
    // Server vector: Protean Greninja U-turn 61-73 vs Torrent 41-49.
    if ((attacker.ability == "protean" || attacker.ability == "libero") && !attacker.proteanUsed &&
        attacker.teraType == data::Type::None) {
        return 1.5;
    }
    const bool originalType = hasType(attacker.types, moveType);
    // Tera Stellar: 2x / 1.2x once per type - every time for Terapagos, the one
    // Stellar user in the format.
    if (attacker.teraType == data::Type::Stellar) return originalType ? 2.0 : 4915.0 / 4096.0;
    const bool teraMatch = attacker.teraType != data::Type::None && attacker.teraType == moveType;
    const bool teraElsewhere = attacker.teraType != data::Type::None &&
                               attacker.teraType != data::Type::Stellar && !teraMatch;
    double stab = teraMatch ? (originalType ? 2.0 : 1.5) : originalType ? 1.5 : 1.0;
    if (attacker.ability == "adaptability" && stab >= 1.5) {
        // Current typing: after an off-type tera the original types are gone.
        const bool currentType = teraMatch || (!teraElsewhere && originalType);
        if (currentType) stab = stab == 2.0 ? 2.25 : 2.0;
    }
    return stab;
}

// data/moves.json stores one fixed type per move, but a few moves change type
// with the user's form or the weather. Resolved here so every caller (search,
// agent, MCTS worlds) prices e.g. Ogerpon-Wellspring's Ivy Cudgel as Water.
data::Type resolveMoveType(const data::MoveData& move, const Combatant& attacker,
                           data::Weather weather) {
    using data::Type;
    const std::string& speciesName = attacker.species.str();
    const auto speciesHas = [&](const char* fragment) {
        return data::containsStr(speciesName, fragment);
    };
    if (move.name == "Ivy Cudgel") {
        if (speciesHas("Wellspring")) return Type::Water;
        if (speciesHas("Hearthflame")) return Type::Fire;
        if (speciesHas("Cornerstone")) return Type::Rock;
        return Type::Grass;
    }
    if (move.name == "Raging Bull") {
        if (speciesHas("Paldea-Combat")) return Type::Fighting;
        if (speciesHas("Blaze")) return Type::Fire;
        if (speciesHas("Aqua")) return Type::Water;
        return move.type;
    }
    if (move.name == "Weather Ball") {
        if (weather == data::Weather::SunnyDay) return Type::Fire;
        if (weather == data::Weather::RainDance) return Type::Water;
        if (weather == data::Weather::Snow) return Type::Ice;
        if (weather == data::Weather::Sandstorm) return Type::Rock;
        return move.type;
    }
    if (move.name == "Tera Blast") {
        // Becomes the user's tera type once terastallized (regression: a +2
        // tera-Fighting Tera Blast priced as neutral Normal OHKO'd us). Tera
        // Stellar's typeless variant is priced as plain Normal.
        if (attacker.teraType != data::Type::None && attacker.teraType != data::Type::Stellar) {
            return attacker.teraType;
        }
        return move.type;
    }
    if (move.name == "Judgment") {
        // Arceus's plate type == the forme's sole type (Arceus-Fire is Fire).
        return attacker.types.empty() ? move.type : attacker.types[0];
    }
    if (move.name == "Revelation Dance") {
        // The user's current primary type (tera type once terastallized).
        if (attacker.teraType != data::Type::None && attacker.teraType != data::Type::Stellar) {
            return attacker.teraType;
        }
        return attacker.types.empty() ? move.type : attacker.types[0];
    }
    if (move.name == "Struggle") return Type::None;  // typeless
    if (move.name == "Aura Wheel") return speciesHas("Hangry") ? Type::Dark : Type::Electric;
    if (move.name == "Tera Starstorm" && speciesHas("Stellar")) return Type::Stellar;
    if (move.isSound && attacker.ability == "liquidvoice") return Type::Water;
    if (move.type == data::Type::Normal) {
        // -ate abilities retype Normal moves (and add 1.2x power, see the
        // BasePower chain).
        if (attacker.ability == "pixilate") return Type::Fairy;
        if (attacker.ability == "galvanize") return Type::Electric;
        if (attacker.ability == "aerilate") return Type::Flying;
        if (attacker.ability == "refrigerate") return Type::Ice;
    }
    return move.type;
}

}  // namespace

bool shieldBroken(const Combatant& mon) {
    const std::string& s = mon.species.str();
    return data::containsStr(s, "-Busted") || data::containsStr(s, "-Noice");
}

data::Type effectiveMoveType(const data::MoveData& move, const Combatant& attacker,
                             data::Weather weather) {
    return resolveMoveType(move, attacker, weather);
}

// Defender ability/item grants full immunity to this move. Type absorbers
// (heal/boost instead of damage — Earth Eater included), flag-based blockers
// (Bulletproof vs ballistic, Soundproof vs sound), and Good as Gold, which
// blanks every STATUS move aimed at the holder. Public: estimateDamage covers
// the damaging cases, but the sim's status-move path must consult this too.
bool defenderImmuneToMove(const Combatant& defender, const data::MoveData& move,
                          data::Type moveType) {
    const data::AbilityId a = defender.ability;
    if (moveType == data::Type::Ground &&
        (a == "levitate" || a == "eartheater" || defender.magnetRise ||
         heldItem(defender) == "airballoon")) {
        return true;
    }
    if (moveType == data::Type::Fire && (a == "flashfire" || a == "wellbakedbody")) return true;
    if (moveType == data::Type::Water &&
        (a == "waterabsorb" || a == "stormdrain" || a == "dryskin")) {
        return true;
    }
    if (moveType == data::Type::Electric &&
        (a == "voltabsorb" || a == "lightningrod" || a == "motordrive")) {
        return true;
    }
    if (moveType == data::Type::Grass && a == "sapsipper") return true;
    if (a == "bulletproof" && move.isBullet) return true;
    if (a == "soundproof" && move.isSound) return true;
    if (a == "windrider" && move.isWind) return true;
    // Queenly Majesty / Dazzling / Armor Tail block opposing priority moves.
    if ((a == "queenlymajesty" || a == "dazzling" || a == "armortail") && move.priority > 0 &&
        move.targetsFoe) {
        return true;
    }
    if (a == "goodasgold" && move.category == data::MoveCategory::Status && move.targetsFoe) {
        return true;
    }
    return false;
}

bool weatherNegated(const Combatant& a, const Combatant& b) {
    const auto negates = [](data::AbilityId ab) { return ab == "airlock" || ab == "cloudnine"; };
    return negates(a.ability) || negates(b.ability);
}

double moveAccuracy(const data::MoveData& move, data::Weather weather) {
    if (move.name == "Thunder" || move.name == "Hurricane") {
        if (weather == data::Weather::RainDance) return 1.0;
        if (weather == data::Weather::SunnyDay) return 0.5;
    }
    if (move.name == "Blizzard" && weather == data::Weather::Snow) return 1.0;
    if (weather == data::Weather::RainDance &&
        (move.name == "Bleakwind Storm" || move.name == "Wildbolt Storm" ||
         move.name == "Sandsear Storm")) {
        return 1.0;
    }
    return move.accuracyFraction();
}

double moveAccuracy(const data::MoveData& move, data::Weather weather, const Combatant& attacker) {
    if (attacker.ability == "noguard") return 1.0;
    if (move.name == "Toxic" && hasType(attacker.types, data::Type::Poison)) return 1.0;
    double acc = moveAccuracy(move, weather);
    if (acc >= 1.0 && move.accuracy < 0) return 1.0;  // "can't miss" stays exempt
    if (attacker.ability == "compoundeyes") acc *= 1.3;
    if (attacker.ability == "victorystar") acc *= 1.1;
    if (attacker.ability == "hustle" && move.category == data::MoveCategory::Physical) {
        acc *= 0.8;
    }
    if (heldItem(attacker) == "widelens") acc *= 1.1;
    return std::min(1.0, acc);
}

double moveAccuracy(const data::MoveData& move, data::Weather weather, const Combatant& attacker,
                    const Combatant& defender) {
    return defender.glaiveRush ? 1.0 : moveAccuracy(move, weather, attacker);
}

double critChance(const Combatant& attacker, const Combatant& defender,
                  const data::MoveData& move) {
    if (move.willCrit || move.category == data::MoveCategory::Status || move.damageIsLevel ||
        move.fixedDamage > 0) {
        return 0;
    }
    const bool breaks = attacker.ability == "moldbreaker" || attacker.ability == "teravolt" ||
                        attacker.ability == "turboblaze" || move.ignoreAbility;
    if (!breaks && (defender.ability == "shellarmor" || defender.ability == "battlearmor")) {
        return 0;
    }
    int stage = move.critRatio;
    if (attacker.ability == "superluck") ++stage;
    if (heldItem(attacker) == "scopelens" || heldItem(attacker) == "razorclaw") ++stage;
    if (attacker.ability == "merciless" &&
        (defender.status == data::Status::Psn || defender.status == data::Status::Tox)) {
        stage = 4;
    }
    return stage >= 4 ? 1.0 : stage == 3 ? 0.5 : stage == 2 ? 0.125 : 1.0 / 24.0;
}

uint64_t estimateDamageCalls() {
    return damageMemo().calls;
}

uint64_t estimateDamageMemoHits() {
    return damageMemo().hits;
}

void clearDamageMemo() {
    for (DamageMemo::Slot& slot : damageMemo().slots) slot.key = 0;
    for (DamageMemo::BestSlot& slot : damageMemo().bestSlots) slot.key = 0;
}

namespace {

// The defender's ability does not exist for this move: Mold Breaker /
// Teravolt / Turboblaze on the attacker, or an ignoreAbility move (Sunsteel
// Strike, Moongeist Beam, Photon Geyser) — but ONLY for abilities the data
// flags `breakable` (sim/battle.ts: the handler is skipped when
// flags.breakable && suppressingAbility). Immunities, halvers, Sturdy,
// Disguise, Ice Face, Unaware, Multiscale, Tera Shell ... are breakable; the
// four Ruin auras, Shadow Shield, Prism Armor and Full Metal Body are NOT
// (server: MB Iron Head vs Wo-Chien 67-79 either way; MB Crunch vs Shadow
// Shield Lunala stays halved). Items (Air Balloon) always apply.
bool ignoresAbility(const Combatant& attacker, const data::MoveData& move) {
    const data::AbilityId a = attacker.ability;
    if (a == "moldbreaker" || a == "teravolt" || a == "turboblaze") return true;
    return move.ignoreAbility;  // Sunsteel Strike / Moongeist Beam / Photon Geyser
}

bool abilityBroken(const Combatant& attacker, const data::MoveData& move,
                   data::AbilityId defenderAbility, const data::Dex& dex) {
    if (defenderAbility.empty() || !ignoresAbility(attacker, move)) return false;
    const data::AbilityData* ad = dex.ability(defenderAbility);
    return ad != nullptr && ad->breakable;
}

// Type-boosting held items: 1.2x base power on moves of the listed type.
// Species-locked items (plates, masks, the Origin-forme orbs, Soul Dew) only
// appear on their species in randbats, so no species check is needed here.
data::Type itemBoostedType(data::ItemId item) {
    static const std::unordered_map<data::ItemId, data::Type> kTable = {
        {"dracoplate", data::Type::Dragon},  {"flameplate", data::Type::Fire},
        {"earthplate", data::Type::Ground},  {"fistplate", data::Type::Fighting},
        {"meadowplate", data::Type::Grass},  {"toxicplate", data::Type::Poison},
        {"stoneplate", data::Type::Rock},    {"ironplate", data::Type::Steel},
        {"insectplate", data::Type::Bug},    {"dreadplate", data::Type::Dark},
        {"zapplate", data::Type::Electric},  {"pixieplate", data::Type::Fairy},
        {"skyplate", data::Type::Flying},    {"spookyplate", data::Type::Ghost},
        {"icicleplate", data::Type::Ice},    {"mindplate", data::Type::Psychic},
        {"splashplate", data::Type::Water},  {"silkscarf", data::Type::Normal},
        {"magnet", data::Type::Electric},    {"silverpowder", data::Type::Bug},
        {"charcoal", data::Type::Fire},      {"mysticwater", data::Type::Water},
        {"miracleseed", data::Type::Grass},  {"blackbelt", data::Type::Fighting},
        {"poisonbarb", data::Type::Poison},  {"softsand", data::Type::Ground},
        {"sharpbeak", data::Type::Flying},   {"twistedspoon", data::Type::Psychic},
        {"hardstone", data::Type::Rock},     {"spelltag", data::Type::Ghost},
        {"dragonfang", data::Type::Dragon},  {"blackglasses", data::Type::Dark},
        {"metalcoat", data::Type::Steel},    {"nevermeltice", data::Type::Ice},
        {"fairyfeather", data::Type::Fairy},
    };
    const auto it = kTable.find(item);
    return it == kTable.end() ? data::Type::None : it->second;
}

// Items the sim refuses to remove (Knock Off deals no bonus damage and the
// item stays): Arceus plates, Ogerpon masks, the Origin-forme orbs, the
// Rusted weapons, Booster Energy on a Paradox mon. (Sticky Hold keeps the
// item too, but Knock Off still hits it at 1.5x.)
bool itemUnremovableImpl(const Combatant& d) {
    const data::ItemId it = heldItem(d);
    if (it.empty()) return false;
    if (data::isPlateItem(it) && data::startsWith(d.species.str(), "Arceus")) return true;
    if (data::isMaskItem(it) && data::startsWith(d.species.str(), "Ogerpon")) return true;
    if (it == "rustedsword" || it == "rustedshield") return true;
    if (it == "adamantcrystal" || it == "lustrousglobe" || it == "griseouscore") return true;
    if (it == "boosterenergy") return true;  // only Paradox mons hold it
    return false;
}

// ---- computeDamage's chains, one named function each (Q14) ---------------
// Every helper is pure; computeDamage below strings them together in the
// sim's order: immunities, fixed damage, callbacks (variable base power),
// the Atk and Def stat chains, the BasePower chain, the base formula,
// weather / crit / STAB / type / burn, the ModifyDamage chain, hit count.

double weightOf(const Combatant& c) {
    return c.weightKg * (c.ability == "heavymetal" ? 2.0 : c.ability == "lightmetal" ? 0.5 : 1.0);
}

// Variable-power callbacks (basePowerCallback): 0 when the move has none.
int variableBasePower(const data::MoveData& move, const Combatant& attacker,
                      const Combatant& defender, data::Weather weather, const DamageContext& ctx) {
    int variablePower = 0;
    if (move.name == "Grass Knot" || move.name == "Low Kick") {
        // Defender WEIGHT based.
        const double w = weightOf(defender);
        variablePower = w >= 200   ? 120
                        : w >= 100 ? 100
                        : w >= 50  ? 80
                        : w >= 25  ? 60
                        : w >= 10  ? 40
                                   : 20;
    } else if (move.name == "Heavy Slam" || move.name == "Heat Crash") {
        // Weight RATIO attacker/defender.
        const double r = defender.weightKg > 0 ? weightOf(attacker) / weightOf(defender) : 0;
        variablePower = r >= 5 ? 120 : r >= 4 ? 100 : r >= 3 ? 80 : r >= 2 ? 60 : 40;
    } else if (move.name == "Stored Power" || move.name == "Power Trip") {
        // 20 + 20 per positive boost stage across ALL stats (regression: a
        // +2/+2/+2 Shell Smasher's 140-BP Stored Power was priced at its
        // listed 20 and swept five mons at rising eval).
        const auto& b = attacker.boosts;
        const int stages = std::max(0, b.atk) + std::max(0, b.def) + std::max(0, b.spa) +
                           std::max(0, b.spd) + std::max(0, b.spe);
        variablePower = 20 + 20 * stages;
    } else if (move.name == "Triple Axel" || move.name == "Triple Kick") {
        // basePowerCallback returns basePower * move.hit, so the three hits are
        // 20/40/60 (Axel) and 10/20/30 (Kick) — 120 and 60 total, not 3x the
        // listed 20/10. The multihit multiplier below scales ONE hit, so feed
        // it the per-hit average. Measured before this: Triple Axel was outside
        // the predicted range on 92.5% of 255 real uses, under-priced 13.3pp.
        variablePower = move.basePower * 2;  // (1+2+3)/3 = 2
    } else if (move.name == "Acrobatics") {
        // Doubles to 110 only when the user is KNOWN to hold nothing. Keying on
        // item.empty() treated every unpinned opponent as itemless and doubled
        // it: measured +26.4pp over-prediction across 228 real uses before this.
        variablePower = attacker.itemGone ? 110 : 55;
    } else if (move.name == "Electro Ball") {
        // Attacker/defender SPEED ratio (boosted stats; items/para ignored).
        const int atkSpe = boostedStat(attacker.stats.spe, attacker.boosts.spe);
        const int defSpe = std::max(1, boostedStat(defender.stats.spe, defender.boosts.spe));
        const double r = static_cast<double>(atkSpe) / defSpe;
        variablePower = r >= 4 ? 150 : r >= 3 ? 120 : r >= 2 ? 80 : r >= 1 ? 60 : 40;
    } else if (move.name == "Gyro Ball") {
        // min(150, floor(25 * targetSpeed / userSpeed) + 1).
        const int atkSpe = std::max(1, boostedStat(attacker.stats.spe, attacker.boosts.spe));
        const int defSpe = boostedStat(defender.stats.spe, defender.boosts.spe);
        variablePower = std::min(150, 25 * defSpe / atkSpe + 1);
    } else if (move.name == "Weather Ball") {
        // Doubles to 100 in any weather, on top of the type change.
        variablePower = weather == data::Weather::None ? move.basePower : move.basePower * 2;
    } else if (move.name == "Hex") {
        variablePower = defender.status == data::Status::None ? move.basePower : move.basePower * 2;
    } else if (move.name == "Eruption" || move.name == "Water Spout" ||
               move.name == "Dragon Energy") {
        // 150 * currentHP / maxHP, floored, minimum 1.
        variablePower = std::max(1, move.basePower * attacker.hpPercent / 100);
    } else if (move.name == "Rage Fist") {
        // 50 + 50 per time the user was hit by a move, capped at 350.
        variablePower = std::min(350, 50 + 50 * attacker.timesAttacked);
    } else if (move.name == "Stomping Tantrum" || move.name == "Temper Flare") {
        variablePower = attacker.lastMoveFailed ? move.basePower * 2 : move.basePower;
    } else if (move.name == "Lash Out") {
        variablePower = attacker.statsLoweredThisTurn ? move.basePower * 2 : move.basePower;
    } else if (move.name == "Payback" || move.name == "Avalanche") {
        // Doubled when the user moves after the target (Payback: not into a
        // target that switched in this turn; Avalanche: "damaged by the
        // target this turn", approximated the same way). Server: Ursaluna
        // Payback 79-94 moving last vs 40-48 moving first.
        variablePower =
            ctx.movesLast && !ctx.defenderSwitchedIn ? move.basePower * 2 : move.basePower;
    }
    return variablePower;
}

// The attacking stat after stages and the ModifyAtk / ModifySpA chain.
int attackStat(const Combatant& attacker, const Combatant& defender, data::Type moveType,
               bool physical, bool crit, bool bodyPress, bool foulPlay, data::Weather weather,
               const DamageContext& ctx) {
    int rawAtk = bodyPress  ? attacker.stats.def
                 : foulPlay ? defender.stats.atk
                 : physical ? attacker.stats.atk
                            : attacker.stats.spa;
    int atkStages = bodyPress  ? attacker.boosts.def
                    : foulPlay ? defender.boosts.atk
                    : physical ? attacker.boosts.atk
                               : attacker.boosts.spa;
    // Unaware defenders ignore the attacker's offensive stages (Foul Play
    // included: the target's own Atk stages are zeroed — server 97-115 into
    // a +2 Unaware Clodsire, same as +0); a crit ignores the attacker's
    // NEGATIVE stages.
    if (defender.ability == "unaware") atkStages = 0;
    if (crit) atkStages = std::max(0, atkStages);

    // Attack-side modifier chain (ModifyAtk / ModifySpA), applied after
    // boosts. Always the attacker's own — see above.
    int atkMod = kUnit;
    {
        const data::AbilityId srcAbility = attacker.ability;
        const data::ItemId srcItem = heldItem(attacker);
        if (physical && (srcAbility == "hugepower" || srcAbility == "purepower")) {
            atkMod = chainMod(atkMod, kMod2);
        }
        if (physical && srcAbility == "guts" && attacker.status != data::Status::None) {
            atkMod = chainMod(atkMod, kMod1p5);
        }
        if (physical && srcAbility == "hustle") atkMod = chainMod(atkMod, kMod1p5);
        if (physical && srcAbility == "toxicboost" &&
            (attacker.status == data::Status::Psn || attacker.status == data::Status::Tox)) {
            atkMod = chainMod(atkMod, kMod1p5);
        }
        if (!physical && srcAbility == "flareboost" && attacker.status == data::Status::Brn) {
            atkMod = chainMod(atkMod, kMod1p5);
        }
        if (physical && srcAbility == "slowstart" && !attacker.slowStartDone) {
            atkMod = chainMod(atkMod, kMod0p5);
        }
        if (attacker.flashFire && srcAbility == "flashfire" && moveType == data::Type::Fire)
            atkMod = chainMod(atkMod, kMod1p5);
        if (srcAbility == "waterbubble" && moveType == data::Type::Water)
            atkMod = chainMod(atkMod, kMod2);
        if (srcAbility == "transistor" && moveType == data::Type::Electric) {
            atkMod = chainMod(atkMod, kMod1p3);
        }
        if (srcAbility == "dragonsmaw" && moveType == data::Type::Dragon)
            atkMod = chainMod(atkMod, kMod1p5);
        if (srcAbility == "rockypayload" && moveType == data::Type::Rock)
            atkMod = chainMod(atkMod, kMod1p5);
        if (physical && srcAbility == "orichalcumpulse" && weather == data::Weather::SunnyDay) {
            atkMod = chainMod(atkMod, kMod1p33);
        }
        if (!physical && srcAbility == "hadronengine" && ctx.terrain == data::Terrain::Electric) {
            atkMod = chainMod(atkMod, kMod1p33);
        }
        // Protosynthesis / Quark Drive: 1.3x to the highest stat when active.
        const std::string paradox = paradoxBoostedStat(attacker, weather, ctx.terrain);
        if ((physical && paradox == "atk") || (!physical && paradox == "spa")) {
            atkMod = chainMod(atkMod, kMod1p3);
        }
        if (physical && srcItem == "choiceband") atkMod = chainMod(atkMod, kMod1p5);
        if (!physical && srcItem == "choicespecs") atkMod = chainMod(atkMod, kMod1p5);
        if (srcItem == "lightball") atkMod = chainMod(atkMod, kMod2);  // only on Pikachu
        // Ruin abilities: the opposing field aura (0.75 to the relevant stat).
        if (physical && defender.ability == "tabletsofruin") atkMod = chainMod(atkMod, kMod0p75);
        if (!physical && defender.ability == "vesselofruin") atkMod = chainMod(atkMod, kMod0p75);
        // Stakeout doubles the attacking stat into a target that switched in.
        if (attacker.ability == "stakeout" && ctx.defenderSwitchedIn) {
            atkMod = chainMod(atkMod, kMod2);
        }
        // Defender abilities the sim implements as attacker-stat halvers.
        if (defender.ability == "thickfat" &&
            (moveType == data::Type::Fire || moveType == data::Type::Ice)) {
            atkMod = chainMod(atkMod, kMod0p5);
        }
        if (defender.ability == "heatproof" && moveType == data::Type::Fire)
            atkMod = chainMod(atkMod, kMod0p5);
        if (defender.ability == "waterbubble" && moveType == data::Type::Fire)
            atkMod = chainMod(atkMod, kMod0p5);
        if (defender.ability == "purifyingsalt" && moveType == data::Type::Ghost) {
            atkMod = chainMod(atkMod, kMod0p5);
        }
    }
    return std::max(1, modify4096(boostedStat(rawAtk, atkStages), atkMod));
}

// The defending stat after stages and the ModifyDef / ModifySpD chain.
int defenseStat(const Combatant& attacker, const Combatant& defender, const data::MoveData& move,
                bool defendsWithDef, bool crit, data::Weather weather, const DamageContext& ctx) {
    const int rawDef = defendsWithDef ? defender.stats.def : defender.stats.spd;
    int defStages = defendsWithDef ? defender.boosts.def : defender.boosts.spd;
    // Unaware attackers ignore the defender's defensive stages; a crit ignores
    // the defender's POSITIVE stages; ignoreDefensive moves (Sacred Sword,
    // Darkest Lariat, Chip Away) ignore them all (server: Gallade Sacred
    // Sword 135-160 into Corviknight at +2, +0 and -2 alike).
    if (attacker.ability == "unaware") defStages = 0;
    if (crit) defStages = std::min(0, defStages);
    if (move.ignoreDefensive) defStages = 0;  // Sacred Sword / Darkest Lariat / Chip Away

    // Defense-side modifier chain (ModifyDef / ModifySpD).
    int defMod = kUnit;
    if (defendsWithDef && defender.ability == "furcoat") defMod = chainMod(defMod, kMod2);
    if (!defendsWithDef && heldItem(defender) == "assaultvest") defMod = chainMod(defMod, kMod1p5);
    if (heldItem(defender) == "eviolite" && defender.nfe) defMod = chainMod(defMod, kMod1p5);
    if (defendsWithDef && attacker.ability == "swordofruin") defMod = chainMod(defMod, kMod0p75);
    if (!defendsWithDef && attacker.ability == "beadsofruin") defMod = chainMod(defMod, kMod0p75);
    // Sand grants Rock-types 1.5x SpD; snow grants Ice-types 1.5x Def (gen 9).
    // Keyed on CURRENT typing: tera replaces the defensive types wholesale.
    const auto defenderHasType = [&](data::Type t) {
        return defender.teraType == data::Type::None || defender.teraType == data::Type::Stellar
                   ? hasType(defender.types, t)
                   : defender.teraType == t;
    };
    if (!defendsWithDef && weather == data::Weather::Sandstorm &&
        defenderHasType(data::Type::Rock)) {
        defMod = chainMod(defMod, kMod1p5);
    }
    if (defendsWithDef && weather == data::Weather::Snow && defenderHasType(data::Type::Ice)) {
        defMod = chainMod(defMod, kMod1p5);
    }
    const std::string defParadox = paradoxBoostedStat(defender, weather, ctx.terrain);
    if ((defendsWithDef && defParadox == "def") || (!defendsWithDef && defParadox == "spd")) {
        defMod = chainMod(defMod, kMod1p3);
    }
    return std::max(1, modify4096(boostedStat(rawDef, defStages), defMod));
}

// Base power after the callbacks, the BasePower modifier chain and the tera
// 60-BP floor.
int finalBasePower(const data::MoveData& move, const Combatant& attacker, const Combatant& defender,
                   data::Type moveType, int variablePower, int steps, bool facade,
                   data::Weather weather, const DamageContext& ctx) {
    // --- Base power: callbacks first, then the BasePower modifier chain. ---
    int basePower = variablePower > 0 ? variablePower : move.basePower;
    // Facade doubles against burn/poison/paralysis (and, below, is exempt from
    // burn's physical halving — otherwise the two cancel). Unmodelled before:
    // 240 real uses, 92.1% outside the predicted range, under-priced 35.6pp.
    if (facade && (attacker.status == data::Status::Brn || attacker.status == data::Status::Psn ||
                   attacker.status == data::Status::Tox || attacker.status == data::Status::Par)) {
        basePower *= 2;
    }
    // Solar Beam is halved in any non-sun weather.
    if (move.name == "Solar Beam" && weather != data::Weather::None &&
        weather != data::Weather::SunnyDay) {
        basePower = basePower / 2;
    }

    int bpMod = kUnit;
    // -ate abilities: Normal moves become the ability's type and get 1.2x.
    const bool ateBoost = move.type == data::Type::Normal && moveType != move.type &&
                          move.name != "Struggle" &&
                          (attacker.ability == "pixilate" || attacker.ability == "galvanize" ||
                           attacker.ability == "aerilate" || attacker.ability == "refrigerate");
    if (ateBoost) bpMod = chainMod(bpMod, kMod1p2);
    if (attacker.ability == "technician" && basePower <= 60) bpMod = chainMod(bpMod, kMod1p5);
    if (attacker.charged && moveType == data::Type::Electric) bpMod = chainMod(bpMod, kMod2);
    // Knock Off is 1.5x into a target actually holding something it can lose.
    // Keyed on itemGone, NOT item.empty(): the opponent's item is usually just
    // unknown, and in randbats every set carries one. Unremovable items
    // (Sticky Hold, plates, masks, ...) grant nothing. Measured over 2000
    // human replays before this existed: 3146 real Knock Offs, 82.6% landed
    // outside the predicted roll range, under-predicted by 7.1pp on average -
    // the single most-used move in the format.
    if (move.name == "Knock Off" && !defender.itemGone && !itemUnremovableImpl(defender)) {
        bpMod = chainMod(bpMod, kMod1p5);
    }
    if (attacker.ability == "strongjaw" && move.isBite) bpMod = chainMod(bpMod, kMod1p5);
    if (attacker.ability == "sharpness" && move.isSlicing) bpMod = chainMod(bpMod, kMod1p5);
    if (attacker.ability == "megalauncher" && move.isPulse) bpMod = chainMod(bpMod, kMod1p5);
    if (attacker.ability == "ironfist" && move.isPunch) bpMod = chainMod(bpMod, kMod1p2);
    if (attacker.ability == "toughclaws" && move.makesContact) bpMod = chainMod(bpMod, kMod1p3);
    if (attacker.ability == "reckless" && (move.recoilFraction > 0 || move.hasCrashDamage)) {
        bpMod = chainMod(bpMod, kMod1p2);
    }
    if (attacker.ability == "sandforce" && weather == data::Weather::Sandstorm &&
        (moveType == data::Type::Rock || moveType == data::Type::Ground ||
         moveType == data::Type::Steel)) {
        bpMod = chainMod(bpMod, kMod1p3);
    }
    if (attacker.ability == "sheerforce" && move.hasSecondaries) bpMod = chainMod(bpMod, kMod1p3);
    // Punk Rock: 1.3x on the user's sound moves (server: Toxtricity Boomburst
    // 133-157 vs 102-121 with Plus).
    if (attacker.ability == "punkrock" && move.isSound) bpMod = chainMod(bpMod, kMod1p3);
    // Analytic: 1.3x when no other active still has a move queued — the
    // user acts last (server: Magnezone Flash Cannon 127-150 last, 97-115
    // first).
    if (attacker.ability == "analytic" && ctx.movesLast) bpMod = chainMod(bpMod, kMod1p3);
    // Supreme Overlord: 1 + 0.1 per fainted teammate, capped at 5 (server:
    // Kingambit Kowtow Cleave 67-81 / 88-105 / 102-120 at 0 / 3 / 5 fallen).
    if (attacker.ability == "supremeoverlord" && ctx.attackerFallen > 0) {
        static const int kFallenMod[6] = {kUnit, kMod1p1, kMod1p2, kMod1p3, kMod1p4, kMod1p5};
        bpMod = chainMod(bpMod, kFallenMod[std::min(5, ctx.attackerFallen)]);
    }
    // Pinch abilities: 1.5x power on the matching type below 1/3 HP.
    if (attacker.hpPercent <= 33 &&
        ((attacker.ability == "blaze" && moveType == data::Type::Fire) ||
         (attacker.ability == "torrent" && moveType == data::Type::Water) ||
         (attacker.ability == "overgrow" && moveType == data::Type::Grass) ||
         (attacker.ability == "swarm" && moveType == data::Type::Bug))) {
        bpMod = chainMod(bpMod, kMod1p5);
    }
    // Type-boosting items (plates, Silk Scarf, ...), Ogerpon's masks (every
    // move), Soul Dew (Latias/Latios Psychic + Dragon), the Origin-forme orbs.
    {
        const data::Type boosted = itemBoostedType(heldItem(attacker));
        const bool mask = data::isMaskItem(heldItem(attacker)) &&
                          data::startsWith(attacker.species.str(), "Ogerpon");
        const bool soulDew = heldItem(attacker) == "souldew" &&
                             (moveType == data::Type::Psychic || moveType == data::Type::Dragon);
        const bool originOrb =
            ((heldItem(attacker) == "adamantcrystal" || heldItem(attacker) == "adamantorb") &&
             (moveType == data::Type::Steel || moveType == data::Type::Dragon)) ||
            ((heldItem(attacker) == "lustrousglobe" || heldItem(attacker) == "lustrousorb") &&
             (moveType == data::Type::Water || moveType == data::Type::Dragon)) ||
            ((heldItem(attacker) == "griseouscore" || heldItem(attacker) == "griseousorb") &&
             (moveType == data::Type::Ghost || moveType == data::Type::Dragon));
        if ((boosted != data::Type::None && boosted == moveType) || mask || soulDew || originOrb) {
            bpMod = chainMod(bpMod, kMod1p2);
        }
    }
    // Terrain: 1.3x for grounded attackers' matching moves; Grassy halves
    // Earthquake-class moves; Misty halves Dragon damage into grounded targets.
    if (ctx.terrain != data::Terrain::None) {
        const bool atkGrounded = isGroundedMon(attacker);
        if (atkGrounded &&
            ((ctx.terrain == data::Terrain::Electric && moveType == data::Type::Electric) ||
             (ctx.terrain == data::Terrain::Psychic && moveType == data::Type::Psychic) ||
             (ctx.terrain == data::Terrain::Grassy && moveType == data::Type::Grass))) {
            bpMod = chainMod(bpMod, kMod1p3);
        }
        if (ctx.terrain == data::Terrain::Grassy &&
            (move.name == "Earthquake" || move.name == "Bulldoze")) {
            bpMod = chainMod(bpMod, kMod0p5);
        }
        if (ctx.terrain == data::Terrain::Misty && moveType == data::Type::Dragon &&
            isGroundedMon(defender)) {
            bpMod = chainMod(bpMod, kMod0p5);
        }
        if (atkGrounded &&
            ((move.name == "Psyblade" && ctx.terrain == data::Terrain::Electric) ||
             (move.name == "Expanding Force" && ctx.terrain == data::Terrain::Psychic))) {
            bpMod = chainMod(bpMod, kMod1p5);
        }
    }
    if (move.name == "Hydro Steam" && weather == data::Weather::SunnyDay)
        bpMod = chainMod(bpMod, kMod1p5);
    if ((move.name == "Collision Course" || move.name == "Electro Drift") && steps > 0) {
        bpMod = chainMod(bpMod, kMod1p33);
    }
    if (defender.ability == "dryskin" && moveType == data::Type::Fire)
        bpMod = chainMod(bpMod, kMod1p25);
    basePower = std::max(1, modify4096(basePower, bpMod));
    // Tera 60-BP floor (battle-actions.ts getDamage): applied AFTER the
    // BasePower chain to a tera-type move under 60, unless the move has
    // priority, is multi-hit, or is a variable-power callback whose listed
    // power is 0 or 150 (Grass Knot / Low Kick / weight ratio / speed ratio /
    // Eruption class). Stored Power (20) and Acrobatics (55) DO get floored.
    // Server: Technician tera-Psychic Confusion 100-118 vs 80-96 plain —
    // 75/60, i.e. the floor saw the Technician-boosted 75, not the raw 50.
    const bool exemptCallback = variablePower > 0 && (move.basePower == 0 || move.basePower == 150);
    const bool teraBoosted = attacker.teraType == moveType || attacker.teraType == data::Type::Stellar;
    if (attacker.teraType != data::Type::None && teraBoosted && basePower < 60 &&
        move.priority <= 0 && move.expectedHits <= 1 && !move.variableMultihit && !exemptCallback) {
        basePower = 60;
    }
    return basePower;
}

// The ModifyDamage chain: screens, then the attacker's, then the defender's
// damage modifiers (Multiscale is per-hit and stays in computeDamage).
int damageModifier(const Combatant& attacker, const Combatant& defender, const data::MoveData& move,
                   data::Type moveType, bool physical, bool crit, int steps,
                   const DamageContext& ctx) {
    int dmgMod = kUnit;
    if (ctx.defenderSide && !crit && attacker.ability != "infiltrator") {
        const auto& sc = *ctx.defenderSide;
        if (sc.auroraVeil || (physical && sc.reflect) || (!physical && sc.lightScreen)) {
            dmgMod = chainMod(dmgMod, kMod0p5);
        }
    }
    if (heldItem(attacker) == "lifeorb") dmgMod = chainMod(dmgMod, kModLifeOrb);
    if (heldItem(attacker) == "expertbelt" && steps > 0) dmgMod = chainMod(dmgMod, kMod1p2);
    if (attacker.ability == "tintedlens" && steps < 0) dmgMod = chainMod(dmgMod, kMod2);
    if (attacker.ability == "sniper" && crit) dmgMod = chainMod(dmgMod, kMod1p5);
    if (defender.glaiveRush) dmgMod = chainMod(dmgMod, kMod2);
    if (defender.ability == "icescales" && !physical) dmgMod = chainMod(dmgMod, kMod0p5);
    if (defender.ability == "fluffy") {
        if (move.makesContact) dmgMod = chainMod(dmgMod, kMod0p5);
        if (moveType == data::Type::Fire) dmgMod = chainMod(dmgMod, kMod2);
    }
    if (defender.ability == "punkrock" && move.isSound) dmgMod = chainMod(dmgMod, kMod0p5);
    if ((defender.ability == "filter" || defender.ability == "solidrock" ||
         defender.ability == "prismarmor") &&
        steps > 0) {
        dmgMod = chainMod(dmgMod, kMod0p75);
    }
    return dmgMod;
}

// Expected number of hits of a multi-hit move.
double expectedHitCount(const data::MoveData& move, const Combatant& attacker,
                        data::Weather weather) {
    double expectedHits = move.expectedHits;
    if (move.variableMultihit) {
        if (attacker.ability == "skilllink")
            expectedHits = 5.0;
        else if (heldItem(attacker) == "loadeddice")
            expectedHits = 4.5;
    } else if (move.multiaccuracy) {
        if (heldItem(attacker) == "loadeddice") {
            if (move.name == "Population Bomb") expectedHits = 7.0;
        } else if (attacker.ability != "skilllink") {
            const double p = std::min(1.0, moveAccuracy(move, weather, attacker));
            if (move.name == "Triple Axel" || move.name == "Triple Kick") {
                // Hits are 1x/2x/3x the base: total = bp * (1 + 2p + 3p^2),
                // expressed in units of the 2x per-hit average fed above.
                expectedHits = (1.0 + 2.0 * p + 3.0 * p * p) / 2.0;
            } else {
                double sum = 0, pk = 1;
                for (int i = 0; i < static_cast<int>(move.expectedHits); ++i) {
                    sum += pk;
                    pk *= p;
                }
                expectedHits = sum;
            }
        }
    }
    return expectedHits;
}

// The full damage pipeline (uncached). Public estimateDamage wraps it with
// the thread-local memo above.
//
// Modifier placement mirrors the sim's three chains, each accumulated in
// 4096-fixed-point (chainMod) and applied once (modify4096):
//   - BasePower chain (Technician, type items, terrain, Sheer Force, ...)
//   - stat chains: boosts first (floor table), then Choice Band / Guts /
//     Assault Vest / Ruin auras / Thick Fat class as ModifyAtk/Def modifiers
//   - ModifyDamage chain (screens, Life Orb, Expert Belt, Multiscale, ...)
// Within a chain the sim orders handlers by effect priority and speed; we use
// a fixed order, which can differ from the sim by one HP on exact ties.
DamageEstimate computeDamage(const Combatant& attacker, const Combatant& defenderIn,
                             const data::MoveData& move, const data::Dex& dex,
                             const DamageContext& ctx) {
    DamageEstimate out;
    if (move.category == data::MoveCategory::Status) return out;

    // Terapagos: the predicted / announced ability is Tera Shift, the ability
    // that actually shields the Terastal forme is Tera Shell. One spelling
    // from here on.
    Combatant adjusted;
    const Combatant* defPtr = &defenderIn;
    if (defenderIn.ability == "terashift" &&
        !data::containsStr(defenderIn.species.str(), "Stellar")) {
        adjusted = defenderIn;
        adjusted.ability = "terashell";
        defPtr = &adjusted;
    }
    // Mold Breaker class / ignoreAbility moves: a BREAKABLE defender ability
    // is blanked for this move (the Ruin auras, Shadow Shield, Prism Armor
    // and Full Metal Body survive).
    if (abilityBroken(attacker, move, defPtr->ability, dex)) {
        if (defPtr != &adjusted) adjusted = defenderIn;
        adjusted.ability.clear();
        defPtr = &adjusted;
    }
    const Combatant& defender = *defPtr;

    // Air Lock / Cloud Nine on either active nullifies every weather effect
    // (a Rain-boosted Water gKO into a Golduck's Cloud Nine was 33% short).
    const data::Weather weather =
        weatherNegated(attacker, defender) ? data::Weather::None : ctx.weather;

    const data::Type moveType = resolveMoveType(move, attacker, weather);
    int steps = typeModSteps(moveType, move, attacker, defender, dex);
    if (steps == kImmune) return out;
    if (defenderImmuneToMove(defender, move, moveType)) return out;
    if (defender.ability == "wonderguard" && steps <= 0) return out;
    // Psychic Terrain blocks priority moves against grounded targets.
    if (move.priority > 0 && ctx.terrain == data::Terrain::Psychic && isGroundedMon(defender)) {
        return out;
    }
    // Poltergeist fails against a target that holds nothing.
    if (move.name == "Poltergeist" && defender.itemGone) return out;
    // Tera Shell (Terapagos-Terastal at full HP): nothing is better than
    // not-very-effective.
    if (defender.ability == "terashell" && defender.hpPercent >= 100 && steps >= 0) steps = -1;

    // Fixed-damage moves (Seismic Toss / Night Shade: the user's level; Dragon
    // Rage / Sonic Boom: a flat number) bypass every modifier — boosts, STAB,
    // effectiveness — but NOT the immunity checks above (Seismic Toss still
    // does 0 into Ghost). Regression: these were modeled as zero damage.
    if (move.damageIsLevel || move.fixedDamage > 0) {
        int dmg = move.damageIsLevel ? attacker.level : move.fixedDamage;
        if (defender.hpPercent >= 100 &&
            (defender.ability == "sturdy" || heldItem(defender) == "focussash")) {
            dmg = std::min(dmg, std::max(1, defender.stats.hp - 1));
        }
        out.minDamage = out.maxDamage = dmg;
        const double fixedMaxHp = std::max(1, defender.stats.hp);
        out.minPercent = out.maxPercent = dmg * 100.0 / fixedMaxHp;
        return out;
    }

    // Half-current-HP moves (Super Fang, Ruination): fixed-fraction, so they
    // bypass the modifier chain like the fixed-damage moves above — but the
    // type-immunity checks already ran (Super Fang is Normal: 0 into Ghost).
    if (move.name == "Super Fang" || move.name == "Ruination") {
        out.minPercent = out.maxPercent = defender.hpPercent / 2.0;
        const int halfHp = std::max(1, defender.stats.hp) * defender.hpPercent / 200;
        out.minDamage = out.maxDamage = halfHp;
        return out;
    }

    // Variable-power moves ship basePower 0 (or a placeholder) in the data;
    // resolve the real power here so they price like the moves they are
    // (regression: a Grass Knot Minun read as harmless and killed two mons).
    const int variablePower = variableBasePower(move, attacker, defender, weather, ctx);
    if (move.basePower <= 0 && variablePower <= 0) return out;

    bool physical = move.category == data::MoveCategory::Physical;
    // Tera Blast turns physical when the terastallized user's Attack beats
    // its Special Attack (boosts included, modifiers excluded — the sim's
    // getStat(stat, false, true)).
    if (move.name == "Tera Blast" && attacker.teraType != data::Type::None &&
        boostedStat(attacker.stats.atk, attacker.boosts.atk) >
            boostedStat(attacker.stats.spa, attacker.boosts.spa)) {
        physical = true;
    }
    if (moveType == data::Type::Stellar &&
        boostedStat(attacker.stats.atk, attacker.boosts.atk) >
            boostedStat(attacker.stats.spa, attacker.boosts.spa)) {
        physical = true;  // Tera Starstorm
    }
    // Photon Geyser reads the same comparison without needing a Tera.
    if (move.name == "Photon Geyser" && boostedStat(attacker.stats.atk, attacker.boosts.atk) >
                                            boostedStat(attacker.stats.spa, attacker.boosts.spa)) {
        physical = true;
    }
    // Shell Side Arm takes whichever side does more damage.
    if (move.name == "Shell Side Arm") {
        const double phys =
            static_cast<double>(boostedStat(attacker.stats.atk, attacker.boosts.atk)) /
            std::max(1, boostedStat(defender.stats.def, defender.boosts.def));
        const double spec =
            static_cast<double>(boostedStat(attacker.stats.spa, attacker.boosts.spa)) /
            std::max(1, boostedStat(defender.stats.spd, defender.boosts.spd));
        physical = phys > spec;
    }
    // Always-crit moves: 1.5x, the attacker's negative offensive stages and
    // the defender's positive defensive stages are ignored, screens are
    // bypassed. A random crit (critChance) is priced the same way when the
    // caller asks for it (ctx.crit).
    const bool crit = (move.willCrit || ctx.crit) && defender.ability != "shellarmor" &&
                      defender.ability != "battlearmor";

    // Stat-override moves (battle-actions.ts getDamage): the STAT and its
    // STAGES come from the override — Body Press: the user's Def + Def
    // stages; Foul Play: the target's Atk + the target's Atk stages — but the
    // modifier chain that follows is always the USER's ModifyAtk chain
    // (`runEvent('ModifyAtk', source, target, move, attack)`): the user's
    // Choice Band / Guts / Huge Power, the opposing Tablets of Ruin. No
    // Def-side modifier (Fur Coat, Eviolite, snow, Sword of Ruin) touches
    // Body Press, and none of the TARGET's items / abilities touch Foul Play.
    // Server vectors: Corviknight@Band Body Press 76-90 (plain 51-60), Fur
    // Coat / Eviolite / Sword-of-Ruin cases unchanged from plain; Foul Play
    // user@Band 160-189, target@Band 106-126 (plain), vs Huge Power 30-36.
    const bool bodyPress = move.name == "Body Press";
    const bool foulPlay = move.name == "Foul Play";

    const int atkStat =
        attackStat(attacker, defender, moveType, physical, crit, bodyPress, foulPlay, weather, ctx);

    // Psyshock / Psystrike / Secret Sword are special attacks that hit the
    // target's DEFENSE: everything Def-sided (stat, stages, Fur Coat, snow)
    // applies, everything SpD-sided (Assault Vest, Calm Mind stacks, sand)
    // does not. (Regression: a +6 SpD target shrugged off a priced Psyshock.)
    const bool targetsDef =
        move.name == "Psyshock" || move.name == "Psystrike" || move.name == "Secret Sword";
    const bool defendsWithDef = physical || targetsDef;

    const int defStat = defenseStat(attacker, defender, move, defendsWithDef, crit, weather, ctx);

    // Facade doubles against burn/poison/paralysis and is exempt from burn's
    // physical halving below (otherwise the two cancel).
    const bool facade = move.name == "Facade";
    const int basePower = finalBasePower(move, attacker, defender, moveType, variablePower, steps,
                                         facade, weather, ctx);

    // base = tr(tr(tr(tr(2L/5 + 2) * BP * Atk) / Def) / 50) + 2
    double base = tr(2.0 * attacker.level / 5.0 + 2.0);
    base = tr(base * basePower * atkStat);
    base = tr(base / defStat);
    base = tr(base / 50.0);
    base += 2.0;

    // Weather is a modifier applied BEFORE the random roll. Hydro Steam is
    // exempt from sun's Water penalty (it is boosted above instead).
    double weatherMod = 1.0;
    if (weather == data::Weather::RainDance) {
        weatherMod = moveType == data::Type::Water ? 1.5 : moveType == data::Type::Fire ? 0.5 : 1.0;
    } else if (weather == data::Weather::SunnyDay) {
        weatherMod = moveType == data::Type::Fire                                    ? 1.5
                     : (moveType == data::Type::Water && move.name != "Hydro Steam") ? 0.5
                                                                                     : 1.0;
    }
    if (weatherMod != 1.0) base = pokeRound(base * weatherMod);
    // Crit: 1.5x, floored, after weather and before the roll.
    if (crit) base = tr(base * 1.5);

    const double stab = stabMultiplier(attacker, move, moveType);
    const bool burned =
        physical && attacker.status == data::Status::Brn && attacker.ability != "guts" && !facade;

    // ModifyDamage chain: screens (bypassed by crits and Infiltrator), then
    // the attacker's, then the defender's damage modifiers.
    const int dmgMod =
        damageModifier(attacker, defender, move, moveType, physical, crit, steps, ctx);
    // Multiscale / Shadow Shield halve only the FIRST hit from full HP.
    const bool multiscale =
        (defender.ability == "multiscale" || defender.ability == "shadowshield") &&
        defender.hpPercent >= 100;

    // Multi-hit count: 2-5-hit moves average 3.1 hits, but Loaded Dice
    // guarantees 4-5 (4.5 avg) and Skill Link pins 5. Fixed-count moves
    // (Triple Axel's 3) are unaffected. Per-hit accuracy (Population Bomb /
    // Triple Axel: the move stops on the first miss) shrinks the expected
    // count given that the first hit landed; Loaded Dice skips those rolls
    // and makes Population Bomb 4-10 hits.
    const double expectedHits = expectedHitCount(move, attacker, weather);

    // Roll -> STAB -> type (repeated doubling/halving) -> burn -> the
    // ModifyDamage chain -> min 1, per hit.
    auto perHit = [&](int roll, bool firstHit) {
        double d = tr(base * roll / 100.0);
        if (stab != 1.0) d = pokeRound(d * stab);
        for (int i = 0; i < steps; ++i) d *= 2.0;
        for (int i = 0; i > steps; --i) d = tr(d / 2.0);
        if (burned) d = tr(d / 2.0);
        int mod = dmgMod;
        if (multiscale && firstHit) mod = chainMod(mod, kMod0p5);
        if (mod != kUnit) d = modify4096(static_cast<int>(d), mod);
        return d > 0.0 ? d : 1.0;
    };
    const double hits = std::max(1.0, expectedHits);
    auto total = [&](int roll) {
        const double first = perHit(roll, true);
        if (hits <= 1.0) return first;
        return first + tr(perHit(roll, false) * (hits - 1.0));
    };

    out.minDamage = static_cast<int>(total(85));
    out.maxDamage = static_cast<int>(total(100));
    // Sturdy / Focus Sash: cannot be taken from full HP to zero in one HIT.
    // Multi-hit moves break through: only the first hit is held at 1 HP (and
    // only when that hit alone would overkill from full); the remaining hits
    // land in full — Rock Blast into Sturdy is a KO, not a never-KO.
    if (defender.hpPercent >= 100 &&
        (defender.ability == "sturdy" || heldItem(defender) == "focussash")) {
        const int cap = std::max(1, defender.stats.hp - 1);
        const auto capped = [&](int roll, int totalDmg) {
            if (hits <= 1.0) return std::min(totalDmg, cap);
            const double first = perHit(roll, true);
            if (first < defender.stats.hp) return totalDmg;
            return static_cast<int>(cap + tr(perHit(roll, false) * (hits - 1.0)));
        };
        out.minDamage = capped(85, out.minDamage);
        out.maxDamage = capped(100, out.maxDamage);
    }
    // Disguise: an intact Mimikyu blocks the first hit outright — it only
    // loses 1/8 max HP busting the disguise (a "guaranteed KO" into fresh
    // Mimikyu is anything but). Later hits of a multi-hit move land in full.
    // Ice Face (Eiscue, not the Noice forme): the first PHYSICAL hit deals
    // nothing at all; special hits land and leave the face intact. Both
    // shields are `breakable` (Mold Breaker Iron Head into Eiscue 168-198).
    // `defender.ability` is already blank when the attacker breaks it.
    const std::string& defSpecies = defender.species.str();
    const bool disguise = data::startsWith(defSpecies, "Mimikyu") &&
                          (defender.ability.empty() || defender.ability == "disguise");
    const bool iceFace = physical && data::startsWith(defSpecies, "Eiscue") &&
                         !data::containsStr(defSpecies, "Noice") &&
                         (defender.ability.empty() || defender.ability == "iceface");
    if (!defender.disguiseBusted && (disguise || iceFace) &&
        !abilityBroken(attacker, move, "disguise", dex)) {
        const int bust = disguise ? std::max(1, defender.stats.hp / 8) : 0;
        if (hits <= 1.0) {
            out.minDamage = std::min(out.minDamage, bust);
            out.maxDamage = std::min(out.maxDamage, bust);
        } else {
            out.minDamage = bust + static_cast<int>(tr(perHit(85, false) * (hits - 1.0)));
            out.maxDamage = bust + static_cast<int>(tr(perHit(100, false) * (hits - 1.0)));
        }
    }
    const double maxHp = std::max(1, defender.stats.hp);
    out.minPercent = out.minDamage * 100.0 / maxHp;
    out.maxPercent = out.maxDamage * 100.0 / maxHp;
    out.effectivenessSteps = steps;
    return out;
}

}  // namespace

bool itemUnremovable(const Combatant& mon) {
    return mon.ability == "stickyhold" || itemUnremovableImpl(mon);
}

DamageEstimate estimateDamage(const Combatant& attacker, const Combatant& defender,
                              const data::MoveData& move, const data::Dex& dex,
                              const DamageContext& ctx) {
    DamageMemo& memo = damageMemo();
    ++memo.calls;
    // Status moves never reach the pipeline: skip the hash for the free path.
    if (move.category == data::MoveCategory::Status) return {};
#ifdef BOT_BENCH
    // CALC_MEMO_OFF: benchmarking switch so before/after A/Bs run on one
    // binary (MCTS_ITER_LOG + CALC_PROFILE against the same scenario).
    static const bool memoOff = std::getenv("CALC_MEMO_OFF") != nullptr;
    if (memoOff) return computeDamage(attacker, defender, move, dex, ctx);
#endif
    const uint64_t key = damageKey(attacker, defender, move, ctx);
    DamageMemo::Slot& slot = memo.slots[key & (DamageMemo::kSlots - 1)];
    if (slot.key == key) {
        ++memo.hits;
        return slot.est;
    }
    slot.est = computeDamage(attacker, defender, move, dex, ctx);
    slot.key = key;
    return slot.est;
}

double bestExpectedDamage(const Combatant& attacker, const Combatant& defender,
                          const data::MoveList& moves, const data::Dex& dex,
                          const DamageContext& ctx) {
    bool attackerHpExact = false, defenderHpExact = false;
    KeyMixer k;
    for (size_t i = 0; i < moves.size(); i += 2) {
        k.pair(moves[i].h, i + 1 < moves.size() ? moves[i + 1].h : 0);
    }
    for (const data::MoveId id : moves) {
        attackerHpExact = attackerHpExact || readsAttackerHp(id);
        defenderHpExact = defenderHpExact || readsDefenderHp(id);
    }
    hashCombatant(k, attacker, attackerHpExact ? attacker.hpPercent : (attacker.hpPercent <= 33));
    hashCombatant(k, defender, defenderHpExact ? defender.hpPercent : (defender.hpPercent >= 100));
    const SideConditions* side = ctx.defenderSide;
    k.pair(field(static_cast<int>(ctx.weather), 8, 0) | field(static_cast<int>(ctx.terrain), 8, 8) |
               field(ctx.movesLast, 1, 16) | field(ctx.defenderSwitchedIn, 1, 17) |
               field(side && side->reflect, 1, 18) | field(side && side->lightScreen, 1, 19) |
               field(side && side->auroraVeil, 1, 20) | field(ctx.attackerFallen, 8, 24),
           moves.size());
    DamageMemo::BestSlot& slot = damageMemo().bestSlots[k.h & (DamageMemo::kSlots - 1)];
    if (slot.key == k.h) return slot.best;
    double best = 0;
    for (const data::MoveId id : moves) {
        if (const data::MoveData* m = dex.move(id)) {
            // Future Sight hits once every three turns at most.
            const double share = m->delayed ? 1.0 / 3.0 : 1.0;
            best = std::max(best,
                            share * estimateDamage(attacker, defender, *m, dex, ctx).expected());
        }
    }
    slot = {k.h, best};
    return best;
}

double effectiveSpeed(const Combatant& mon, bool tailwind, data::Weather weather,
                      data::Terrain terrain) {
    double spe = boostedStat(mon.stats.spe, mon.boosts.spe);
    double mods = 1.0;
    if (tailwind) mods *= 2.0;
    if (heldItem(mon) == "choicescarf") mods *= 1.5;
    // Unburden: 2x once the held item is gone (consumed / knocked off) —
    // keyed on itemGone, never on item.empty() (an unknown item is an item).
    if (mon.ability == "unburden" && mon.itemGone) mods *= 2.0;
    // Protosynthesis / Quark Drive: 1.5x Speed when Speed is the stat they
    // pick (otherwise the boost lands on an attacking/defending stat instead).
    if (paradoxBoostedStat(mon, weather, terrain) == "spe") mods *= 1.5;
    if ((mon.ability == "swiftswim" && weather == data::Weather::RainDance) ||
        (mon.ability == "chlorophyll" && weather == data::Weather::SunnyDay) ||
        (mon.ability == "sandrush" && weather == data::Weather::Sandstorm) ||
        (mon.ability == "slushrush" && weather == data::Weather::Snow) ||
        (mon.ability == "surgesurfer" && terrain == data::Terrain::Electric)) {
        mods *= 2.0;
    } else if (mon.ability == "quickfeet" && mon.status != data::Status::None) {
        mods *= 1.5;
    }
    if (mon.ability == "slowstart" && !mon.slowStartDone) mods *= 0.5;
    if (mods != 1.0) spe = pokeRound(spe * mods);
    if (mon.status == data::Status::Par && mon.ability != "quickfeet") {
        spe = tr(spe / 2.0);  // paralysis applies last
    }
    return spe;
}

}  // namespace battle::calc
