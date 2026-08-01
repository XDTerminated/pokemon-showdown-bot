// Damage calculator verified against hand-derived + sim-verified test vectors
// (see the mechanics research: Showdown sim source + @smogon/calc).
// These vectors deliberately exercise pokeRound half-down cases (91.5 -> 91,
// 76.5 -> 76) that naive rounding gets wrong.
#include <cmath>
#include <cstdio>
#include <string>

#include "battle/calc.h"
#include "data/dex.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

using battle::calc::Combatant;
using battle::calc::DamageContext;
using battle::calc::estimateRandbatsStats;

static Combatant makeMon(const data::Dex& dex, const std::string& species, int level) {
    const data::Species* s = dex.species(species);
    Combatant c;
    c.level = level;
    if (s) {
        c.stats = estimateRandbatsStats(s->baseStats, level);
        c.types = s->types;
    }
    return c;
}

int main(int argc, char** argv) {
    const std::string dataDir = argc > 1 ? argv[1] : "data";
    data::Dex dex;
    try {
        dex = data::Dex::load(dataDir);
    } catch (const std::exception& e) {
        std::printf("FAIL could not load dex: %s\n", e.what());
        return 1;
    }

    // --- TV1: stat formula, L80, 85 EV / 31 IV / neutral ---
    Combatant garchomp = makeMon(dex, "Garchomp", 80);
    CHECK(garchomp.stats.hp == 304);
    CHECK(garchomp.stats.atk == 254);
    CHECK(garchomp.stats.def == 198);
    CHECK(garchomp.stats.spa == 174);
    CHECK(garchomp.stats.spd == 182);
    CHECK(garchomp.stats.spe == 209);

    Combatant toxapex = makeMon(dex, "Toxapex", 80);
    CHECK(toxapex.stats.hp == 211);
    CHECK(toxapex.stats.def == 289);
    Combatant greninja = makeMon(dex, "Greninja", 80);
    CHECK(greninja.stats.spa == 211);
    Combatant blissey = makeMon(dex, "Blissey", 80);
    CHECK(blissey.stats.hp == 539);
    CHECK(blissey.stats.spd == 262);
    Combatant heatran = makeMon(dex, "Heatran", 80);
    CHECK(heatran.stats.hp == 277);
    CHECK(heatran.stats.def == 216);

    const data::MoveData* earthquake = dex.move("earthquake");
    const data::MoveData* surf = dex.move("surf");
    CHECK(earthquake && earthquake->basePower == 100);
    CHECK(surf && surf->basePower == 90);

    // --- TV2: Garchomp EQ vs Toxapex: STAB, 2x. Min 152, max 182. ---
    auto tv2 = battle::calc::estimateDamage(garchomp, toxapex, *earthquake, dex);
    CHECK(tv2.minDamage == 152);
    CHECK(tv2.maxDamage == 182);
    CHECK(!tv2.guaranteedKO(100) && !tv2.possibleKO(100));  // never OHKOs from full

    // --- TV3: Greninja Surf vs Blissey in rain: STAB + weather. Min 96, max 114. ---
    DamageContext rain;
    rain.weather = "RainDance";
    auto tv3 = battle::calc::estimateDamage(greninja, blissey, *surf, dex, rain);
    CHECK(tv3.minDamage == 96);
    CHECK(tv3.maxDamage == 114);

    // --- TV3b: Garchomp EQ vs Heatran: STAB + 4x. Min 408, max 484 (OHKO). ---
    auto tv3b = battle::calc::estimateDamage(garchomp, heatran, *earthquake, dex);
    CHECK(tv3b.minDamage == 408);
    CHECK(tv3b.maxDamage == 484);
    CHECK(tv3b.guaranteedKO(100));

    // --- Modifier behaviors ---
    // Burn halves physical damage.
    Combatant burnedChomp = garchomp;
    burnedChomp.status = "brn";
    auto burned = battle::calc::estimateDamage(burnedChomp, toxapex, *earthquake, dex);
    CHECK(burned.maxDamage == 91);  // floor(182/2)

    // Reflect halves physical damage.
    battle::SideConditions screens;
    screens.reflect = true;
    DamageContext screened;
    screened.defenderSide = &screens;
    auto reflected = battle::calc::estimateDamage(garchomp, toxapex, *earthquake, dex, screened);
    CHECK(reflected.maxDamage == 91);

    // Immunity -> zero damage.
    Combatant corviknight = makeMon(dex, "Corviknight", 80);  // Flying/Steel
    auto immune = battle::calc::estimateDamage(garchomp, corviknight, *earthquake, dex);
    CHECK(immune.maxDamage == 0);

    // Tera defender: EQ vs Heatran tera'd to Grass is 0.5x, not 4x.
    Combatant teraHeatran = heatran;
    teraHeatran.teraType = "Grass";
    auto teraDef = battle::calc::estimateDamage(garchomp, teraHeatran, *earthquake, dex);
    CHECK(teraDef.maxDamage < tv3b.maxDamage / 4);

    // Tera attacker matching original type: STAB becomes 2.0 (damage grows).
    Combatant teraChomp = garchomp;
    teraChomp.teraType = "Ground";
    auto teraAtk = battle::calc::estimateDamage(teraChomp, toxapex, *earthquake, dex);
    CHECK(teraAtk.maxDamage > tv2.maxDamage);

    // --- Boosts (plain floor with exact fractions) ---
    CHECK(battle::calc::boostMultiplier(2) == 2.0);
    Combatant boosted = garchomp;
    boosted.boosts.atk = 1;
    auto plusOne = battle::calc::estimateDamage(boosted, toxapex, *earthquake, dex);
    CHECK(plusOne.maxDamage > tv2.maxDamage);

    // --- Speed ---
    Combatant fast = garchomp;  // 209 speed
    CHECK(battle::calc::effectiveSpeed(fast, false) == 209);
    fast.status = "par";
    CHECK(battle::calc::effectiveSpeed(fast, false) == 104);  // floor(209/2)
    fast.status = "";
    fast.boosts.spe = -1;
    CHECK(battle::calc::effectiveSpeed(fast, false) == 139);  // floor(209*2/3)
    fast.boosts.spe = 0;
    CHECK(battle::calc::effectiveSpeed(fast, true) == 418);  // tailwind

    if (failures == 0) {
        std::printf("OK: all damage-calc vectors passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
