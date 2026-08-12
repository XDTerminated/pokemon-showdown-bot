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
//   - pokeRound (round half DOWN): "modifier"-class multipliers — weather,
//     STAB, burn, screens
// Every multiplier we use is a multiple of 0.5, which doubles represent
// exactly, so double math with these two roundings matches the integer sim.

namespace battle::calc {

namespace {

double tr(double x) {
    return std::floor(x);
}

double pokeRound(double x) {
    return std::ceil(x - 0.5);  // 91.5 -> 91, 91.6 -> 92
}

// floor(stat * num/den) with the exact stage fractions from the boost table.
int boostedStat(int stat, int stage) {
    if (stage > 6) stage = 6;
    if (stage < -6) stage = -6;
    return stage >= 0 ? (stat * (2 + stage)) / 2 : (stat * 2) / (2 - stage);
}

bool hasType(const std::vector<std::string>& types, const std::string& t) {
    for (const auto& x : types) {
        if (x == t) return true;
    }
    return false;
}

constexpr int kImmune = -100;

// --- Damage memo (thread-local; see calc.h) ---
//
// estimateDamage is pure in its inputs, and the searches (MCTS playouts, the
// endgame solver, maximin) recompute the same matchups thousands of times per
// decision. The memo keys on EVERYTHING the function reads:
//   - both Combatants, every field: level, species, stats, types, teraType,
//     boosts, status, hpPercent, ability, item, nfe, weightKg, disguiseBusted
//     (hashing the whole struct is cheaper than proving per-field relevance
//     and can never go stale when the calc grows a new field READER — only a
//     new Combatant FIELD needs a hasher update, flagged below)
//   - the move's identity and every field the calc consults: name (drives all
//     the name-special-cased moves), type, category, basePower, priority,
//     fixedDamage, damageIsLevel, expectedHits, variableMultihit, contact/
//     bite/punch/slicing/pulse/bullet/sound flags, targetsFoe, and the
//     secondary-effect chances (Sheer Force's hasSecondaryEffect())
//   - ctx: weather, terrain, defenderSwitchedIn, and the three screen
//     booleans actually read off defenderSide
// Deliberately EXCLUDED (documented, not oversight):
//   - move.accuracy and the selfBoost*/inflictsStatus/heals/recoil/drain
//     fields: estimateDamage never reads them (accuracy and side effects are
//     applied by the callers)
//   - the Dex: one dex per process; type chart and species data are static
//   - SideConditions beyond reflect/lightScreen/auroraVeil: hazards never
//     enter the damage formula
// 64-bit FNV-1a; collisions are astronomically unlikely and accepted.
thread_local uint64_t g_estimateCalls = 0;
thread_local uint64_t g_estimateMemoHits = 0;
thread_local std::unordered_map<uint64_t, DamageEstimate> g_damageMemo;
constexpr size_t kDamageMemoCap = 1u << 20;  // hard bound; cleared per search too

// Word-at-a-time mixer (boost::hash_combine's 64-bit form). Byte-wise FNV-1a
// cost more than the calc it was saving on simple matchups — the key covers
// ~250 bytes, so the hash must chew 8 bytes per step to stay profitable.
struct Fnv1a {
    uint64_t h = 1469598103934665603ull;
    void word(uint64_t w) {
        h ^= w + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    }
    void bytes(const void* p, size_t n) {
        const unsigned char* c = static_cast<const unsigned char*>(p);
        uint64_t w;
        while (n >= 8) {
            std::memcpy(&w, c, 8);
            word(w);
            c += 8;
            n -= 8;
        }
        if (n > 0) {
            w = 0;
            std::memcpy(&w, c, n);
            word(w ^ (static_cast<uint64_t>(n) << 56));
        }
    }
    void num(int64_t v) { word(static_cast<uint64_t>(v)); }
    void real(double v) {
        uint64_t w;
        std::memcpy(&w, &v, sizeof w);
        word(w);
    }
    void str(const std::string& s) {
        bytes(s.data(), s.size());
        num(0x1F);  // length/field separator: "ab","c" != "a","bc"
    }
};

// NOTE: update when Combatant grows a field (see the memo contract above).
void hashCombatant(Fnv1a& k, const Combatant& c) {
    k.num(c.level);
    k.str(c.species);
    k.num(c.stats.hp);
    k.num(c.stats.atk);
    k.num(c.stats.def);
    k.num(c.stats.spa);
    k.num(c.stats.spd);
    k.num(c.stats.spe);
    for (const auto& t : c.types) k.str(t);
    k.num(-2);  // types list terminator
    k.str(c.teraType);
    k.num(c.boosts.atk);
    k.num(c.boosts.def);
    k.num(c.boosts.spa);
    k.num(c.boosts.spd);
    k.num(c.boosts.spe);
    k.str(c.status);
    k.num(c.hpPercent);
    k.str(c.ability);
    k.str(c.item);
    k.num(c.itemGone);  // distinct from item: two mons differ on Knock Off alone
    k.num(c.nfe);
    k.real(c.weightKg);
    k.num(c.disguiseBusted);
}

uint64_t damageKey(const Combatant& attacker, const Combatant& defender,
                   const data::MoveData& move, const DamageContext& ctx) {
    Fnv1a k;
    hashCombatant(k, attacker);
    hashCombatant(k, defender);
    k.str(move.name);
    k.str(move.type);
    k.num(static_cast<int>(move.category));
    k.num(move.basePower);
    k.num(move.priority);
    k.num(move.fixedDamage);
    k.num(move.damageIsLevel);
    k.real(move.expectedHits);
    k.num((move.variableMultihit << 8) | (move.makesContact << 7) |
          (move.isBite << 6) | (move.isPunch << 5) | (move.isSlicing << 4) |
          (move.isPulse << 3) | (move.isBullet << 2) | (move.isSound << 1) |
          move.targetsFoe);
    k.real(move.secondaryChance);
    k.real(move.flinchChance);
    k.real(move.targetDropChance);
    k.str(ctx.weather);
    k.str(ctx.terrain);
    const bool reflect = ctx.defenderSide && ctx.defenderSide->reflect;
    const bool lightScreen = ctx.defenderSide && ctx.defenderSide->lightScreen;
    const bool auroraVeil = ctx.defenderSide && ctx.defenderSide->auroraVeil;
    k.num((ctx.defenderSwitchedIn << 3) | (reflect << 2) | (lightScreen << 1) |
          auroraVeil);
    return k.h;
}

// Type effectiveness as doubling steps: +1 per 2x, -1 per 0.5x, immune sentinel.
int typeModSteps(const std::string& moveType, const Combatant& defender,
                 const data::Dex& dex) {
    // Terastallization replaces the defensive typing with the tera type alone.
    const std::vector<std::string> teraTypes =
        defender.teraType.empty() ? std::vector<std::string>{}
                                  : std::vector<std::string>{defender.teraType};
    const std::vector<std::string>& defTypes =
        defender.teraType.empty() ? defender.types : teraTypes;
    int steps = 0;
    for (const auto& t : defTypes) {
        const double eff = dex.effectiveness(moveType, {t});
        if (eff == 0.0) return kImmune;
        if (eff == 2.0) ++steps;
        if (eff == 0.5) --steps;
    }
    return steps;
}

}  // namespace

Stats estimateRandbatsStats(const data::BaseStats& base, int level) {
    // 85 EVs / 31 IVs / neutral nature (floor(85/4) = 21):
    //   non-HP = floor((2B + 52) * L / 100) + 5
    //   HP     = floor((2B + 52) * L / 100) + L + 10   (the +100 inside the
    //            official formula contributes exactly +L)
    auto statOf = [level](int b, bool isHp) {
        int core = (2 * b + 52) * level / 100;
        return isHp ? core + level + 10 : core + 5;
    };
    Stats s;
    s.hp = statOf(base.hp, true);
    s.atk = statOf(base.atk, false);
    s.def = statOf(base.def, false);
    s.spa = statOf(base.spa, false);
    s.spd = statOf(base.spd, false);
    s.spe = statOf(base.spe, false);
    return s;
}

double boostMultiplier(int stage) {
    return stage >= 0 ? (2.0 + stage) / 2.0 : 2.0 / (2.0 - stage);
}

bool isGroundedMon(const Combatant& mon) {
    if (!mon.teraType.empty()) {
        if (mon.teraType == "Flying") return false;
    } else {
        for (const auto& t : mon.types) {
            if (t == "Flying") return false;
        }
    }
    return mon.ability != "levitate" && mon.item != "airballoon";
}

double effectivenessVs(const std::string& moveType, const Combatant& defender,
                       const data::Dex& dex) {
    if (!defender.teraType.empty()) return dex.effectiveness(moveType, {defender.teraType});
    return dex.effectiveness(moveType, defender.types);
}

// STAB: 1.5 for original types; tera doubles it to 2.0 only when the tera type
// matches an original type; tera into a new type gives that type 1.5 while
// original types keep their 1.5. (Adaptability etc. ignored.)
static double stabMultiplier(const Combatant& attacker, const std::string& moveType) {
    const bool originalType = hasType(attacker.types, moveType);
    if (!attacker.teraType.empty() && attacker.teraType == moveType) {
        return originalType ? 2.0 : 1.5;
    }
    return originalType ? 1.5 : 1.0;
}

namespace {

// data/moves.json stores one fixed type per move, but a few moves change type
// with the user's form or the weather. Resolved here so every caller (search,
// agent, MCTS worlds) prices e.g. Ogerpon-Wellspring's Ivy Cudgel as Water.
std::string resolveMoveType(const data::MoveData& move, const Combatant& attacker,
                            const std::string& weather) {
    const auto speciesHas = [&](const char* fragment) {
        return attacker.species.find(fragment) != std::string::npos;
    };
    if (move.name == "Ivy Cudgel") {
        if (speciesHas("Wellspring")) return "Water";
        if (speciesHas("Hearthflame")) return "Fire";
        if (speciesHas("Cornerstone")) return "Rock";
        return "Grass";
    }
    if (move.name == "Raging Bull") {
        if (speciesHas("Paldea-Combat")) return "Fighting";
        if (speciesHas("Blaze")) return "Fire";
        if (speciesHas("Aqua")) return "Water";
        return move.type;
    }
    if (move.name == "Weather Ball") {
        if (weather == "SunnyDay") return "Fire";
        if (weather == "RainDance") return "Water";
        if (weather == "Snow" || weather == "Hail") return "Ice";
        if (weather == "Sandstorm") return "Rock";
        return move.type;
    }
    if (move.name == "Tera Blast") {
        // Becomes the user's tera type once terastallized (regression: a +2
        // tera-Fighting Tera Blast priced as neutral Normal OHKO'd us).
        if (!attacker.teraType.empty()) return attacker.teraType;
        return move.type;
    }
    return move.type;
}

}  // namespace

// Defender ability/item grants full immunity to this move. Type absorbers
// (heal/boost instead of damage — Earth Eater included), flag-based blockers
// (Bulletproof vs ballistic, Soundproof vs sound), and Good as Gold, which
// blanks every STATUS move aimed at the holder. Public: estimateDamage covers
// the damaging cases, but the sim's status-move path must consult this too.
bool defenderImmuneToMove(const Combatant& defender, const data::MoveData& move,
                          const std::string& moveType) {
    const std::string& a = defender.ability;
    if (moveType == "Ground" &&
        (a == "levitate" || a == "eartheater" || defender.item == "airballoon")) {
        return true;
    }
    if (moveType == "Fire" && (a == "flashfire" || a == "wellbakedbody")) return true;
    if (moveType == "Water" &&
        (a == "waterabsorb" || a == "stormdrain" || a == "dryskin")) {
        return true;
    }
    if (moveType == "Electric" &&
        (a == "voltabsorb" || a == "lightningrod" || a == "motordrive")) {
        return true;
    }
    if (moveType == "Grass" && a == "sapsipper") return true;
    if (a == "bulletproof" && move.isBullet) return true;
    if (a == "soundproof" && move.isSound) return true;
    if (a == "goodasgold" && move.category == data::MoveCategory::Status &&
        move.targetsFoe) {
        return true;
    }
    return false;
}

bool weatherNegated(const Combatant& a, const Combatant& b) {
    const auto negates = [](const std::string& ab) {
        return ab == "airlock" || ab == "cloudnine";
    };
    return negates(a.ability) || negates(b.ability);
}

double moveAccuracy(const data::MoveData& move, const std::string& weather) {
    if (move.name == "Thunder" || move.name == "Hurricane") {
        if (weather == "RainDance") return 1.0;
        if (weather == "SunnyDay") return 0.5;
    }
    if (move.name == "Blizzard" && (weather == "Snow" || weather == "Hail")) return 1.0;
    return move.accuracyFraction();
}

uint64_t estimateDamageCalls() {
    return g_estimateCalls;
}

uint64_t estimateDamageMemoHits() {
    return g_estimateMemoHits;
}

void clearDamageMemo() {
    g_damageMemo.clear();
}

namespace {

// The full damage pipeline (uncached). Public estimateDamage wraps it with
// the thread-local memo above.
DamageEstimate computeDamage(const Combatant& attacker, const Combatant& defender,
                             const data::MoveData& move, const data::Dex& dex,
                             const DamageContext& ctx) {
    DamageEstimate out;
    if (move.category == data::MoveCategory::Status) return out;

    // Air Lock / Cloud Nine on either active nullifies every weather effect
    // (a Rain-boosted Water gKO into a Golduck's Cloud Nine was 33% short).
    const std::string weather = weatherNegated(attacker, defender) ? "" : ctx.weather;

    const std::string moveType = resolveMoveType(move, attacker, weather);
    const int steps = typeModSteps(moveType, defender, dex);
    if (steps == kImmune) return out;
    if (defenderImmuneToMove(defender, move, moveType)) return out;
    if (defender.ability == "wonderguard" && steps <= 0) return out;
    // Psychic Terrain blocks priority moves against grounded targets.
    if (move.priority > 0 && ctx.terrain == "psychicterrain" && isGroundedMon(defender)) {
        return out;
    }

    // Fixed-damage moves (Seismic Toss / Night Shade: the user's level; Dragon
    // Rage / Sonic Boom: a flat number) bypass every modifier — boosts, STAB,
    // effectiveness — but NOT the immunity checks above (Seismic Toss still
    // does 0 into Ghost). Regression: these were modeled as zero damage.
    if (move.damageIsLevel || move.fixedDamage > 0) {
        int dmg = move.damageIsLevel ? attacker.level : move.fixedDamage;
        if (defender.hpPercent >= 100 &&
            (defender.ability == "sturdy" || defender.item == "focussash")) {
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

    // Variable-power moves ship basePower 0 in the data; resolve the real
    // power here so they price like the moves they are (regression: a Grass
    // Knot Minun read as harmless and killed two mons).
    int variablePower = 0;
    if (move.name == "Grass Knot" || move.name == "Low Kick") {
        // Defender WEIGHT based.
        const double w = defender.weightKg;
        variablePower = w >= 200 ? 120
                      : w >= 100 ? 100
                      : w >= 50  ? 80
                      : w >= 25  ? 60
                      : w >= 10  ? 40
                                 : 20;
    } else if (move.name == "Heavy Slam" || move.name == "Heat Crash") {
        // Weight RATIO attacker/defender.
        const double r = defender.weightKg > 0 ? attacker.weightKg / defender.weightKg : 0;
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
    }
    if (move.basePower <= 0 && variablePower <= 0) return out;

    const bool physical = move.category == data::MoveCategory::Physical;

    // Stat-override moves: Body Press attacks with the user's Defense;
    // Foul Play attacks with the TARGET's Attack (and its boosts).
    const bool bodyPress = move.name == "Body Press";
    const bool foulPlay = move.name == "Foul Play";

    int rawAtk = bodyPress   ? attacker.stats.def
                 : foulPlay  ? defender.stats.atk
                 : physical  ? attacker.stats.atk
                             : attacker.stats.spa;
    // Attacker ability/item stat modifiers (approximated as flat stat mods).
    if (physical && (attacker.ability == "hugepower" || attacker.ability == "purepower")) {
        rawAtk *= 2;
    }
    if (physical && attacker.ability == "guts" && !attacker.status.empty()) {
        rawAtk = rawAtk * 3 / 2;
    }
    if (attacker.ability == "waterbubble" && moveType == "Water") rawAtk *= 2;
    if (attacker.ability == "transistor" && moveType == "Electric") {
        rawAtk = rawAtk * 13 / 10;
    }
    if (physical && attacker.item == "choiceband") rawAtk = rawAtk * 3 / 2;
    if (!physical && attacker.item == "choicespecs") rawAtk = rawAtk * 3 / 2;
    if (attacker.item == "lightball") rawAtk *= 2;  // only appears on Pikachu
    // Ruin abilities: the opposing field aura (0.75 to the relevant stat).
    if (physical && defender.ability == "tabletsofruin") rawAtk = rawAtk * 3 / 4;
    if (!physical && defender.ability == "vesselofruin") rawAtk = rawAtk * 3 / 4;

    // Unaware defenders ignore the attacker's offensive stages.
    const int atkStages = defender.ability == "unaware" ? 0
                          : bodyPress                   ? attacker.boosts.def
                          : foulPlay                    ? defender.boosts.atk
                          : physical                    ? attacker.boosts.atk
                                                        : attacker.boosts.spa;
    const int atkStat = boostedStat(rawAtk, atkStages);

    // Psyshock / Psystrike / Secret Sword are special attacks that hit the
    // target's DEFENSE: everything Def-sided (stat, stages, Fur Coat, snow)
    // applies, everything SpD-sided (Assault Vest, Calm Mind stacks, sand)
    // does not. (Regression: a +6 SpD target shrugged off a priced Psyshock.)
    const bool targetsDef = move.name == "Psyshock" || move.name == "Psystrike" ||
                            move.name == "Secret Sword";
    const bool defendsWithDef = physical || targetsDef;

    int rawDef = defendsWithDef ? defender.stats.def : defender.stats.spd;
    if (defendsWithDef && defender.ability == "furcoat") rawDef *= 2;
    if (!defendsWithDef && defender.item == "assaultvest") rawDef = rawDef * 3 / 2;
    if (defender.item == "eviolite" && defender.nfe) rawDef = rawDef * 3 / 2;
    if (defendsWithDef && attacker.ability == "swordofruin") rawDef = rawDef * 3 / 4;
    if (!defendsWithDef && attacker.ability == "beadsofruin") rawDef = rawDef * 3 / 4;

    // Unaware attackers ignore the defender's defensive stages.
    const int defStages =
        attacker.ability == "unaware"
            ? 0
            : (defendsWithDef ? defender.boosts.def : defender.boosts.spd);
    int defStat = boostedStat(rawDef, defStages);
    // Sand grants Rock-types 1.5x SpD; snow grants Ice-types 1.5x Def (gen 9).
    // Keyed on CURRENT typing: tera replaces the defensive types wholesale.
    const auto defenderHasType = [&](const char* t) {
        return defender.teraType.empty() ? hasType(defender.types, t)
                                         : defender.teraType == t;
    };
    if (!defendsWithDef && weather == "Sandstorm" && defenderHasType("Rock")) {
        defStat = defStat * 3 / 2;
    }
    if (defendsWithDef && weather == "Snow" && defenderHasType("Ice")) {
        defStat = defStat * 3 / 2;
    }
    if (defStat < 1) defStat = 1;

    // Terastallized attackers get a minimum 60 BP on weak tera-type moves.
    int basePower = variablePower > 0 ? variablePower : move.basePower;
    if (!attacker.teraType.empty() && attacker.teraType == moveType && basePower < 60 &&
        move.priority <= 0) {
        basePower = 60;
    }
    // Facade doubles against burn/poison/paralysis (and, below, is exempt from
    // burn's physical halving — otherwise the two cancel). Unmodelled before:
    // 240 real uses, 92.1% outside the predicted range, under-priced 35.6pp.
    const bool facade = move.name == "Facade";
    if (facade && (attacker.status == "brn" || attacker.status == "psn" ||
                   attacker.status == "tox" || attacker.status == "par")) {
        basePower *= 2;
    }
    // Knock Off is 1.5x into a target actually holding something it can lose.
    // Keyed on itemGone, NOT item.empty(): the opponent's item is usually just
    // unknown, and in randbats every set carries one. Sticky Hold makes the
    // item unremovable, so the boost does not apply. Measured over 2000 human
    // replays before this existed: 3146 real Knock Offs, 82.6% landed outside
    // the predicted roll range, under-predicted by 7.1pp on average - the
    // single most-used move in the format.
    if (move.name == "Knock Off" && !defender.itemGone &&
        defender.ability != "stickyhold") {
        basePower = basePower * 3 / 2;
    }
    if (attacker.ability == "technician" && basePower <= 60) basePower = basePower * 3 / 2;
    if (attacker.ability == "strongjaw" && move.isBite) basePower = basePower * 3 / 2;
    if (attacker.ability == "sharpness" && move.isSlicing) basePower = basePower * 3 / 2;
    if (attacker.ability == "megalauncher" && move.isPulse) basePower = basePower * 3 / 2;
    if (attacker.ability == "ironfist" && move.isPunch) basePower = basePower * 6 / 5;
    if (attacker.ability == "toughclaws" && move.makesContact) basePower = basePower * 13 / 10;
    // Pinch abilities: 1.5x power on the matching type below 1/3 HP.
    if (attacker.hpPercent <= 33 &&
        ((attacker.ability == "blaze" && moveType == "Fire") ||
         (attacker.ability == "torrent" && moveType == "Water") ||
         (attacker.ability == "overgrow" && moveType == "Grass") ||
         (attacker.ability == "swarm" && moveType == "Bug"))) {
        basePower = basePower * 3 / 2;
    }

    // base = tr(tr(tr(tr(2L/5 + 2) * BP * Atk) / Def) / 50) + 2
    double base = tr(2.0 * attacker.level / 5.0 + 2.0);
    base = tr(base * basePower * atkStat);
    base = tr(base / defStat);
    base = tr(base / 50.0);
    base += 2.0;

    // Weather is a modifier applied BEFORE the random roll.
    double weatherMod = 1.0;
    if (weather == "RainDance") {
        weatherMod = moveType == "Water" ? 1.5 : moveType == "Fire" ? 0.5 : 1.0;
    } else if (weather == "SunnyDay") {
        weatherMod = moveType == "Fire" ? 1.5 : moveType == "Water" ? 0.5 : 1.0;
    }
    if (weatherMod != 1.0) base = pokeRound(base * weatherMod);

    double stab = stabMultiplier(attacker, moveType);
    if (attacker.ability == "adaptability" && stab >= 1.5) stab = stab == 2.0 ? 2.25 : 2.0;
    const bool burned = physical && attacker.status == "brn" &&
                        attacker.ability != "guts" && !facade;
    bool screened = false;
    if (ctx.defenderSide) {
        const auto& sc = *ctx.defenderSide;
        screened = sc.auroraVeil || (physical && sc.reflect) || (!physical && sc.lightScreen);
    }

    // Final-modifier chain from abilities/items (approximate placement).
    double finalMod = 1.0;
    // Terrain: 1.3x for grounded attackers' matching moves; Grassy halves
    // Earthquake-class moves; Misty halves Dragon damage into grounded targets.
    if (!ctx.terrain.empty()) {
        const bool atkGrounded = isGroundedMon(attacker);
        if (atkGrounded &&
            ((ctx.terrain == "electricterrain" && moveType == "Electric") ||
             (ctx.terrain == "psychicterrain" && moveType == "Psychic") ||
             (ctx.terrain == "grassyterrain" && moveType == "Grass"))) {
            finalMod *= 1.3;
        }
        if (ctx.terrain == "grassyterrain" &&
            (move.name == "Earthquake" || move.name == "Bulldoze")) {
            finalMod *= 0.5;
        }
        if (ctx.terrain == "mistyterrain" && moveType == "Dragon" &&
            isGroundedMon(defender)) {
            finalMod *= 0.5;
        }
    }
    if (attacker.item == "lifeorb") finalMod *= 1.3;
    if (attacker.item == "expertbelt" && steps > 0) finalMod *= 1.2;
    if (attacker.ability == "sheerforce" && move.hasSecondaryEffect()) finalMod *= 1.3;
    if (attacker.ability == "tintedlens" && steps < 0) finalMod *= 2.0;
    if (attacker.ability == "stakeout" && ctx.defenderSwitchedIn) finalMod *= 2.0;
    if (defender.ability == "purifyingsalt" && moveType == "Ghost") finalMod *= 0.5;
    if ((defender.ability == "multiscale" || defender.ability == "shadowshield") &&
        defender.hpPercent >= 100) {
        finalMod *= 0.5;
    }
    if (defender.ability == "icescales" && !physical) finalMod *= 0.5;
    if (defender.ability == "thickfat" && (moveType == "Fire" || moveType == "Ice")) {
        finalMod *= 0.5;
    }
    if ((defender.ability == "filter" || defender.ability == "solidrock" ||
         defender.ability == "prismarmor") &&
        steps > 0) {
        finalMod *= 0.75;
    }

    // Multi-hit count: 2-5-hit moves average 3.1667 hits, but Loaded Dice
    // guarantees 4-5 (4.5 avg) and Skill Link pins 5. Fixed-count moves
    // (Triple Axel's 3) are unaffected.
    double expectedHits = move.expectedHits;
    if (move.variableMultihit) {
        if (attacker.ability == "skilllink") expectedHits = 5.0;
        else if (attacker.item == "loadeddice") expectedHits = 4.5;
    }

    // Roll -> STAB -> type (repeated doubling/halving) -> burn -> screens ->
    // final mods -> multihit -> min 1.
    auto finish = [&](int roll) {
        double d = tr(base * roll / 100.0);
        if (stab != 1.0) d = pokeRound(d * stab);
        for (int i = 0; i < steps; ++i) d *= 2.0;
        for (int i = 0; i > steps; --i) d = tr(d / 2.0);
        if (burned) d = tr(d / 2.0);
        if (screened) d = tr(d / 2.0);  // modify(d, 0.5) == floor for integers
        if (finalMod != 1.0) d = pokeRound(d * finalMod);
        if (expectedHits > 1) d = tr(d * expectedHits);
        return d > 0.0 ? d : 1.0;
    };

    out.minDamage = static_cast<int>(finish(85));
    out.maxDamage = static_cast<int>(finish(100));
    // Sturdy / Focus Sash: cannot be taken from full HP to zero in one HIT.
    // Multi-hit moves break through: only the first hit is held at 1 HP (and
    // only when that hit alone would overkill from full); the remaining hits
    // land in full — Rock Blast into Sturdy is a KO, not a never-KO.
    if (defender.hpPercent >= 100 &&
        (defender.ability == "sturdy" || defender.item == "focussash")) {
        const int cap = std::max(1, defender.stats.hp - 1);
        if (expectedHits > 1) {
            const auto capMulti = [&](int total) {
                const double perHit = total / expectedHits;
                if (perHit < defender.stats.hp) return total;
                return static_cast<int>(cap + perHit * (expectedHits - 1));
            };
            out.minDamage = capMulti(out.minDamage);
            out.maxDamage = capMulti(out.maxDamage);
        } else {
            out.minDamage = std::min(out.minDamage, cap);
            out.maxDamage = std::min(out.maxDamage, cap);
        }
    }
    // Disguise: an intact Mimikyu blocks the first hit outright — it only
    // loses 1/8 max HP busting the disguise (a "guaranteed KO" into fresh
    // Mimikyu is anything but).
    if (!defender.disguiseBusted && defender.species.rfind("Mimikyu", 0) == 0 &&
        (defender.ability.empty() || defender.ability == "disguise")) {
        const int bust = std::max(1, defender.stats.hp / 8);
        out.minDamage = std::min(out.minDamage, bust);
        out.maxDamage = std::min(out.maxDamage, bust);
    }
    const double maxHp = std::max(1, defender.stats.hp);
    out.minPercent = out.minDamage * 100.0 / maxHp;
    out.maxPercent = out.maxDamage * 100.0 / maxHp;
    return out;
}

}  // namespace

DamageEstimate estimateDamage(const Combatant& attacker, const Combatant& defender,
                              const data::MoveData& move, const data::Dex& dex,
                              const DamageContext& ctx) {
    ++g_estimateCalls;
    // Status moves never reach the pipeline: skip the hash for the free path.
    if (move.category == data::MoveCategory::Status) return {};
    // CALC_MEMO_OFF: benchmarking switch so before/after A/Bs run on one
    // binary (MCTS_ITER_LOG + CALC_PROFILE against the same scenario).
    static const bool memoOff = std::getenv("CALC_MEMO_OFF") != nullptr;
    if (memoOff) return computeDamage(attacker, defender, move, dex, ctx);
    const uint64_t key = damageKey(attacker, defender, move, ctx);
    const auto it = g_damageMemo.find(key);
    if (it != g_damageMemo.end()) {
        ++g_estimateMemoHits;
        return it->second;
    }
    const DamageEstimate est = computeDamage(attacker, defender, move, dex, ctx);
    if (g_damageMemo.size() >= kDamageMemoCap) g_damageMemo.clear();
    g_damageMemo.emplace(key, est);
    return est;
}

double effectiveSpeed(const Combatant& mon, bool tailwind, const std::string& weather) {
    double spe = boostedStat(mon.stats.spe, mon.boosts.spe);
    double mods = 1.0;
    if (tailwind) mods *= 2.0;
    if (mon.item == "choicescarf") mods *= 1.5;
    // Booster Energy usually boosts Speed on the mons that run it (approximation).
    if (mon.item == "boosterenergy") mods *= 1.5;
    if ((mon.ability == "swiftswim" && weather == "RainDance") ||
        (mon.ability == "chlorophyll" && weather == "SunnyDay") ||
        (mon.ability == "sandrush" && weather == "Sandstorm") ||
        (mon.ability == "slushrush" && weather == "Snow")) {
        mods *= 2.0;
    } else if (mon.ability == "quickfeet" && !mon.status.empty()) {
        mods *= 1.5;
    }
    if (mods != 1.0) spe = pokeRound(spe * mods);
    if (mon.status == "par" && mon.ability != "quickfeet") {
        spe = tr(spe / 2.0);  // paralysis applies last
    }
    return spe;
}

}  // namespace battle::calc
