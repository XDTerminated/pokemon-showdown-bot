#include "battle/calc.h"

#include <cmath>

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

// Type effectiveness as doubling steps: +1 per 2x, -1 per 0.5x, immune sentinel.
int typeModSteps(const std::string& moveType, const Combatant& defender,
                 const data::Dex& dex) {
    // Terastallization replaces the defensive typing with the tera type alone.
    const std::vector<std::string> defTypes =
        defender.teraType.empty() ? defender.types
                                  : std::vector<std::string>{defender.teraType};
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

double effectivenessVs(const std::string& moveType, const Combatant& defender,
                       const data::Dex& dex) {
    if (!defender.teraType.empty()) return dex.effectiveness(moveType, {defender.teraType});
    return dex.effectiveness(moveType, defender.types);
}

// STAB: 1.5 for original types; tera doubles it to 2.0 only when the tera type
// matches an original type; tera into a new type gives that type 1.5 while
// original types keep their 1.5. (Adaptability etc. ignored.)
double stabMultiplier(const Combatant& attacker, const std::string& moveType) {
    const bool originalType = hasType(attacker.types, moveType);
    if (!attacker.teraType.empty() && attacker.teraType == moveType) {
        return originalType ? 2.0 : 1.5;
    }
    return originalType ? 1.5 : 1.0;
}

DamageEstimate estimateDamage(const Combatant& attacker, const Combatant& defender,
                              const data::MoveData& move, const data::Dex& dex,
                              const DamageContext& ctx) {
    DamageEstimate out;
    if (move.category == data::MoveCategory::Status || move.basePower <= 0) return out;

    const int steps = typeModSteps(move.type, defender, dex);
    if (steps == kImmune) return out;

    const bool physical = move.category == data::MoveCategory::Physical;

    const int atkStat = boostedStat(physical ? attacker.stats.atk : attacker.stats.spa,
                                    physical ? attacker.boosts.atk : attacker.boosts.spa);
    int defStat = boostedStat(physical ? defender.stats.def : defender.stats.spd,
                              physical ? defender.boosts.def : defender.boosts.spd);
    // Sand grants Rock-types 1.5x SpD; snow grants Ice-types 1.5x Def (gen 9).
    if (!physical && ctx.weather == "Sandstorm" && hasType(defender.types, "Rock")) {
        defStat = defStat * 3 / 2;
    }
    if (physical && ctx.weather == "Snow" && hasType(defender.types, "Ice")) {
        defStat = defStat * 3 / 2;
    }
    if (defStat < 1) defStat = 1;

    // Terastallized attackers get a minimum 60 BP on weak tera-type moves.
    int basePower = move.basePower;
    if (!attacker.teraType.empty() && attacker.teraType == move.type && basePower < 60 &&
        move.priority <= 0) {
        basePower = 60;
    }

    // base = tr(tr(tr(tr(2L/5 + 2) * BP * Atk) / Def) / 50) + 2
    double base = tr(2.0 * attacker.level / 5.0 + 2.0);
    base = tr(base * basePower * atkStat);
    base = tr(base / defStat);
    base = tr(base / 50.0);
    base += 2.0;

    // Weather is a modifier applied BEFORE the random roll.
    double weatherMod = 1.0;
    if (ctx.weather == "RainDance") {
        weatherMod = move.type == "Water" ? 1.5 : move.type == "Fire" ? 0.5 : 1.0;
    } else if (ctx.weather == "SunnyDay") {
        weatherMod = move.type == "Fire" ? 1.5 : move.type == "Water" ? 0.5 : 1.0;
    }
    if (weatherMod != 1.0) base = pokeRound(base * weatherMod);

    const double stab = stabMultiplier(attacker, move.type);
    const bool burned = physical && attacker.status == "brn";
    bool screened = false;
    if (ctx.defenderSide) {
        const auto& sc = *ctx.defenderSide;
        screened = sc.auroraVeil || (physical && sc.reflect) || (!physical && sc.lightScreen);
    }

    // Roll -> STAB -> type (repeated doubling/halving) -> burn -> screens -> min 1.
    auto finish = [&](int roll) {
        double d = tr(base * roll / 100.0);
        if (stab != 1.0) d = pokeRound(d * stab);
        for (int i = 0; i < steps; ++i) d *= 2.0;
        for (int i = 0; i > steps; --i) d = tr(d / 2.0);
        if (burned) d = tr(d / 2.0);
        if (screened) d = tr(d / 2.0);  // modify(d, 0.5) == floor for integers
        return d > 0.0 ? d : 1.0;
    };

    out.minDamage = static_cast<int>(finish(85));
    out.maxDamage = static_cast<int>(finish(100));
    const double maxHp = std::max(1, defender.stats.hp);
    out.minPercent = out.minDamage * 100.0 / maxHp;
    out.maxPercent = out.maxDamage * 100.0 / maxHp;
    return out;
}

double effectiveSpeed(const Combatant& mon, bool tailwind) {
    double spe = boostedStat(mon.stats.spe, mon.boosts.spe);
    if (tailwind) spe = pokeRound(spe * 2.0);
    if (mon.status == "par") spe = tr(spe / 2.0);  // paralysis applies last
    return spe;
}

}  // namespace battle::calc
