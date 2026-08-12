// Damage calculator verified against hand-derived + sim-verified test vectors
// (see the mechanics research: Showdown sim source + @smogon/calc).
// These vectors deliberately exercise pokeRound half-down cases (91.5 -> 91,
// 76.5 -> 76) that naive rounding gets wrong.
#include <cmath>
#include <cstdio>
#include <cstdlib>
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
        c.weightKg = s->weightkg;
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

    // --- Knock Off: 1.5x into a target holding something it can lose. ---
    // Found by tools/sim-fidelity over 2000 human replays: 3146 real Knock
    // Offs, 82.6% outside the predicted roll range, under-predicted 7.1pp.
    {
        const data::MoveData* knockoff = dex.move("knockoff");
        CHECK(knockoff != nullptr);
        Combatant holder = makeMon(dex, "Toxapex", 80);
        holder.item = "blacksludge";
        Combatant stripped = makeMon(dex, "Toxapex", 80);
        stripped.itemGone = true;  // consumed or already knocked off
        Combatant sticky = makeMon(dex, "Toxapex", 80);
        sticky.ability = "stickyhold";  // item cannot be removed -> no boost
        Combatant unknown = makeMon(dex, "Toxapex", 80);  // item "" but NOT gone

        const auto boosted = battle::calc::estimateDamage(garchomp, holder, *knockoff, dex);
        const auto plain = battle::calc::estimateDamage(garchomp, stripped, *knockoff, dex);
        const auto held = battle::calc::estimateDamage(garchomp, sticky, *knockoff, dex);
        const auto unk = battle::calc::estimateDamage(garchomp, unknown, *knockoff, dex);

        CHECK(plain.maxDamage > 0);
        CHECK(boosted.maxDamage > plain.maxDamage);
        // 65 -> 97 base power under integer 3/2, so ~1.49x.
        const double ratio = static_cast<double>(boosted.maxDamage) / plain.maxDamage;
        CHECK(ratio > 1.42 && ratio < 1.56);
        CHECK(held.maxDamage == plain.maxDamage);
        // The whole point of itemGone: an UNKNOWN item is still an item, so an
        // unpinned opponent must be priced like the holder, never like the
        // stripped one. (Also fails if the damage memo key omits itemGone —
        // these four differ by little else.)
        CHECK(unk.maxDamage == boosted.maxDamage);
    }

    // --- Facade: 2x base power when statused, AND exempt from burn's
    // physical halving (otherwise the two cancel and it reads as unchanged).
    // 240 real uses, 92.1% outside the predicted range, under-priced 35.6pp. ---
    {
        const data::MoveData* facade = dex.move("facade");
        const data::MoveData* bodyslam = dex.move("bodyslam");
        CHECK(facade != nullptr && bodyslam != nullptr);
        Combatant healthy = makeMon(dex, "Garchomp", 80);
        Combatant burned = makeMon(dex, "Garchomp", 80);
        burned.status = "brn";
        Combatant para = makeMon(dex, "Garchomp", 80);
        para.status = "par";
        Combatant target = makeMon(dex, "Blissey", 80);

        const auto fh = battle::calc::estimateDamage(healthy, target, *facade, dex);
        const auto fb = battle::calc::estimateDamage(burned, target, *facade, dex);
        const auto fp = battle::calc::estimateDamage(para, target, *facade, dex);
        CHECK(fh.maxDamage > 0);
        const double rb = static_cast<double>(fb.maxDamage) / fh.maxDamage;
        const double rp = static_cast<double>(fp.maxDamage) / fh.maxDamage;
        CHECK(rb > 1.9 && rb < 2.1);  // doubled AND unburned, not 2x*0.5 = 1x
        CHECK(rp > 1.9 && rp < 2.1);
        // The burn exemption is Facade-specific: an ordinary physical move
        // from the same burned mon must still be halved.
        const auto bs = battle::calc::estimateDamage(healthy, target, *bodyslam, dex);
        const auto bsb = battle::calc::estimateDamage(burned, target, *bodyslam, dex);
        CHECK(bsb.maxDamage < bs.maxDamage);
    }

    // --- Acrobatics: 110 only when the user is KNOWN to hold nothing. ---
    {
        const data::MoveData* acro = dex.move("acrobatics");
        CHECK(acro != nullptr);
        Combatant unknown = makeMon(dex, "Garchomp", 80);  // item "" but NOT gone
        Combatant itemless = makeMon(dex, "Garchomp", 80);
        itemless.itemGone = true;
        Combatant target = makeMon(dex, "Blissey", 80);
        const auto au = battle::calc::estimateDamage(unknown, target, *acro, dex);
        const auto ai = battle::calc::estimateDamage(itemless, target, *acro, dex);
        CHECK(au.maxDamage > 0);
        CHECK(ai.maxDamage > au.maxDamage);
        const double r = static_cast<double>(ai.maxDamage) / au.maxDamage;
        CHECK(r > 1.9 && r < 2.1);  // 55 -> 110
    }

    // --- Triple Axel / Triple Kick: escalating per-hit power. ---
    // The hits are 20/40/60 and 10/20/30, so the totals are 120 and 60 - double
    // the naive listed-power x 3. 255 real Triple Axels were outside the
    // predicted range 92.5% of the time before this.
    {
        const data::MoveData* axel = dex.move("tripleaxel");
        const data::MoveData* kick = dex.move("triplekick");
        CHECK(axel != nullptr && kick != nullptr);
        CHECK(axel->basePower == 20 && kick->basePower == 10);
        CHECK(axel->expectedHits == 3 && kick->expectedHits == 3);

        // Reference: a single-hit move at the true AVERAGE per-hit power,
        // scaled by the same 3 hits, must match.
        data::MoveData axelRef = *axel;
        axelRef.name = "Triple Axel Ref";
        axelRef.basePower = 40;  // (20+40+60)/3
        Combatant target = makeMon(dex, "Blissey", 80);
        CHECK(battle::calc::estimateDamage(garchomp, target, *axel, dex).maxDamage ==
              battle::calc::estimateDamage(garchomp, target, axelRef, dex).maxDamage);

        // And it must be strictly more than the naive listed-power reading.
        data::MoveData naive = *axel;
        naive.name = "Triple Axel Naive";
        naive.basePower = 20;
        const auto real = battle::calc::estimateDamage(garchomp, target, *axel, dex);
        const auto flat = battle::calc::estimateDamage(garchomp, target, naive, dex);
        CHECK(real.maxDamage > flat.maxDamage);
        const double ratio = static_cast<double>(real.maxDamage) / flat.maxDamage;
        CHECK(ratio > 1.9 && ratio < 2.1);
    }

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

    // Disguise: an intact Mimikyu only loses the 1/8 bust to the first hit;
    // once busted the same move deals full damage.
    Combatant mimikyu = makeMon(dex, "Mimikyu", 80);
    mimikyu.species = "Mimikyu";
    auto disguised = battle::calc::estimateDamage(garchomp, mimikyu, *earthquake, dex);
    CHECK(disguised.minDamage == mimikyu.stats.hp / 8);
    CHECK(disguised.maxDamage == mimikyu.stats.hp / 8);
    CHECK(!disguised.guaranteedKO(100));
    Combatant bustedMimikyu = mimikyu;
    bustedMimikyu.disguiseBusted = true;
    auto fullHit = battle::calc::estimateDamage(garchomp, bustedMimikyu, *earthquake, dex);
    CHECK(fullHit.minDamage > disguised.maxDamage);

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

    // --- Ability and item modifiers ---
    // Levitate: immune to Ground.
    Combatant levitator = makeMon(dex, "Rotom-Wash", 80);
    levitator.ability = "levitate";
    CHECK(battle::calc::estimateDamage(garchomp, levitator, *earthquake, dex).maxDamage == 0);

    // Life Orb: 1.3x, applied with pokeRound. 182 * 1.3 = 236.6 -> 237.
    Combatant lifeOrbChomp = garchomp;
    lifeOrbChomp.item = "lifeorb";
    auto lo = battle::calc::estimateDamage(lifeOrbChomp, toxapex, *earthquake, dex);
    CHECK(lo.maxDamage == 237);

    // Choice Band: 1.5x Atk stat (254 -> 381) before the formula.
    Combatant bandChomp = garchomp;
    bandChomp.item = "choiceband";
    auto cb = battle::calc::estimateDamage(bandChomp, toxapex, *earthquake, dex);
    CHECK(cb.maxDamage > tv2.maxDamage * 4 / 3);

    // Multiscale at full HP halves damage; broken once chipped.
    Combatant multi = toxapex;
    multi.ability = "multiscale";
    CHECK(battle::calc::estimateDamage(garchomp, multi, *earthquake, dex).maxDamage == 91);
    multi.hpPercent = 60;
    CHECK(battle::calc::estimateDamage(garchomp, multi, *earthquake, dex).maxDamage == 182);

    // Guts negates the burn damage drop.
    Combatant gutsChomp = garchomp;
    gutsChomp.status = "brn";
    gutsChomp.ability = "guts";
    auto guts = battle::calc::estimateDamage(gutsChomp, toxapex, *earthquake, dex);
    CHECK(guts.maxDamage > tv2.maxDamage);  // 1.5x Atk, no burn halving

    // --- Move extras parsed from data ---
    const auto* flareblitz = dex.move("Flare Blitz");
    CHECK(flareblitz && flareblitz->recoilFraction > 0.3 && flareblitz->recoilFraction < 0.4);
    const auto* gigadrain = dex.move("Giga Drain");
    CHECK(gigadrain && gigadrain->drainFraction == 0.5);
    const auto* scald = dex.move("Scald");
    CHECK(scald && scald->secondaryChance == 0.3 && scald->secondaryStatus == "brn");
    const auto* bulletseed = dex.move("Bullet Seed");
    CHECK(bulletseed && bulletseed->expectedHits > 3.0 && bulletseed->expectedHits < 3.3);

    // --- New ability/item coverage ---
    // Sturdy: no OHKO from full; broken once chipped.
    Combatant sturdyHeatran = heatran;
    sturdyHeatran.ability = "sturdy";
    auto sturdy = battle::calc::estimateDamage(garchomp, sturdyHeatran, *earthquake, dex);
    CHECK(sturdy.maxDamage == heatran.stats.hp - 1 && !sturdy.guaranteedKO(100));
    sturdyHeatran.hpPercent = 90;
    CHECK(battle::calc::estimateDamage(garchomp, sturdyHeatran, *earthquake, dex)
              .guaranteedKO(90));

    // Unaware defender ignores attacker boosts.
    Combatant unawarePex = toxapex;
    unawarePex.ability = "unaware";
    Combatant boostedChomp = garchomp;
    boostedChomp.boosts.atk = 2;
    CHECK(battle::calc::estimateDamage(boostedChomp, unawarePex, *earthquake, dex).maxDamage ==
          tv2.maxDamage);

    // Expert Belt: 1.2x on super-effective only.
    Combatant beltChomp = garchomp;
    beltChomp.item = "expertbelt";
    CHECK(battle::calc::estimateDamage(beltChomp, toxapex, *earthquake, dex).maxDamage >
          tv2.maxDamage);
    const auto* dragonclaw = dex.move("Dragon Claw");
    CHECK(dragonclaw);
    CHECK(battle::calc::estimateDamage(beltChomp, blissey, *dragonclaw, dex).maxDamage ==
          battle::calc::estimateDamage(garchomp, blissey, *dragonclaw, dex).maxDamage);

    // Sword of Ruin (attacker aura) lowers defender Def.
    Combatant ruinChomp = garchomp;
    ruinChomp.ability = "swordofruin";
    CHECK(battle::calc::estimateDamage(ruinChomp, toxapex, *earthquake, dex).maxDamage >
          tv2.maxDamage);

    // Contact flag parsed.
    const auto* closecombat = dex.move("Close Combat");
    CHECK(closecombat && closecombat->makesContact);
    CHECK(earthquake && !earthquake->makesContact);

    // --- Form-dependent move types (regression: Ivy Cudgel data-typed Grass
    // always; the bot switched Water Absorb Cacturne OUT of a Wellspring one) ---
    const auto* ivycudgel = dex.move("Ivy Cudgel");
    CHECK(ivycudgel && ivycudgel->type == "Grass");
    Combatant ogerpon = makeMon(dex, "Ogerpon-Wellspring", 80);
    ogerpon.species = "Ogerpon-Wellspring";
    Combatant absorber = makeMon(dex, "Vaporeon", 80);
    absorber.ability = "waterabsorb";
    // Wellspring form: Water move, so Water Absorb zeroes it.
    CHECK(battle::calc::estimateDamage(ogerpon, absorber, *ivycudgel, dex).maxDamage == 0);
    // Base form: stays Grass and hits through Water Absorb.
    Combatant baseOgerpon = ogerpon;
    baseOgerpon.species = "Ogerpon";
    CHECK(battle::calc::estimateDamage(baseOgerpon, absorber, *ivycudgel, dex).maxDamage > 0);

    // Weather Ball becomes Fire in sun: a Flash Fire defender takes zero.
    const auto* weatherball = dex.move("Weather Ball");
    CHECK(weatherball);
    Combatant flashfire = heatran;
    flashfire.ability = "flashfire";
    DamageContext sun;
    sun.weather = "SunnyDay";
    CHECK(battle::calc::estimateDamage(blissey, flashfire, *weatherball, dex, sun).maxDamage ==
          0);
    CHECK(battle::calc::estimateDamage(blissey, garchomp, *weatherball, dex).maxDamage > 0);

    // --- Fixed-damage moves (regression: basePower 0 made them price as zero,
    // so Calm Mind was clicked into a revealed-Seismic-Toss Chansey) ---
    const auto* seismictoss = dex.move("Seismic Toss");
    CHECK(seismictoss && seismictoss->damageIsLevel);
    auto st = battle::calc::estimateDamage(blissey, garchomp, *seismictoss, dex);
    CHECK(st.minDamage == 80 && st.maxDamage == 80);  // = the user's level
    // Fixed damage ignores boosts, burn, and STAB entirely.
    Combatant boostedBliss = blissey;
    boostedBliss.boosts.atk = 6;
    boostedBliss.status = "brn";
    CHECK(battle::calc::estimateDamage(boostedBliss, garchomp, *seismictoss, dex).maxDamage ==
          80);
    // ...but NOT type immunity: Seismic Toss still does 0 into Ghost.
    Combatant mismagius = makeMon(dex, "Mismagius", 80);
    CHECK(battle::calc::estimateDamage(blissey, mismagius, *seismictoss, dex).maxDamage == 0);
    const auto* nightshade = dex.move("Night Shade");
    CHECK(nightshade && nightshade->damageIsLevel);
    CHECK(battle::calc::estimateDamage(mismagius, blissey, *nightshade, dex).maxDamage ==
          0);  // Ghost into Normal: immune
    CHECK(battle::calc::estimateDamage(mismagius, garchomp, *nightshade, dex).maxDamage == 80);
    const auto* dragonrage = dex.move("Dragon Rage");
    CHECK(dragonrage && dragonrage->fixedDamage == 40);
    CHECK(battle::calc::estimateDamage(garchomp, blissey, *dragonrage, dex).maxDamage == 40);

    // --- Tera Blast takes the user's tera type (regression: a +2 tera-Fighting
    // Tera Blast was priced as neutral Normal and OHKO'd a full-HP mon) ---
    const auto* terablast = dex.move("Tera Blast");
    CHECK(terablast);
    auto plainTb = battle::calc::estimateDamage(mismagius, blissey, *terablast, dex);
    CHECK(plainTb.maxDamage > 0);  // untera'd: plain Normal, neutral into Blissey
    Combatant teraFighting = mismagius;
    teraFighting.teraType = "Fighting";
    auto teraTb = battle::calc::estimateDamage(teraFighting, blissey, *terablast, dex);
    CHECK(teraTb.maxDamage >= plainTb.maxDamage * 5 / 2);  // 2x SE + 1.5 STAB ~ 3x
    Combatant teraGhost = mismagius;
    teraGhost.teraType = "Ghost";
    CHECK(battle::calc::estimateDamage(teraGhost, blissey, *terablast, dex).maxDamage ==
          0);  // resolved Ghost: Normal-types are immune
    // Weak tera-type moves get floored to 60 BP: 50-BP Rapid Spin at tera
    // Normal is 60 BP + 1.5 STAB, so > 1.5x the un-tera'd damage.
    const auto* rapidspin = dex.move("Rapid Spin");
    CHECK(rapidspin && rapidspin->basePower == 50);
    Combatant teraNormalChomp = garchomp;
    teraNormalChomp.teraType = "Normal";
    CHECK(battle::calc::estimateDamage(teraNormalChomp, toxapex, *rapidspin, dex).maxDamage >
          battle::calc::estimateDamage(garchomp, toxapex, *rapidspin, dex).maxDamage * 3 / 2);

    // --- Weight-based variable-power moves (regression: basePower 0 in the
    // data made them price as zero; a Grass Knot Minun read as harmless) ---
    const auto* grassknot = dex.move("Grass Knot");
    CHECK(grassknot && grassknot->basePower == 0);  // data ships 0; we resolve it
    CHECK(dex.species("Copperajah") && dex.species("Copperajah")->weightkg == 650);
    Combatant copperajah = makeMon(dex, "Copperajah", 80);  // 650 kg -> 120 BP
    Combatant flittle = makeMon(dex, "Flittle", 80);        // 1.5 kg -> 20 BP
    // Resolved power must hit exactly like the same move at that basePower.
    data::MoveData gkAt120 = *grassknot;
    gkAt120.basePower = 120;
    CHECK(battle::calc::estimateDamage(blissey, copperajah, *grassknot, dex).maxDamage ==
          battle::calc::estimateDamage(blissey, copperajah, gkAt120, dex).maxDamage);
    CHECK(battle::calc::estimateDamage(blissey, copperajah, *grassknot, dex).maxDamage > 0);
    data::MoveData gkAt20 = *grassknot;
    gkAt20.basePower = 20;
    CHECK(battle::calc::estimateDamage(blissey, flittle, *grassknot, dex).maxDamage ==
          battle::calc::estimateDamage(blissey, flittle, gkAt20, dex).maxDamage);

    // Heavy Slam: attacker/defender weight ratio. Copperajah (650) into
    // Garchomp (95): ratio 6.8 -> 120 BP; into Snorlax (460): 1.4 -> 40 BP.
    const auto* heavyslam = dex.move("Heavy Slam");
    CHECK(heavyslam && heavyslam->basePower == 0);
    Combatant snorlax = makeMon(dex, "Snorlax", 80);
    data::MoveData hsAt120 = *heavyslam;
    hsAt120.basePower = 120;
    CHECK(battle::calc::estimateDamage(copperajah, garchomp, *heavyslam, dex).maxDamage ==
          battle::calc::estimateDamage(copperajah, garchomp, hsAt120, dex).maxDamage);
    data::MoveData hsAt40 = *heavyslam;
    hsAt40.basePower = 40;
    CHECK(battle::calc::estimateDamage(copperajah, snorlax, *heavyslam, dex).maxDamage ==
          battle::calc::estimateDamage(copperajah, snorlax, hsAt40, dex).maxDamage);

    // Super Fang: half the target's CURRENT HP, immune into Ghost.
    const auto* superfang = dex.move("Super Fang");
    CHECK(superfang);
    auto sf = battle::calc::estimateDamage(blissey, garchomp, *superfang, dex);
    CHECK(sf.maxPercent == 50.0 && sf.minPercent == 50.0);
    Combatant chippedChomp = garchomp;
    chippedChomp.hpPercent = 60;
    CHECK(battle::calc::estimateDamage(blissey, chippedChomp, *superfang, dex).maxPercent ==
          30.0);
    CHECK(battle::calc::estimateDamage(blissey, mismagius, *superfang, dex).maxDamage ==
          0);  // Normal into Ghost: immune
    const auto* ruination = dex.move("Ruination");
    CHECK(ruination);  // Dark: no immunity, same half-current-HP math
    CHECK(battle::calc::estimateDamage(blissey, mismagius, *ruination, dex).maxPercent == 50.0);

    // --- Stakeout doubles damage into a defender that switched in ---
    Combatant stakeoutChomp = garchomp;
    stakeoutChomp.ability = "stakeout";
    DamageContext switchedIn;
    switchedIn.defenderSwitchedIn = true;
    CHECK(battle::calc::estimateDamage(stakeoutChomp, toxapex, *earthquake, dex, switchedIn)
              .maxDamage == 364);  // 182 * 2
    CHECK(battle::calc::estimateDamage(stakeoutChomp, toxapex, *earthquake, dex).maxDamage ==
          182);  // no doubling when the target stayed in

    // --- Base-power callbacks (regression: Stored Power was priced at its
    // listed 20 BP while a +2/+2/+2 Shell Smasher's real 140-BP Stored Power
    // swept five mons) ---
    const auto* storedpower = dex.move("Stored Power");
    CHECK(storedpower && storedpower->basePower == 20);
    // Rename the reference copy so the callback path doesn't re-resolve it.
    data::MoveData spRef = *storedpower;
    spRef.name = "Stored Power Ref";
    spRef.basePower = 20;  // no boosts: stays 20
    CHECK(battle::calc::estimateDamage(mismagius, garchomp, *storedpower, dex).maxDamage ==
          battle::calc::estimateDamage(mismagius, garchomp, spRef, dex).maxDamage);
    Combatant smashed = mismagius;  // +2/+2/+2: 6 stages -> 140 BP
    smashed.boosts.spa = 2;
    smashed.boosts.def = 2;
    smashed.boosts.spe = 2;
    spRef.basePower = 140;
    CHECK(battle::calc::estimateDamage(smashed, garchomp, *storedpower, dex).maxDamage ==
          battle::calc::estimateDamage(smashed, garchomp, spRef, dex).maxDamage);
    Combatant loweredSp = mismagius;  // negative stages don't count
    loweredSp.boosts.atk = -2;
    spRef.basePower = 20;
    CHECK(battle::calc::estimateDamage(loweredSp, garchomp, *storedpower, dex).maxDamage ==
          battle::calc::estimateDamage(loweredSp, garchomp, spRef, dex).maxDamage);
    const auto* powertrip = dex.move("Power Trip");  // physical twin
    CHECK(powertrip && powertrip->basePower == 20);
    data::MoveData ptRef = *powertrip;
    ptRef.name = "Power Trip Ref";
    ptRef.basePower = 40;  // +1 Atk -> 1 stage
    Combatant ptChomp = garchomp;
    ptChomp.boosts.atk = 1;
    CHECK(battle::calc::estimateDamage(ptChomp, blissey, *powertrip, dex).maxDamage ==
          battle::calc::estimateDamage(ptChomp, blissey, ptRef, dex).maxDamage);

    // Acrobatics: 110 BP with no (or a consumed) item, 55 while holding one.
    // "Itemless" is now itemGone, not item.empty(): a bare Combatant means
    // UNKNOWN, and unknown must price as holding something (see the itemGone
    // contract in calc.h). Same assertion as before, restated in the new
    // vocabulary — the 110 case still has to hit 110.
    const auto* acrobatics = dex.move("Acrobatics");
    CHECK(acrobatics && acrobatics->basePower == 55);
    data::MoveData acroRef = *acrobatics;
    acroRef.name = "Acrobatics Ref";
    acroRef.basePower = 110;
    Combatant barehandedChomp = garchomp;
    barehandedChomp.itemGone = true;  // KNOWN to hold nothing
    CHECK(battle::calc::estimateDamage(barehandedChomp, toxapex, *acrobatics, dex).maxDamage ==
          battle::calc::estimateDamage(barehandedChomp, toxapex, acroRef, dex).maxDamage);
    Combatant heldChomp = garchomp;
    heldChomp.item = "heavydutyboots";
    acroRef.basePower = 55;
    CHECK(battle::calc::estimateDamage(heldChomp, toxapex, *acrobatics, dex).maxDamage ==
          battle::calc::estimateDamage(heldChomp, toxapex, acroRef, dex).maxDamage);
    // An UNKNOWN item prices like a held one, not like an empty hand.
    CHECK(battle::calc::estimateDamage(garchomp, toxapex, *acrobatics, dex).maxDamage ==
          battle::calc::estimateDamage(heldChomp, toxapex, acroRef, dex).maxDamage);

    // Electro Ball: speed-ratio power. Garchomp 209 spe into Copperajah 94:
    // ratio 2.2 -> 80 BP.
    const auto* electroball = dex.move("Electro Ball");
    CHECK(electroball && electroball->basePower == 0);
    data::MoveData ebRef = *electroball;
    ebRef.name = "Electro Ball Ref";
    ebRef.basePower = 80;
    CHECK(battle::calc::estimateDamage(garchomp, copperajah, *electroball, dex).maxDamage ==
          battle::calc::estimateDamage(garchomp, copperajah, ebRef, dex).maxDamage);
    CHECK(battle::calc::estimateDamage(garchomp, copperajah, *electroball, dex).maxDamage > 0);

    // Gyro Ball: min(150, 25 * targetSpe / userSpe + 1). Copperajah (94) into
    // Garchomp (209): 56 BP; a slower user hits harder.
    const auto* gyroball = dex.move("Gyro Ball");
    CHECK(gyroball && gyroball->basePower == 0);
    data::MoveData gbRef = *gyroball;
    gbRef.name = "Gyro Ball Ref";
    gbRef.basePower = 56;
    CHECK(battle::calc::estimateDamage(copperajah, garchomp, *gyroball, dex).maxDamage ==
          battle::calc::estimateDamage(copperajah, garchomp, gbRef, dex).maxDamage);
    Combatant slowedajah = copperajah;
    slowedajah.boosts.spe = -6;
    CHECK(battle::calc::estimateDamage(slowedajah, garchomp, *gyroball, dex).maxDamage >
          battle::calc::estimateDamage(copperajah, garchomp, *gyroball, dex).maxDamage);

    // --- Multi-hit items: Loaded Dice 4.5 expected hits, Skill Link 5;
    // fixed-count moves (Triple Axel) unaffected ---
    CHECK(bulletseed->variableMultihit);
    data::MoveData bsOnce = *bulletseed;
    bsOnce.expectedHits = 1;
    bsOnce.variableMultihit = false;
    const int oneHit = battle::calc::estimateDamage(garchomp, blissey, bsOnce, dex).maxDamage;
    // Gen 5+ 2-5 hit distribution (35/35/15/15): E[hits] = 3.1.
    CHECK(battle::calc::estimateDamage(garchomp, blissey, *bulletseed, dex).maxDamage ==
          static_cast<int>(oneHit * 3.1));
    Combatant diceChomp = garchomp;
    diceChomp.item = "loadeddice";
    CHECK(battle::calc::estimateDamage(diceChomp, blissey, *bulletseed, dex).maxDamage ==
          static_cast<int>(oneHit * 4.5));
    Combatant skillLinkChomp = garchomp;
    skillLinkChomp.ability = "skilllink";
    CHECK(battle::calc::estimateDamage(skillLinkChomp, blissey, *bulletseed, dex).maxDamage ==
          static_cast<int>(oneHit * 5.0));
    const auto* tripleaxel = dex.move("Triple Axel");
    CHECK(tripleaxel && !tripleaxel->variableMultihit && tripleaxel->expectedHits == 3);

    // --- Sturdy/Sash cap only the FIRST hit of a multi-hit move: the
    // remaining hits complete the KO (Rock Blast into Sturdy is not a
    // never-KO). Single hit stays capped at hp - 1. ---
    Combatant sturdyMon = makeMon(dex, "Blissey", 80);
    sturdyMon.ability = "sturdy";
    sturdyMon.stats.hp = 10;  // any one Bullet Seed hit overkills from full
    CHECK(battle::calc::estimateDamage(garchomp, sturdyMon, bsOnce, dex).maxDamage == 9);
    CHECK(battle::calc::estimateDamage(garchomp, sturdyMon, *bulletseed, dex).maxDamage > 9);

    // --- Sand's Rock SpD boost (and snow's Ice Def boost) key on CURRENT
    // typing: tera INTO Rock earns it, tera OFF Rock loses it. ---
    {
        const auto* surf = dex.move("Surf");
        DamageContext sand;
        sand.weather = "Sandstorm";
        const DamageContext calm;
        Combatant teraRock = makeMon(dex, "Blissey", 80);
        teraRock.teraType = "Rock";
        CHECK(battle::calc::estimateDamage(greninja, teraRock, *surf, dex, sand).maxDamage <
              battle::calc::estimateDamage(greninja, teraRock, *surf, dex, calm).maxDamage);
        Combatant exRock = makeMon(dex, "Tyranitar", 80);
        exRock.teraType = "Water";
        CHECK(battle::calc::estimateDamage(greninja, exRock, *surf, dex, sand).maxDamage ==
              battle::calc::estimateDamage(greninja, exRock, *surf, dex, calm).maxDamage);
    }
    CHECK(battle::calc::estimateDamage(diceChomp, blissey, *tripleaxel, dex).maxDamage ==
          battle::calc::estimateDamage(garchomp, blissey, *tripleaxel, dex).maxDamage);

    // --- Air Lock / Cloud Nine: weather mods vanish while either active has
    // it; weather-dependent accuracy (Thunder in rain) is suppressed too. ---
    {
        DamageContext rain;
        rain.weather = "RainDance";
        const auto boosted = battle::calc::estimateDamage(greninja, blissey, *surf, dex, rain);
        const auto calm = battle::calc::estimateDamage(greninja, blissey, *surf, dex);
        CHECK(boosted.maxDamage > calm.maxDamage);  // rain boosts Water
        Combatant cloudNine = blissey;
        cloudNine.ability = "cloudnine";
        const auto suppressed =
            battle::calc::estimateDamage(greninja, cloudNine, *surf, dex, rain);
        CHECK(suppressed.maxDamage == calm.maxDamage);  // defender's Cloud Nine
        Combatant airLockAtk = greninja;
        airLockAtk.ability = "airlock";
        CHECK(battle::calc::estimateDamage(airLockAtk, blissey, *surf, dex, rain).maxDamage ==
              calm.maxDamage);  // attacker's Air Lock

        const data::MoveData* thunder = dex.move("thunder");
        const data::MoveData* blizzard = dex.move("blizzard");
        CHECK(thunder && blizzard);
        CHECK(battle::calc::moveAccuracy(*thunder, "") == 0.7);
        CHECK(battle::calc::moveAccuracy(*thunder, "RainDance") == 1.0);
        CHECK(battle::calc::moveAccuracy(*thunder, "SunnyDay") == 0.5);
        CHECK(battle::calc::moveAccuracy(*blizzard, "Snow") == 1.0);
        CHECK(battle::calc::weatherNegated(airLockAtk, blissey));
        CHECK(!battle::calc::weatherNegated(greninja, blissey));
    }

    // --- Psyshock class hits DEFENSE (regression: a +6 SpD target shrugged
    // off a priced Psyshock): SpD boosts and Assault Vest do nothing, Def
    // boosts and Def-side auras apply. ---
    {
        const auto* psyshock = dex.move("Psyshock");
        const auto* psychic = dex.move("Psychic");
        CHECK(psyshock && psychic);
        const auto base = battle::calc::estimateDamage(greninja, garchomp, *psyshock, dex);
        CHECK(base.maxDamage > 0);
        // +6 SpD changes nothing: the full Psyshock still lands.
        Combatant calmMinded = garchomp;
        calmMinded.boosts.spd = 6;
        CHECK(battle::calc::estimateDamage(greninja, calmMinded, *psyshock, dex).maxDamage ==
              base.maxDamage);
        // ...but the same +6 SpD guts Psychic (special vs SpD control).
        CHECK(battle::calc::estimateDamage(greninja, calmMinded, *psychic, dex).maxDamage <
              battle::calc::estimateDamage(greninja, garchomp, *psychic, dex).maxDamage);
        // +6 Def DOES blunt Psyshock.
        Combatant ironDef = garchomp;
        ironDef.boosts.def = 6;
        CHECK(battle::calc::estimateDamage(greninja, ironDef, *psyshock, dex).maxDamage <
              base.maxDamage);
        // Assault Vest (SpD item) does not help against Psyshock.
        Combatant vested = garchomp;
        vested.item = "assaultvest";
        CHECK(battle::calc::estimateDamage(greninja, vested, *psyshock, dex).maxDamage ==
              base.maxDamage);
        // Secret Sword is in the same class.
        const auto* secretsword = dex.move("Secret Sword");
        CHECK(secretsword);
        const auto ssBase =
            battle::calc::estimateDamage(greninja, garchomp, *secretsword, dex);
        CHECK(battle::calc::estimateDamage(greninja, calmMinded, *secretsword, dex)
                  .maxDamage == ssBase.maxDamage);
        CHECK(battle::calc::estimateDamage(greninja, ironDef, *secretsword, dex).maxDamage <
              ssBase.maxDamage);
    }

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

    // --- Ability immunities: Earth Eater (Ground), Bulletproof (ballistic
    // flag), Soundproof (sound flag), Good as Gold (foe-targeted STATUS only
    // — damaging moves still connect). Mutation controls flip the ability
    // off or use a non-flagged move and expect damage. ---
    {
        Combatant chomp = makeMon(dex, "Garchomp", 80);
        Combatant tran = makeMon(dex, "Heatran", 80);
        const data::MoveData* eq = dex.move("earthquake");
        tran.ability = "eartheater";
        CHECK(battle::calc::estimateDamage(chomp, tran, *eq, dex).maxDamage == 0);
        tran.ability = "";
        CHECK(battle::calc::estimateDamage(chomp, tran, *eq, dex).maxDamage > 0);

        Combatant gren = makeMon(dex, "Greninja", 80);
        const data::MoveData* shadowball = dex.move("shadowball");
        const data::MoveData* icebeam = dex.move("icebeam");
        const data::MoveData* hypervoice = dex.move("hypervoice");
        CHECK(shadowball && shadowball->isBullet && !shadowball->isSound);
        CHECK(hypervoice && hypervoice->isSound && !hypervoice->isBullet);

        tran.ability = "bulletproof";
        CHECK(battle::calc::estimateDamage(gren, tran, *shadowball, dex).maxDamage == 0);
        CHECK(battle::calc::estimateDamage(gren, tran, *icebeam, dex).maxDamage > 0);

        tran.ability = "soundproof";
        CHECK(battle::calc::estimateDamage(gren, tran, *hypervoice, dex).maxDamage == 0);
        CHECK(battle::calc::estimateDamage(gren, tran, *shadowball, dex).maxDamage > 0);

        tran.ability = "goodasgold";
        // Damaging moves are NOT blocked...
        CHECK(battle::calc::estimateDamage(gren, tran, *shadowball, dex).maxDamage > 0);
        // ...foe-targeted status moves are; side-targeted hazards are not.
        CHECK(battle::calc::defenderImmuneToMove(tran, *dex.move("thunderwave"),
                                                 "Electric"));
        CHECK(!battle::calc::defenderImmuneToMove(tran, *dex.move("stealthrock"),
                                                  "Rock"));
    }

    // --- Damage memo: a repeated identical query is a memo hit returning
    // the identical estimate; a query differing ONLY in a memoized-key field
    // (attacker boosts) is NOT served the stale entry. Skipped under
    // CALC_MEMO_OFF (the benchmarking switch). ---
    if (!std::getenv("CALC_MEMO_OFF")) {
        Combatant atk = makeMon(dex, "Garchomp", 80);
        Combatant def = makeMon(dex, "Heatran", 80);
        battle::calc::clearDamageMemo();
        const auto first = battle::calc::estimateDamage(atk, def, *earthquake, dex);
        const uint64_t hits0 = battle::calc::estimateDamageMemoHits();
        const auto second = battle::calc::estimateDamage(atk, def, *earthquake, dex);
        CHECK(battle::calc::estimateDamageMemoHits() == hits0 + 1);  // served from memo
        CHECK(second.minDamage == first.minDamage &&
              second.maxDamage == first.maxDamage &&
              second.minPercent == first.minPercent &&
              second.maxPercent == first.maxPercent);
        // Boosts are part of the key: +2 Atk must MISS the memo and price
        // bigger, not return the unboosted entry (the mutation this guards:
        // dropping boosts from hashCombatant).
        atk.boosts.atk = 2;
        const auto boosted = battle::calc::estimateDamage(atk, def, *earthquake, dex);
        CHECK(boosted.maxDamage > first.maxDamage);
        // Same again for a defender-side key field: a burned attacker's
        // physical hit halves — status must not collide with the clean entry.
        atk.boosts.atk = 0;
        atk.status = "brn";
        const auto burned = battle::calc::estimateDamage(atk, def, *earthquake, dex);
        CHECK(burned.maxDamage < first.maxDamage);
    }

    if (failures == 0) {
        std::printf("OK: all damage-calc vectors passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
