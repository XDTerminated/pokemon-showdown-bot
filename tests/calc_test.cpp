// Damage calculator verified against hand-derived + sim-verified test vectors
// (see the mechanics research: Showdown sim source + @smogon/calc).
// These vectors deliberately exercise pokeRound half-down cases (91.5 -> 91,
// 76.5 -> 76) that naive rounding gets wrong.
#include "battle/calc.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "check.h"
#include "data/dex.h"
#include "fixtures.h"

using battle::calc::Combatant;
using battle::calc::DamageContext;
using battle::calc::estimateRandbatsStats;

// Suite-local spelling of the shared builder (tests/fixtures.h).
static Combatant makeMon(const data::Dex& dex, const std::string& species, int level) {
    return fixtures::makeCombatant(dex, species, level);
}

int main(int argc, char** argv) {
    std::optional<data::Dex> dexOpt = loadDexOrFail(argc, argv);
    if (!dexOpt) return 1;
    data::Dex& dex = *dexOpt;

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
    rain.weather = data::Weather::RainDance;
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
        sticky.ability = "stickyhold";                    // item cannot be removed -> no boost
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
        burned.status = data::Status::Brn;
        Combatant para = makeMon(dex, "Garchomp", 80);
        para.status = data::Status::Par;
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
        // scaled by the same 3 hits, must match — for a No Guard attacker.
        // Every hit of Triple Axel rolls its own 90% accuracy and the move
        // stops on a miss, so given the first hit lands the expected total is
        // 20 + 0.9*40 + 0.81*60 = 104.6, i.e. 2.615 average-power hits.
        data::MoveData axelRef = *axel;
        axelRef.name = "Triple Axel Ref";
        axelRef.basePower = 40;  // (20+40+60)/3
        axelRef.multiaccuracy = false;
        Combatant target = makeMon(dex, "Blissey", 80);
        Combatant noGuard = garchomp;
        noGuard.ability = "noguard";
        CHECK(battle::calc::estimateDamage(noGuard, target, *axel, dex).maxDamage ==
              battle::calc::estimateDamage(noGuard, target, axelRef, dex).maxDamage);
        data::MoveData oneHit = axelRef;
        oneHit.name = "Triple Axel One";
        oneHit.expectedHits = 1;
        const int perHit = battle::calc::estimateDamage(garchomp, target, oneHit, dex).maxDamage;
        CHECK(battle::calc::estimateDamage(garchomp, target, *axel, dex).maxDamage ==
              perHit + static_cast<int>(std::floor(perHit * 1.615)));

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
    burnedChomp.status = data::Status::Brn;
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
    teraHeatran.teraType = data::Type::Grass;
    auto teraDef = battle::calc::estimateDamage(garchomp, teraHeatran, *earthquake, dex);
    CHECK(teraDef.maxDamage < tv3b.maxDamage / 4);

    // Tera attacker matching original type: STAB becomes 2.0 (damage grows).
    Combatant teraChomp = garchomp;
    teraChomp.teraType = data::Type::Ground;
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
    gutsChomp.status = data::Status::Brn;
    gutsChomp.ability = "guts";
    auto guts = battle::calc::estimateDamage(gutsChomp, toxapex, *earthquake, dex);
    CHECK(guts.maxDamage > tv2.maxDamage);  // 1.5x Atk, no burn halving

    // --- Move extras parsed from data ---
    const auto* flareblitz = dex.move("Flare Blitz");
    CHECK(flareblitz && flareblitz->recoilFraction > 0.3 && flareblitz->recoilFraction < 0.4);
    const auto* gigadrain = dex.move("Giga Drain");
    CHECK(gigadrain && gigadrain->drainFraction == 0.5);
    const auto* scald = dex.move("Scald");
    CHECK(scald && scald->secondaryChance == 0.3 && scald->secondaryStatus == data::Status::Brn);
    const auto* bulletseed = dex.move("Bullet Seed");
    CHECK(bulletseed && bulletseed->expectedHits > 3.0 && bulletseed->expectedHits < 3.3);

    // --- New ability/item coverage ---
    // Sturdy: no OHKO from full; broken once chipped.
    Combatant sturdyHeatran = heatran;
    sturdyHeatran.ability = "sturdy";
    auto sturdy = battle::calc::estimateDamage(garchomp, sturdyHeatran, *earthquake, dex);
    CHECK(sturdy.maxDamage == heatran.stats.hp - 1 && !sturdy.guaranteedKO(100));
    sturdyHeatran.hpPercent = 90;
    CHECK(battle::calc::estimateDamage(garchomp, sturdyHeatran, *earthquake, dex).guaranteedKO(90));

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
    CHECK(ivycudgel && ivycudgel->type == data::Type::Grass);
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
    sun.weather = data::Weather::SunnyDay;
    CHECK(battle::calc::estimateDamage(blissey, flashfire, *weatherball, dex, sun).maxDamage == 0);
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
    boostedBliss.status = data::Status::Brn;
    CHECK(battle::calc::estimateDamage(boostedBliss, garchomp, *seismictoss, dex).maxDamage == 80);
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
    teraFighting.teraType = data::Type::Fighting;
    auto teraTb = battle::calc::estimateDamage(teraFighting, blissey, *terablast, dex);
    CHECK(teraTb.maxDamage >= plainTb.maxDamage * 5 / 2);  // 2x SE + 1.5 STAB ~ 3x
    Combatant teraGhost = mismagius;
    teraGhost.teraType = data::Type::Ghost;
    CHECK(battle::calc::estimateDamage(teraGhost, blissey, *terablast, dex).maxDamage ==
          0);  // resolved Ghost: Normal-types are immune
    // Weak tera-type moves get floored to 60 BP: 50-BP Rapid Spin at tera
    // Normal is 60 BP + 1.5 STAB, so > 1.5x the un-tera'd damage.
    const auto* rapidspin = dex.move("Rapid Spin");
    CHECK(rapidspin && rapidspin->basePower == 50);
    Combatant teraNormalChomp = garchomp;
    teraNormalChomp.teraType = data::Type::Normal;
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
    CHECK(battle::calc::estimateDamage(blissey, chippedChomp, *superfang, dex).maxPercent == 30.0);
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
    // Stakeout doubles the ATTACKING STAT (the sim's onModifyAtk), not the
    // final damage: Atk 254 -> 508, base 121, STAB 181, 2x = 362 (a final
    // 2x on 182 would read 364).
    CHECK(battle::calc::estimateDamage(stakeoutChomp, toxapex, *earthquake, dex, switchedIn)
              .maxDamage == 362);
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
        const auto* surfMove = dex.move("Surf");
        DamageContext sand;
        sand.weather = data::Weather::Sandstorm;
        const DamageContext calm;
        Combatant teraRock = makeMon(dex, "Blissey", 80);
        teraRock.teraType = data::Type::Rock;
        CHECK(battle::calc::estimateDamage(greninja, teraRock, *surfMove, dex, sand).maxDamage <
              battle::calc::estimateDamage(greninja, teraRock, *surfMove, dex, calm).maxDamage);
        Combatant exRock = makeMon(dex, "Tyranitar", 80);
        exRock.teraType = data::Type::Water;
        CHECK(battle::calc::estimateDamage(greninja, exRock, *surfMove, dex, sand).maxDamage ==
              battle::calc::estimateDamage(greninja, exRock, *surfMove, dex, calm).maxDamage);
    }
    // Loaded Dice skips Triple Axel's per-hit accuracy rolls (all three hits
    // land, 120 total) — strictly more than the 90%-per-hit expectation.
    CHECK(battle::calc::estimateDamage(diceChomp, blissey, *tripleaxel, dex).maxDamage >
          battle::calc::estimateDamage(garchomp, blissey, *tripleaxel, dex).maxDamage);
    {
        Combatant noGuardChomp = garchomp;
        noGuardChomp.ability = "noguard";
        CHECK(battle::calc::estimateDamage(diceChomp, blissey, *tripleaxel, dex).maxDamage ==
              battle::calc::estimateDamage(noGuardChomp, blissey, *tripleaxel, dex).maxDamage);
    }

    // --- Air Lock / Cloud Nine: weather mods vanish while either active has
    // it; weather-dependent accuracy (Thunder in rainCtx) is suppressed too. ---
    {
        DamageContext rainCtx;
        rainCtx.weather = data::Weather::RainDance;
        const auto rainBoosted =
            battle::calc::estimateDamage(greninja, blissey, *surf, dex, rainCtx);
        const auto calm = battle::calc::estimateDamage(greninja, blissey, *surf, dex);
        CHECK(rainBoosted.maxDamage > calm.maxDamage);  // rainCtx boosts Water
        Combatant cloudNine = blissey;
        cloudNine.ability = "cloudnine";
        const auto suppressed =
            battle::calc::estimateDamage(greninja, cloudNine, *surf, dex, rainCtx);
        CHECK(suppressed.maxDamage == calm.maxDamage);  // defender's Cloud Nine
        Combatant airLockAtk = greninja;
        airLockAtk.ability = "airlock";
        CHECK(battle::calc::estimateDamage(airLockAtk, blissey, *surf, dex, rainCtx).maxDamage ==
              calm.maxDamage);  // attacker's Air Lock

        const data::MoveData* thunder = dex.move("thunder");
        const data::MoveData* blizzard = dex.move("blizzard");
        CHECK(thunder && blizzard);
        CHECK(battle::calc::moveAccuracy(*thunder, data::Weather::None) == 0.7);
        CHECK(battle::calc::moveAccuracy(*thunder, data::Weather::RainDance) == 1.0);
        CHECK(battle::calc::moveAccuracy(*thunder, data::Weather::SunnyDay) == 0.5);
        CHECK(battle::calc::moveAccuracy(*blizzard, data::Weather::Snow) == 1.0);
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
        const auto ssBase = battle::calc::estimateDamage(greninja, garchomp, *secretsword, dex);
        CHECK(battle::calc::estimateDamage(greninja, calmMinded, *secretsword, dex).maxDamage ==
              ssBase.maxDamage);
        CHECK(battle::calc::estimateDamage(greninja, ironDef, *secretsword, dex).maxDamage <
              ssBase.maxDamage);
    }

    // --- Speed ---
    Combatant fast = garchomp;  // 209 speed
    CHECK(battle::calc::effectiveSpeed(fast, false) == 209);
    fast.status = data::Status::Par;
    CHECK(battle::calc::effectiveSpeed(fast, false) == 104);  // floor(209/2)
    fast.status = data::Status::None;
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
                                                 data::Type::Electric));
        CHECK(
            !battle::calc::defenderImmuneToMove(tran, *dex.move("stealthrock"), data::Type::Rock));
    }

    // --- Audit 2026-08-26: mechanics the calc used to price wrong. Each block
    // pins the sim rule with an exact reference move run through the same
    // pipeline, so a regression flips a specific check. ---
    {
        const auto dmg = [&](const Combatant& a, const Combatant& d, const data::MoveData& m,
                             const DamageContext& c = {}) {
            return battle::calc::estimateDamage(a, d, m, dex, c).maxDamage;
        };
        // Freeze-Dry: super effective on Water (2x pure Water, 4x Water/Ground).
        const auto* freezedry = dex.move("Freeze-Dry");
        CHECK(freezedry);
        Combatant vaporeon = makeMon(dex, "Vaporeon", 80);
        Combatant gastrodon = makeMon(dex, "Gastrodon", 80);
        Combatant neutralVap = vaporeon;
        neutralVap.types = {"Normal"};
        Combatant neutralGas = gastrodon;
        neutralGas.types = {"Normal"};
        CHECK(dmg(greninja, vaporeon, *freezedry) == 2 * dmg(greninja, neutralVap, *freezedry));
        CHECK(dmg(greninja, gastrodon, *freezedry) == 4 * dmg(greninja, neutralGas, *freezedry));

        // Judgment takes the plate (forme) type: Arceus-Water into Water Absorb
        // is zero, base Arceus (Normal) is not.
        const auto* judgment = dex.move("Judgment");
        CHECK(judgment && judgment->type == data::Type::Normal);
        Combatant arcWater = makeMon(dex, "Arceus-Water", 80);
        arcWater.species = "Arceus-Water";
        Combatant arceus = makeMon(dex, "Arceus", 80);
        arceus.species = "Arceus";
        Combatant waterAbsorber = vaporeon;
        waterAbsorber.ability = "waterabsorb";
        CHECK(arcWater.types == data::TypeList{"Water"});
        CHECK(dmg(arcWater, waterAbsorber, *judgment) == 0);
        CHECK(dmg(arceus, waterAbsorber, *judgment) > 0);

        // Revelation Dance takes the user's primary type (tera type once
        // terastallized): Oricorio-Sensu (Ghost) can't touch Blissey.
        const auto* revdance = dex.move("Revelation Dance");
        Combatant sensu = makeMon(dex, "Oricorio-Sensu", 80);
        CHECK(revdance && !sensu.types.empty() && sensu.types[0] == data::Type::Ghost);
        CHECK(dmg(sensu, blissey, *revdance) == 0);
        Combatant sensuTera = sensu;
        sensuTera.teraType = data::Type::Fire;
        CHECK(dmg(sensuTera, blissey, *revdance) > 0);

        // Weather Ball: type change AND 50 -> 100 power in weather.
        const auto* wball = dex.move("Weather Ball");
        CHECK(wball && wball->basePower == 50);
        DamageContext sunCtx;
        sunCtx.weather = data::Weather::SunnyDay;
        data::MoveData fire100 = *wball;
        fire100.name = "Weather Ball Ref";
        fire100.type = data::Type::Fire;
        fire100.basePower = 100;
        CHECK(dmg(blissey, garchomp, *wball, sunCtx) == dmg(blissey, garchomp, fire100, sunCtx));

        // Tera Stellar keeps the original defensive typing.
        const auto* shadowball = dex.move("Shadow Ball");
        Combatant stellar = blissey;
        stellar.teraType = data::Type::Stellar;
        CHECK(dmg(greninja, stellar, *shadowball) == 0);
        CHECK(dmg(greninja, stellar, *dex.move("Close Combat")) ==
              dmg(greninja, blissey, *dex.move("Close Combat")));

        // Pixilate: Normal moves become Fairy at 1.2x (90 -> 108 BP, STAB).
        const auto* hypervoice = dex.move("Hyper Voice");
        Combatant sylveon = makeMon(dex, "Sylveon", 80);
        sylveon.ability = "pixilate";
        data::MoveData fairy108 = *hypervoice;
        fairy108.name = "Hyper Voice Ref";
        fairy108.type = data::Type::Fairy;
        fairy108.basePower = 108;
        Combatant plainSylveon = sylveon;
        plainSylveon.ability.clear();
        CHECK(dmg(sylveon, garchomp, *hypervoice) == dmg(plainSylveon, garchomp, fairy108));
        CHECK(dmg(sylveon, garchomp, *hypervoice) > dmg(plainSylveon, garchomp, *hypervoice));

        // Mold Breaker: the defender's ability does not exist for the move.
        Combatant excadrill = makeMon(dex, "Excadrill", 80);
        excadrill.ability = "moldbreaker";
        Combatant rotom = makeMon(dex, "Rotom-Wash", 80);
        rotom.ability = "levitate";
        CHECK(dmg(excadrill, rotom, *earthquake) > 0);
        Combatant plainDrill = excadrill;
        plainDrill.ability.clear();
        CHECK(dmg(plainDrill, rotom, *earthquake) == 0);
        Combatant multiscaleNite = makeMon(dex, "Dragonite", 80);
        multiscaleNite.ability = "multiscale";
        Combatant plainNite = multiscaleNite;
        plainNite.ability.clear();
        const auto* ironhead = dex.move("Iron Head");  // Dragonite is EQ-immune
        CHECK(dmg(excadrill, multiscaleNite, *ironhead) == dmg(excadrill, plainNite, *ironhead));
        CHECK(dmg(plainDrill, multiscaleNite, *ironhead) < dmg(plainDrill, plainNite, *ironhead));

        // Tera 60-BP floor does NOT apply to multi-hit moves: a tera-Normal
        // Population Bomb gains STAB only (1.5x), not 3x per hit.
        const auto* popbomb = dex.move("Population Bomb");
        CHECK(popbomb && popbomb->multiaccuracy && popbomb->expectedHits == 10);
        Combatant teraNormChomp = garchomp;
        teraNormChomp.teraType = data::Type::Normal;
        CHECK(dmg(teraNormChomp, blissey, *popbomb) <= 2 * dmg(garchomp, blissey, *popbomb));
        CHECK(dmg(teraNormChomp, blissey, *popbomb) > dmg(garchomp, blissey, *popbomb));
        // Per-hit accuracy: given the first hit lands, 10 x 90% hits average
        // (1 - 0.9^10) / 0.1 = 6.513 hits; No Guard restores all 10.
        data::MoveData pbOnce = *popbomb;
        pbOnce.name = "Population Bomb One";
        pbOnce.expectedHits = 1;
        pbOnce.multiaccuracy = false;
        const int pbHit = dmg(garchomp, blissey, pbOnce);
        CHECK(dmg(garchomp, blissey, *popbomb) ==
              pbHit + static_cast<int>(std::floor(pbHit * 5.513215599)));
        Combatant noGuardChomp = garchomp;
        noGuardChomp.ability = "noguard";
        CHECK(dmg(noGuardChomp, blissey, *popbomb) == pbHit + 9 * pbHit);

        // Sheer Force triggers on ANY secondary (Hurricane's confusion), not on
        // self drops (Superpower).
        const auto* hurricane = dex.move("Hurricane");
        const auto* superpower = dex.move("Superpower");
        CHECK(hurricane && hurricane->hasSecondaries && superpower && !superpower->hasSecondaries);
        Combatant sheerForceChomp = garchomp;
        sheerForceChomp.ability = "sheerforce";
        CHECK(dmg(sheerForceChomp, blissey, *hurricane) > dmg(garchomp, blissey, *hurricane));
        CHECK(dmg(sheerForceChomp, blissey, *superpower) == dmg(garchomp, blissey, *superpower));

        // Knock Off: no 1.5x into an unremovable item (Arceus plate), the
        // 1.5x into a removable one.
        const auto* knockoff = dex.move("Knock Off");
        Combatant plateArceus = arceus;
        plateArceus.item = "flameplate";
        Combatant leftoversArceus = arceus;
        leftoversArceus.item = "leftovers";
        Combatant bareArceus = arceus;
        bareArceus.itemGone = true;
        CHECK(dmg(garchomp, plateArceus, *knockoff) == dmg(garchomp, bareArceus, *knockoff));
        CHECK(dmg(garchomp, leftoversArceus, *knockoff) > dmg(garchomp, bareArceus, *knockoff));

        // Always-crit moves: 1.5x, ignore the defender's positive Def stages
        // and screens.
        const auto* wickedblow = dex.move("Wicked Blow");
        CHECK(wickedblow && wickedblow->willCrit);
        data::MoveData wbRef = *wickedblow;
        wbRef.name = "Wicked Blow Ref";
        wbRef.willCrit = false;
        Combatant urshifu = makeMon(dex, "Urshifu", 80);
        CHECK(dmg(urshifu, toxapex, *wickedblow) > dmg(urshifu, toxapex, wbRef));
        Combatant bulkedPex = toxapex;
        bulkedPex.boosts.def = 2;
        CHECK(dmg(urshifu, bulkedPex, *wickedblow) == dmg(urshifu, toxapex, *wickedblow));
        CHECK(dmg(urshifu, bulkedPex, wbRef) < dmg(urshifu, toxapex, wbRef));
        battle::SideConditions reflectSide;
        reflectSide.reflect = true;
        DamageContext reflectCtx;
        reflectCtx.defenderSide = &reflectSide;
        CHECK(dmg(urshifu, toxapex, *wickedblow, reflectCtx) == dmg(urshifu, toxapex, *wickedblow));
        CHECK(dmg(urshifu, toxapex, wbRef, reflectCtx) < dmg(urshifu, toxapex, wbRef));
        // Infiltrator bypasses screens the same way.
        Combatant infiltrator = urshifu;
        infiltrator.ability = "infiltrator";
        CHECK(dmg(infiltrator, toxapex, wbRef, reflectCtx) == dmg(urshifu, toxapex, wbRef));

        // Foul Play / Body Press modifier chains (audit M2/M3): the stat and
        // stages come from the override, the modifier chain is ALWAYS the
        // user's. The hand-reasoned pins that used to sit here asserted the
        // opposite; the server-derived vectors live in the step1/calc block
        // below. Kept here: a Choice Band on the USER boosts all three.
        const auto* foulplay = dex.move("Foul Play");
        const auto* bodypress = dex.move("Body Press");
        Combatant bandedTusk = makeMon(dex, "Great Tusk", 80);
        bandedTusk.item = "choiceband";
        Combatant plainTusk = bandedTusk;
        plainTusk.item.clear();
        CHECK(dmg(blissey, bandedTusk, *foulplay) == dmg(blissey, plainTusk, *foulplay));
        Combatant bandedBlissey = blissey;
        bandedBlissey.item = "choiceband";
        CHECK(dmg(bandedBlissey, plainTusk, *foulplay) > dmg(blissey, plainTusk, *foulplay));
        CHECK(dmg(bandedBlissey, plainTusk, *bodypress) > dmg(blissey, plainTusk, *bodypress));
        CHECK(dmg(bandedBlissey, plainTusk, *earthquake) > dmg(blissey, plainTusk, *earthquake));

        // Tera Blast goes physical when the user's Attack beats its Special
        // Attack: tera-Ground Garchomp's Tera Blast equals a physical Ground
        // 80 BP reference.
        const auto* tblast = dex.move("Tera Blast");
        Combatant teraGroundChomp = garchomp;
        teraGroundChomp.teraType = data::Type::Ground;
        data::MoveData physGround = *tblast;
        physGround.name = "Tera Blast Ref";
        physGround.type = data::Type::Ground;
        physGround.category = data::MoveCategory::Physical;
        CHECK(dmg(teraGroundChomp, blissey, *tblast) == dmg(teraGroundChomp, blissey, physGround));
        data::MoveData specGround = physGround;
        specGround.category = data::MoveCategory::Special;
        CHECK(dmg(teraGroundChomp, blissey, *tblast) > dmg(teraGroundChomp, blissey, specGround));

        // Hex doubles into a statused target; Eruption scales with the user's
        // HP; Hydro Steam is boosted, not halved, by sun.
        const auto* hex = dex.move("Hex");
        Combatant parPex = toxapex;
        parPex.status = data::Status::Par;
        CHECK(dmg(greninja, parPex, *hex) > 1.8 * dmg(greninja, toxapex, *hex));
        const auto* eruption = dex.move("Eruption");
        Combatant halfTran = heatran;
        halfTran.hpPercent = 50;
        CHECK(dmg(halfTran, blissey, *eruption) < 0.6 * dmg(heatran, blissey, *eruption));
        const auto* hydrosteam = dex.move("Hydro Steam");
        CHECK(dmg(greninja, garchomp, *hydrosteam, sunCtx) > dmg(greninja, garchomp, *hydrosteam));
        CHECK(dmg(greninja, garchomp, *surf, sunCtx) < dmg(greninja, garchomp, *surf));

        // Disguise / Multiscale only absorb the FIRST hit of a multi-hit move.
        const auto* rockblast = dex.move("Rock Blast");
        Combatant mimi = makeMon(dex, "Mimikyu", 80);
        mimi.species = "Mimikyu";
        mimi.ability = "disguise";
        CHECK(dmg(garchomp, mimi, *earthquake) == std::max(1, mimi.stats.hp / 8));
        CHECK(dmg(garchomp, mimi, *rockblast) > mimi.stats.hp / 8);
        CHECK(dmg(garchomp, multiscaleNite, *rockblast) > dmg(garchomp, plainNite, *rockblast) / 2);
        CHECK(dmg(garchomp, multiscaleNite, *rockblast) < dmg(garchomp, plainNite, *rockblast));

        // Adaptability is judged on the CURRENT typing: after a tera into a
        // new type the original types no longer get the 2.0x.
        Combatant crawdaunt = makeMon(dex, "Crawdaunt", 80);
        crawdaunt.ability = "adaptability";
        Combatant plainDaunt = crawdaunt;
        plainDaunt.ability.clear();
        CHECK(dmg(crawdaunt, blissey, *knockoff) > dmg(plainDaunt, blissey, *knockoff));
        Combatant teraDaunt = crawdaunt;
        teraDaunt.teraType = data::Type::Ghost;
        Combatant teraPlainDaunt = plainDaunt;
        teraPlainDaunt.teraType = data::Type::Ghost;
        CHECK(dmg(teraDaunt, blissey, *knockoff) == dmg(teraPlainDaunt, blissey, *knockoff));

        // Struggle is typeless: hits Ghosts, no STAB for Normal users.
        const auto* struggle = dex.move("Struggle");
        Combatant misma = makeMon(dex, "Mismagius", 80);
        CHECK(dmg(garchomp, misma, *struggle) > 0);
        Combatant normalChomp = garchomp;
        normalChomp.types = {"Normal"};
        CHECK(dmg(normalChomp, blissey, *struggle) == dmg(garchomp, blissey, *struggle));

        // Poltergeist fails into a target known to hold nothing.
        const auto* poltergeist = dex.move("Poltergeist");
        Combatant barePex = toxapex;
        barePex.itemGone = true;
        CHECK(dmg(misma, barePex, *poltergeist) == 0);
        CHECK(dmg(misma, toxapex, *poltergeist) > 0);

        // Protosynthesis / Quark Drive boost the HIGHEST stat: Great Tusk's
        // Booster Energy lands on Attack (not Speed); Iron Bundle's on Speed.
        Combatant boosterTusk = plainTusk;
        boosterTusk.ability = "protosynthesis";
        boosterTusk.item = "boosterenergy";
        CHECK(dmg(boosterTusk, blissey, *earthquake) > dmg(plainTusk, blissey, *earthquake));
        CHECK(battle::calc::effectiveSpeed(boosterTusk, false) ==
              battle::calc::effectiveSpeed(plainTusk, false));
        Combatant bundle = makeMon(dex, "Iron Bundle", 80);
        bundle.ability = "quarkdrive";
        Combatant boosterBundle = bundle;
        boosterBundle.item = "boosterenergy";
        CHECK(battle::calc::effectiveSpeed(boosterBundle, false) >
              battle::calc::effectiveSpeed(bundle, false));
        // Weather / terrain activation without the item.
        Combatant sunTusk = plainTusk;
        sunTusk.ability = "protosynthesis";
        CHECK(dmg(sunTusk, blissey, *earthquake, sunCtx) > dmg(sunTusk, blissey, *earthquake));
        DamageContext electric;
        electric.terrain = data::Terrain::Electric;
        CHECK(battle::calc::effectiveSpeed(bundle, false, data::Weather::None,
                                           data::Terrain::Electric) >
              battle::calc::effectiveSpeed(bundle, false));

        // Fluffy halves contact, doubles Fire; Wind Rider blanks wind moves.
        Combatant fluffy = makeMon(dex, "Houndstone", 80);
        fluffy.ability = "fluffy";
        Combatant plainHound = fluffy;
        plainHound.ability.clear();
        const auto* crunch = dex.move("Crunch");  // contact; Houndstone is Fighting-immune
        CHECK(dmg(garchomp, fluffy, *crunch) < dmg(garchomp, plainHound, *crunch));
        const auto* flamethrower = dex.move("Flamethrower");
        CHECK(dmg(heatran, fluffy, *flamethrower) > dmg(heatran, plainHound, *flamethrower));
        Combatant windRider = makeMon(dex, "Brambleghast", 80);
        windRider.ability = "windrider";
        CHECK(dmg(blissey, windRider, *hurricane) == 0);

        // Attacker accuracy modifiers.
        Combatant hustler = garchomp;
        hustler.ability = "hustle";
        CHECK(battle::calc::moveAccuracy(*closecombat, data::Weather::None, hustler) == 0.8);
        CHECK(battle::calc::moveAccuracy(*surf, data::Weather::None, hustler) ==
              1.0);  // special: unaffected
        Combatant eyes = garchomp;
        eyes.ability = "compoundeyes";
        const auto* thunder = dex.move("Thunder");
        CHECK(std::abs(battle::calc::moveAccuracy(*thunder, data::Weather::None, eyes) - 0.91) <
              1e-9);
        CHECK(battle::calc::moveAccuracy(*thunder, data::Weather::RainDance, eyes) == 1.0);
        CHECK(dmg(hustler, blissey, *earthquake) > dmg(garchomp, blissey, *earthquake));

        // Chained final modifiers round ONCE: Reflect + Life Orb on the 182
        // Garchomp EQ vector is modify(182, chain(2048, 5324) = 2662) = 118.
        Combatant orbChomp = garchomp;
        orbChomp.item = "lifeorb";
        CHECK(dmg(orbChomp, toxapex, *earthquake, reflectCtx) == 118);
    }

    // --- step1/calc (master plan Step 1, fix31): server-derived vectors.
    // Every number below was measured on the vendored server (simcheck.js /
    // simcheck2.js: gen9customgame, L80, 85 EV / 31 IV / neutral, crits
    // disabled, rolls pinned to 85 and 100), so a check names the exact
    // min..max the sim produced. ---
    {
        const auto range = [&](const Combatant& a, const Combatant& d, const data::MoveData& m,
                               int expLo, int expHi, const DamageContext& c = {}) {
            const auto est = battle::calc::estimateDamage(a, d, m, dex, c);
            return est.minDamage == expLo && est.maxDamage == expHi;
        };
        const auto dmg = [&](const Combatant& a, const Combatant& d, const data::MoveData& m,
                             const DamageContext& c = {}) {
            return battle::calc::estimateDamage(a, d, m, dex, c).maxDamage;
        };
        const auto mon = [&](const char* species, const char* ability, const char* item = "") {
            Combatant c = makeMon(dex, species, 80);
            c.ability = ability;
            c.item = item;
            return c;
        };
        const Combatant chomp = mon("Garchomp", "roughskin");
        const Combatant pex = mon("Toxapex", "regenerator");

        // M2 Body Press: user's Def + Def stages, then the USER's Atk chain.
        const auto* bodypress = dex.move("Body Press");
        CHECK(range(mon("Corviknight", "pressure"), chomp, *bodypress, 51, 60));
        CHECK(range(mon("Corviknight", "pressure", "choiceband"), chomp, *bodypress, 76, 90));
        Combatant gutsCorv = mon("Corviknight", "guts");
        gutsCorv.status = data::Status::Brn;
        CHECK(range(gutsCorv, chomp, *bodypress, 76, 90));  // Guts, and no burn halving
        CHECK(range(mon("Corviknight", "hugepower"), chomp, *bodypress, 101, 119));
        // No Def-side modifier touches it: Fur Coat, Eviolite, Sword of Ruin,
        // snow's Ice Def boost all read like their plain counterparts.
        CHECK(range(mon("Persian-Alola", "furcoat"), chomp, *bodypress, 34, 41));
        CHECK(range(mon("Persian-Alola", "technician"), chomp, *bodypress, 34, 41));
        CHECK(range(mon("Dusclops", "pressure", "eviolite"), chomp, *bodypress, 60, 71));
        CHECK(range(mon("Dusclops", "pressure"), chomp, *bodypress, 60, 71));
        {  // 228-259 on the server, 259 being Chien-Pao's max HP (a KO)
            const auto ruin = battle::calc::estimateDamage(
                mon("Corviknight", "pressure"), mon("Chien-Pao", "swordofruin"), *bodypress, dex);
            const auto plain = battle::calc::estimateDamage(
                mon("Corviknight", "pressure"), mon("Chien-Pao", "pressure"), *bodypress, dex);
            CHECK(ruin.minDamage == 228 && ruin.maxDamage >= 259);
            CHECK(plain.minDamage == ruin.minDamage && plain.maxDamage == ruin.maxDamage);
        }
        // ...but the opposing Tablets of Ruin (an Atk-chain aura) does.
        CHECK(range(mon("Corviknight", "pressure"), mon("Wo-Chien", "tabletsofruin"), *bodypress,
                    74, 88));
        DamageContext snowCtx;
        snowCtx.weather = data::Weather::Snow;
        CHECK(range(mon("Avalugg", "sturdy"), chomp, *bodypress, 80, 95, snowCtx));
        CHECK(range(mon("Avalugg", "sturdy"), chomp, *bodypress, 80, 95));
        // Def stages count, Atk stages do not.
        Combatant lowDefCorv = mon("Corviknight", "pressure");
        lowDefCorv.boosts.def = -1;
        CHECK(range(lowDefCorv, chomp, *bodypress, 34, 41));
        Combatant atkUpCorv = mon("Corviknight", "pressure");
        atkUpCorv.boosts.atk = 1;
        CHECK(range(atkUpCorv, chomp, *bodypress, 51, 60));

        // M3 Foul Play: target's Atk + target's Atk stages, then the USER's
        // chain — the target's Band / Huge Power / Guts count for nothing.
        const auto* foulplay = dex.move("Foul Play");
        const Combatant buzz = mon("Mandibuzz", "overcoat");
        CHECK(range(buzz, chomp, *foulplay, 106, 126));
        CHECK(range(buzz, mon("Garchomp", "roughskin", "choiceband"), *foulplay, 106, 126));
        CHECK(range(mon("Mandibuzz", "overcoat", "choiceband"), chomp, *foulplay, 160, 189));
        CHECK(range(buzz, mon("Azumarill", "hugepower"), *foulplay, 30, 36));
        CHECK(range(mon("Mandibuzz", "hugepower"), chomp, *foulplay, 211, 250));
        Combatant burnedConk = mon("Conkeldurr", "guts");
        burnedConk.status = data::Status::Brn;
        CHECK(range(buzz, burnedConk, *foulplay, 57, 67));
        CHECK(range(buzz, mon("Conkeldurr", "ironfist"), *foulplay, 57, 67));
        Combatant burnedBuzz = buzz;
        burnedBuzz.status = data::Status::Brn;  // the USER's burn halves it
        CHECK(range(burnedBuzz, chomp, *foulplay, 53, 63));
        Combatant boostedClod = mon("Clodsire", "waterabsorb");
        boostedClod.boosts.atk = 2;
        CHECK(range(buzz, boostedClod, *foulplay, 195, 229));
        CHECK(range(buzz, mon("Clodsire", "waterabsorb"), *foulplay, 97, 115));
        Combatant unawareClod = boostedClod;
        unawareClod.ability = "unaware";  // Unaware target: its own stages zeroed
        CHECK(range(buzz, unawareClod, *foulplay, 97, 115));

        // M4 Mold Breaker class suppresses ONLY `breakable` abilities (loaded
        // from abilities.json flags): the Ruin auras, Shadow Shield and
        // Prism Armor survive; Multiscale does not.
        CHECK(dex.ability("multiscale") && dex.ability("multiscale")->breakable);
        CHECK(dex.ability("disguise") && dex.ability("disguise")->breakable);
        CHECK(dex.ability("tabletsofruin") && !dex.ability("tabletsofruin")->breakable);
        CHECK(dex.ability("shadowshield") && !dex.ability("shadowshield")->breakable);
        CHECK(dex.ability("prismarmor") && !dex.ability("prismarmor")->breakable);
        const auto* ironhead = dex.move("Iron Head");
        const auto* crunch = dex.move("Crunch");
        const Combatant mbDrill = mon("Excadrill", "moldbreaker");
        const Combatant plainDrill = mon("Excadrill", "sandrush");
        CHECK(range(mbDrill, mon("Wo-Chien", "tabletsofruin"), *ironhead, 67, 79));
        CHECK(range(plainDrill, mon("Wo-Chien", "tabletsofruin"), *ironhead, 67, 79));
        CHECK(range(mbDrill, mon("Lunala", "shadowshield"), *crunch, 130, 154));
        CHECK(range(plainDrill, mon("Lunala", "shadowshield"), *crunch, 130, 154));
        CHECK(range(mbDrill, mon("Necrozma", "prismarmor"), *ironhead, 88, 105));
        CHECK(range(plainDrill, mon("Necrozma", "prismarmor"), *ironhead, 88, 105));
        CHECK(range(mbDrill, mon("Dragonite", "multiscale"), *crunch, 62, 73));
        CHECK(dmg(plainDrill, mon("Dragonite", "multiscale"), *crunch) < 62);

        // ignoreAbility moves follow the same breakable rule.
        const auto* sunsteel = dex.move("Sunsteel Strike");
        const auto* moongeist = dex.move("Moongeist Beam");
        const Combatant dusk = mon("Necrozma-Dusk-Mane", "prismarmor");
        CHECK(range(dusk, mon("Dragonite", "multiscale"), *sunsteel, 132, 156));
        CHECK(range(dusk, mon("Dragonite", "innerfocus"), *sunsteel, 132, 156));
        CHECK(range(dusk, mon("Dragonite", "multiscale"), *ironhead, 52, 62));
        CHECK(range(mon("Lunala", "shadowshield"), mon("Lunala", "shadowshield"), *moongeist, 216,
                    254));
        CHECK(dmg(mon("Lunala", "shadowshield"), mon("Lunala", "pressure"), *moongeist) >= 350);

        // Tera Shift (the predicted / announced ability) IS Tera Shell in the
        // calc: a fresh Terapagos-Terastal resists everything.
        const Combatant shift = mon("Terapagos-Terastal", "terashift");
        const Combatant shell = mon("Terapagos-Terastal", "terashell");
        CHECK(range(chomp, shift, *earthquake, 50, 59));
        CHECK(range(chomp, shell, *earthquake, 50, 59));
        Combatant chippedShift = shift;
        chippedShift.hpPercent = 99;
        CHECK(range(chomp, chippedShift, *earthquake, 100, 118));

        // Ice Face: the first PHYSICAL hit into a fresh Eiscue is nothing;
        // special hits land; later hits of a multi-hit move land; a busted
        // face takes full damage; Mold Breaker goes straight through. An
        // unknown ability on Eiscue is priced as the shield (it is the only
        // ability the species has).
        const auto* dracometeor = dex.move("Draco Meteor");
        const auto* rockblast = dex.move("Rock Blast");
        const Combatant eiscue = mon("Eiscue", "iceface");
        CHECK(range(chomp, eiscue, *earthquake, 0, 0));
        CHECK(range(chomp, mon("Eiscue", ""), *earthquake, 0, 0));
        CHECK(range(chomp, eiscue, *dracometeor, 103, 123));
        CHECK(dmg(chomp, eiscue, *rockblast) > 0);
        CHECK(dmg(chomp, eiscue, *rockblast) < dmg(chomp, mon("Eiscue", "pressure"), *rockblast));
        Combatant bustedEiscue = eiscue;
        bustedEiscue.disguiseBusted = true;
        CHECK(dmg(chomp, bustedEiscue, *earthquake) > 0);
        CHECK(range(mbDrill, eiscue, *ironhead, 168, 198));
        CHECK(dmg(chomp, mon("Eiscue-Noice", "iceface"), *earthquake) > 0);

        // Punk Rock: 1.3x on the user's sound moves.
        const auto* boomburst = dex.move("Boomburst");
        CHECK(range(mon("Toxtricity", "punkrock"), chomp, *boomburst, 133, 157));
        CHECK(range(mon("Toxtricity", "plus"), chomp, *boomburst, 102, 121));
        CHECK(range(mon("Toxtricity", "punkrock", "choicespecs"), chomp, *boomburst, 199, 235));

        // Sacred Sword ignores the target's Def stages (both signs).
        const auto* sacredsword = dex.move("Sacred Sword");
        const Combatant gallade = mon("Gallade", "sharpness");
        Combatant corvUp = mon("Corviknight", "pressure");
        corvUp.boosts.def = 2;
        Combatant corvDown = mon("Corviknight", "pressure");
        corvDown.boosts.def = -2;
        CHECK(range(gallade, corvUp, *sacredsword, 135, 160));
        CHECK(range(gallade, mon("Corviknight", "pressure"), *sacredsword, 135, 160));
        CHECK(range(gallade, corvDown, *sacredsword, 135, 160));
        CHECK(dmg(gallade, corvUp, *ironhead) < dmg(gallade, corvDown, *ironhead));

        // Supreme Overlord: 1 + 0.1 per fallen teammate, capped at 5.
        const auto* kowtow = dex.move("Kowtow Cleave");
        const Combatant gambit = mon("Kingambit", "supremeoverlord");
        DamageContext fallen3, fallen5, fallen7;
        fallen3.attackerFallen = 3;
        fallen5.attackerFallen = 5;
        fallen7.attackerFallen = 7;
        CHECK(range(gambit, pex, *kowtow, 67, 81));
        CHECK(range(gambit, pex, *kowtow, 88, 105, fallen3));
        CHECK(range(gambit, pex, *kowtow, 102, 120, fallen5));
        CHECK(range(gambit, pex, *kowtow, 102, 120, fallen7));
        CHECK(range(mon("Kingambit", "defiant"), pex, *kowtow, 67, 81, fallen5));

        // Analytic: 1.3x only when the user acts last (ctx.movesLast).
        const auto* flashcannon = dex.move("Flash Cannon");
        DamageContext last;
        last.movesLast = true;
        CHECK(range(mon("Magnezone", "analytic"), chomp, *flashcannon, 127, 150, last));
        CHECK(range(mon("Magnezone", "analytic"), chomp, *flashcannon, 97, 115));
        CHECK(range(mon("Magnezone", "magnetpull"), chomp, *flashcannon, 97, 115, last));

        // Payback / Avalanche double when moving last — Payback not into a
        // target that switched in this turn.
        const auto* payback = dex.move("Payback");
        const auto* avalanche = dex.move("Avalanche");
        CHECK(range(mon("Ursaluna", "guts"), chomp, *payback, 79, 94, last));
        CHECK(range(mon("Ursaluna", "guts"), chomp, *payback, 40, 48));
        DamageContext lastIntoSwitch = last;
        lastIntoSwitch.defenderSwitchedIn = true;
        CHECK(range(mon("Ursaluna", "guts"), chomp, *payback, 40, 48, lastIntoSwitch));
        CHECK(range(mon("Avalugg", "sturdy"), chomp, *avalanche, 252, 300));
        CHECK(dmg(mon("Avalugg", "sturdy"), chomp, *avalanche, last) > 1.9 * 300);

        // Protean / Libero: an unfired change STABs the next move at the calc
        // level (root threat / gKO helpers see it, not just the sim); a burned
        // change (proteanUsed) or a tera locks the typing.
        const auto* uturn = dex.move("U-turn");
        CHECK(range(mon("Greninja", "protean"), chomp, *uturn, 61, 73));
        CHECK(range(mon("Greninja", "torrent"), chomp, *uturn, 41, 49));
        Combatant usedGren = mon("Greninja", "protean");
        usedGren.types = {"Ice"};  // retyped by an earlier Ice Beam
        usedGren.proteanUsed = true;
        CHECK(range(usedGren, chomp, *uturn, 41, 49));
        Combatant teraGren = mon("Greninja", "libero");
        teraGren.teraType = data::Type::Water;
        CHECK(range(teraGren, chomp, *uturn, 41, 49));
        // Same mon, same typing, ONLY proteanUsed differs from the fresh query
        // above: the memo key must carry the flag (else this reads 61-73).
        Combatant burnedGren = mon("Greninja", "protean");
        burnedGren.proteanUsed = true;
        CHECK(range(burnedGren, chomp, *uturn, 41, 49));

        // Unburden: 2x Speed once the item is KNOWN gone — never off an
        // unknown item.
        Combatant lucha = mon("Hawlucha", "unburden");
        const double luchaSpe = battle::calc::effectiveSpeed(lucha, false);
        Combatant poppedLucha = lucha;
        poppedLucha.itemGone = true;
        CHECK(battle::calc::effectiveSpeed(poppedLucha, false) == 2 * luchaSpe);
        Combatant holdingLucha = lucha;
        holdingLucha.item = "sitrusberry";
        CHECK(battle::calc::effectiveSpeed(holdingLucha, false) == luchaSpe);

        // Paralysis order (server conditions.ts): the rounded modifier chain
        // FIRST, then floor(spe / 2). Garchomp L79 (207 Spe) + Scarf + par:
        // floor(pokeRound(310.5) / 2) = 155, not pokeRound(103 * 1.5) = 154.
        Combatant slowChomp = makeMon(dex, "Garchomp", 79);
        CHECK(slowChomp.stats.spe == 207);
        slowChomp.item = "choicescarf";
        slowChomp.status = data::Status::Par;
        CHECK(battle::calc::effectiveSpeed(slowChomp, false) == 155);

        // Tera 60-BP floor: applied AFTER the BasePower chain (Technician's
        // 75 is not floored, and not raised to 90 either), exempt for
        // priority / multi-hit / bp-0-or-150 callbacks; Stored Power and
        // Acrobatics ARE floored.
        const auto* confusion = dex.move("Confusion");
        const auto* psychic = dex.move("Psychic");
        Combatant mimeTech = mon("Mr. Mime", "technician");
        mimeTech.teraType = data::Type::Psychic;
        Combatant mimeFilter = mon("Mr. Mime", "filter");
        mimeFilter.teraType = data::Type::Psychic;
        CHECK(range(mimeTech, chomp, *confusion, 100, 118));
        CHECK(range(mimeFilter, chomp, *confusion, 80, 96));
        CHECK(range(mimeFilter, chomp, *psychic, 120, 142));
        Combatant luchaFlying = mon("Hawlucha", "unburden", "leftovers");
        luchaFlying.teraType = data::Type::Flying;
        Combatant luchaFighting = mon("Hawlucha", "unburden", "leftovers");
        luchaFighting.teraType = data::Type::Fighting;
        CHECK(range(luchaFlying, chomp, *acrobatics, 68, 82));
        CHECK(range(luchaFighting, chomp, *acrobatics, 48, 57));
        const auto* mudshot = dex.move("Mud Shot");
        const auto* bulldoze = dex.move("Bulldoze");
        const auto* lowkick = dex.move("Low Kick");
        Combatant groundChomp = chomp;
        groundChomp.teraType = data::Type::Ground;
        CHECK(range(groundChomp, pex, *mudshot, 92, 112));
        CHECK(range(groundChomp, pex, *bulldoze, 124, 148));
        Combatant fightChomp = chomp;
        fightChomp.teraType = data::Type::Fighting;
        CHECK(range(fightChomp, pex, *lowkick, 15, 18));  // bp-0 callback: exempt
        Combatant espeonTera = mon("Espeon", "magicbounce");
        espeonTera.teraType = data::Type::Psychic;
        CHECK(range(espeonTera, chomp, *storedpower, 98, 116));
        CHECK(range(mon("Espeon", "magicbounce"), chomp, *storedpower, 25, 30));

        // M1 at the calc end: "Snow" is the token every snow effect keys on
        // (battle_state aliases the protocol's "Snowscape" to it).
        CHECK(range(mon("Falinks", "defiant"), mon("Abomasnow", "soundproof"), *closecombat, 174,
                    206, snowCtx));
        {  // no weather: 260-275 on the server, the 275 being max HP (a KO)
            const auto est = battle::calc::estimateDamage(
                mon("Falinks", "defiant"), mon("Abomasnow", "soundproof"), *closecombat, dex);
            CHECK(est.minDamage == 260 && est.maxDamage >= 275);
        }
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
        CHECK(second.minDamage == first.minDamage && second.maxDamage == first.maxDamage &&
              second.minPercent == first.minPercent && second.maxPercent == first.maxPercent);
        // Boosts are part of the key: +2 Atk must MISS the memo and price
        // bigger, not return the unboosted entry (the mutation this guards:
        // dropping boosts from hashCombatant).
        atk.boosts.atk = 2;
        const auto boostedHit = battle::calc::estimateDamage(atk, def, *earthquake, dex);
        CHECK(boostedHit.maxDamage > first.maxDamage);
        // Same again for a defender-side key field: a burnedHit attacker's
        // physical hit halves — status must not collide with the clean entry.
        atk.boosts.atk = 0;
        atk.status = data::Status::Brn;
        const auto burnedHit = battle::calc::estimateDamage(atk, def, *earthquake, dex);
        CHECK(burnedHit.maxDamage < first.maxDamage);
    }

    // --- Step 3: role-aware stat estimate. Blissey L85 base Atk 10: neutral
    // floor((20+52)*85/100)+5 = 66, the role's 0 Atk EV+IV gives
    // floor(20*85/100)+5 = 22 (the mechanics audit's 66-vs-22). Calyrex-Ice
    // L72 base Spe 50: 114 neutral, 77 on the 0-Spe Trick Room role. The set
    // overload applies a deviation only when EVERY role agrees: Blissey's
    // single role does, Calyrex-Ice's two roles disagree on Spe. ---
    {
        const data::Species* bl = dex.species("Blissey");
        const data::RandbatsSet* blSet = dex.randbats("Blissey");
        CHECK(bl && blSet && !blSet->roles.empty());
        if (bl && blSet && !blSet->roles.empty()) {
            CHECK(estimateRandbatsStats(bl->baseStats, 85).atk == 66);
            CHECK(estimateRandbatsStats(bl->baseStats, 85, blSet->roles[0]).atk == 22);
            CHECK(estimateRandbatsStats(bl->baseStats, 85, *blSet).atk == 22);
            // Untouched stats are bit-identical to the neutral estimate.
            CHECK(estimateRandbatsStats(bl->baseStats, 85, *blSet).hp ==
                  estimateRandbatsStats(bl->baseStats, 85).hp);
            CHECK(estimateRandbatsStats(bl->baseStats, 85, *blSet).spe ==
                  estimateRandbatsStats(bl->baseStats, 85).spe);
        }
        const data::Species* ci = dex.species("Calyrex-Ice");
        const data::RandbatsSet* ciSet = dex.randbats("Calyrex-Ice");
        CHECK(ci && ciSet && ciSet->roles.size() >= 2);
        if (ci && ciSet && ciSet->roles.size() >= 2) {
            CHECK(estimateRandbatsStats(ci->baseStats, 72).spe == 114);
            const data::RandbatsRole* tr = nullptr;
            for (const auto& r : ciSet->roles) {
                if (r.evs.spe == 0) tr = &r;
            }
            CHECK(tr != nullptr);
            if (tr) CHECK(estimateRandbatsStats(ci->baseStats, 72, *tr).spe == 77);
            // Roles disagree -> the set overload keeps the neutral Spe.
            CHECK(estimateRandbatsStats(ci->baseStats, 72, *ciSet).spe == 114);
        }
    }

    return finishSuite("damage-calc");
}
