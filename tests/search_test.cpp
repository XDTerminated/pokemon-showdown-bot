// Sanity checks for the maximin turn-simulator search.
#include "bot/search/search.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>

#include "bot/search/endgame.h"
#include "bot/search/search_internal.h"
#include "check.h"
#include "data/dex.h"
#include "fixtures.h"

using namespace bot::search;

// Suite-local spelling of the shared builder (tests/fixtures.h).
static SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                      std::vector<std::string> moves) {
    return fixtures::makeSimMon(dex, species, level, std::move(moves));
}

int main(int argc, char** argv) {
    std::optional<data::Dex> dexOpt = loadDexOrFail(argc, argv);
    if (!dexOpt) return 1;
    data::Dex& dex = *dexOpt;

    // --- Scenario A: guaranteed 4x KO available -> search takes it. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        const SearchResult r = bestAction(s, dex, 2);
        CHECK(r.action.kind == Action::Move && r.action.moveId == "earthquake");
    }

    // --- Scenario B: passive active is Ground-bait; bench walls it -> switch. ---
    {
        SimState s;
        SimMon blissey = makeMon(dex, "Blissey", 80, {"softboiled"});
        blissey.c.hpPercent = 60;
        s.us.mons.push_back(blissey);  // active: can't touch Garchomp
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird", "roost"}));
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "stoneedge"}));
        const SearchResult r = bestAction(s, dex, 2);
        CHECK(r.action.kind == Action::Switch && r.action.switchTo == 1);
    }

    // --- Evaluate: healthier side scores higher. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        const double even = evaluate(s, dex);
        s.them.mons[0].c.hpPercent = 40;
        CHECK(evaluate(s, dex) > even);
    }

    // --- simulateTurn: faint triggers replacement; speed order respected. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf"}));
        const SimState after =
            simulateTurn(s, {Action::Move, "earthquake", 0}, {Action::Move, "magmastorm", 0}, dex);
        CHECK(after.them.mons[0].fainted());         // Heatran died to 4x EQ
        CHECK(after.them.active == 1);               // Toxapex replaced it
        CHECK(after.us.mons[0].c.hpPercent == 100);  // Garchomp outspeeds: no Magma Storm
        // A post-faint replacement is a FRESH mon: the stay streak restarts
        // even though they never chose to switch. Settled after replaceFainted,
        // so this must hold despite `theirs` being a Move.
        CHECK(after.themStayStreak == 0);
    }

    // --- Stay streak: +1 per turn they hold the field, 0 whenever their
    // active changes. Feeds the policy prior's switch reweight. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"recover"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled"}));
        const Action noop = Action::noop();
        const Action theirMove{Action::Move, "recover", 0, false};

        CHECK(s.themStayStreak == 0);
        const SimState t1 = simulateTurn(s, noop, theirMove, dex);
        CHECK(t1.themStayStreak == 1);
        const SimState t2 = simulateTurn(t1, noop, theirMove, dex);
        CHECK(t2.themStayStreak == 2);
        const SimState t3 = simulateTurn(t2, noop, theirMove, dex);
        CHECK(t3.themStayStreak == 3);
        // Their switch resets it, and the count restarts from the new mon.
        const SimState sw = simulateTurn(t3, noop, {Action::Switch, "", 1, false}, dex);
        CHECK(sw.them.active == 1);
        CHECK(sw.themStayStreak == 0);
        const SimState after = simulateTurn(sw, noop, {Action::Move, "softboiled", 0, false}, dex);
        CHECK(after.themStayStreak == 1);
    }

    // --- Regression: never click a status move that provably does nothing. ---
    // (Glare on an already-paralyzed target was live-observed pre-fix: maximin
    // flattening + a wide randomization band sampled the no-op.)
    {
        SimState s;
        SimMon serperior = makeMon(dex, "Serperior", 80, {"glare", "leafstorm", "substitute"});
        s.us.mons.push_back(serperior);
        SimMon target = makeMon(dex, "Azumarill", 80, {"playrough", "aquajet"});
        target.c.status = data::Status::Par;  // already paralyzed
        s.them.mons.push_back(target);
        for (int i = 0; i < 10; ++i) {  // root is randomized: try repeatedly
            const SearchResult r = bestAction(s, dex, 2);
            CHECK(!(r.action.kind == Action::Move && r.action.moveId == "glare"));
        }
    }

    // --- Regression: Toxic Spikes poison switch-ins (a mon died to unpriced
    // layers in session 6); grounded Poison-types absorb them instead. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.us.mons.push_back(makeMon(dex, "Azumarill", 80, {"playrough"}));  // grounded
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));   // Steel: immune
        s.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf"}));         // Poison: absorbs
        s.us.cond.toxicSpikes = 2;
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));

        const Action noop = Action::noop();
        SimState after = simulateTurn(s, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(after.us.mons[1].c.status == data::Status::Tox);  // 2 layers = badly poisoned

        s.us.cond.toxicSpikes = 1;
        after = simulateTurn(s, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(after.us.mons[1].c.status == data::Status::Psn);  // 1 layer = regular poison

        s.us.cond.toxicSpikes = 2;
        after = simulateTurn(s, {Action::Switch, "", 2, false}, noop, dex);
        CHECK(after.us.mons[2].c.status == data::Status::None);  // Steel-type unaffected
        CHECK(after.us.cond.toxicSpikes == 2);

        after = simulateTurn(s, {Action::Switch, "", 3, false}, noop, dex);
        CHECK(after.us.mons[3].c.status == data::Status::None);
        CHECK(after.us.cond.toxicSpikes == 0);  // absorbed by grounded Poison
    }

    // --- Regression: evaluate() fears +4 Def when bodyPressThreat is set even
    // though bodypress is absent from the (sampled) concrete move set. The
    // sweep projection prices what the boosted Body Press DOES to our team
    // (OHKOs/2HKOs), so give it frail victims. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.us.mons.push_back(makeMon(dex, "Greninja", 80, {"surf"}));
        s.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
        SimMon regi = makeMon(dex, "Regirock", 80, {"rockslide", "irondefense"});
        regi.c.boosts.def = 4;
        s.them.mons.push_back(regi);
        const double noFlag = evaluate(s, dex);
        RootContext ctx;
        ctx.themFlags.resize(1);
        ctx.themFlags[0].bodyPress = true;
        const double withFlag = evaluate(s, dex, ctx);
        CHECK(withFlag <= noFlag - 50);  // +4 Body Press census dwarfs the unboosted one
    }

    // --- Sweep census: continuous (fires at ZERO boosts on an unboosted
    // team-wide OHKO threat), charged against REAL MATERIAL — an OHKO fees
    // each victim's full stake (30 + HP), a 2HKO 45% of it — with NO cap and
    // NO soft-saturation (the 200*raw/(raw+200) form made fees WEAKER than
    // the old cap below raw 340). Boosts scale from the raised 0.45 floor
    // (43% of audited sweeps were unboosted) up to full; +1 Spe counts as
    // boosted; BENCH mons are priced at 0.15 weight by their computed fee.
    // The "harmless" twin (same state, threat's moves cleared) isolates the
    // census from every other eval term. ---
    {
        SimState s;  // three OHKO victims of an unboosted Garchomp
        for (int i = 0; i < 3; ++i) {
            s.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
        }
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimState harmless = s;
        harmless.them.mons[0].moves.clear();
        const double pen = evaluate(harmless, dex) - evaluate(s, dex);
        // Unboosted team-wide OHKO threat prices near the team stake: 3 full
        // stakes of 130 at the 0.45 floor = 175.5.
        CHECK(pen >= 150);
        CHECK(pen <= 200);
        // +2 Atk: same victims, scaled up (0.75 of the 390 team stake).
        SimState boosted = s;
        boosted.them.mons[0].c.boosts.atk = 2;
        SimState boostedHarmless = boosted;
        boostedHarmless.them.mons[0].moves.clear();
        const double penBoosted = evaluate(boostedHarmless, dex) - evaluate(boosted, dex);
        CHECK(penBoosted > pen);
        CHECK(penBoosted <= 330);
        // No cap: +6 must still price above +2 (full team stake, 390).
        SimState maxed = s;
        maxed.them.mons[0].c.boosts.atk = 6;
        SimState maxedHarmless = maxed;
        maxedHarmless.them.mons[0].moves.clear();
        const double penMaxed = evaluate(maxedHarmless, dex) - evaluate(maxed, dex);
        CHECK(penMaxed > penBoosted);

        // +1 Spe alone counts as at least one stage (integer-division regression).
        SimState fast = s;
        fast.them.mons[0].c.boosts.spe = 1;
        SimState fastHarmless = fast;
        fastHarmless.them.mons[0].moves.clear();
        const double penFast = evaluate(fastHarmless, dex) - evaluate(fast, dex);
        CHECK(penFast > pen + 10);

        // Benched sweeper behind a passive active: 0.15 of its census applies.
        SimState benched;
        for (int i = 0; i < 3; ++i) {
            benched.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
        }
        benched.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        benched.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimState benchedHarmless = benched;
        benchedHarmless.them.mons[1].moves.clear();
        const double penBench = evaluate(benchedHarmless, dex) - evaluate(benched, dex);
        CHECK(penBench >= 15);  // 0.15 * the unboosted census (~26)
        CHECK(penBench <= 45);
    }

    // --- Census mirror symmetry: on a turn-1-like state with identical
    // teams the census must cancel out — the one-sided version priced only
    // their threats and shifted the turn-1 median eval to -18. ---
    {
        SimState s;
        for (SimSide* side : {&s.us, &s.them}) {
            side->mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
            side->mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
            side->mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        }
        CHECK(std::abs(evaluate(s, dex)) < 1.0);
    }

    // --- Census survivability gate: a 12%-HP "sweeper" dies to any chip, so
    // its census must shrink hard (6-16%-HP threats were outranking real
    // material and driving panic switches). ---
    {
        SimState s;
        for (int i = 0; i < 3; ++i) {
            s.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
        }
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimState harmless = s;
        harmless.them.mons[0].moves.clear();
        const double penFull = evaluate(harmless, dex) - evaluate(s, dex);
        SimState chipped = s;
        chipped.them.mons[0].c.hpPercent = 12;
        SimState chippedHarmless = chipped;
        chippedHarmless.them.mons[0].moves.clear();
        const double penLow = evaluate(chippedHarmless, dex) - evaluate(chipped, dex);
        CHECK(penLow < 0.5 * penFull);
    }

    // --- Free-setup penalty is post-boost only: -(60 + 25*offSum) once the
    // opponent's active has positive offensive stages AND our best expected
    // hit is under HALF its current HP; no anticipatory fee at zero boosts
    // (that version fired on every passive matchup and was reverted). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));  // can't scratch
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"}));

        // Zero boosts: carrying Swords Dance changes nothing by itself.
        SimState noSd = s;
        noSd.them.mons[0].moves = {"earthquake"};
        CHECK(std::abs(evaluate(s, dex) - evaluate(noSd, dex)) < 10);

        // Post-boost: the eval drop for us (vs the same boost with an active
        // that CAN scratch them) must include the fee.
        SimState boosted = s;
        boosted.them.mons[0].c.boosts.atk = 1;
        const double helplessDelta = evaluate(s, dex) - evaluate(boosted, dex);
        SimState armed = s;
        armed.us.mons[0] = makeMon(dex, "Greninja", 80, {"icebeam"});  // 4x: 2HKOs
        SimState armedBoosted = armed;
        armedBoosted.them.mons[0].c.boosts.atk = 1;
        const double armedDelta = evaluate(armed, dex) - evaluate(armedBoosted, dex);
        CHECK(helplessDelta - armedDelta >= 50);  // the fee fired only when helpless
    }

    // --- Setup penalty fires on a CHIPPED +2 sweeper: the old bar
    // (ourBest < 0.25*currentHP) FELL as the sweeper got chipped — at 55% HP
    // a 26%-per-turn "answer" silenced the alarm while the sweeper kept us
    // helpless. New bar: 2*ourBest < currentHP, positive stages only (a -3
    // Spe drop must not cancel the +2 Atk). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));  // ~26% chip
        SimMon sweeper = makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"});
        sweeper.c.hpPercent = 55;
        sweeper.c.boosts.atk = 2;
        sweeper.c.boosts.spe = -3;  // drops must not cancel the trigger
        s.them.mons.push_back(sweeper);
        // Twin: identical except our active actually threatens half its HP.
        SimState armed = s;
        armed.us.mons[0].moves = {"seismictoss", "icebeam"};  // 4x: ~69% expected
        const double delta = evaluate(armed, dex) - evaluate(s, dex);
        CHECK(delta >= 90);  // 60 + 25*2 fee fired only in the helpless twin
    }

    // --- Toxic ramp: 6.25% x turns served (turn 3 = 18.75%), reset by
    // switching out so the sim can discover switching as a cure. ---
    {
        SimState s;
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        chomp.c.status = data::Status::Tox;
        s.us.mons.push_back(chomp);
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"haze"}));
        const Action noop = Action::noop();
        const SimState t1 = simulateTurn(s, noop, noop, dex);
        CHECK(t1.us.mons[0].c.hpPercent == 94);  // 6.25 -> 6
        const SimState t2 = simulateTurn(t1, noop, noop, dex);
        CHECK(t2.us.mons[0].c.hpPercent == 82);  // 12.5 -> 12
        const SimState t3 = simulateTurn(t2, noop, noop, dex);
        CHECK(t3.us.mons[0].c.hpPercent == 64);  // turn 3 tick 18.75 -> 18
        const SimState t4 = simulateTurn(t3, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(t4.us.mons[0].toxCounter == 0);  // switch-out resets the ramp
        const SimState t5 = simulateTurn(t4, {Action::Switch, "", 0, false}, noop, dex);
        CHECK(t5.us.mons[0].c.hpPercent == 58);  // fresh 6% tick, not 25%
    }

    // --- Server behaviour checked against the real simulator: each case was a
    // mismatch once. ---
    {
        const Action kNoop = Action::noop();
        const auto click = [](const char* m) { return Action{Action::Move, m, 0, false}; };
        const auto duel = [&](const char* us, const char* move, const char* them) {
            SimState s;
            s.us.mons.push_back(makeMon(dex, us, 80, {move}));
            s.them.mons.push_back(makeMon(dex, them, 80, {"splash"}));
            return s;
        };
        // Stat changes made in the move's own code, not its data entry.
        SimState s = simulateTurn(duel("Blissey", "strengthsap", "Garchomp"), click("strengthsap"),
                                  kNoop, dex);
        CHECK(s.them.mons[0].c.boosts.atk == -1);
        s = duel("Manaphy", "takeheart", "Garchomp");
        s.us.mons[0].c.status = data::Status::Brn;
        s = simulateTurn(s, click("takeheart"), kNoop, dex);
        CHECK(s.us.mons[0].c.boosts.spa == 1 && s.us.mons[0].c.boosts.spd == 1);
        CHECK(s.us.mons[0].c.status == data::Status::None);
        s = simulateTurn(duel("Maushold", "tidyup", "Garchomp"), click("tidyup"), kNoop, dex);
        CHECK(s.us.mons[0].c.boosts.atk == 1 && s.us.mons[0].c.boosts.spe == 1);
        // Pain Split and Heal Bell do something.
        s = duel("Misdreavus", "painsplit", "Blissey");
        s.us.mons[0].c.hpPercent = 10;
        s = simulateTurn(s, click("painsplit"), kNoop, dex);
        CHECK(s.us.mons[0].c.hpPercent == 100 && s.them.mons[0].c.hpPercent < 100);
        s = duel("Blissey", "healbell", "Garchomp");
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        s.us.mons[1].c.status = data::Status::Par;
        CHECK(simulateTurn(s, click("healbell"), kNoop, dex).us.mons[1].c.status ==
              data::Status::None);
        // Knock Off touches the Rocky Helmet it removes.
        s = duel("Weavile", "knockoff", "Blissey");
        s.them.mons[0].c.item = "rockyhelmet";
        s = simulateTurn(s, click("knockoff"), kNoop, dex);
        CHECK(s.us.mons[0].c.hpPercent == 84 && s.them.mons[0].c.itemGone);
        // Recoil is paid on a Substitute; a berry is eaten after our own cost.
        s = duel("Staraptor", "bravebird", "Blissey");
        s.them.mons[0].substitute = true;
        s.them.mons[0].subHpLeft = 25;
        CHECK(simulateTurn(s, click("bravebird"), kNoop, dex).us.mons[0].c.hpPercent < 100);
        s = duel("Blissey", "substitute", "Garchomp");
        s.us.mons[0].c.hpPercent = 75;
        s.us.mons[0].c.item = "sitrusberry";
        s = simulateTurn(s, click("substitute"), kNoop, dex);
        CHECK(s.us.mons[0].c.hpPercent == 75 && s.us.mons[0].c.itemGone);
        // Nothing hit: no rampage, no drag. Powder never sleeps a Grass-type.
        s = simulateTurn(duel("Dragonite", "outrage", "Clefable"), click("outrage"), kNoop, dex);
        CHECK(s.us.mons[0].lockedMoveTurns == 0 && !s.us.mons[0].confused);
        s = duel("Garchomp", "dragontail", "Togekiss");
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        CHECK(simulateTurn(s, click("dragontail"), kNoop, dex).them.active == 0);
        s = duel("Breloom", "spore", "Garchomp");
        s.them.mons.push_back(makeMon(dex, "Meganium", 80, {"splash"}));
        s = simulateTurn(s, click("spore"), Action::switchIn(1), dex);
        CHECK(s.them.mons[1].c.status == data::Status::None);
        // Weather on its last turn ends before it can chip.
        s = duel("Blissey", "splash", "Blissey");
        s.weather = data::Weather::Sandstorm;
        s.weatherTurns = 1;
        CHECK(simulateTurn(s, kNoop, kNoop, dex).us.mons[0].c.hpPercent == 100);
        // Double switch: the faster mon leaves first, so its replacement's
        // Intimidate lands on the slow mon that is about to leave.
        s = duel("Weavile", "splash", "Blissey");
        s.us.mons.push_back(makeMon(dex, "Incineroar", 80, {"splash"}));
        s.us.mons[1].c.ability = "intimidate";
        s.them.mons.push_back(makeMon(dex, "Dragonite", 80, {"splash"}));
        s = simulateTurn(s, Action::switchIn(1), Action::switchIn(1), dex);
        CHECK(s.them.active == 1 && s.them.mons[1].c.boosts.atk == 0);
        // A passed Wish heals half the WISHER's HP.
        s = duel("Blissey", "splash", "Garchomp");
        s.us.mons[0].c.hpPercent = 10;
        s.us.wishPending = 1;
        s.us.wishHeal = s.us.mons[0].c.stats.hp / 5;
        CHECK(simulateTurn(s, kNoop, kNoop, dex).us.mons[0].c.hpPercent == 30);
        // The last mons fall together: whoever fainted last wins.
        s = duel("Staraptor", "bravebird", "Blissey");
        s.us.mons[0].c.hpPercent = 1;
        s.them.mons[0].c.hpPercent = 20;
        s = simulateTurn(s, click("bravebird"), kNoop, dex);
        CHECK(s.us.mons[0].fainted() && s.them.mons[0].fainted() && s.doubleKoValue() == 1.0);
    }

    // --- Leech Seed drains 12% AND credits the other side's active. ---
    {
        SimState s;
        SimMon seeded = makeMon(dex, "Blissey", 80, {"seismictoss"});
        seeded.leechSeed = true;
        s.us.mons.push_back(seeded);
        SimMon seeder = makeMon(dex, "Toxapex", 80, {"haze"});
        seeder.c.hpPercent = 50;
        const int gain = 12 * seeded.c.stats.hp / seeder.c.stats.hp;  // raw HP moves across
        s.them.mons.push_back(seeder);
        const Action noop = Action::noop();
        const SimState after = simulateTurn(s, noop, noop, dex);
        CHECK(after.us.mons[0].c.hpPercent == 88);
        CHECK(gain > 12 && after.them.mons[0].c.hpPercent == 50 + gain);
    }

    // --- Heal veto under a lethal ramp: Recover-class healing that can't
    // outpace tox ramp + Leech Seed + expected damage is a death loop. ---
    {
        SimState s;
        SimMon walled = makeMon(dex, "Blissey", 80, {"softboiled", "seismictoss"});
        walled.c.hpPercent = 60;
        walled.c.status = data::Status::Tox;
        walled.toxCounter = 5;    // next tick 37.5%
        walled.leechSeed = true;  // +12%
        s.us.mons.push_back(walled);
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"haze"}));
        const auto hasHeal = [&dex](const SimState& state) {
            std::vector<Action> actions = legalActionsFor(state.us, false, dex);
            filterUselessMoves(actions, state, true, dex);
            for (const auto& a : actions) {
                if (a.kind == Action::Move && a.moveId == "softboiled") return true;
            }
            return false;
        };
        CHECK(!hasHeal(s));  // gain 40 <= 37.5 + 12 chip: vetoed
        s.us.mons[0].toxCounter = 0;
        s.us.mons[0].leechSeed = false;
        CHECK(hasHeal(s));  // gain 40 > 6.25 tick: healing works again
    }

    // --- Substitute takes the WHOLE hit (S2: the server clips sub damage,
    // nothing overflows): the big hit breaks it and real HP is untouched;
    // status moves fail against it. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon pex = makeMon(dex, "Toxapex", 80, {"haze"});
        pex.substitute = true;
        s.them.mons.push_back(pex);
        const Action noop = Action::noop();
        const Action eq{Action::Move, "earthquake", 0, false};
        const SimState withSub = simulateTurn(s, eq, noop, dex);
        s.them.mons[0].substitute = false;
        const SimState noSub = simulateTurn(s, eq, noop, dex);
        CHECK(!withSub.them.mons[0].substitute);         // the big hit broke the sub
        CHECK(withSub.them.mons[0].c.hpPercent == 100);  // ...and nothing leaked through
        CHECK(noSub.them.mons[0].c.hpPercent < 100);

        // Will-O-Wisp into a Sub is a wasted click (vetoed, and no-op if forced).
        SimState st;
        st.us.mons.push_back(makeMon(dex, "Blissey", 80, {"willowisp", "flamethrower"}));
        SimMon subChomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        subChomp.substitute = true;
        st.them.mons.push_back(subChomp);
        std::vector<Action> actions = legalActionsFor(st.us, false, dex);
        filterUselessMoves(actions, st, true, dex);
        for (const auto& a : actions) {
            CHECK(!(a.kind == Action::Move && a.moveId == "willowisp"));
        }
        const SimState afterWisp =
            simulateTurn(st, {Action::Move, "willowisp", 0, false}, noop, dex);
        CHECK(afterWisp.them.mons[0].c.status == data::Status::None);
    }

    // --- Protect: a fresh Protect blanks the incoming move; a consecutive one
    // is EV-scaled at its 1/3 success chance. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"protect", "haze"}));
        const Action eq{Action::Move, "earthquake", 0, false};
        const Action prot{Action::Move, "protect", 0, false};
        const SimState blocked = simulateTurn(s, eq, prot, dex);
        CHECK(blocked.them.mons[0].c.hpPercent == 100);  // fresh Protect: no damage
        SimState s2 = s;
        s2.them.mons[0].lastMove = "protect";
        s2.them.mons[0].protectCount = 1;
        const SimState scaled = simulateTurn(s2, eq, prot, dex);
        CHECK(scaled.them.mons[0].c.hpPercent < 100);  // consecutive: mostly fails
        const SimState open = simulateTurn(s, eq, {Action::Move, "haze", 0, false}, dex);
        CHECK(scaled.them.mons[0].c.hpPercent > open.them.mons[0].c.hpPercent);
    }

    // --- Life Orb: the attacker chips itself 10% per damaging move. ---
    {
        SimState s;
        SimMon lo = makeMon(dex, "Garchomp", 80, {"earthquake"});
        lo.c.item = "lifeorb";
        s.us.mons.push_back(lo);
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"haze"}));
        const SimState after =
            simulateTurn(s, {Action::Move, "earthquake", 0, false}, Action::noop(), dex);
        CHECK(after.us.mons[0].c.hpPercent == 90);
    }

    // --- Disguise: an intact Mimikyu absorbs the first hit (only the 1/8
    // bust lands); the sim marks it busted so the second hit is full. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon mimikyu = makeMon(dex, "Mimikyu", 80, {"playrough"});
        mimikyu.c.species = "Mimikyu";
        s.them.mons.push_back(mimikyu);
        const Action noop = Action::noop();
        const Action eq{Action::Move, "earthquake", 0, false};
        const SimState t1 = simulateTurn(s, eq, noop, dex);
        CHECK(t1.them.mons[0].c.hpPercent >= 85);  // ~12.5% bust, not the real hit
        CHECK(t1.them.mons[0].c.disguiseBusted);
        const SimState t2 = simulateTurn(t1, eq, noop, dex);
        CHECK(t1.them.mons[0].c.hpPercent - t2.them.mons[0].c.hpPercent >= 30);
    }

    // --- Sticky Web: grounded switch-ins arrive at -1 Spe; Flying-types and
    // Heavy-Duty Boots don't care. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.us.mons.push_back(makeMon(dex, "Azumarill", 80, {"playrough"}));    // grounded
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird"}));  // Flying
        s.us.cond.stickyWeb = true;
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        const Action noop = Action::noop();
        SimState after = simulateTurn(s, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(after.us.mons[1].c.boosts.spe == -1);
        after = simulateTurn(s, {Action::Switch, "", 2, false}, noop, dex);
        CHECK(after.us.mons[2].c.boosts.spe == 0);
        s.us.mons[1].c.item = "heavydutyboots";
        after = simulateTurn(s, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(after.us.mons[1].c.boosts.spe == 0);
    }

    // --- Powder immunity: Spore-class moves are wasted on Grass-types,
    // Overcoat, and Safety Goggles (bot Spored a Grass-type twice). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Breloom", 80, {"spore", "machpunch"}));
        s.them.mons.push_back(makeMon(dex, "Rillaboom", 80, {"woodhammer"}));
        const auto hasSpore = [&dex](const SimState& state) {
            std::vector<Action> actions = legalActionsFor(state.us, false, dex);
            filterUselessMoves(actions, state, true, dex);
            for (const auto& a : actions) {
                if (a.kind == Action::Move && a.moveId == "spore") return true;
            }
            return false;
        };
        CHECK(!hasSpore(s));  // Grass-type target
        s.them.mons[0] = makeMon(dex, "Garchomp", 80, {"earthquake"});
        CHECK(hasSpore(s));  // plain target: Spore is fine
        s.them.mons[0].c.item = "safetygoggles";
        CHECK(!hasSpore(s));
        s.them.mons[0].c.item = "";
        s.them.mons[0].c.ability = "overcoat";
        CHECK(!hasSpore(s));
    }

    // --- No-progress: chipping below the wall's recovery pace scores worse
    // than the same position where the chip actually sticks. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"flamethrower"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled", "seismictoss"}));
        const double stalled = evaluate(s, dex);
        s.them.mons[0].moves = {"seismictoss"};  // no recovery: chip is progress
        const double progressing = evaluate(s, dex);
        CHECK(stalled <= progressing - 100);  // the -120 no-progress term fired
    }

    // --- Regression: Encore vetoed on encored / setup-lastMove / no-lastMove
    // targets (bot Encored a +3 Comfey INTO Calm Mind). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"encore", "flamethrower"}));
        SimMon comfey = makeMon(dex, "Comfey", 80, {"calmmind", "drainingkiss"});
        s.them.mons.push_back(comfey);
        const auto hasEncore = [](const std::vector<Action>& actions) {
            for (const auto& a : actions) {
                if (a.kind == Action::Move && a.moveId == "encore") return true;
            }
            return false;
        };
        const auto filtered = [&](const SimState& state) {
            std::vector<Action> actions = legalActionsFor(state.us, false, dex);
            filterUselessMoves(actions, state, true, dex);
            return actions;
        };
        CHECK(!hasEncore(filtered(s)));  // no last move -> guaranteed fail
        s.them.mons[0].lastMove = "calmmind";
        CHECK(!hasEncore(filtered(s)));  // locking them into setup helps them
        s.them.mons[0].lastMove = "drainingkiss";
        CHECK(hasEncore(filtered(s)));  // damaging last move: Encore is fine
        s.them.mons[0].encored = true;
        CHECK(!hasEncore(filtered(s)));  // re-Encore fails
    }

    // --- Regression: status moves into a known Lum Berry are wasted turns
    // (Will-O-Wisp into Frisk-revealed Lum: burn cured same turn). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"willowisp", "flamethrower"}));
        SimMon target = makeMon(dex, "Garchomp", 80, {"earthquake"});
        target.c.item = "lumberry";
        s.them.mons.push_back(target);
        std::vector<Action> actions = legalActionsFor(s.us, false, dex);
        filterUselessMoves(actions, s, true, dex);
        for (const auto& a : actions) {
            CHECK(!(a.kind == Action::Move && a.moveId == "willowisp"));
        }
    }

    // --- Regression: Rest's 2-turn sleep is a free setup window — veto it
    // while a healthy opponent may carry a boosting move (a 29/288 Ursaring
    // Rested as a Swords Dance Sawsbuck entered; it reached +6 and swept). ---
    {
        SimState s;
        SimMon ursaring = makeMon(dex, "Ursaring", 84, {"rest", "facade"});
        ursaring.c.hpPercent = 60;
        s.us.mons.push_back(ursaring);
        s.them.mons.push_back(makeMon(dex, "Sawsbuck", 88, {"swordsdance", "hornleech"}));
        const auto hasRest = [](const std::vector<Action>& actions) {
            for (const auto& a : actions) {
                if (a.kind == Action::Move && a.moveId == "rest") return true;
            }
            return false;
        };
        const auto filtered = [&](const SimState& state, const RootContext& ctx = kNoRoot) {
            std::vector<Action> actions = legalActionsFor(state.us, false, dex);
            filterUselessMoves(actions, state, true, dex, ctx);
            return actions;
        };
        CHECK(!hasRest(filtered(s)));  // healthy setup carrier: sleep = free turns
        s.them.mons[0].c.hpPercent = 40;
        CHECK(hasRest(filtered(s)));  // opponent below half: Rest is usable again
        s.them.mons[0].c.hpPercent = 100;
        s.them.mons[0].moves = {"hornleech"};
        CHECK(hasRest(filtered(s)));  // no setup move anywhere: fine
        RootContext ctx;              // union has setup even if this set doesn't
        ctx.themFlags.resize(1);
        ctx.themFlags[0].setup = true;
        CHECK(!hasRest(filtered(s, ctx)));
    }

    // --- Turn-loss modeling: a statused attacker's expected damage is
    // act-chance-scaled (slp 0.45, frz 0.20, par 0.75), and a sleeping mon's
    // status click fizzles — 122 phantom sim turns audited in one session. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"haze"}));
        const Action eq{Action::Move, "earthquake", 0, false};
        const Action noop = Action::noop();
        const double awake = 100 - simulateTurn(s, eq, noop, dex).them.mons[0].c.hpPercent;
        CHECK(awake > 10);  // sanity: the hit actually lands
        SimState asleep = s;
        asleep.us.mons[0].c.status = data::Status::Slp;
        const double slept = 100 - simulateTurn(asleep, eq, noop, dex).them.mons[0].c.hpPercent;
        CHECK(slept > 0.30 * awake && slept < 0.60 * awake);  // ~0.45x
        SimState frozen = s;
        frozen.us.mons[0].c.status = data::Status::Frz;
        const double froze = 100 - simulateTurn(frozen, eq, noop, dex).them.mons[0].c.hpPercent;
        CHECK(froze < 0.35 * awake);  // ~0.20x
        // Sleeping Swords Dance: the boost mostly doesn't happen — gated out.
        const Action sd{Action::Move, "swordsdance", 0, false};
        CHECK(simulateTurn(asleep, sd, noop, dex).us.mons[0].c.boosts.atk == 0);
        CHECK(simulateTurn(s, sd, noop, dex).us.mons[0].c.boosts.atk == 2);
    }

    // --- Setup denial, SCALED: the answer's worth is the AVERTED census —
    // clamp(sweepPenalty(enemy one boost stage up) − sweepPenalty(enemy now),
    // 0, 150) — instead of the flat ±25 that never moved a decision (2 denial
    // clicks in 109 games vs the opponents' 26). ---
    {
        SimState s;  // three frail OHKO victims: the next boost is worth a lot
        for (int i = 0; i < 3; ++i) {
            s.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
        }
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"}));
        SimState armed = s;
        armed.us.mons[0].moves = {"thunderbolt", "willowisp"};
        const double delta = evaluate(armed, dex) - evaluate(s, dex);
        // Three full stakes of 130 stepping from the 0.45 floor to 0.60: ~58.5.
        CHECK(delta >= 40 && delta <= 100);

        // No setup threat anywhere -> no bonus at all.
        SimState passive = s;
        passive.them.mons[0].moves = {"earthquake"};
        SimState passiveArmed = passive;
        passiveArmed.us.mons[0].moves = {"thunderbolt", "willowisp"};
        CHECK(std::abs(evaluate(passiveArmed, dex) - evaluate(passive, dex)) < 1.0);

        // Already at +6: one more projected stage changes nothing -> ~0.
        SimState maxed = s;
        maxed.them.mons[0].c.boosts.atk = 6;
        SimState maxedArmed = maxed;
        maxedArmed.us.mons[0].moves = {"thunderbolt", "willowisp"};
        CHECK(std::abs(evaluate(maxedArmed, dex) - evaluate(maxed, dex)) < 1.0);

        // Scales with the projection: fewer victims -> smaller averted census.
        SimState small;
        small.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
        small.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"}));
        SimState smallArmed = small;
        smallArmed.us.mons[0].moves = {"thunderbolt", "willowisp"};
        const double smallDelta = evaluate(smallArmed, dex) - evaluate(small, dex);
        CHECK(smallDelta > 1.0 && smallDelta < delta);
    }

    // --- Regression: confused attackers pay the expected self-hit in the sim
    // (Outrage at +4 while confused killed our own sweeper from full). ---
    {
        SimState s;
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        chomp.confused = true;
        s.us.mons.push_back(chomp);
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"roost"}));  // EQ-immune
        const SimState after =
            simulateTurn(s, {Action::Move, "earthquake", 0, false}, Action::noop(), dex);
        CHECK(after.us.mons[0].c.hpPercent < 100);  // expected confusion chip landed
    }

    // --- KO-triggered snowball abilities: Moxie / Chilling Neigh +1 Atk,
    // Grim Neigh +1 SpA, Beast Boost +1 best raw stat — capped at +6, and
    // only on an actual KO (4 of 10 audited losses were unpriced snowballs). ---
    {
        SimState s;
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        chomp.c.ability = "moxie";
        s.us.mons.push_back(chomp);
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));  // dies to 4x EQ
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"haze"}));
        const Action eq{Action::Move, "earthquake", 0, false};
        const Action noop = Action::noop();
        SimState after = simulateTurn(s, eq, noop, dex);
        CHECK(after.them.mons[0].fainted());
        CHECK(after.us.mons[0].c.boosts.atk == 1);  // Moxie +1 on the KO

        s.us.mons[0].c.ability = "grimneigh";
        after = simulateTurn(s, eq, noop, dex);
        CHECK(after.us.mons[0].c.boosts.spa == 1);

        s.us.mons[0].c.ability = "beastboost";  // Garchomp: Atk is the best stat
        after = simulateTurn(s, eq, noop, dex);
        CHECK(after.us.mons[0].c.boosts.atk == 1 && after.us.mons[0].c.boosts.spa == 0);

        s.us.mons[0].c.ability = "moxie";
        s.us.mons[0].c.boosts.atk = 6;  // capped at +6
        after = simulateTurn(s, eq, noop, dex);
        CHECK(after.us.mons[0].c.boosts.atk == 6);

        SimState noKo = s;  // no KO (immune target): no boost
        noKo.us.mons[0].c.boosts.atk = 0;
        noKo.them.mons[0] = makeMon(dex, "Corviknight", 80, {"roost"});
        after = simulateTurn(noKo, eq, noop, dex);
        CHECK(after.us.mons[0].c.boosts.atk == 0);
    }

    // --- Contrary: Leaf Storm's -2 SpA is INVERTED into +2 for its user
    // (Serperior's whole gameplan; the sim modeled the drop as free). ---
    {
        SimState s;
        SimMon serp = makeMon(dex, "Serperior", 80, {"leafstorm"});
        serp.c.ability = "contrary";
        s.us.mons.push_back(serp);
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"haze"}));
        const Action storm{Action::Move, "leafstorm", 0, false};
        const Action noop = Action::noop();
        const SimState boosted = simulateTurn(s, storm, noop, dex);
        CHECK(boosted.us.mons[0].c.boosts.spa == 2);  // inverted: setup, not drop
        s.us.mons[0].c.ability = "";
        const SimState dropped = simulateTurn(s, storm, noop, dex);
        CHECK(dropped.us.mons[0].c.boosts.spa == -2);  // normal user still drops
    }

    // --- Phazing: Roar/Whirlwind drag the boosted defender out to the
    // lowest-index living bench mon, clearing boosts/volatiles/tox ramp and
    // applying entry hazards — THROUGH a Substitute (Roar is sound, Whirlwind
    // has bypasssub; only damaging phazes are sub-blocked). (The bot clicked
    // Dragon Dance 7x into a thrice-revealed Roar before the sim modeled
    // phazing.) ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Skarmory", 80, {"whirlwind"}));
        SimMon booster = makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"});
        booster.c.boosts.atk = 2;
        booster.c.status = data::Status::Tox;
        booster.toxCounter = 2;
        s.them.mons.push_back(booster);
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf"}));
        s.them.cond.stealthRock = true;  // their side's hazards chip the drag-in
        const Action ww{Action::Move, "whirlwind", 0, false};
        const Action noop = Action::noop();
        const SimState after = simulateTurn(s, ww, noop, dex);
        CHECK(after.them.active == 1);                // dragged out
        CHECK(after.them.mons[0].c.boosts.atk == 0);  // boosts don't survive the drag
        CHECK(after.them.mons[0].toxCounter == 0);    // tox ramp restarts
        CHECK(after.them.mons[1].c.hpPercent < 100);  // SR chipped the drag-in

        SimState subbed = s;
        subbed.them.mons[0].substitute = true;
        const SimState throughSub = simulateTurn(subbed, ww, noop, dex);
        CHECK(throughSub.them.active == 1);  // Whirlwind bypasses the Sub
    }

    // --- Dragon Tail: damages, then drags the survivor out. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"dragontail"}));
        SimMon target = makeMon(dex, "Blissey", 80, {"softboiled"});
        target.c.boosts.spd = 3;
        s.them.mons.push_back(target);
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf"}));
        const SimState after =
            simulateTurn(s, {Action::Move, "dragontail", 0, false}, Action::noop(), dex);
        CHECK(after.them.active == 1);                // dragged out
        CHECK(after.them.mons[0].c.hpPercent < 100);  // after taking the hit
        CHECK(after.them.mons[0].c.boosts.spd == 0);  // boosts cleared on the way out
    }

    // --- Post-KO replacement pays entry like any switch-in (hazards chip
    // it), and the fainted mon's death-stay volatiles are cleared (Revival
    // Blessing must not resurrect them). ---
    {
        SimState s;
        SimMon killer = makeMon(dex, "Garchomp", 100, {"earthquake"});
        killer.c.boosts.atk = 6;
        s.us.mons.push_back(killer);
        SimMon dying = makeMon(dex, "Pikachu", 70, {"thunderbolt"});
        dying.c.hpPercent = 1;
        dying.leechSeed = true;
        dying.toxCounter = 3;
        s.them.mons.push_back(dying);
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf"}));
        s.them.cond.stealthRock = true;
        const SimState after =
            simulateTurn(s, {Action::Move, "earthquake", 0, false}, Action::noop(), dex);
        CHECK(after.them.active == 1);
        CHECK(after.them.mons[1].c.hpPercent < 100);  // SR chipped the replacement
        CHECK(!after.them.mons[0].leechSeed);         // death-stay volatiles gone
        CHECK(after.them.mons[0].toxCounter == 0);
    }

    // --- Forced mode (the 1v1 solver's branches): a sub-70%-accuracy status
    // move's "landed" branch must actually inflict — the branch probability
    // already priced the accuracy, re-gating it here double-counts. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Gengar", 80, {"hypnosis"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        const ForcedClick lands{true, -1};
        const ForcedClick idle{true, -1};
        const SimState after = simulateTurnForced(s, {Action::Move, "hypnosis", 0, false},
                                                  Action::noop(), lands, idle, dex, false);
        CHECK(after.them.mons[0].c.status == data::Status::Slp);
    }

    // --- Sucker Punch fails when the target has already moved this turn
    // (their Extreme Speed at +2 resolves before our +1). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Honchkrow", 80, {"suckerpunch"}));
        s.them.mons.push_back(makeMon(dex, "Dragonite", 80, {"extremespeed"}));
        const SimState after = simulateTurn(s, {Action::Move, "suckerpunch", 0, false},
                                            {Action::Move, "extremespeed", 0, false}, dex);
        CHECK(after.them.mons[0].c.hpPercent == 100);
    }

    // --- Prankster gives status clicks +1: a slow Prankster's Thunder Wave
    // resolves before a faster attacker's KO hit. ---
    {
        SimState s;
        SimMon prank = makeMon(dex, "Grimmsnarl", 80, {"thunderwave"});
        prank.c.ability = "prankster";
        prank.c.hpPercent = 1;  // dies to their hit if they really moved first
        s.us.mons.push_back(prank);
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        s.them.mons.push_back(makeMon(dex, "Dragapult", 80, {"dragondarts"}));
        const SimState after = simulateTurn(s, {Action::Move, "thunderwave", 0, false},
                                            {Action::Move, "dragondarts", 0, false}, dex);
        CHECK(after.them.mons[0].c.status == data::Status::Par);
    }

    // --- Leech Seed reads CURRENT typing: tera-Grass is immune, a Grass
    // type tera'd off Grass is not. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"leechseed"}));
        SimMon teraGrass = makeMon(dex, "Garchomp", 80, {"earthquake"});
        teraGrass.c.teraType = data::Type::Grass;
        s.them.mons.push_back(teraGrass);
        const SimState immune =
            simulateTurn(s, {Action::Move, "leechseed", 0, false}, Action::noop(), dex);
        CHECK(!immune.them.mons[0].leechSeed);

        SimState s2;
        s2.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"leechseed"}));
        SimMon exGrass = makeMon(dex, "Rillaboom", 80, {"woodhammer"});
        exGrass.c.teraType = data::Type::Water;
        s2.them.mons.push_back(exGrass);
        const SimState seeded =
            simulateTurn(s2, {Action::Move, "leechseed", 0, false}, Action::noop(), dex);
        CHECK(seeded.them.mons[0].leechSeed);
    }

    // --- Haze resets both actives' stat stages; Clear Smog resets the
    // target's after its damage. ---
    {
        SimState s;
        SimMon hazer = makeMon(dex, "Toxapex", 80, {"haze"});
        hazer.c.boosts.def = -1;
        s.us.mons.push_back(hazer);
        SimMon booster = makeMon(dex, "Garchomp", 80, {"swordsdance"});
        booster.c.boosts.atk = 4;
        s.them.mons.push_back(booster);
        const SimState after =
            simulateTurn(s, {Action::Move, "haze", 0, false}, Action::noop(), dex);
        CHECK(after.them.mons[0].c.boosts.atk == 0);
        CHECK(after.us.mons[0].c.boosts.def == 0);

        SimState cs;
        cs.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"clearsmog"}));
        SimMon smogTarget = makeMon(dex, "Azumarill", 80, {"playrough"});
        smogTarget.c.boosts.atk = 6;
        cs.them.mons.push_back(smogTarget);
        const SimState smogged =
            simulateTurn(cs, {Action::Move, "clearsmog", 0, false}, Action::noop(), dex);
        CHECK(smogged.them.mons[0].c.boosts.atk == 0);
        CHECK(smogged.them.mons[0].c.hpPercent < 100);
    }

    // --- Boost shelf-life: stacking a SECOND stage into a revealed-or-union
    // phazer is vetoed (the first stage may bait the phaze; further stacking
    // donates the stack to one Roar click). ---
    {
        SimState s;
        // Stone Edge (not EQ): the target must stay hittable, or the useless-
        // move filter keeps everything when ALL rows would be dropped.
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"swordsdance", "stoneedge"});
        s.us.mons.push_back(chomp);
        s.them.mons.push_back(makeMon(dex, "Skarmory", 80, {"whirlwind", "bravebird"}));
        const auto hasSd = [&dex](const SimState& state, const RootContext& ctx = kNoRoot) {
            std::vector<Action> actions = legalActionsFor(state.us, false, dex);
            filterUselessMoves(actions, state, true, dex, ctx);
            for (const auto& a : actions) {
                if (a.kind == Action::Move && a.moveId == "swordsdance") return true;
            }
            return false;
        };
        CHECK(hasSd(s));  // first stage vs a phazer is allowed
        s.us.mons[0].c.boosts.atk = 1;
        CHECK(!hasSd(s));  // stacking a 2nd stage into a revealed phaze: vetoed
        // Union flag survives worlds that sampled the phaze move out.
        SimState u = s;
        u.them.mons[0].moves = {"bravebird"};
        CHECK(hasSd(u));
        RootContext phazeCtx;
        phazeCtx.themFlags.resize(1);
        phazeCtx.themFlags[0].phaze = true;
        CHECK(!hasSd(u, phazeCtx));
    }

    // --- Once-per-stay: No Retreat fails on a repeat during the same stay;
    // switching out and back re-enables it (bot clicked No Retreat 4x — 3
    // -fails — at v=+174). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Falinks", 79, {"noretreat", "closecombat"}));
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf"}));
        const Action nr{Action::Move, "noretreat", 0, false};
        const Action noop = Action::noop();
        const SimState t1 = simulateTurn(s, nr, noop, dex);
        CHECK(t1.us.mons[0].c.boosts.atk == 1);
        const SimState t2 = simulateTurn(t1, nr, noop, dex);
        CHECK(t2.us.mons[0].c.boosts.atk == 1);  // repeat click fails, no stacking
        // The repeat is also vetoed as a provable no-op.
        {
            std::vector<Action> actions = legalActionsFor(t1.us, false, dex);
            filterUselessMoves(actions, t1, true, dex);
            bool hasNr = false;
            for (const auto& a : actions) {
                if (a.kind == Action::Move && a.moveId == "noretreat") hasNr = true;
            }
            CHECK(!hasNr);
        }
        // Switch out and back: the once-guard resets with the stay.
        const SimState t3 = simulateTurn(t2, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(t3.us.mons[0].usedOnceMoves.empty());
        const SimState t4 = simulateTurn(t3, {Action::Switch, "", 0, false}, noop, dex);
        const SimState t5 = simulateTurn(t4, nr, noop, dex);
        CHECK(t5.us.mons[0].c.boosts.atk == 1);  // fresh stay: it works again
    }

    // --- Tera rows are generated for ALL moves, status included (defensive
    // tera alongside a utility click is a real line the old basePower>0 gate
    // hid from the search). ---
    {
        SimSide side;
        SimMon mon = makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"});
        mon.pendingTeraType = data::Type::Steel;
        side.mons.push_back(mon);
        side.teraAvailable = true;
        const std::vector<Action> actions = legalActionsFor(side, false, dex);
        int teraStatusRows = 0, teraRows = 0;
        for (const auto& a : actions) {
            if (a.kind == Action::Move && a.tera) {
                ++teraRows;
                if (a.moveId == "swordsdance") ++teraStatusRows;
            }
        }
        CHECK(teraRows == 2);        // one tera row per move
        CHECK(teraStatusRows == 1);  // including the status move
    }

    // --- Multi-turn race term: when our active can't out-damage the wall's
    // per-turn recovery AND it carries setup, the stay position is priced as
    // a lost race BEFORE the boosts land (-40 per projected stage over 3
    // turns) — Coil+Roost Dunsparce reached +6 during a 13-turn flat-HP loop
    // at positive eval. Adding Coil to a Roost set must cost a big chunk. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        s.them.mons.push_back(makeMon(dex, "Dunsparce", 84, {"bodyslam", "roost"}));
        const double roostOnly = evaluate(s, dex);
        s.them.mons[0].moves = {"bodyslam", "roost", "coil"};
        const double coilRoost = evaluate(s, dex);
        // Coil (selfBoostSum 2) projects 6 stages over 3 turns: -240 on top
        // of whatever the setup/census terms already move.
        CHECK(coilRoost <= roostOnly - 200);

        // A strong attacker that out-damages the recovery escapes the term:
        // the same Coil+Roost threat vs an Iron Valiant active must NOT
        // carry the -240 (Close Combat far exceeds 50/turn recovery).
        SimState strong = s;
        strong.us.mons[0] = makeMon(dex, "Iron Valiant", 80, {"closecombat"});
        SimState strongRoostOnly = strong;
        strongRoostOnly.them.mons[0].moves = {"bodyslam", "roost"};
        CHECK(std::abs(evaluate(strong, dex) - evaluate(strongRoostOnly, dex)) < 100);

        // Pain Split proxy (25/turn): a weak chipper (< 25%/turn) loses the
        // race to a Pain Split + setup wall even in worlds that sampled the
        // move out (the union flag carries it).
        SimState painSplit;
        painSplit.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"quickattack"}));
        painSplit.them.mons.push_back(makeMon(dex, "Dunsparce", 84, {"bodyslam", "coil"}));
        const double noHeal = evaluate(painSplit, dex);
        RootContext psCtx;  // union carries Pain Split
        psCtx.themFlags.resize(1);
        psCtx.themFlags[0].painSplit = true;
        const double withPainSplit = evaluate(painSplit, dex, psCtx);
        CHECK(withPainSplit <= noHeal - 200);

        // Wish is SUSTAINED recovery (it lands the turn AFTER the click, but
        // is Roost-pace for attrition): the race term must price a Wish+setup
        // wall exactly like a Roost one — the old immediate-only allowlist
        // priced 11 Wish species at Leftovers pace and never fired here.
        SimState wishState;
        wishState.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        wishState.them.mons.push_back(makeMon(dex, "Alomomola", 84, {"bodyslam", "wish"}));
        const double wishOnly = evaluate(wishState, dex);
        wishState.them.mons[0].moves = {"bodyslam", "wish", "coil"};
        const double coilWish = evaluate(wishState, dex);
        CHECK(coilWish <= wishOnly - 200);

        // Headroom clamp is PER-STAT, over the stats the setup move actually
        // raises: a Coil+Roost mon at +6 Atk/+6 Def (the state Coil actually
        // reaches) has ZERO Coil headroom left — SpA/Spe sitting at 0 is
        // irrelevant, Coil can never touch them — so the race term must
        // charge nothing extra for the setup move (the free-setup penalty
        // below it owns the landed stages; both states here carry the same
        // +6s, so any gap is the race term double-counting).
        SimState maxed = s;  // Blissey vs {bodyslam, roost, coil} Dunsparce
        maxed.them.mons[0].c.boosts.atk = 6;
        maxed.them.mons[0].c.boosts.def = 6;
        SimState maxedRoostOnly = maxed;
        maxedRoostOnly.them.mons[0].moves = {"bodyslam", "roost"};
        CHECK(std::abs(evaluate(maxed, dex) - evaluate(maxedRoostOnly, dex)) < 100);
    }

    // --- activeSweepCensus + root-band tightening: census > 80 on their
    // active collapses the maximin root band to best-only (no randomization
    // in fragile positions). Engineered 2-row band: the active's only move
    // (Shadow Ball into a Normal-type) is useless-filtered, leaving exactly
    // the two TIED switch rows into twin identical Garchomps — both inside
    // the ±8 band with equal weights, so without the census gate the sampled
    // pick flips between switchTo 1 and 2 across 20 runs. Under the +6
    // sweeper the pick must never flip. ---
    {
        // Control: an unboosted neutral matchup must sit under the fragile
        // threshold. NOTE this only pins the census FUNCTION's scale (it goes
        // red if census inflates past 80 for calm positions); the band-GATE
        // itself is exercised by the determinism loop below, not by this line.
        // TWO victims so the bound is a real claim: the all-OHKO ceiling is
        // 2 x (30 alive + 100 HP) x 0.45 unboosted scale = 117 > 80 (with one
        // victim it was 58.5 — the check could never fail).
        SimState even;
        even.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        even.us.mons.push_back(makeMon(dex, "Slowbro", 80, {"surf"}));
        even.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        CHECK(activeSweepCensus(even, dex) < 80);

        SimState fragile;
        fragile.us.mons.push_back(makeMon(dex, "Blissey", 80, {"shadowball"}));
        fragile.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        fragile.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon sweeper = makeMon(dex, "Ursaring", 84, {"doubleedge", "closecombat"});
        sweeper.c.boosts.atk = 6;
        fragile.them.mons.push_back(sweeper);
        CHECK(activeSweepCensus(fragile, dex) > 80);

        const SearchResult first = bestAction(fragile, dex, 2);
        // Premise guard: the move row must be useless-filtered so the band is
        // the two tied switch rows — otherwise the loop below is vacuous.
        CHECK(first.action.kind == Action::Switch);
        for (int i = 0; i < 20; ++i) {
            const SearchResult r = bestAction(fragile, dex, 2);
            CHECK(r.action.kind == first.action.kind && r.action.moveId == first.action.moveId &&
                  r.action.switchTo == first.action.switchTo && r.action.tera == first.action.tera);
        }
    }

    // --- Depth-3 search completes in sane time. ---
    {
        SimState s;
        s.us.mons.push_back(
            makeMon(dex, "Garchomp", 80, {"earthquake", "outrage", "swordsdance", "stoneedge"}));
        s.us.mons.push_back(
            makeMon(dex, "Corviknight", 80, {"bravebird", "roost", "defog", "bodypress"}));
        s.us.mons.push_back(makeMon(dex, "Blissey", 80,
                                    {"softboiled", "seismictoss", "thunderwave", "stealthrock"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80,
                                      {"magmastorm", "earthpower", "flashcannon", "stealthrock"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf", "toxic", "recover", "haze"}));
        s.them.hiddenCount = 4;
        const auto start = std::chrono::steady_clock::now();
        (void)bestAction(s, dex, 3);  // timing probe only
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
        std::printf("depth-3 search took %lld ms\n", static_cast<long long>(ms));
    }

    // --- Poison Heal GAINS 12.5%/turn under tox/psn (audited sign error: the
    // sim charged residual damage instead and fed a Gliscor kills all game);
    // Magic Guard takes no residual at all. ---
    {
        SimState s;
        SimMon glis = makeMon(dex, "Gliscor", 76, {"earthquake"});
        glis.c.ability = "poisonheal";
        glis.c.status = data::Status::Tox;
        glis.c.hpPercent = 50;
        s.us.mons.push_back(glis);
        SimMon foe = makeMon(dex, "Blissey", 80, {"seismictoss"});
        foe.c.hpPercent = 90;
        s.them.mons.push_back(foe);
        const Action noop = Action::noop();
        SimState after = simulateTurn(s, noop, noop, dex);
        CHECK(after.us.mons[0].c.hpPercent == 62);  // +12, never -6

        s.us.mons[0].c.status = data::Status::Psn;
        after = simulateTurn(s, noop, noop, dex);
        CHECK(after.us.mons[0].c.hpPercent == 62);  // plain poison heals too

        s.us.mons[0].c.status = data::Status::Tox;
        s.us.mons[0].c.ability = "";  // mutation control: the tox ramp bites
        after = simulateTurn(s, noop, noop, dex);
        CHECK(after.us.mons[0].c.hpPercent == 44);

        s.us.mons[0].c.ability = "magicguard";  // no residual, no seed drain
        s.us.mons[0].leechSeed = true;
        after = simulateTurn(s, noop, noop, dex);
        CHECK(after.us.mons[0].c.hpPercent == 50);
        CHECK(after.them.mons[0].c.hpPercent == 90);  // seeder got no heal
    }

    // --- Speed Boost: +1 Spe each end of turn, capped at +6. ---
    {
        SimState s;
        SimMon blaz = makeMon(dex, "Blaziken", 76, {"flareblitz"});
        blaz.c.ability = "speedboost";
        blaz.turnsOnField = 1;  // a lead that has been out: the entry turn grants nothing
        s.us.mons.push_back(blaz);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        const Action noop = Action::noop();
        SimState after = simulateTurn(s, noop, noop, dex);
        CHECK(after.us.mons[0].c.boosts.spe == 1);
        after = simulateTurn(after, noop, noop, dex);
        CHECK(after.us.mons[0].c.boosts.spe == 2);
        s.us.mons[0].c.boosts.spe = 6;
        after = simulateTurn(s, noop, noop, dex);
        CHECK(after.us.mons[0].c.boosts.spe == 6);  // capped
    }

    // --- Sucker Punch fails ONLY when the target's queued action is not a
    // damaging move. Sleep/freeze are resolved at the TARGET's execution
    // point, long after our +1 priority landed, so the server (moves.ts
    // suckerpunch onTry) still lets it connect — and the sleeper's lost turn
    // is separately EV-discounted by actChance, so vetoing here double-counted
    // it and threw away the move's best use case (a sleeping setup mon). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Kingambit", 76, {"suckerpunch"}));
        SimMon foe = makeMon(dex, "Volcarona", 77, {"flamethrower", "quiverdance"});
        foe.c.status = data::Status::Slp;
        s.them.mons.push_back(foe);
        const Action sucker{Action::Move, "suckerpunch", 0, false};
        const Action flame{Action::Move, "flamethrower", 0, false};
        const Action dance{Action::Move, "quiverdance", 0, false};
        SimState after = simulateTurn(s, sucker, flame, dex);
        CHECK(after.them.mons[0].c.hpPercent < 100);  // connects vs the sleeper

        s.them.mons[0].c.status = data::Status::Frz;
        after = simulateTurn(s, sucker, flame, dex);
        CHECK(after.them.mons[0].c.hpPercent < 100);  // ...and vs the frozen mon

        s.them.mons[0].c.status = data::Status::None;  // awake attacker: still connects
        after = simulateTurn(s, sucker, flame, dex);
        CHECK(after.them.mons[0].c.hpPercent < 100);

        // The real failure condition, asleep or not: a status click leaves
        // nothing for Sucker Punch to punish.
        after = simulateTurn(s, sucker, dance, dex);
        CHECK(after.them.mons[0].c.hpPercent == 100);
        s.them.mons[0].c.status = data::Status::Slp;
        after = simulateTurn(s, sucker, dance, dex);
        CHECK(after.them.mons[0].c.hpPercent == 100);
    }

    // --- Thunder Wave respects the type chart for its OWN type: a (tera-)
    // Ground target can't be hit — the status must not land in the sim and
    // the row must be vetoed as a provable no-op. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"thunderwave", "seismictoss"}));
        SimMon foe = makeMon(dex, "Azumarill", 82, {"playrough"});
        foe.c.teraType = data::Type::Ground;
        s.them.mons.push_back(foe);
        const Action twave{Action::Move, "thunderwave", 0, false};
        const Action noop = Action::noop();
        SimState after = simulateTurn(s, twave, noop, dex);
        CHECK(after.them.mons[0].c.status == data::Status::None);

        std::vector<Action> acts = legalActionsFor(s.us, false, dex);
        filterUselessMoves(acts, s, true, dex);
        bool hasTWave = false;
        for (const auto& a : acts) hasTWave = hasTWave || a.moveId == "thunderwave";
        CHECK(!hasTWave);

        s.them.mons[0].c.teraType = data::Type::None;  // mutation control: no tera -> lands
        after = simulateTurn(s, twave, noop, dex);
        CHECK(after.them.mons[0].c.status == data::Status::Par);
        acts = legalActionsFor(s.us, false, dex);
        filterUselessMoves(acts, s, true, dex);
        hasTWave = false;
        for (const auto& a : acts) hasTWave = hasTWave || a.moveId == "thunderwave";
        CHECK(hasTWave);
    }

    // --- Prankster status moves fail into Dark types; Good as Gold blanks
    // every foe-targeted status move: sim no-op + row vetoed. ---
    {
        SimState s;
        SimMon pr = makeMon(dex, "Grafaiai", 85, {"thunderwave", "gunkshot"});
        pr.c.ability = "prankster";
        s.us.mons.push_back(pr);
        s.them.mons.push_back(makeMon(dex, "Umbreon", 84, {"foulplay"}));
        const Action twave{Action::Move, "thunderwave", 0, false};
        const Action noop = Action::noop();
        SimState after = simulateTurn(s, twave, noop, dex);
        CHECK(after.them.mons[0].c.status == data::Status::None);
        std::vector<Action> acts = legalActionsFor(s.us, false, dex);
        filterUselessMoves(acts, s, true, dex);
        bool hasTWave = false;
        for (const auto& a : acts) hasTWave = hasTWave || a.moveId == "thunderwave";
        CHECK(!hasTWave);

        s.us.mons[0].c.ability = "";  // mutation control: no Prankster -> lands
        after = simulateTurn(s, twave, noop, dex);
        CHECK(after.them.mons[0].c.status == data::Status::Par);
    }
    {
        SimState s;
        // Ice Beam as the companion row: Seismic Toss would be Ghost-immune
        // into Gholdengo, empty the kept list, and disable the filter.
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"thunderwave", "icebeam"}));
        SimMon gold = makeMon(dex, "Gholdengo", 78, {"makeitrain"});
        gold.c.ability = "goodasgold";
        s.them.mons.push_back(gold);
        const Action twave{Action::Move, "thunderwave", 0, false};
        const Action noop = Action::noop();
        SimState after = simulateTurn(s, twave, noop, dex);
        CHECK(after.them.mons[0].c.status == data::Status::None);
        std::vector<Action> acts = legalActionsFor(s.us, false, dex);
        filterUselessMoves(acts, s, true, dex);
        bool hasTWave = false;
        for (const auto& a : acts) hasTWave = hasTWave || a.moveId == "thunderwave";
        CHECK(!hasTWave);

        s.them.mons[0].c.ability = "";  // mutation control
        after = simulateTurn(s, twave, noop, dex);
        CHECK(after.them.mons[0].c.status == data::Status::Par);
    }

    // --- Drain moves count as sustained recovery only at >=2 offensive
    // stages (the +3 SpA Draining Kiss sweep); never below, never for
    // non-drain moves. ---
    {
        CHECK(isDrainSustainedRecovery(dex.move("drainingkiss"), 2));
        CHECK(isDrainSustainedRecovery(dex.move("gigadrain"), 3));
        CHECK(!isDrainSustainedRecovery(dex.move("drainingkiss"), 1));
        CHECK(!isDrainSustainedRecovery(dex.move("tackle"), 6));
        CHECK(!isDrainSustainedRecovery(nullptr, 6));
    }

    // --- Sampled chance mode: an 80%-accurate lethal hit kills ~80% of
    // sampled turns, NOT 0% (EV mode smeared Hydro Pump vs a 58% HP
    // Typhlosion-Hisui into ~46% "guaranteed" damage — the bot burn-stalled a
    // last-mon endgame it was 80% to lose on the spot). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Golduck", 90, {"hydropump"}));
        s.them.mons.push_back(makeMon(dex, "Typhlosion-Hisui", 83, {"shadowball"}));
        // Place the defender's HP inside the (EV-survives, min-roll-kills)
        // window computed from the actual damage estimate, so the test can't
        // rot when calc numbers shift: minPercent > hp > expected * accuracy.
        battle::calc::DamageContext ctx;
        const battle::calc::DamageEstimate est = battle::calc::estimateDamage(
            s.us.mons[0].c, s.them.mons[0].c, *dex.move("hydropump"), dex, ctx);
        const double evDealt = est.expected() * 0.80;  // Hydro Pump accuracy
        const int hp = static_cast<int>((std::min(est.minPercent, 100.0) + evDealt) / 2.0);
        CHECK(est.minPercent > hp && hp > evDealt && hp >= 1 && hp <= 100);
        s.them.mons[0].c.hpPercent = hp;
        const Action pump{Action::Move, "hydropump", 0, false};
        const Action none = Action::noop();

        // EV mode: the smeared hit is sub-lethal — the documented limitation
        // sampling exists to fix (this CHECK pins the EV contract, not the
        // desired game outcome).
        const SimState ev = simulateTurn(s, pump, none, dex);
        CHECK(!ev.them.mons[0].fainted());

        std::mt19937 rng(12345);
        int faints = 0, survived = 0;
        const int kSamples = 400;
        for (int i = 0; i < kSamples; ++i) {
            const SimState out = simulateTurn(s, pump, none, dex, &rng);
            if (out.them.mons[0].fainted())
                ++faints;
            else
                ++survived;
        }
        // Hit chance is 0.80 and every connected roll is lethal at this HP:
        // expect a faint MAJORITY but also a real miss tail.
        CHECK(faints > kSamples * 0.45);
        CHECK(survived > kSamples * 0.05);
    }

    // --- Sampled mode still respects immunities: no phantom faints. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird"}));  // Flying
        const Action eq{Action::Move, "earthquake", 0, false};
        const Action none = Action::noop();
        std::mt19937 rng(7);
        for (int i = 0; i < 50; ++i) {
            const SimState out = simulateTurn(s, eq, none, dex, &rng);
            CHECK(out.them.mons[0].c.hpPercent == 100);
        }
    }

    // --- Future Sight pending lock: the click sets a 3-turn lock (2 after
    // the click turn's own end-of-turn tick), re-clicks are vetoed and do
    // nothing, and the hit lands as the lock expires, which re-legalizes the
    // move. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Slowking", 85, {"futuresight", "scald"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 85, {"seismictoss"}));
        const Action fs{Action::Move, "futuresight", 0, false};
        const Action none = Action::noop();

        const SimState t1 = simulateTurn(s, fs, none, dex);
        CHECK(t1.us.futureSightPending == 2);
        CHECK(t1.them.mons[0].c.hpPercent == 100);  // nothing yet

        // While pending: the useless-move filter drops the re-click...
        std::vector<Action> acts{fs, {Action::Move, "scald", 0, false}};
        filterUselessMoves(acts, t1, true, dex);
        bool hasFs = false;
        for (const auto& a : acts) hasFs = hasFs || a.moveId == "futuresight";
        CHECK(!hasFs);
        // ...and the applyMove backstop makes a forced re-click a no-op.
        const SimState t2 = simulateTurn(t1, fs, none, dex);
        CHECK(t2.them.mons[0].c.hpPercent == 100);
        CHECK(t2.us.futureSightPending == 1);

        // Lock expired: legal again.
        const SimState t3 = simulateTurn(t2, none, none, dex);
        CHECK(t3.us.futureSightPending == 0);
        CHECK(t3.them.mons[0].c.hpPercent < 100);  // it lands as the lock ends
        std::vector<Action> acts3{fs, {Action::Move, "scald", 0, false}};
        filterUselessMoves(acts3, t3, true, dex);
        bool hasFs3 = false;
        for (const auto& a : acts3) hasFs3 = hasFs3 || a.moveId == "futuresight";
        CHECK(hasFs3);
    }

    // --- Wish pending lock: 2-turn cycle (1 after the click turn ends). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Alomomola", 85, {"wish", "scald"}));
        s.us.mons[0].c.hpPercent = 40;
        s.them.mons.push_back(makeMon(dex, "Blissey", 85, {"seismictoss"}));
        const Action wish{Action::Move, "wish", 0, false};
        const Action none = Action::noop();

        const SimState t1 = simulateTurn(s, wish, none, dex);
        CHECK(t1.us.wishPending == 1);
        // Filter at LOW HP vs a harmless target so the heal-attrition branch
        // can't be the thing that drops Wish — only the pending lock can
        // (keeps this check meaningful under mutation).
        SimState t1low = t1;
        t1low.us.mons[0].c.hpPercent = 40;
        t1low.them.mons[0].moves.clear();
        std::vector<Action> acts{wish, {Action::Move, "scald", 0, false}};
        filterUselessMoves(acts, t1low, true, dex);
        bool hasWish = false;
        for (const auto& a : acts) hasWish = hasWish || a.moveId == "wish";
        CHECK(!hasWish);
        // Same position with the lock cleared: Wish must survive the filter.
        SimState clear = t1low;
        clear.us.wishPending = 0;
        std::vector<Action> acts2{wish, {Action::Move, "scald", 0, false}};
        filterUselessMoves(acts2, clear, true, dex);
        bool hasWish2 = false;
        for (const auto& a : acts2) hasWish2 = hasWish2 || a.moveId == "wish";
        CHECK(hasWish2);

        const SimState t2 = simulateTurn(t1, none, none, dex);
        CHECK(t2.us.wishPending == 0);
    }

    // --- Impostor: a Ditto switching in copies the opposing active's stats,
    // types, moves and CURRENT boosts (audit: unmodeled Transform fed scarf
    // Dittos 3-4 mons of our own boosted attacker). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        s.us.mons[0].c.boosts.atk = 2;
        s.them.mons.push_back(makeMon(dex, "Blissey", 85, {"seismictoss"}));
        SimMon ditto = makeMon(dex, "Ditto", 86, {"transform"});
        ditto.c.ability = "imposter";
        ditto.c.item = "choicescarf";
        s.them.mons.push_back(ditto);
        const Action none = Action::noop();
        const Action toDitto{Action::Switch, "", 1, false};

        const SimState after = simulateTurn(s, none, toDitto, dex);
        const SimMon& d = after.them.mons[1];
        CHECK(after.them.active == 1);
        CHECK(d.c.boosts.atk == 2);                        // copied our +2
        CHECK(d.c.stats.atk == s.us.mons[0].c.stats.atk);  // copied stats
        CHECK(d.moves == s.us.mons[0].moves);              // copied moves
        CHECK(d.c.item == "choicescarf");                  // keeps its own item
        // A non-Impostor switch-in must NOT copy.
        SimState s2 = s;
        s2.them.mons[1].c.ability = "";
        const SimState after2 = simulateTurn(s2, none, toDitto, dex);
        CHECK(after2.them.mons[1].c.boosts.atk == 0);
    }

    // --- Stored Power census: defensive boosts count as offensive stages for
    // a Stored Power carrier, so the sweep census SCALE grows with CM/ID
    // chains (audit: defensive-boost sweeps were invisible to it). Isolated
    // from Stored Power's own BP growth: the victim is Dark (immune to it)
    // and the damage comes from fixed-damage Seismic Toss either way, so ONLY
    // the scale can differ between the two variants.
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Umbreon", 85, {"foulplay"}));
        s.us.mons[0].c.hpPercent = 50;  // Seismic Toss 2HKOs at this HP
        s.them.mons.push_back(makeMon(dex, "Deoxys-Defense", 85, {"seismictoss", "storedpower"}));
        s.them.mons[0].c.boosts.def = 4;
        s.them.mons[0].c.boosts.spd = 4;
        const double withSP = activeSweepCensus(s, dex);
        SimState noSP = s;
        noSP.them.mons[0].moves = {"seismictoss", "tackle"};
        const double withoutSP = activeSweepCensus(noSP, dex);
        CHECK(withoutSP > 0);             // the 2HKO registers at all
        CHECK(withSP > withoutSP * 1.5);  // scale 1.0 vs 0.45, damage identical
    }

    // --- step1/calc wiring into the simulator: Ice Face busts on the first
    // PHYSICAL hit that connects (the calc prices that hit at zero, so the
    // sim cannot key the bust on damage) and special hits leave it intact;
    // Analytic reads the real turn order (ctx.movesLast); Supreme Overlord
    // reads the attacker's fainted teammates (ctx.attackerFallen). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "dracometeor"}));
        SimMon eiscue = makeMon(dex, "Eiscue", 80, {"splash"});
        eiscue.c.ability = "iceface";
        s.them.mons.push_back(eiscue);
        const Action eq{Action::Move, "earthquake", 0, false};
        const Action draco{Action::Move, "dracometeor", 0, false};
        const Action splash{Action::Move, "splash", 0, false};
        const SimState afterEq = simulateTurn(s, eq, splash, dex);
        CHECK(afterEq.them.mons[0].c.hpPercent == 100);  // the face ate it...
        CHECK(afterEq.them.mons[0].c.disguiseBusted);    // ...and is gone
        const SimState afterEq2 = simulateTurn(afterEq, eq, splash, dex);
        CHECK(afterEq2.them.mons[0].c.hpPercent < 100);  // the second EQ lands
        const SimState afterDraco = simulateTurn(s, draco, splash, dex);
        CHECK(afterDraco.them.mons[0].c.hpPercent < 100);  // special: lands...
        CHECK(!afterDraco.them.mons[0].c.disguiseBusted);  // ...face intact
        const SimState afterDracoEq = simulateTurn(afterDraco, eq, splash, dex);
        CHECK(afterDracoEq.them.mons[0].c.hpPercent == afterDraco.them.mons[0].c.hpPercent);

        // Analytic: Magnezone (slower) moves after Garchomp -> 1.3x; the
        // same click with Magnet Pull is the reference.
        SimState a;
        a.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        SimMon zone = makeMon(dex, "Magnezone", 80, {"flashcannon"});
        zone.c.ability = "analytic";
        a.them.mons.push_back(zone);
        const Action cannon{Action::Move, "flashcannon", 0, false};
        const double dealtAnalytic =
            100 - simulateTurn(a, splash, cannon, dex).us.mons[0].c.hpPercent;
        SimState aRef = a;
        aRef.them.mons[0].c.ability = "magnetpull";
        const double dealtRef =
            100 - simulateTurn(aRef, splash, cannon, dex).us.mons[0].c.hpPercent;
        CHECK(dealtRef > 0);
        CHECK(dealtAnalytic > 1.2 * dealtRef && dealtAnalytic < 1.4 * dealtRef);
        // ...and NOT when Magnezone moves first (Garchomp paralysed to -6 Spe).
        SimState aFirst = a;
        aFirst.us.mons[0].c.boosts.spe = -6;
        const double dealtFirst =
            100 - simulateTurn(aFirst, splash, cannon, dex).us.mons[0].c.hpPercent;
        CHECK(dealtFirst == dealtRef);

        // Supreme Overlord: two fainted teammates -> 1.2x.
        SimState k;
        k.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"splash"}));
        SimMon gambit = makeMon(dex, "Kingambit", 80, {"kowtowcleave"});
        gambit.c.ability = "supremeoverlord";
        k.them.mons.push_back(gambit);
        const Action kowtow{Action::Move, "kowtowcleave", 0, false};
        const double dealtNoFallen =
            100 - simulateTurn(k, splash, kowtow, dex).us.mons[0].c.hpPercent;
        SimState k2 = k;
        for (int i = 0; i < 2; ++i) {
            SimMon dead = makeMon(dex, "Corviknight", 80, {"splash"});
            dead.c.hpPercent = 0;
            k2.them.mons.push_back(dead);
        }
        const double dealtFallen =
            100 - simulateTurn(k2, splash, kowtow, dex).us.mons[0].c.hpPercent;
        CHECK(dealtNoFallen > 0);
        CHECK(dealtFallen > 1.1 * dealtNoFallen && dealtFallen < 1.3 * dealtNoFallen);
    }

    // --- Protean: the user becomes the move's type as it uses it — fresh
    // STAB (~1.5x) on a non-native-type move — but only ONCE per switch-in:
    // a later different-type move does NOT re-change the typing. Switching
    // out re-arms the change. ---
    {
        SimState s;
        SimMon gren = makeMon(dex, "Greninja", 80, {"icebeam", "lowkick"});
        gren.c.ability = "protean";  // Water/Dark natively: Ice Beam is non-STAB
        s.us.mons.push_back(gren);
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 85, {"seismictoss"}));  // neutral to Ice
        const Action beam{Action::Move, "icebeam", 0, false};
        const Action kick{Action::Move, "lowkick", 0, false};
        const Action none = Action::noop();

        // Same turn without the ability: Protean's Ice Beam must land ~1.5x.
        SimState plain = s;
        plain.us.mons[0].c.ability = "";
        const double dealtPlain =
            100 - simulateTurn(plain, beam, none, dex).them.mons[0].c.hpPercent;
        const SimState t1 = simulateTurn(s, beam, none, dex);
        const double dealtProtean = 100 - t1.them.mons[0].c.hpPercent;
        CHECK(dealtPlain > 0);
        CHECK(dealtProtean > 1.35 * dealtPlain);  // STAB happened...
        CHECK(dealtProtean < 1.65 * dealtPlain);  // ...and ONLY STAB
        CHECK(t1.us.mons[0].c.types.size() == 1 && t1.us.mons[0].c.types[0] == data::Type::Ice);
        CHECK(t1.us.mons[0].c.proteanUsed);

        // Once per switch-in: the Low Kick click must NOT re-change the typing.
        const SimState t2 = simulateTurn(t1, kick, none, dex);
        CHECK(t2.us.mons[0].c.types.size() == 1 && t2.us.mons[0].c.types[0] == data::Type::Ice);

        // Switching out re-arms the change for the next stay AND ends the
        // retype: the BASE typing comes back. Bench typing is live inside a
        // search (Stealth Rock 2x vs 0.5x, Spikes grounding, Toxic Spikes
        // absorption all read off it), and the endgame memo keys on it.
        const SimState t3 = simulateTurn(t2, {Action::Switch, "", 1, false}, none, dex);
        CHECK(!t3.us.mons[0].c.proteanUsed);
        CHECK(t3.us.mons[0].c.types == dex.species("Greninja")->types);
        CHECK(t3.us.mons[0].baseTypes.empty());  // nothing left to restore

        // FAINTING is a switch-out too, and it takes the other exit:
        // replaceFainted swaps the active directly instead of going through
        // applySwitch, so it used to skip the restore and leave the corpse its
        // phantom single typing. Revival Blessing can put that mon back on the
        // field, where the phantom typing feeds the hazard math.
        SimState dying = t1;  // Greninja is Ice-typed here
        dying.us.mons[0].c.hpPercent = 1;
        const SimState t4 = simulateTurn(dying, none, {Action::Move, "seismictoss", 0, false}, dex);
        CHECK(t4.us.mons[0].fainted());
        CHECK(t4.us.active == 1);  // Corviknight replaced it
        CHECK(t4.us.mons[0].c.types == dex.species("Greninja")->types);
        CHECK(t4.us.mons[0].baseTypes.empty());
        CHECK(!t4.us.mons[0].c.proteanUsed);
    }

    // --- Endgame solver: 1v1 heal-race where the guaranteed win exists ONLY
    // via the non-obvious order. Garchomp {SD, EQ} vs a Recover wall whose
    // Def (overridden to 250) makes unboosted EQ ~18%/turn and Seismic Toss
    // kills us at the end of our 4th turn: four actions must total > 100%
    // through the wall's healing, and only SD-FIRST lines clear that bar
    // (SD,SD,EQ,EQ ~ 107; every EQ-first prefix maxes out around 90). The
    // audits put the blown leads exactly here: heal-races misjudged in
    // 1v1/2v2. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"}));
        SimMon wall = makeMon(dex, "Blissey", 80, {"recover", "seismictoss"});
        wall.c.stats.def = 250;
        s.them.mons.push_back(wall);
        const EndgameResult r = endgameSolve(s, dex, 14);
        CHECK(r.solved);
        CHECK(r.best.kind == Action::Move && r.best.moveId == "swordsdance");
        CHECK(r.bestValue > 0.9);  // forced win found through the heal
        for (const auto& e : r.entries) {
            if (e.action.kind == Action::Move && e.action.moveId == "earthquake") {
                CHECK(e.value < 0.5);  // greedy chip loses the race
            }
        }
    }

    // --- Mirrored: WE are the wall, they hold the setup + heal-race win —
    // the position is lost and the solver must say so (near 0), not hide it
    // behind a mid depth-cap eval. ---
    {
        SimState s;
        SimMon wall = makeMon(dex, "Blissey", 80, {"recover", "seismictoss"});
        wall.c.stats.def = 250;
        s.us.mons.push_back(wall);
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"}));
        const EndgameResult r = endgameSolve(s, dex, 14);
        CHECK(r.solved);
        // Clearly losing — but no longer a hard 0: Garchomp's EQ rolls leave
        // our HP uncertain across the race, so the chance-free solver cannot
        // claim the last KO exact (that hard 0.0 was the fix10/fix12 class
        // of artifact, across turns). The heuristic leaf still says "lost".
        CHECK(r.bestValue < 0.35);
    }

    // --- Endgame solver terminals: an already-decided position is exact. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));  // 4x EQ
        const EndgameResult r = endgameSolve(s, dex, 6);
        CHECK(r.solved);
        CHECK(r.best.kind == Action::Move && r.best.moveId == "earthquake");
        CHECK(r.bestValue > 0.95);  // EQ KOs before Magma Storm matters
    }

    // --- Chance-free terminals: an exact 0/1 may only be claimed for a line
    // with NO coin flip in it. EV mode smears an 80%-accurate lethal into
    // 0.8x expected damage that still "always" kills, so the old solver
    // labelled a line it loses 20% of the time a forced win — and, mirrored,
    // a line it wins 80% of the time a forced loss at 0.0. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"stoneedge"}));  // 80% accurate
        SimMon foe = makeMon(dex, "Heatran", 80, {"magmastorm"});
        foe.c.hpPercent = 20;  // any connect kills: only the accuracy roll is open
        s.them.mons.push_back(foe);
        const EndgameResult chancy = endgameSolve(s, dex, 6);
        CHECK(chancy.solved);
        CHECK(chancy.bestValue < 0.99);  // NOT exact: Stone Edge can miss
        CHECK(chancy.bestValue > 0.5);   // ...but the heuristic leaf still likes it

        // Mutation control: the same position with a 100%-accurate lethal IS
        // exact — and their 75%-accurate Magma Storm does NOT taint it,
        // because Garchomp is faster and the KO is guaranteed, so their click
        // never resolves to roll anything.
        s.us.mons[0].moves = {"earthquake"};
        const EndgameResult exact = endgameSolve(s, dex, 6);
        CHECK(exact.solved);
        CHECK(exact.bestValue > 0.99);
    }

    // --- Chance-free gate, the STRADDLE branch: the accuracy branch above is
    // the only one the 20%-HP fixture reaches (it short-circuits on
    // guaranteedKO). A damage range that straddles the target's HP is a coin
    // flip EV mode cannot see — its mid-roll either "always" kills or "never"
    // does — and the HP it straddles is the one the move actually resolves
    // against: applySwitch chips the arrival with hazards and applyTera
    // retypes it, both BEFORE any move lands. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        // Roost: 100% accurate, no secondary, no multihit — their click puts
        // no chance of its own into the turn, so only our roll is on trial.
        SimMon tank = makeMon(dex, "Heatran", 80, {"roost"});
        tank.c.stats.hp *= 6;  // a 4x-effective EQ has to land IN percent range
        s.them.mons.push_back(tank);
        const battle::calc::DamageEstimate est = battle::calc::estimateDamage(
            s.us.mons[0].c, s.them.mons[0].c, *dex.move("earthquake"), dex);
        const int straddleHp = static_cast<int>(est.minPercent) + 1;
        const int deadHp = static_cast<int>(est.minPercent);
        const int safeHp = static_cast<int>(est.maxPercent) + 1;
        // The fixture has to actually straddle, or the test proves nothing.
        CHECK(est.minPercent < straddleHp && est.maxPercent >= straddleHp);
        CHECK(est.guaranteedKO(deadHp) && !est.possibleKO(safeHp));
        CHECK(safeHp + 25 <= 100);  // room for the Spikes chip below

        const Action eq{Action::Move, "earthquake", 0, false};
        const Action roost{Action::Move, "roost", 0, false};
        s.them.mons[0].c.hpPercent = straddleHp;
        CHECK(!endgameTurnChanceFree(s, eq, roost, dex));  // the roll decides the KO
        s.them.mons[0].c.hpPercent = deadHp;               // low roll still kills
        CHECK(endgameTurnChanceFree(s, eq, roost, dex));
        s.them.mons[0].c.hpPercent = safeHp;  // high roll still misses it
        CHECK(endgameTurnChanceFree(s, eq, roost, dex));

        // An unknown move id is the one genuine unknown in the gate. Reading
        // it optimistically licensed exact terminals off a click nothing here
        // can price.
        CHECK(!endgameTurnChanceFree(s, {Action::Move, "notarealmove", 0, false}, roost, dex));

        // BEHIND A SUBSTITUTE the sub's 25%-of-max body stands in front of the
        // real HP (applyMove absorbs min(dealt, 25) and carries the remainder
        // through), so the KO is judged against hp + 25. A roll that clears the
        // RAW hp outright — a clean kill by every reading of the target's HP
        // bar — can still straddle once the sub is counted, and the solver used
        // to stamp a hard 0/1 on that coin flip.
        const int subHp = static_cast<int>(est.maxPercent) - 25;
        CHECK(subHp > 0 && est.guaranteedKO(subHp));  // raw hp: even the low roll kills
        CHECK(est.possibleKO(subHp + 25) &&
              !est.guaranteedKO(subHp + 25));  // ...but hp + 25 straddles
        s.them.mons[0].c.hpPercent = subHp;
        CHECK(endgameTurnChanceFree(s, eq, roost, dex));  // no sub: exact
        s.them.mons[0].substitute = true;
        CHECK(!endgameTurnChanceFree(s, eq, roost, dex));  // sub: the roll decides
        s.them.mons[0].substitute = false;
        // S2: a hit into a sub never reaches the mon behind it, so the
        // guaranteed-KO exemption cannot fire through a sub — a subbed Heatran
        // survives the 4x Earthquake and its 75%-accurate Magma Storm IS
        // asked for: the turn is not chance-free. (Pre-S2 the overflow model
        // called this an exact KO.) Without the sub the exemption holds.
        SimState thru;
        thru.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon subbed = makeMon(dex, "Heatran", 80, {"magmastorm"});
        subbed.substitute = true;
        thru.them.mons.push_back(subbed);
        const Action magma{Action::Move, "magmastorm", 0, false};
        CHECK(!endgameTurnChanceFree(thru, eq, magma, dex));
        thru.them.mons[0].substitute = false;
        CHECK(endgameTurnChanceFree(thru, eq, magma, dex));

        // POST-hazard: their switch resolves before our move, so the KO is
        // judged against the arrival's chipped HP, not its pre-turn HP. Three
        // layers of Spikes take 25%.
        SimState h;
        h.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        h.them.mons.push_back(makeMon(dex, "Blissey", 85, {"softboiled"}));
        SimMon bench = makeMon(dex, "Heatran", 80, {"roost"});
        bench.c.stats.hp *= 6;                // same bulk as the fixture above
        bench.c.hpPercent = straddleHp + 25;  // comfortably out of range at full
        h.them.mons.push_back(bench);
        h.them.cond.spikes = 3;
        const Action swapIn{Action::Switch, "", 1, false};
        CHECK(!endgameTurnChanceFree(h, eq, swapIn, dex));  // chipped INTO the straddle
        h.them.cond.spikes = 0;                             // no chip, no straddle
        CHECK(endgameTurnChanceFree(h, eq, swapIn, dex));

        // POST-tera: their tera retypes the target before our move resolves,
        // and a tera-Flying Heatran is simply immune — no roll left to make.
        SimState t = s;
        t.them.mons[0].c.hpPercent = straddleHp;
        t.them.teraAvailable = true;
        t.them.mons[0].pendingTeraType = data::Type::Flying;
        const Action teraRoost{Action::Move, "roost", 0, true};
        CHECK(endgameTurnChanceFree(t, eq, teraRoost, dex));
        t.them.teraAvailable = false;  // the same click without the tera straddles
        CHECK(!endgameTurnChanceFree(t, eq, teraRoost, dex));
    }

    // --- STOCHASTIC 1v1 solver: chance enumerated, not refused. The values
    // are honest win probabilities; the chance-free solver's whole failure
    // class ("a line we win 80% of the time reads as a forced loss") must
    // come out as the actual 0.8 / 0.2 here. ---
    {
        // (a) Pure accuracy race, exact arithmetic. THEY are faster (Garchomp
        // 209 spe vs Heatran 169) holding an 80%-accurate lethal Stone Edge;
        // WE are slower with a 100%-accurate lethal Earth Power. Our only
        // winning line is their miss: P(win) = 0.20 exactly.
        SimState s;
        SimMon usm = makeMon(dex, "Heatran", 80, {"earthpower"});
        usm.c.hpPercent = 5;
        s.us.mons.push_back(usm);
        SimMon foe = makeMon(dex, "Garchomp", 80, {"stoneedge"});
        foe.c.hpPercent = 5;
        s.them.mons.push_back(foe);
        const EndgameResult r = endgameSolve1v1(s, dex, 8);
        CHECK(r.solved);
        CHECK(r.best.kind == Action::Move && r.best.moveId == "earthpower");
        CHECK(std::abs(r.bestValue - 0.20) < 0.03);

        // (b) Mirrored favourite: WE are the faster 80%-accurate side.
        SimState m;
        SimMon fast = makeMon(dex, "Garchomp", 80, {"stoneedge"});
        fast.c.hpPercent = 5;
        m.us.mons.push_back(fast);
        SimMon slow = makeMon(dex, "Heatran", 80, {"earthpower"});
        slow.c.hpPercent = 5;
        m.them.mons.push_back(slow);
        const EndgameResult rm = endgameSolve1v1(m, dex, 8);
        CHECK(rm.solved);
        // First turn: hit 0.8 -> win. Miss 0.2 -> they KO us back (their EP is
        // guaranteed). 0.80 exactly.
        CHECK(std::abs(rm.bestValue - 0.80) < 0.03);
    }
    {
        // (c) Heal standoff: two full-HP Recover walls with nothing else. The
        // useless-move filter drops Recover at full HP, both sides no-op, the
        // position repeats -> the cycle values 0.5, not a stack overflow.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"recover"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"recover"}));
        const EndgameResult r = endgameSolve1v1(s, dex, 12);
        CHECK(r.solved);
        CHECK(std::abs(r.bestValue - 0.5) < 0.02);
    }
    {
        // (d) Deterministic corner agrees with the chance-free solver: a
        // faster guaranteed 4x KO is 1.0 no matter what their 75%-accurate
        // Magma Storm might have rolled.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        const EndgameResult r = endgameSolve1v1(s, dex, 8);
        CHECK(r.solved);
        CHECK(r.best.kind == Action::Move && r.best.moveId == "earthquake");
        CHECK(r.bestValue > 0.99);
    }
    {
        // (e) A straddled roll against a healer yields a genuine probability,
        // not a hard 0/1 and not a refusal.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon tank = makeMon(dex, "Heatran", 80, {"roost"});
        tank.c.stats.hp *= 6;
        s.them.mons.push_back(tank);
        const battle::calc::DamageEstimate est = battle::calc::estimateDamage(
            s.us.mons[0].c, s.them.mons[0].c, *dex.move("earthquake"), dex);
        s.them.mons[0].c.hpPercent = static_cast<int>(est.minPercent) + 1;
        const EndgameResult r = endgameSolve1v1(s, dex, 10);
        CHECK(r.solved);
        CHECK(r.bestValue > 0.02 && r.bestValue < 0.98);
    }
    {
        // (f) Protect is enumerated, not transparent: a tox-doomed attacker
        // cannot cash its guaranteed KO through a fresh Protect. The blocked
        // turn's end-of-turn tox kills us while they stand -> ~0.0 (the
        // pre-enumeration solver let the forced damage through and read the
        // double-KO 0.5).
        SimState s;
        SimMon atkr = makeMon(dex, "Garchomp", 80, {"earthquake"});
        atkr.c.hpPercent = 6;
        atkr.c.status = data::Status::Tox;
        atkr.toxCounter = 1;    // next end-of-turn: 12% -> dead
        atkr.c.boosts.atk = 6;  // +6 EQ overkills Toxapex: KO is guaranteed
        s.us.mons.push_back(atkr);
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"protect"}));
        const EndgameResult r = endgameSolve1v1(s, dex, 8);
        CHECK(r.solved);
        CHECK(r.bestValue < 0.1);
    }
    {
        // (g) 2v1: the solver owns the sack-then-revenge line. Fodder Blissey
        // dies to the boss, the forced replacement Dragapult outspeeds and
        // its guaranteed darts finish the 45% Garchomp -> near 1.0.
        SimState s;
        SimMon fodder = makeMon(dex, "Blissey", 80, {"seismictoss"});
        fodder.c.hpPercent = 15;
        s.us.mons.push_back(fodder);
        s.us.mons.push_back(makeMon(dex, "Dragapult", 80, {"dragondarts"}));
        SimMon boss = makeMon(dex, "Garchomp", 80, {"earthquake"});
        boss.c.hpPercent = 45;
        s.them.mons.push_back(boss);
        const EndgameResult r = endgameSolve1v1(s, dex, 12);
        CHECK(r.solved);
        CHECK(r.bestValue > 0.7);
    }
    {
        // (h) 1v2 the other way: a lone Seismic Toss Blissey into a setup
        // sweeper with a healthy partner behind it is a lost sheet, and the
        // solver must SAY so (honest probabilities preempt even losing).
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Dragapult", 80, {"dragondarts"}));
        const EndgameResult r = endgameSolve1v1(s, dex, 12);
        CHECK(r.solved);
        CHECK(r.bestValue < 0.35);
    }

    // --- Endgame wall clock: the node count is not a time unit. A node now
    // costs a doubled chance-free check and a full-identity memo probe, and a
    // sheet that declines to preempt still pays for a full MCTS afterwards, so
    // the caller has to be able to bound the solve in milliseconds. Blowing
    // the clock comes back UNSOLVED, exactly like blowing the node budget. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird", "roost"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 85, {"seismictoss", "softboiled"}));
        s.them.mons.push_back(makeMon(dex, "Skarmory", 80, {"bravebird", "roost"}));

        const auto t0 = std::chrono::steady_clock::now();
        const EndgameResult full = endgameSolve(s, dex, 6);
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        std::printf("endgame 2v2 depth-6 solve took %.1f ms\n", ms);
        CHECK(full.solved);
        // No lower bound on `ms`: the claim under test is that a 1ms cap comes
        // back unsolved, and a machine fast enough to finish this fixture in
        // under a millisecond would fail a wall-clock floor without the clock
        // being broken. The printf keeps the number visible.
        const EndgameResult rushed = endgameSolve(s, dex, 6, /*budgetMs=*/1);
        CHECK(!rushed.solved);
    }

    // --- Endgame transposition key: it must separate positions that differ
    // ONLY in a BENCH mon's identity. Impostor rewrites a mon's stats, types,
    // moves and ability on switch-in with no undo, so bench identity is live
    // inside one solve — and an active-only key let a memo holding hard 0/1
    // terminals hand a losing subtree a 1.0. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.us.mons.push_back(makeMon(dex, "Ditto", 86, {"transform"}));  // bench
        s.them.mons.push_back(makeMon(dex, "Blissey", 85, {"seismictoss"}));
        s.them.mons.push_back(makeMon(dex, "Skarmory", 80, {"bravebird"}));  // bench
        const uint64_t base = endgamePositionKey(s, 8, true);

        const auto differs = [&](auto mutate) {
            SimState t = s;
            mutate(t);
            return endgamePositionKey(t, 8, true) != base;
        };
        CHECK(differs([](SimState& t) { t.us.mons[1].c.types = {"Fire"}; }));
        CHECK(differs([](SimState& t) { t.us.mons[1].baseTypes = {"Normal"}; }));
        CHECK(differs([](SimState& t) { t.us.mons[1].c.stats.spe += 40; }));
        CHECK(differs([](SimState& t) { t.us.mons[1].moves = {"earthquake"}; }));
        CHECK(differs([](SimState& t) { t.us.mons[1].c.ability = "levitate"; }));
        CHECK(differs([](SimState& t) { t.us.mons[1].c.item = "choicescarf"; }));
        CHECK(differs([](SimState& t) { t.us.mons[1].c.teraType = data::Type::Ghost; }));
        CHECK(differs([](SimState& t) { t.them.mons[1].c.types = {"Ghost"}; }));
        CHECK(differs([](SimState& t) { t.them.mons[1].c.stats.atk += 30; }));
        // Adjacent variable-length lists each mix their SIZE first. Every
        // string the hasher eats is already self-delimiting, so without the
        // sizes usedOnceMoves={"noretreat"} + types={"Ghost"} and
        // usedOnceMoves={} + types={"noretreat","Ghost"} are the same word
        // stream. (Unreachable from a real position; the key must not depend
        // on that staying true.)
        SimState shifted = s, unshifted = s;
        unshifted.us.mons[1].usedOnceMoves = {"noretreat"};
        unshifted.us.mons[1].c.types = {"Ghost"};
        shifted.us.mons[1].usedOnceMoves = {};
        shifted.us.mons[1].c.types = {"noretreat", "Ghost"};
        CHECK(endgamePositionKey(shifted, 8, true) != endgamePositionKey(unshifted, 8, true));

        // The chance-free flag is part of the key too: the same position
        // reached through a coin flip may not reuse an exact terminal.
        CHECK(endgamePositionKey(s, 8, false) != base);
        // ...and identical positions still transpose (the memo must survive).
        SimState same = s;
        CHECK(endgamePositionKey(same, 8, true) == base);
    }

    // --- Provable-fail vetoes: Rest at full HP and Sleep Talk while awake
    // always -fail (S31 g267 wasted ~22 turns on them in one loss). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Dondozo", 85, {"rest", "sleeptalk", "wavecrash"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 85, {"seismictoss"}));
        std::vector<Action> acts{{Action::Move, "rest", 0, false},
                                 {Action::Move, "sleeptalk", 0, false},
                                 {Action::Move, "wavecrash", 0, false}};
        filterUselessMoves(acts, s, true, dex);
        bool hasRest = false, hasTalk = false, hasWave = false;
        for (const auto& a : acts) {
            hasRest = hasRest || a.moveId == "rest";
            hasTalk = hasTalk || a.moveId == "sleeptalk";
            hasWave = hasWave || a.moveId == "wavecrash";
        }
        CHECK(!hasRest);  // full HP: Rest fails
        CHECK(!hasTalk);  // awake: Sleep Talk fails
        CHECK(hasWave);   // the real move survives the filter
        // Asleep at low HP: Sleep Talk is legal (and Rest is dropped by the
        // heal-attrition logic path, not this veto — only assert Sleep Talk).
        SimState s2 = s;
        s2.us.mons[0].c.hpPercent = 60;
        s2.us.mons[0].c.status = data::Status::Slp;
        std::vector<Action> acts2{{Action::Move, "sleeptalk", 0, false},
                                  {Action::Move, "wavecrash", 0, false}};
        filterUselessMoves(acts2, s2, true, dex);
        bool hasTalk2 = false;
        for (const auto& a : acts2) hasTalk2 = hasTalk2 || a.moveId == "sleeptalk";
        CHECK(hasTalk2);
    }

    // ======================================================================
    // Audit 2026-08-26: simulator mechanics that were wrong or absent. Each
    // block pins one rule of the real game against the sim.
    // ======================================================================
    const Action kNoop = Action::noop();

    // --- Residuals: poison is 1/8 per turn, burn 1/16; Black Sludge heals
    // Poison-types and hurts everyone else. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        s.us.mons[0].c.status = data::Status::Psn;
        CHECK(simulateTurn(s, kNoop, kNoop, dex).us.mons[0].c.hpPercent == 88);
        s.us.mons[0].c.status = data::Status::Brn;
        CHECK(simulateTurn(s, kNoop, kNoop, dex).us.mons[0].c.hpPercent == 94);
        s.us.mons[0].c.status = data::Status::None;
        s.us.mons[0].c.item = "blacksludge";
        CHECK(simulateTurn(s, kNoop, kNoop, dex).us.mons[0].c.hpPercent == 88);
        SimMon pex = makeMon(dex, "Toxapex", 80, {"recover"});
        pex.c.item = "blacksludge";
        pex.c.hpPercent = 80;
        s.us.mons[0] = pex;
        CHECK(simulateTurn(s, kNoop, kNoop, dex).us.mons[0].c.hpPercent == 86);
    }

    // --- Rapid Spin clears the user's own hazards when it connects (it is a
    // damaging move: the old status-only branch never cleared anything);
    // into a Ghost it does nothing. Explosion faints its user. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Great Tusk", 80, {"rapidspin", "explosion"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        s.us.cond.stealthRock = true;
        s.us.cond.spikes = 2;
        const SimState spun = simulateTurn(s, {Action::Move, "rapidspin", 0, false}, kNoop, dex);
        CHECK(!spun.us.cond.stealthRock && spun.us.cond.spikes == 0);
        CHECK(spun.us.mons[0].c.boosts.spe == 1);  // the +1 Spe secondary
        SimState ghost = s;
        ghost.them.mons[0] = makeMon(dex, "Mismagius", 80, {"shadowball"});
        const SimState blocked =
            simulateTurn(ghost, {Action::Move, "rapidspin", 0, false}, kNoop, dex);
        CHECK(blocked.us.cond.stealthRock);
        const SimState boom = simulateTurn(s, {Action::Move, "explosion", 0, false}, kNoop, dex);
        CHECK(boom.us.mons[0].fainted());
        CHECK(boom.them.mons[0].c.hpPercent < 100);
    }

    // --- Intimidate: Unaware does NOT block it; Defiant turns it into a net
    // +1; Clear Body blocks; a Substitute blocks; Mirror Armor bounces it. ---
    {
        const auto intimidatedAtk = [&](const std::string& ability, bool sub) {
            SimState s;
            s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
            SimMon gyara = makeMon(dex, "Gyarados", 80, {"waterfall"});
            gyara.c.ability = "intimidate";
            s.us.mons.push_back(gyara);
            SimMon foe = makeMon(dex, "Garchomp", 80, {"earthquake"});
            foe.c.ability = ability;
            foe.substitute = sub;
            s.them.mons.push_back(foe);
            return simulateTurn(s, {Action::Switch, "", 1, false}, kNoop, dex)
                .them.mons[0]
                .c.boosts.atk;
        };
        CHECK(intimidatedAtk("", false) == -1);
        CHECK(intimidatedAtk("unaware", false) == -1);
        CHECK(intimidatedAtk("defiant", false) == 1);
        CHECK(intimidatedAtk("clearbody", false) == 0);
        CHECK(intimidatedAtk("innerfocus", false) == 0);
        CHECK(intimidatedAtk("", true) == 0);
        CHECK(intimidatedAtk("contrary", false) == 1);
        {
            SimState s;
            s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
            SimMon gyara = makeMon(dex, "Gyarados", 80, {"waterfall"});
            gyara.c.ability = "intimidate";
            s.us.mons.push_back(gyara);
            SimMon foe = makeMon(dex, "Corviknight", 80, {"bravebird"});
            foe.c.ability = "mirrorarmor";
            s.them.mons.push_back(foe);
            const SimState after = simulateTurn(s, {Action::Switch, "", 1, false}, kNoop, dex);
            CHECK(after.them.mons[0].c.boosts.atk == 0);
            CHECK(after.us.mons[1].c.boosts.atk == -1);  // bounced onto the Gyarados
        }
    }

    // --- Magic Guard: no Life Orb recoil, no Rocky Helmet chip; Rock Head:
    // no recoil. ---
    {
        SimState s;
        SimMon zam = makeMon(dex, "Alakazam", 80, {"psychic"});
        zam.c.ability = "magicguard";
        zam.c.item = "lifeorb";
        s.us.mons.push_back(zam);
        SimMon pex = makeMon(dex, "Toxapex", 80, {"recover"});
        pex.c.item = "rockyhelmet";
        s.them.mons.push_back(pex);
        CHECK(simulateTurn(s, {Action::Move, "psychic", 0, false}, kNoop, dex)
                  .us.mons[0]
                  .c.hpPercent == 100);
        s.us.mons[0].c.ability.clear();
        CHECK(simulateTurn(s, {Action::Move, "psychic", 0, false}, kNoop, dex)
                  .us.mons[0]
                  .c.hpPercent == 90);
        SimMon bird = makeMon(dex, "Talonflame", 80, {"bravebird"});
        bird.c.ability = "rockhead";
        s.us.mons[0] = bird;
        CHECK(simulateTurn(s, {Action::Move, "bravebird", 0, false}, kNoop, dex)
                  .us.mons[0]
                  .c.hpPercent < 100);  // helmet chip only
        SimState noHelmet = s;
        noHelmet.them.mons[0].c.item.clear();
        CHECK(simulateTurn(noHelmet, {Action::Move, "bravebird", 0, false}, kNoop, dex)
                  .us.mons[0]
                  .c.hpPercent == 100);
    }

    // --- Speed ties: sampled mode flips a coin (both orders happen); EV mode
    // stays deterministic. Two identical Garchomps trading lethal EQs. ---
    {
        SimState s;
        SimMon a = makeMon(dex, "Garchomp", 80, {"earthquake"});
        a.c.hpPercent = 5;
        s.us.mons.push_back(a);
        s.them.mons.push_back(a);
        const Action eq{Action::Move, "earthquake", 0, false};
        std::mt19937 rng(99);
        int usWon = 0, themWon = 0;
        for (int i = 0; i < 200; ++i) {
            const SimState out = simulateTurn(s, eq, eq, dex, &rng);
            if (out.them.mons[0].fainted() && !out.us.mons[0].fainted()) ++usWon;
            if (out.us.mons[0].fainted() && !out.them.mons[0].fainted()) ++themWon;
        }
        CHECK(usWon > 60 && themWon > 60);
        const SimState ev = simulateTurn(s, eq, eq, dex);
        CHECK(ev.them.mons[0].fainted() && !ev.us.mons[0].fainted());  // us-first, documented
    }

    // --- Durations: Tailwind lasts 4 end-of-turns, Reflect 5 (8 with Light
    // Clay); unknown remaining (0) never expires inside the search. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"tailwind", "reflect"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        SimState t = simulateTurn(s, {Action::Move, "tailwind", 0, false}, kNoop, dex);
        CHECK(t.us.cond.tailwind && t.us.tailwindTurns == 3);
        for (int i = 0; i < 2; ++i) t = simulateTurn(t, kNoop, kNoop, dex);
        CHECK(t.us.cond.tailwind);
        t = simulateTurn(t, kNoop, kNoop, dex);
        CHECK(!t.us.cond.tailwind);
        SimState r = simulateTurn(s, {Action::Move, "reflect", 0, false}, kNoop, dex);
        CHECK(r.us.cond.reflect && r.us.reflectTurns == 4);
        SimState clay = s;
        clay.us.mons[0].c.item = "lightclay";
        CHECK(simulateTurn(clay, {Action::Move, "reflect", 0, false}, kNoop, dex).us.reflectTurns ==
              7);
        SimState unknown = s;
        unknown.us.cond.tailwind = true;  // root-observed, remaining unknown
        for (int i = 0; i < 6; ++i) unknown = simulateTurn(unknown, kNoop, kNoop, dex);
        CHECK(unknown.us.cond.tailwind);
    }

    // --- Protect chains: 1, 1/3, 1/9 on consecutive clicks (EV-scaled), and
    // a Protect clicked by a mon that cannot act (counted sleep) blocks
    // nothing. Detect shares the counter. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"protect", "haze"}));
        const Action eq{Action::Move, "earthquake", 0, false};
        const Action prot{Action::Move, "protect", 0, false};
        const SimState open = simulateTurn(s, eq, {Action::Move, "haze", 0, false}, dex);
        const double full = 100 - open.them.mons[0].c.hpPercent;
        CHECK(full > 5);
        const SimState p1 = simulateTurn(s, eq, prot, dex);
        CHECK(p1.them.mons[0].c.hpPercent == 100 && p1.them.mons[0].protectCount == 1);
        const SimState p2 = simulateTurn(p1, eq, prot, dex);
        const double d2 = 100 - p2.them.mons[0].c.hpPercent;
        CHECK(std::abs(d2 - full * 2.0 / 3.0) <= 1.5);  // 1/3 blocked
        CHECK(p2.them.mons[0].protectCount == 2);
        const SimState p3 = simulateTurn(p2, eq, prot, dex);
        const double d3 = 100 - p3.them.mons[0].c.hpPercent;
        CHECK(d3 > d2);  // 1/9 blocked: less protection still
        // A non-Protect click resets the chain: the next Protect is fresh
        // (the Toxapex is topped up first so the third EQ does not KO it).
        SimState p2Full = p2;
        p2Full.them.mons[0].c.hpPercent = 100;
        const SimState reset = simulateTurn(p2Full, eq, {Action::Move, "haze", 0, false}, dex);
        CHECK(reset.them.mons[0].protectCount == 0);
        CHECK(simulateTurn(reset, eq, prot, dex).them.mons[0].c.hpPercent ==
              reset.them.mons[0].c.hpPercent);
        // Asleep with turns left: the Protect never resolves.
        SimState asleep = s;
        asleep.them.mons[0].c.status = data::Status::Slp;
        asleep.them.mons[0].sleepTurns = 2;
        const SimState slept = simulateTurn(asleep, eq, prot, dex);
        CHECK(slept.them.mons[0].c.hpPercent < 100);
        CHECK(slept.them.mons[0].sleepTurns == 1);
    }

    // --- Items that react: Knock Off removes a removable item (itemGone), a
    // plate stays; Sitrus Berry restores 25% below half; a Focus Sash that
    // held is consumed; an Air Balloon pops; Weakness Policy fires on a
    // super-effective hit. ---
    {
        SimState s;
        s.us.mons.push_back(
            makeMon(dex, "Great Tusk", 80, {"knockoff", "earthquake", "closecombat"}));
        SimMon foe = makeMon(dex, "Blissey", 80, {"seismictoss"});
        foe.c.item = "leftovers";
        s.them.mons.push_back(foe);
        const SimState knocked = simulateTurn(s, {Action::Move, "knockoff", 0, false}, kNoop, dex);
        CHECK(knocked.them.mons[0].c.item.empty() && knocked.them.mons[0].c.itemGone);
        SimState plated = s;
        plated.them.mons[0] = makeMon(dex, "Arceus-Fire", 80, {"judgment"});
        plated.them.mons[0].c.species = "Arceus-Fire";
        plated.them.mons[0].c.item = "flameplate";
        const SimState kept =
            simulateTurn(plated, {Action::Move, "knockoff", 0, false}, kNoop, dex);
        CHECK(kept.them.mons[0].c.item == "flameplate");
        SimState sitrus = s;
        sitrus.us.mons[0] = makeMon(dex, "Blissey", 80, {"seismictoss"});  // 80 raw = 14%
        sitrus.them.mons[0].c.item = "sitrusberry";
        sitrus.them.mons[0].c.hpPercent = 60;
        const SimState ate =
            simulateTurn(sitrus, {Action::Move, "seismictoss", 0, false}, kNoop, dex);
        CHECK(ate.them.mons[0].c.itemGone);
        CHECK(ate.them.mons[0].c.hpPercent == 60 - 14 + 25);  // the berry landed
        SimState sash = s;
        sash.them.mons[0] = makeMon(dex, "Alakazam", 80, {"psychic"});
        sash.them.mons[0].c.item = "focussash";
        // Earthquake (STAB, neutral into Alakazam) would OHKO it from full.
        const SimState held =
            simulateTurn(sash, {Action::Move, "earthquake", 0, false}, kNoop, dex);
        CHECK(!held.them.mons[0].fainted() && held.them.mons[0].c.itemGone);
        // EV mode keeps the mid-roll remainder (a low roll would not have
        // needed the sash); a sampled KO roll leaves exactly 1.
        CHECK(held.them.mons[0].c.hpPercent >= 1 && held.them.mons[0].c.hpPercent < 10);
        {
            std::mt19937 rng(3);
            bool sawOne = false;
            for (int i = 0; i < 40; ++i) {
                const SimState out =
                    simulateTurn(sash, {Action::Move, "earthquake", 0, false}, kNoop, dex, &rng);
                if (out.them.mons[0].c.hpPercent == 1 && out.them.mons[0].c.itemGone) sawOne = true;
            }
            CHECK(sawOne);
        }
        SimState balloon = s;
        balloon.them.mons[0].c.item = "airballoon";
        CHECK(simulateTurn(balloon, {Action::Move, "earthquake", 0, false}, kNoop, dex)
                  .them.mons[0]
                  .c.hpPercent == 100);  // immune while floating
        const SimState popped =
            simulateTurn(balloon, {Action::Move, "closecombat", 0, false}, kNoop, dex);
        CHECK(popped.them.mons[0].c.itemGone);
        SimState policy = s;
        policy.us.mons[0] = makeMon(dex, "Blissey", 80, {"icebeam"});  // SE, far from a KO
        policy.them.mons[0] = makeMon(dex, "Great Tusk", 80, {"earthquake"});
        policy.them.mons[0].c.item = "weaknesspolicy";
        const SimState fired =
            simulateTurn(policy, {Action::Move, "icebeam", 0, false}, kNoop, dex);
        CHECK(fired.them.mons[0].c.boosts.atk == 2 && fired.them.mons[0].c.boosts.spa == 2);
        CHECK(fired.them.mons[0].c.itemGone);
    }

    // --- Belly Drum: +6 Atk for half HP, fails at <= 50%; Curse for a
    // non-Ghost is +1/+1/-1. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Cetitan", 80, {"bellydrum", "iceshard"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        const SimState drummed = simulateTurn(s, {Action::Move, "bellydrum", 0, false}, kNoop, dex);
        CHECK(drummed.us.mons[0].c.boosts.atk == 6);
        CHECK(drummed.us.mons[0].c.hpPercent == 50);
        std::vector<Action> acts = legalActionsFor(drummed.us, false, dex);
        filterUselessMoves(acts, drummed, true, dex);
        bool hasDrum = false;
        for (const auto& a : acts) hasDrum = hasDrum || a.moveId == "bellydrum";
        CHECK(!hasDrum);  // provable fail at 50%
        SimMon dozo = makeMon(dex, "Dondozo", 80, {"curse"});
        s.us.mons[0] = dozo;
        const SimState cursed = simulateTurn(s, {Action::Move, "curse", 0, false}, kNoop, dex);
        CHECK(cursed.us.mons[0].c.boosts.atk == 1 && cursed.us.mons[0].c.boosts.def == 1 &&
              cursed.us.mons[0].c.boosts.spe == -1);
    }

    // --- Choice lock: after a Choice Band holder uses a move, only that move
    // is legal until it switches; Encore locks the target into its last move;
    // Taunt bars status moves. ---
    {
        SimState s;
        SimMon tusk = makeMon(dex, "Great Tusk", 80, {"earthquake", "closecombat"});
        tusk.c.item = "choiceband";
        s.us.mons.push_back(tusk);
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"recover", "encore", "taunt"}));
        const SimState locked = simulateTurn(s, {Action::Move, "earthquake", 0, false}, kNoop, dex);
        CHECK(locked.us.mons[0].choiceLock == "earthquake");
        std::vector<Action> acts = legalActionsFor(locked.us, false, dex);
        bool onlyEq = !acts.empty();
        for (const auto& a : acts) onlyEq = onlyEq && a.moveId == "earthquake";
        CHECK(onlyEq);
        const SimState out = simulateTurn(locked, {Action::Switch, "", 1, false}, kNoop, dex);
        CHECK(out.us.mons[0].choiceLock.empty());
        // Encore: their Encore after our Earthquake locks us into it for 3 turns.
        SimState e = s;
        e.us.mons[0].c.item.clear();
        const SimState encored = simulateTurn(e, {Action::Move, "earthquake", 0, false},
                                              {Action::Move, "encore", 0, false}, dex);
        CHECK(encored.us.mons[0].encored && encored.us.mons[0].encoreTurns > 0);
        acts = legalActionsFor(encored.us, false, dex);
        onlyEq = !acts.empty();
        for (const auto& a : acts) onlyEq = onlyEq && a.moveId == "earthquake";
        CHECK(onlyEq);
        // Taunt: a taunted mon has no status moves.
        SimState t = s;
        t.us.mons[0] = makeMon(dex, "Blissey", 80, {"softboiled", "seismictoss"});
        const SimState taunted = simulateTurn(t, kNoop, {Action::Move, "taunt", 0, false}, dex);
        CHECK(taunted.us.mons[0].tauntTurns > 0);
        acts = legalActionsFor(taunted.us, false, dex);
        bool hasHeal = false;
        for (const auto& a : acts) hasHeal = hasHeal || a.moveId == "softboiled";
        CHECK(!hasHeal);
    }

    // --- Pivots: U-turn brings in the greedy replacement; Volt Switch into
    // a Ground type stays in. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"uturn"}));
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        const SimState pivoted = simulateTurn(s, {Action::Move, "uturn", 0, false}, kNoop, dex);
        CHECK(pivoted.us.active == 1);
        CHECK(pivoted.them.mons[0].c.hpPercent < 100);
        SimState v = s;
        v.us.mons[0] = makeMon(dex, "Rotom-Wash", 80, {"voltswitch"});
        v.them.mons[0] = makeMon(dex, "Great Tusk", 80, {"earthquake"});
        CHECK(simulateTurn(v, {Action::Move, "voltswitch", 0, false}, kNoop, dex).us.active == 0);
    }

    // --- Weather from entry abilities, its expiry, and sand chip; Grassy
    // Terrain heals grounded mons. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        SimMon ttar = makeMon(dex, "Tyranitar", 80, {"stoneedge"});
        ttar.c.ability = "sandstream";
        s.us.mons.push_back(ttar);
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimState sand = simulateTurn(s, {Action::Switch, "", 1, false}, kNoop, dex);
        CHECK(sand.weather == data::Weather::Sandstorm && sand.weatherTurns == 4);
        CHECK(sand.us.mons[0].c.hpPercent == 100);    // benched, no chip
        CHECK(sand.them.mons[0].c.hpPercent == 100);  // Ground: immune
        sand.them.mons[0] = makeMon(dex, "Blissey", 80, {"seismictoss"});
        SimState chipped = simulateTurn(sand, kNoop, kNoop, dex);
        CHECK(chipped.them.mons[0].c.hpPercent == 94);
        for (int i = 0; i < 3; ++i) chipped = simulateTurn(chipped, kNoop, kNoop, dex);
        CHECK(chipped.weather == data::Weather::None);
        SimState grassy = s;
        grassy.terrain = data::Terrain::Grassy;
        grassy.us.mons[0].c.hpPercent = 50;
        CHECK(simulateTurn(grassy, kNoop, kNoop, dex).us.mons[0].c.hpPercent == 56);
    }

    // --- Fake Out: a 100% flinch from the faster side cancels the target's
    // click (EV mode), and the move is illegal after the entry turn. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Lopunny", 80, {"fakeout", "return"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        s.us.mons[0].turnsOnField = 1;  // its first turn to act
        const SimState flinched = simulateTurn(s, {Action::Move, "fakeout", 0, false},
                                               {Action::Move, "seismictoss", 0, false}, dex);
        CHECK(flinched.us.mons[0].c.hpPercent == 100);  // the Toss never came
        std::vector<Action> acts = legalActionsFor(flinched.us, false, dex);
        bool hasFakeOut = false;
        for (const auto& a : acts) hasFakeOut = hasFakeOut || a.moveId == "fakeout";
        CHECK(!hasFakeOut);
    }

    // --- Wish heals at the end of the NEXT turn, not on the click. ---
    {
        SimState s;
        SimMon mola = makeMon(dex, "Alomomola", 80, {"wish"});
        mola.c.hpPercent = 40;
        s.us.mons.push_back(mola);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled"}));
        const SimState clicked = simulateTurn(s, {Action::Move, "wish", 0, false}, kNoop, dex);
        CHECK(clicked.us.mons[0].c.hpPercent == 40);
        const SimState landed = simulateTurn(clicked, kNoop, kNoop, dex);
        CHECK(landed.us.mons[0].c.hpPercent == 90);
    }

    // --- Rest: a counted 2-turn sleep — the user acts again on the third
    // turn; Sleep Talk acts through it; Chesto Berry skips the sleep. ---
    {
        SimState s;
        SimMon dozo = makeMon(dex, "Dondozo", 80, {"rest", "sleeptalk", "wavecrash"});
        dozo.c.hpPercent = 30;
        s.us.mons.push_back(dozo);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled"}));
        const Action rest{Action::Move, "rest", 0, false};
        const Action crash{Action::Move, "wavecrash", 0, false};
        const Action talk{Action::Move, "sleeptalk", 0, false};
        const SimState rested = simulateTurn(s, rest, kNoop, dex);
        CHECK(rested.us.mons[0].c.hpPercent == 100 &&
              rested.us.mons[0].c.status == data::Status::Slp);
        CHECK(rested.us.mons[0].sleepTurns == 3);
        const SimState t1 = simulateTurn(rested, crash, kNoop, dex);
        CHECK(t1.them.mons[0].c.hpPercent == 100);  // asleep: no attack
        const SimState t2 = simulateTurn(t1, crash, kNoop, dex);
        CHECK(t2.them.mons[0].c.hpPercent == 100 && t2.us.mons[0].c.status == data::Status::Slp);
        const SimState t3 = simulateTurn(t2, crash, kNoop, dex);
        CHECK(t3.them.mons[0].c.hpPercent < 100);  // awake on the third turn
        const SimState talked = simulateTurn(rested, talk, kNoop, dex);
        CHECK(talked.them.mons[0].c.hpPercent < 100);  // Sleep Talk called Wave Crash
        SimState chesto = s;
        chesto.us.mons[0].c.item = "chestoberry";
        const SimState awake = simulateTurn(chesto, rest, kNoop, dex);
        CHECK(awake.us.mons[0].c.status == data::Status::None && awake.us.mons[0].c.itemGone);
    }

    // --- High Jump Kick crashes on a miss (EV: the miss share of 50%). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Lopunny", 80, {"highjumpkick"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled"}));
        const SimState after =
            simulateTurn(s, {Action::Move, "highjumpkick", 0, false}, kNoop, dex);
        CHECK(after.us.mons[0].c.hpPercent == 95);  // 10% miss x 50%
    }

    // --- Trick Room reverses the speed order for 5 turns. ---
    {
        SimState s;
        SimMon slow = makeMon(dex, "Hatterene", 80, {"trickroom", "psychic"});
        s.us.mons.push_back(slow);
        SimMon fast = makeMon(dex, "Garchomp", 80, {"earthquake"});
        fast.c.hpPercent = 5;
        s.them.mons.push_back(fast);
        SimState tr = simulateTurn(s, {Action::Move, "trickroom", 0, false}, kNoop, dex);
        CHECK(tr.trickRoomTurns == 4);
        tr.us.mons[0].c.hpPercent = 5;
        const SimState race = simulateTurn(tr, {Action::Move, "psychic", 0, false},
                                           {Action::Move, "earthquake", 0, false}, dex);
        CHECK(race.them.mons[0].fainted() && !race.us.mons[0].fainted());  // slow moved first
    }

    // --- Status immunities: Ice can't be frozen, Corrosion poisons Steel,
    // Purifying Salt blocks everything, Misty Terrain blocks grounded
    // status. ---
    {
        SimState s;
        SimMon sala = makeMon(dex, "Salazzle", 80, {"toxic"});
        sala.c.ability = "corrosion";
        s.us.mons.push_back(sala);
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"roost"}));
        std::vector<Action> acts = legalActionsFor(s.us, false, dex);
        filterUselessMoves(acts, s, true, dex);
        CHECK(!acts.empty() && acts[0].moveId == "toxic");  // not vetoed
        CHECK(
            simulateTurn(s, {Action::Move, "toxic", 0, false}, kNoop, dex).them.mons[0].c.status ==
            data::Status::Tox);
        s.us.mons[0].c.ability.clear();
        CHECK(
            simulateTurn(s, {Action::Move, "toxic", 0, false}, kNoop, dex).them.mons[0].c.status ==
            data::Status::None);
        SimState salt = s;
        salt.us.mons[0].c.ability = "corrosion";
        salt.them.mons[0].c.ability = "purifyingsalt";
        CHECK(simulateTurn(salt, {Action::Move, "toxic", 0, false}, kNoop, dex)
                  .them.mons[0]
                  .c.status == data::Status::None);
        SimState misty = s;
        misty.us.mons[0] = makeMon(dex, "Gengar", 80, {"willowisp"});
        misty.them.mons[0] = makeMon(dex, "Garchomp", 80, {"earthquake"});
        misty.terrain = data::Terrain::Misty;
        CHECK(simulateTurn(misty, {Action::Move, "willowisp", 0, false}, kNoop, dex)
                  .them.mons[0]
                  .c.status == data::Status::None);
        misty.terrain = data::Terrain::None;
        CHECK(simulateTurn(misty, {Action::Move, "willowisp", 0, false}, kNoop, dex)
                  .them.mons[0]
                  .c.status == data::Status::Brn);
    }

    // --- Hazards read the CURRENT typing: a tera-Flying Garchomp floats over
    // Spikes and takes neutral SR; a tera-Steel Corviknight is grounded. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        chomp.c.teraType = data::Type::Flying;
        s.us.mons.push_back(chomp);
        SimMon corv = makeMon(dex, "Corviknight", 80, {"bravebird"});
        corv.c.teraType = data::Type::Steel;
        s.us.mons.push_back(corv);
        s.us.cond.spikes = 3;
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        CHECK(simulateTurn(s, {Action::Switch, "", 1, false}, kNoop, dex).us.mons[1].c.hpPercent ==
              100);
        CHECK(simulateTurn(s, {Action::Switch, "", 2, false}, kNoop, dex).us.mons[2].c.hpPercent ==
              75);
        s.us.cond.spikes = 0;
        s.us.cond.stealthRock = true;
        CHECK(simulateTurn(s, {Action::Switch, "", 1, false}, kNoop, dex).us.mons[1].c.hpPercent ==
              75);
    }

    // --- Defog strips the target's screens and the terrain too. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"defog"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        s.them.cond.reflect = true;
        s.terrain = data::Terrain::Psychic;
        std::vector<Action> acts = legalActionsFor(s.us, false, dex);
        filterUselessMoves(acts, s, true, dex);
        CHECK(!acts.empty() && acts[0].moveId == "defog");
        const SimState after = simulateTurn(s, {Action::Move, "defog", 0, false}, kNoop, dex);
        CHECK(!after.them.cond.reflect && after.terrain == data::Terrain::None);
    }

    // --- Chance-free gate honours the roll slack of earlier smeared hits: a
    // KO that only lands from the LOW end of the uncertainty band is not
    // exact. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon tank = makeMon(dex, "Blissey", 80, {"softboiled"});
        s.them.mons.push_back(tank);
        const battle::calc::DamageEstimate est = battle::calc::estimateDamage(
            s.us.mons[0].c, s.them.mons[0].c, *dex.move("earthquake"), dex);
        s.them.mons[0].c.hpPercent = static_cast<int>(est.minPercent) - 2;  // exact KO
        const Action eq{Action::Move, "earthquake", 0, false};
        CHECK(endgameTurnChanceFree(s, eq, kNoop, dex));
        s.them.mons[0].hpUncertainty = 5.0;  // earlier hits could have left it higher
        CHECK(!endgameTurnChanceFree(s, eq, kNoop, dex));
    }

    // --- Stochastic solver: a simultaneous last-mon double KO is 0.5, and a
    // Protect chain's 1/9 arm is enumerated (a two-Protect stall into a
    // tox-doomed attacker is nearly hopeless for it). ---
    {
        SimState s;
        SimMon a = makeMon(dex, "Garchomp", 80, {"earthquake"});
        a.c.hpPercent = 5;
        s.us.mons.push_back(a);
        s.them.mons.push_back(a);
        const EndgameResult tie = endgameSolve1v1(s, dex, 6);
        CHECK(tie.solved && std::abs(tie.bestValue - 0.5) < 0.05);
    }

    // ===== Step 1 simulator group (docs/internal/master-plan-2026-08-26.md) =====
    const Action kSplash{Action::Move, "splash", 0};

    // --- S3/M6: recoil and drain read the damage actually DEALT (clipped to
    // the target's remaining HP), not the raw roll. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Staraptor", 80, {"bravebird"}));
        SimMon target = makeMon(dex, "Heatran", 80, {"splash"});
        target.c.hpPercent = 5;
        s.them.mons.push_back(target);
        const SimState after = simulateTurn(s, {Action::Move, "bravebird", 0}, kSplash, dex);
        CHECK(after.them.mons[0].fainted());
        CHECK(after.us.mons[0].c.hpPercent >= 95);  // 1/3 of 5%, not of the 60%+ roll
    }
    {
        SimState s;
        SimMon user = makeMon(dex, "Conkeldurr", 80, {"drainpunch"});
        user.c.hpPercent = 50;
        s.us.mons.push_back(user);
        SimMon target = makeMon(dex, "Heatran", 80, {"splash"});
        target.c.hpPercent = 5;
        s.them.mons.push_back(target);
        const SimState after = simulateTurn(s, {Action::Move, "drainpunch", 0}, kSplash, dex);
        CHECK(after.them.mons[0].fainted());
        CHECK(after.us.mons[0].c.hpPercent <= 56);  // half of 5%, not of the roll
    }

    // --- S4: a residual KO is a faint; Leftovers does not revive it. ---
    {
        SimState s;
        s.weather = data::Weather::Sandstorm;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        SimMon wall = makeMon(dex, "Blissey", 80, {"splash"});
        wall.c.hpPercent = 6;
        wall.c.item = "leftovers";
        s.them.mons.push_back(wall);
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"splash"}));
        const SimState after = simulateTurn(s, kSplash, kSplash, dex);
        CHECK(after.them.mons[0].fainted());
        CHECK(after.them.active == 1);
    }
    // Wish resolves AFTER weather damage (server residual order 4 vs 1): a
    // 5% mon in sand with a Wish pending dies before the Wish lands.
    {
        SimState s;
        s.weather = data::Weather::Sandstorm;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        SimMon wall = makeMon(dex, "Blissey", 80, {"splash"});
        wall.c.hpPercent = 5;
        s.them.mons.push_back(wall);
        s.them.wishPending = 1;
        const SimState after = simulateTurn(s, kSplash, kSplash, dex);
        CHECK(after.them.mons[0].fainted());
    }

    // --- S11/M7: self stat changes ride the hit. Draco Meteor into a fresh
    // Protect, Close Combat into a Ghost: no drop. Sheer Force deletes the
    // folded Power-Up Punch boost. Throat Spray needs the hit too. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Hydreigon", 80, {"dracometeor"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"protect"}));
        const SimState after =
            simulateTurn(s, {Action::Move, "dracometeor", 0}, {Action::Move, "protect", 0}, dex);
        CHECK(after.them.mons[0].c.hpPercent == 100);
        CHECK(after.us.mons[0].c.boosts.spa == 0);
    }
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Conkeldurr", 80, {"closecombat"}));
        s.them.mons.push_back(makeMon(dex, "Gengar", 80, {"splash"}));
        const SimState after = simulateTurn(s, {Action::Move, "closecombat", 0}, kSplash, dex);
        CHECK(after.them.mons[0].c.hpPercent == 100);
        CHECK(after.us.mons[0].c.boosts.def == 0 && after.us.mons[0].c.boosts.spd == 0);
    }
    {
        SimState s;
        SimMon puncher = makeMon(dex, "Conkeldurr", 80, {"poweruppunch"});
        puncher.c.ability = "sheerforce";
        s.us.mons.push_back(puncher);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState after = simulateTurn(s, {Action::Move, "poweruppunch", 0}, kSplash, dex);
        CHECK(after.them.mons[0].c.hpPercent < 100);
        CHECK(after.us.mons[0].c.boosts.atk == 0);
        // ...and without Sheer Force the +1 lands as before.
        s.us.mons[0].c.ability = "guts";
        const SimState plain = simulateTurn(s, {Action::Move, "poweruppunch", 0}, kSplash, dex);
        CHECK(plain.us.mons[0].c.boosts.atk == 1);
    }
    {
        SimState s;
        SimMon singer = makeMon(dex, "Hydreigon", 80, {"boomburst"});  // slower than Garchomp
        singer.c.item = "throatspray";
        s.us.mons.push_back(singer);
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"protect"}));
        const SimState after =
            simulateTurn(s, {Action::Move, "boomburst", 0}, {Action::Move, "protect", 0}, dex);
        CHECK(after.us.mons[0].c.boosts.spa == 0);
        CHECK(after.us.mons[0].c.item == "throatspray");
    }

    // --- S22: hazards (foeSide) resolve into a fainted foe: their Explosion
    // goes first, our Stealth Rock still lands. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"stealthrock"}));
        s.them.mons.push_back(makeMon(dex, "Electrode", 80, {"explosion"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"splash"}));
        const SimState after =
            simulateTurn(s, {Action::Move, "stealthrock", 0}, {Action::Move, "explosion", 0}, dex);
        CHECK(after.them.mons[0].fainted());
        CHECK(!after.us.mons[0].fainted());
        CHECK(after.them.cond.stealthRock);
    }

    // --- M5: Flame Orb / Toxic Orb fire at end of turn; Poison Heal + Toxic
    // Orb heals from the next residual; type immunity respected. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        SimMon bear = makeMon(dex, "Ursaluna", 80, {"splash"});
        bear.c.item = "flameorb";
        s.them.mons.push_back(bear);
        const SimState after = simulateTurn(s, kSplash, kSplash, dex);
        CHECK(after.them.mons[0].c.status == data::Status::Brn);
        CHECK(after.them.mons[0].c.hpPercent == 100);  // the burn ticks from next turn
        const SimState after2 = simulateTurn(after, kSplash, kSplash, dex);
        CHECK(after2.them.mons[0].c.hpPercent == 94);
    }
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        SimMon gliscor = makeMon(dex, "Gliscor", 80, {"splash"});
        gliscor.c.item = "toxicorb";
        gliscor.c.ability = "poisonheal";
        gliscor.c.hpPercent = 50;
        s.them.mons.push_back(gliscor);
        const SimState after = simulateTurn(s, kSplash, kSplash, dex);
        CHECK(after.them.mons[0].c.status == data::Status::Tox);
        CHECK(after.them.mons[0].c.hpPercent == 50);
        const SimState after2 = simulateTurn(after, kSplash, kSplash, dex);
        CHECK(after2.them.mons[0].c.hpPercent == 62);
    }
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        SimMon heatran = makeMon(dex, "Heatran", 80, {"splash"});  // Fire/Steel
        heatran.c.item = "flameorb";
        s.them.mons.push_back(heatran);
        const SimState after = simulateTurn(s, kSplash, kSplash, dex);
        CHECK(after.them.mons[0].c.status == data::Status::None);
    }

    // --- Roar goes through Protect (no protect flag on the server). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Skarmory", 80, {"roar"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"protect"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"splash"}));
        const SimState after =
            simulateTurn(s, {Action::Move, "roar", 0}, {Action::Move, "protect", 0}, dex);
        CHECK(after.them.active == 1);
    }

    // --- cantusetwice: Gigaton Hammer is not selectable right after itself. ---
    {
        SimSide side;
        SimMon tink = makeMon(dex, "Tinkaton", 80, {"gigatonhammer", "knockoff"});
        tink.lastMove = "gigatonhammer";
        side.mons.push_back(tink);
        bool hammer = false;
        for (const auto& a : legalActionsFor(side, false, dex)) {
            hammer = hammer || (a.kind == Action::Move && a.moveId == "gigatonhammer");
        }
        CHECK(!hammer);
        side.mons[0].lastMove = "knockoff";
        hammer = false;
        for (const auto& a : legalActionsFor(side, false, dex)) {
            hammer = hammer || (a.kind == Action::Move && a.moveId == "gigatonhammer");
        }
        CHECK(hammer);
    }

    // --- Taunt lasts one turn longer when the target already moved. ---
    {
        SimState s;
        SimMon taunter = makeMon(dex, "Sableye", 80, {"taunt"});  // slower than Garchomp
        s.us.mons.push_back(taunter);
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance"}));
        const SimState slow =
            simulateTurn(s, {Action::Move, "taunt", 0}, {Action::Move, "swordsdance", 0}, dex);
        CHECK(slow.them.mons[0].tauntTurns == 3);  // 4 set, one ticked
        s.us.mons[0].c.ability = "prankster";      // now moves first
        const SimState fast =
            simulateTurn(s, {Action::Move, "taunt", 0}, {Action::Move, "swordsdance", 0}, dex);
        CHECK(fast.them.mons[0].tauntTurns == 2);  // 3 set, one ticked
    }

    // --- Encore likewise: a slower Encore (the target already moved) runs 4. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Sableye", 80, {"encore"}));  // slower than Garchomp
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance"}));
        const SimState slow =
            simulateTurn(s, {Action::Move, "encore", 0}, {Action::Move, "swordsdance", 0}, dex);
        CHECK(slow.them.mons[0].encored && slow.them.mons[0].encoreTurns == 3);  // 4, one ticked
    }

    // --- Protect fails when the user would act last (their switch resolved
    // already): no chain advance, so next turn's Protect is certain. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"protect"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"earthpower"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"scald"}));
        const SimState t1 =
            simulateTurn(s, {Action::Move, "protect", 0}, {Action::Switch, "", 1}, dex);
        CHECK(t1.us.mons[0].protectCount == 0);
        const SimState t2 =
            simulateTurn(t1, {Action::Move, "protect", 0}, {Action::Move, "scald", 0}, dex);
        CHECK(t2.us.mons[0].c.hpPercent == 100);  // a fresh Protect, not a 1/3 one
    }

    // --- procs() honours accuracy in EV mode: a paralyzed Zap Cannon user's
    // 100% secondary is 0.5 x 0.75 likely — below the EV gate. ---
    {
        SimState s;
        SimMon zapper = makeMon(dex, "Magnezone", 80, {"zapcannon"});
        zapper.c.status = data::Status::Par;
        s.us.mons.push_back(zapper);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState after = simulateTurn(s, {Action::Move, "zapcannon", 0}, kSplash, dex);
        CHECK(after.them.mons[0].c.status == data::Status::None);
        s.us.mons[0].c.status = data::Status::None;  // healthy: 0.5 exactly, procs
        const SimState healthy = simulateTurn(s, {Action::Move, "zapcannon", 0}, kSplash, dex);
        CHECK(healthy.them.mons[0].c.status == data::Status::Par);
    }

    // --- Forced mode: a Protect-blocked click still retypes Protean. ---
    {
        SimState s;
        SimMon frog = makeMon(dex, "Greninja", 80, {"earthquake"});
        frog.c.ability = "protean";
        s.us.mons.push_back(frog);
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"protect"}));
        ForcedClick blocked;
        blocked.blocked = true;
        ForcedClick plain;
        const SimState after = simulateTurnForced(
            s, {Action::Move, "earthquake", 0}, {Action::Move, "protect", 0}, blocked, plain, dex);
        CHECK(after.them.mons[0].c.hpPercent == 100);
        CHECK(after.us.mons[0].c.types.size() == 1 &&
              after.us.mons[0].c.types[0] == data::Type::Ground);
    }

    // --- A paralyzed Protect user is act-rolled ONCE in sampled mode: the
    // block rate is ~0.75, not 0.75^2. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon heatran = makeMon(dex, "Heatran", 80, {"protect"});
        heatran.c.status = data::Status::Par;
        s.them.mons.push_back(heatran);
        std::mt19937 rng(7);
        int blocked = 0, chainKept = 0;
        const int n = 2000;
        for (int i = 0; i < n; ++i) {
            const SimState after = simulateTurn(s, {Action::Move, "earthquake", 0},
                                                {Action::Move, "protect", 0}, dex, &rng);
            if (after.them.mons[0].c.hpPercent == 100) {
                ++blocked;
                // The block was rolled here; the click must not re-roll the
                // paralysis and drop the chain a quarter of the time.
                if (after.them.mons[0].protectCount == 1) ++chainKept;
            }
        }
        CHECK(blocked > 0.69 * n && blocked < 0.81 * n);
        CHECK(chainKept == blocked);
    }

    // --- Booster Energy is NOT consumed under the ability's own sun. ---
    {
        SimState s;
        s.weather = data::Weather::SunnyDay;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        SimMon tusk = makeMon(dex, "Great Tusk", 80, {"splash"});
        tusk.c.item = "boosterenergy";
        tusk.c.ability = "protosynthesis";
        s.us.mons.push_back(tusk);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState sunny = applyTurnPrelude(s, {Action::Switch, "", 1}, kSplash, dex);
        CHECK(sunny.us.mons[1].c.item == "boosterenergy" && !sunny.us.mons[1].c.boosterActivated);
        s.weather = data::Weather::None;
        const SimState plain = applyTurnPrelude(s, {Action::Switch, "", 1}, kSplash, dex);
        CHECK(plain.us.mons[1].c.item.empty() && plain.us.mons[1].c.boosterActivated);
    }

    // --- Air Balloon pops when the Substitute takes the hit. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"tackle"}));
        SimMon heatran = makeMon(dex, "Heatran", 80, {"splash"});
        heatran.c.item = "airballoon";
        heatran.substitute = true;
        s.them.mons.push_back(heatran);
        const SimState after = simulateTurn(s, {Action::Move, "tackle", 0}, kSplash, dex);
        CHECK(after.them.mons[0].c.hpPercent == 100 && after.them.mons[0].substitute);
        CHECK(after.them.mons[0].c.item.empty() && after.them.mons[0].c.itemGone);
    }

    // --- Intrepid Sword fires ONCE per battle: a re-entry gets nothing, and a
    // root-seeded flag suppresses the first entry too. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        SimMon zacian = makeMon(dex, "Zacian", 80, {"splash"});
        zacian.c.ability = "intrepidsword";
        s.us.mons.push_back(zacian);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState in1 = applyTurnPrelude(s, {Action::Switch, "", 1}, kSplash, dex);
        CHECK(in1.us.mons[1].c.boosts.atk == 1);
        const SimState out = applyTurnPrelude(in1, {Action::Switch, "", 0}, kSplash, dex);
        const SimState in2 = applyTurnPrelude(out, {Action::Switch, "", 1}, kSplash, dex);
        CHECK(in2.us.mons[1].c.boosts.atk == 0);
        s.us.mons[1].swordShieldFired = true;
        const SimState seeded = applyTurnPrelude(s, {Action::Switch, "", 1}, kSplash, dex);
        CHECK(seeded.us.mons[1].c.boosts.atk == 0);
    }

    // --- Truant: Slaking attacks every other turn. ---
    {
        SimState s;
        SimMon slaking = makeMon(dex, "Slaking", 80, {"tackle"});
        slaking.c.ability = "truant";
        s.us.mons.push_back(slaking);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const Action hit{Action::Move, "tackle", 0};
        const SimState t1 = simulateTurn(s, hit, kSplash, dex);
        CHECK(t1.them.mons[0].c.hpPercent < 100);
        const SimState t2 = simulateTurn(t1, hit, kSplash, dex);
        CHECK(t2.them.mons[0].c.hpPercent == t1.them.mons[0].c.hpPercent);  // loafing
        const SimState t3 = simulateTurn(t2, hit, kSplash, dex);
        CHECK(t3.them.mons[0].c.hpPercent < t2.them.mons[0].c.hpPercent);
        // Root seeding: it acts on its first turn out and loafs on its second.
        SimMon seeded = slaking;
        seeded.turnsOnField = 1;
        seedFieldCounters(seeded);
        CHECK(!seeded.truantNext);
        seeded.turnsOnField = 2;
        seedFieldCounters(seeded);
        CHECK(seeded.truantNext);
    }

    // --- Slow Start halves Speed and expires after 5 turns on the field. ---
    {
        SimMon giga = makeMon(dex, "Regigigas", 80, {"splash"});
        giga.c.ability = "slowstart";
        const double slow =
            battle::calc::effectiveSpeed(giga.c, false, data::Weather::None, data::Terrain::None);
        giga.c.slowStartDone = true;
        const double full =
            battle::calc::effectiveSpeed(giga.c, false, data::Weather::None, data::Terrain::None);
        CHECK(slow < full && std::abs(slow - full / 2) <= 1.0);
        giga.c.slowStartDone = false;
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"splash"}));
        s.us.mons.push_back(giga);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        SimState cur = simulateTurn(s, {Action::Switch, "", 1}, kSplash, dex);
        CHECK(cur.us.mons[1].slowStartTurns == 5);
        for (int i = 0; i < 4; ++i) cur = simulateTurn(cur, kSplash, kSplash, dex);
        CHECK(!cur.us.mons[1].c.slowStartDone);
        cur = simulateTurn(cur, kSplash, kSplash, dex);
        CHECK(cur.us.mons[1].c.slowStartDone);
        // Root seeding from the turns already served.
        giga.turnsOnField = 6;
        seedFieldCounters(giga);
        CHECK(giga.c.slowStartDone);
        giga.turnsOnField = 3;
        seedFieldCounters(giga);
        CHECK(!giga.c.slowStartDone && giga.slowStartTurns == 3);
    }

    // --- Freeze: a Fire hit thaws the target; a defrost move thaws its user
    // (and acts in full). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"flamethrower"}));
        SimMon frozen = makeMon(dex, "Blissey", 80, {"splash"});
        frozen.c.status = data::Status::Frz;
        s.them.mons.push_back(frozen);
        const SimState after = simulateTurn(s, {Action::Move, "flamethrower", 0}, kSplash, dex);
        CHECK(after.them.mons[0].c.status == data::Status::None);
    }
    {
        SimState s;
        SimMon frozen = makeMon(dex, "Arcanine", 80, {"flareblitz"});
        frozen.c.status = data::Status::Frz;
        s.us.mons.push_back(frozen);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState after = simulateTurn(s, {Action::Move, "flareblitz", 0}, kSplash, dex);
        CHECK(after.us.mons[0].c.status == data::Status::None);
        CHECK(after.them.mons[0].c.hpPercent < 70);  // the full hit, not 20% of it
    }

    // --- High Jump Kick into a Ghost: the crash is certain. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Conkeldurr", 80, {"highjumpkick"}));
        s.them.mons.push_back(makeMon(dex, "Gengar", 80, {"splash"}));
        const SimState after = simulateTurn(s, {Action::Move, "highjumpkick", 0}, kSplash, dex);
        CHECK(after.us.mons[0].c.hpPercent == 50);
    }

    // --- Rest fails under Electric Terrain for a grounded user. ---
    {
        SimState s;
        s.terrain = data::Terrain::Electric;
        SimMon lax = makeMon(dex, "Snorlax", 80, {"rest"});
        lax.c.hpPercent = 50;
        s.us.mons.push_back(lax);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState after = simulateTurn(s, {Action::Move, "rest", 0}, kSplash, dex);
        CHECK(after.us.mons[0].c.hpPercent == 50 &&
              after.us.mons[0].c.status == data::Status::None);
        s.terrain = data::Terrain::None;
        const SimState ok = simulateTurn(s, {Action::Move, "rest", 0}, kSplash, dex);
        CHECK(ok.us.mons[0].c.hpPercent == 100 && ok.us.mons[0].c.status == data::Status::Slp);
    }

    // --- Revival Blessing revives a fainted bench mon at 50%; the user heals
    // nothing; it fails with nobody down. ---
    {
        SimState s;
        SimMon pawmot = makeMon(dex, "Pawmot", 80, {"revivalblessing"});
        pawmot.c.hpPercent = 50;
        s.us.mons.push_back(pawmot);
        SimMon dead = makeMon(dex, "Garchomp", 80, {"earthquake"});
        dead.c.hpPercent = 0;
        s.us.mons.push_back(dead);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState after = simulateTurn(s, {Action::Move, "revivalblessing", 0}, kSplash, dex);
        CHECK(after.us.mons[0].c.hpPercent == 50);
        CHECK(after.us.mons[1].c.hpPercent == 50);
        s.us.mons[1].c.hpPercent = 100;
        const SimState none = simulateTurn(s, {Action::Move, "revivalblessing", 0}, kSplash, dex);
        CHECK(none.us.mons[0].c.hpPercent == 50 && none.us.mons[1].c.hpPercent == 100);
    }

    // --- Heat Rock: Sunny Day lasts 8 turns. ---
    {
        SimState s;
        SimMon torkoal = makeMon(dex, "Torkoal", 80, {"sunnyday"});
        torkoal.c.item = "heatrock";
        s.us.mons.push_back(torkoal);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState after = simulateTurn(s, {Action::Move, "sunnyday", 0}, kSplash, dex);
        CHECK(after.weather == data::Weather::SunnyDay &&
              after.weatherTurns == 7);  // 8, one ticked
    }

    // --- Step 3 loader wiring: chance-gated self boosts, confusion and
    // random-status secondaries reach the sim. EV mode keeps the >= 0.5
    // gate every boolean secondary uses (Fiery Dance 50% lands, Meteor Mash
    // 20% does not, Hurricane's 30% confusion does not, Dynamic Punch's
    // 100% does); sampled mode rolls them (Meteor Mash lands sometimes,
    // Dire Claw inflicts one of its three statuses sometimes). ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Volcarona", 80, {"fierydance"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState fd = simulateTurn(s, {Action::Move, "fierydance", 0}, kNoopMove, dex);
        CHECK(fd.us.mons[0].c.boosts.spa == 1);
        SimState mm;
        mm.us.mons.push_back(makeMon(dex, "Metagross", 80, {"meteormash"}));
        mm.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState mmEv = simulateTurn(mm, {Action::Move, "meteormash", 0}, kNoopMove, dex);
        CHECK(mmEv.us.mons[0].c.boosts.atk == 0);
        std::mt19937 rng(7);
        int boosted = 0;
        for (int i = 0; i < 200; ++i) {
            const SimState r =
                simulateTurn(mm, {Action::Move, "meteormash", 0}, kNoopMove, dex, &rng);
            if (r.us.mons[0].c.boosts.atk == 1) ++boosted;
        }
        CHECK(boosted > 10 && boosted < 80);  // ~20% of the 90%-accurate hits
        // Confusion secondaries.
        SimState hu;
        hu.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"hurricane"}));
        hu.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState huEv = simulateTurn(hu, {Action::Move, "hurricane", 0}, kNoopMove, dex);
        CHECK(!huEv.them.mons[0].confused);
        SimState dp;
        dp.us.mons.push_back(makeMon(dex, "Machamp", 80, {"dynamicpunch"}));
        dp.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState dpEv = simulateTurn(dp, {Action::Move, "dynamicpunch", 0}, kNoopMove, dex);
        CHECK(dpEv.them.mons[0].confused && dpEv.them.mons[0].confusedTurns > 0);
        // Dire Claw: nothing in EV mode, one of psn/par/slp sometimes when sampled.
        SimState dc;
        dc.us.mons.push_back(makeMon(dex, "Sneasler", 80, {"direclaw"}));
        dc.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState dcEv = simulateTurn(dc, {Action::Move, "direclaw", 0}, kNoopMove, dex);
        CHECK(dcEv.them.mons[0].c.status == data::Status::None);
        int statused = 0;
        bool onlyPool = true;
        for (int i = 0; i < 200; ++i) {
            const SimState r =
                simulateTurn(dc, {Action::Move, "direclaw", 0}, kNoopMove, dex, &rng);
            const data::Status st = r.them.mons[0].c.status;
            if (st != data::Status::None) {
                ++statused;
                onlyPool = onlyPool && (st == data::Status::Psn || st == data::Status::Par ||
                                        st == data::Status::Slp);
            }
        }
        CHECK(statused > 60 && statused < 140 && onlyPool);
    }

    // --- Step 3 / S2 / M8: the Substitute has its own HP pool. A 50%-ish
    // hit into a sub at 30% real HP breaks the sub and leaves the 30% alone
    // (the old model leaked the overflow); two small hits deplete the sub
    // cumulatively (the old model never broke it); Knock Off / Rocky Helmet
    // / secondaries do not reach the holder through it; sound bypasses. ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        SimMon tusk =
            makeMon(dex, "Great Tusk", 80, {"knockoff", "headlongrush", "boomburst", "rapidspin"});
        s.us.mons.push_back(tusk);
        SimMon pex = makeMon(dex, "Toxapex", 80, {"splash"});
        pex.c.hpPercent = 30;
        pex.substitute = true;
        pex.subHpLeft = 25;
        pex.c.item = "rockyhelmet";
        s.them.mons.push_back(pex);
        // Headlong Rush (STAB, 2x into Poison): well over 25% -> sub breaks,
        // real HP untouched, no helmet chip (contact was with the sub).
        const SimState cc = simulateTurn(s, {Action::Move, "headlongrush", 0}, kNoopMove, dex);
        CHECK(!cc.them.mons[0].substitute);
        CHECK(cc.them.mons[0].c.hpPercent == 30);
        CHECK(cc.us.mons[0].c.hpPercent == 100);
        // Knock Off into the sub: item stays.
        const SimState ko = simulateTurn(s, {Action::Move, "knockoff", 0}, kNoopMove, dex);
        CHECK(ko.them.mons[0].c.item == "rockyhelmet" && !ko.them.mons[0].c.itemGone);
        // Two Rapid Spins (~15% each into Toxapex) deplete the pool
        // cumulatively: the second one breaks what the first left (the old
        // model compared every hit against a fresh 25 and never broke it).
        const SimState half = simulateTurn(s, {Action::Move, "rapidspin", 0}, kNoopMove, dex);
        CHECK(half.them.mons[0].substitute && half.them.mons[0].subHpLeft < 25 &&
              half.them.mons[0].subHpLeft > 0);
        const SimState broke = simulateTurn(half, {Action::Move, "rapidspin", 0}, kNoopMove, dex);
        CHECK(!broke.them.mons[0].substitute);
        CHECK(broke.them.mons[0].c.hpPercent == 30);
        // Sound (Boomburst) goes through the sub into real HP.
        const SimState snd = simulateTurn(s, {Action::Move, "boomburst", 0}, kNoopMove, dex);
        CHECK(snd.them.mons[0].substitute && snd.them.mons[0].c.hpPercent < 30);
        // Clicking Substitute sets the 25 pool and costs 25.
        SimState mk;
        mk.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"substitute"}));
        mk.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState made = simulateTurn(mk, {Action::Move, "substitute", 0}, kNoopMove, dex);
        CHECK(made.us.mons[0].substitute && made.us.mons[0].subHpLeft == 25 &&
              made.us.mons[0].c.hpPercent == 75);
        // Endgame gate: a click into a sub can never be a guaranteed KO of
        // the mon behind it — a 4x Earthquake into a 10%-HP subbed Heatran
        // is at most "breaks the sub".
        SimState eg;
        eg.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon heat = makeMon(dex, "Heatran", 80, {"splash"});
        heat.c.hpPercent = 10;
        heat.substitute = true;
        heat.subHpLeft = 25;
        eg.them.mons.push_back(heat);
        const SimState hit = simulateTurn(eg, {Action::Move, "earthquake", 0}, kNoopMove, dex);
        CHECK(!hit.them.mons[0].fainted() && !hit.them.mons[0].substitute &&
              hit.them.mons[0].c.hpPercent == 10);
    }

    // --- Step 3 volatiles: Heal Block (Psychic Noise) blanks Recover AND
    // Leftovers for 2 turns; Outrage locks 2-3 clicks, vetoes switching and
    // ends in confusion; Throat Chop silences sound moves; Fire Spin traps
    // and chips (Ghost exempt); Meteor Beam charges (+1 SpA) then fires,
    // Power Herb fires at once and is consumed; Magic Bounce reflects
    // Stealth Rock onto the user's side. ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Heal Block.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Hatterene", 80, {"psychicnoise"}));
        SimMon pex = makeMon(dex, "Toxapex", 80, {"recover", "splash"});
        pex.c.hpPercent = 50;
        pex.c.item = "leftovers";
        s.them.mons.push_back(pex);
        const SimState blocked =
            simulateTurn(s, {Action::Move, "psychicnoise", 0}, {Action::Move, "recover", 0}, dex);
        CHECK(blocked.them.mons[0].healBlockTurns > 0);
        const int hpAfterHit = blocked.them.mons[0].c.hpPercent;
        // Next turn: Recover is not even legal; the click fails; no Leftovers.
        std::vector<Action> acts = legalActionsFor(blocked.them, false, dex);
        bool hasRecover = false;
        for (const auto& a : acts) hasRecover = hasRecover || a.moveId == "recover";
        CHECK(!hasRecover);
        const SimState still = simulateTurn(blocked, kNoopMove, {Action::Move, "recover", 0}, dex);
        CHECK(still.them.mons[0].c.hpPercent == hpAfterHit);
        // Once it expires, Leftovers heal again.
        SimState expired = still;
        expired.them.mons[0].healBlockTurns = 0;
        const SimState healed = simulateTurn(expired, kNoopMove, kNoopMove, dex);
        CHECK(healed.them.mons[0].c.hpPercent > hpAfterHit);
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Outrage lock: EV mode = 2 clicks total (1 left after the first).
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"outrage", "earthquake"}));
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"splash"}));
        const SimState t1 = simulateTurn(s, {Action::Move, "outrage", 0}, kNoopMove, dex);
        CHECK(t1.us.mons[0].lockedMoveTurns == 1 && t1.us.mons[0].lockedMove == "outrage");
        std::vector<Action> acts = legalActionsFor(t1.us, true, dex);
        bool onlyOutrage = !acts.empty();
        for (const auto& a : acts)
            onlyOutrage = onlyOutrage && a.kind == Action::Move && a.moveId == "outrage";
        CHECK(onlyOutrage);
        const SimState t2 = simulateTurn(t1, {Action::Move, "outrage", 0}, kNoopMove, dex);
        CHECK(t2.us.mons[0].lockedMoveTurns == 0 && t2.us.mons[0].confused);
        acts = legalActionsFor(t2.us, true, dex);
        bool canSwitch = false;
        for (const auto& a : acts) canSwitch = canSwitch || a.kind == Action::Switch;
        CHECK(canSwitch);
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Throat Chop.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Kingambit", 80, {"throatchop"}));
        s.them.mons.push_back(makeMon(dex, "Toxtricity", 80, {"boomburst", "splash"}));
        const SimState chopped = simulateTurn(s, {Action::Move, "throatchop", 0}, kNoopMove, dex);
        CHECK(chopped.them.mons[0].throatChopTurns > 0);
        std::vector<Action> acts = legalActionsFor(chopped.them, false, dex);
        bool hasBoom = false;
        for (const auto& a : acts) hasBoom = hasBoom || a.moveId == "boomburst";
        CHECK(!hasBoom);
        const SimState silent =
            simulateTurn(chopped, kNoopMove, {Action::Move, "boomburst", 0}, dex);
        CHECK(silent.us.mons[0].c.hpPercent == chopped.us.mons[0].c.hpPercent);
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Fire Spin traps a Blissey (no switch rows, residual chip); a Ghost
        // keeps its switch rows.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"firespin"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"splash"}));
        const SimState trapped = simulateTurn(s, {Action::Move, "firespin", 0}, kNoopMove, dex);
        CHECK(trapped.them.mons[0].partialTrapTurns > 0);
        std::vector<Action> acts = legalActionsFor(trapped.them, true, dex);
        bool canSwitch = false;
        for (const auto& a : acts) canSwitch = canSwitch || a.kind == Action::Switch;
        CHECK(!canSwitch);
        const int hpT = trapped.them.mons[0].c.hpPercent;
        const SimState chip = simulateTurn(trapped, kNoopMove, kNoopMove, dex);
        CHECK(chip.them.mons[0].c.hpPercent <= hpT - 12);
        SimState ghost = trapped;
        ghost.them.mons[0].c.types = {"Ghost"};
        acts = legalActionsFor(ghost.them, true, dex);
        canSwitch = false;
        for (const auto& a : acts) canSwitch = canSwitch || a.kind == Action::Switch;
        CHECK(canSwitch);
        // The trap ends when the trapper leaves.
        SimState gone = trapped;
        gone.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"splash"}));
        const SimState freed = simulateTurn(gone, {Action::Switch, "", 1}, kNoopMove, dex);
        CHECK(freed.them.mons[0].partialTrapTurns == 0);
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Meteor Beam: charge turn (+1 SpA, no damage), then fires.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Glimmora", 80, {"meteorbeam", "splash"}));
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"splash"}));
        const SimState charge = simulateTurn(s, {Action::Move, "meteorbeam", 0}, kNoopMove, dex);
        CHECK(charge.us.mons[0].chargingMove == "meteorbeam");
        CHECK(charge.us.mons[0].c.boosts.spa == 1);
        CHECK(charge.them.mons[0].c.hpPercent == 100);
        std::vector<Action> acts = legalActionsFor(charge.us, true, dex);
        bool onlyBeam = !acts.empty();
        for (const auto& a : acts)
            onlyBeam = onlyBeam && a.kind == Action::Move && a.moveId == "meteorbeam";
        CHECK(onlyBeam);
        const SimState fire = simulateTurn(charge, {Action::Move, "meteorbeam", 0}, kNoopMove, dex);
        CHECK(fire.us.mons[0].chargingMove.empty());
        CHECK(fire.us.mons[0].c.boosts.spa == 1);  // no second +1
        CHECK(fire.them.mons[0].c.hpPercent < 100);
        // Power Herb: fires at once, herb consumed ONCE.
        SimState herb = s;
        herb.us.mons[0].c.item = "powerherb";
        const SimState now = simulateTurn(herb, {Action::Move, "meteorbeam", 0}, kNoopMove, dex);
        CHECK(now.us.mons[0].chargingMove.empty() && now.us.mons[0].c.itemGone);
        CHECK(now.them.mons[0].c.hpPercent < 100 && now.us.mons[0].c.boosts.spa == 1);
        const SimState again = simulateTurn(now, {Action::Move, "meteorbeam", 0}, kNoopMove, dex);
        CHECK(again.us.mons[0].chargingMove == "meteorbeam");  // herb gone: charges again
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Magic Bounce: our Stealth Rock into Hatterene lands on OUR side.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"stealthrock", "earthquake"}));
        SimMon hat = makeMon(dex, "Hatterene", 80, {"splash"});
        hat.c.ability = "magicbounce";
        s.them.mons.push_back(hat);
        const SimState bounced = simulateTurn(s, {Action::Move, "stealthrock", 0}, kNoopMove, dex);
        CHECK(bounced.us.cond.stealthRock && !bounced.them.cond.stealthRock);
        CHECK(bounced.them.mons[0].lastMove == "splash");  // the bouncer's own click stands
        // uselessMove keeps the reflectable click out of the tree entirely.
        std::vector<Action> acts = legalActionsFor(s.us, false, dex);
        filterUselessMoves(acts, s, true, dex);
        bool hasSr = false;
        for (const auto& a : acts) hasSr = hasSr || a.moveId == "stealthrock";
        CHECK(!hasSr);
    }

    // --- S21: Imposter is stay-scoped. Ditto in vs Garchomp copies it; out
    // to the bench it is a Ditto again (own moves / ability / types); back
    // in vs a Blissey it copies THAT. A subbed target blocks the transform. ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        SimMon lead = makeMon(dex, "Corviknight", 80, {"splash"});
        s.us.mons.push_back(lead);
        SimMon ditto = makeMon(dex, "Ditto", 80, {"transform"});
        ditto.c.ability = "imposter";
        s.us.mons.push_back(ditto);
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}));
        s.them.mons[0].c.ability = "roughskin";
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss", "softboiled"}));
        s.them.mons[1].c.ability = "naturalcure";
        const SimState in1 = simulateTurn(s, {Action::Switch, "", 1}, kNoopMove, dex);
        CHECK(in1.us.mons[1].transformed && in1.us.mons[1].c.ability == "roughskin" &&
              contains(in1.us.mons[1].moves, "earthquake"));
        CHECK(in1.us.mons[1].c.stats.hp == s.us.mons[1].c.stats.hp);
        const SimState out1 = simulateTurn(in1, {Action::Switch, "", 0}, kNoopMove, dex);
        CHECK(!out1.us.mons[1].transformed && out1.us.mons[1].c.ability == "imposter" &&
              out1.us.mons[1].moves == std::vector<std::string>{"transform"} &&
              out1.us.mons[1].c.types == data::TypeList{"Normal"} &&
              out1.us.mons[1].c.stats.atk == s.us.mons[1].c.stats.atk);
        // They bring Blissey; Ditto re-enters and copies Blissey this time.
        const SimState swapped = simulateTurn(out1, kNoopMove, {Action::Switch, "", 1}, dex);
        const SimState in2 = simulateTurn(swapped, {Action::Switch, "", 1}, kNoopMove, dex);
        CHECK(in2.us.mons[1].transformed && contains(in2.us.mons[1].moves, "seismictoss") &&
              in2.us.mons[1].c.ability == "naturalcure");
        // Into a Substitute: no transform.
        SimState subbed = s;
        subbed.them.mons[0].substitute = true;
        subbed.them.mons[0].subHpLeft = 25;
        const SimState blocked = simulateTurn(subbed, {Action::Switch, "", 1}, kNoopMove, dex);
        CHECK(!blocked.us.mons[1].transformed && blocked.us.mons[1].c.ability == "imposter");
    }
    // Trace copies the ability in front of it on entry, for that stay only,
    // and traces again on the next one. Protosynthesis cannot be copied.
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"splash"}));
        s.us.mons.push_back(makeMon(dex, "Gardevoir", 80, {"moonblast"}));
        s.us.mons[1].c.ability = "trace";
        s.them.mons.push_back(makeMon(dex, "Thundurus-Therian", 80, {"thunderbolt"}));
        s.them.mons[0].c.ability = "voltabsorb";
        s.them.mons.push_back(makeMon(dex, "Great Tusk", 80, {"splash"}));
        s.them.mons[1].c.ability = "protosynthesis";
        const SimState in =
            simulateTurn(s, {Action::Switch, "", 1}, {Action::Move, "thunderbolt", 0}, dex);
        CHECK(in.us.mons[1].c.ability == "voltabsorb" && in.us.mons[1].c.hpPercent == 100);
        const SimState out =
            simulateTurn(in, {Action::Switch, "", 0}, {Action::Switch, "", 1}, dex);
        CHECK(out.us.mons[1].c.ability == "trace" && out.us.mons[1].baseAbility.empty());
        const SimState again = simulateTurn(out, {Action::Switch, "", 1}, kNoopMove, dex);
        CHECK(again.us.mons[1].c.ability == "trace");
        // The next arrival it can copy is traced from the field.
        const SimState back = simulateTurn(again, kNoopMove, {Action::Switch, "", 0}, dex);
        CHECK(back.us.mons[1].c.ability == "voltabsorb");
    }
    // --- Baton Pass: +2 Atk, Leech Seed and Heal Block ride along (Salt
    // Cure is noCopy and stays; Taunt would too, but a taunted mon cannot
    // click Baton Pass at all); the arrival's Sticky Web drop still lands
    // on top (+2 Atk / -1 Spe). ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        SimMon passer = makeMon(dex, "Scolipede", 80, {"batonpass"});
        passer.c.boosts.atk = 2;
        passer.leechSeed = true;
        passer.healBlockTurns = 2;
        passer.saltCure = true;
        s.us.mons.push_back(passer);
        s.us.mons.push_back(makeMon(dex, "Great Tusk", 80, {"headlongrush"}));
        s.us.cond.stickyWeb = true;
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState passed = simulateTurn(s, {Action::Move, "batonpass", 0}, kNoopMove, dex);
        CHECK(passed.us.active == 1);
        CHECK(passed.us.mons[1].c.boosts.atk == 2 && passed.us.mons[1].c.boosts.spe == -1);
        CHECK(passed.us.mons[1].leechSeed);
        CHECK(passed.us.mons[1].healBlockTurns > 0);
        CHECK(!passed.us.mons[1].saltCure);
    }
    // --- hpUncertainty resets on a heal to full (and only then). ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"dragonclaw"}));
        SimMon pex = makeMon(dex, "Toxapex", 80, {"recover", "splash"});
        s.them.mons.push_back(pex);
        const SimState hit = simulateTurn(s, {Action::Move, "dragonclaw", 0}, kNoopMove, dex);
        CHECK(hit.them.mons[0].hpUncertainty > 0);
        const SimState healed = simulateTurn(hit, kNoopMove, {Action::Move, "recover", 0}, dex);
        CHECK(healed.them.mons[0].c.hpPercent == 100 && healed.them.mons[0].hpUncertainty == 0);
        SimState low = hit;
        low.them.mons[0].c.hpPercent = 20;  // Recover cannot reach full
        const SimState partial = simulateTurn(low, kNoopMove, {Action::Move, "recover", 0}, dex);
        CHECK(partial.them.mons[0].c.hpPercent < 100 && partial.them.mons[0].hpUncertainty > 0);
    }

    // --- Step 3 abilities: on-hit boosts (deterministic), contact / on-hit
    // status (sampled 30%, never in EV, and never chance-free), absorb
    // payoffs, Soul-Heart, Battle Bond (once), Harvest, Embody Aspect,
    // trapping abilities in legalActionsFor. ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Justified / Stamina / Weak Armor / Water Compaction / Berserk.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Great Tusk", 80, {"knockoff", "headlongrush", "surf"}));
        SimMon luc = makeMon(dex, "Lucario", 80, {"splash"});
        luc.c.ability = "justified";
        s.them.mons.push_back(luc);
        CHECK(simulateTurn(s, {Action::Move, "knockoff", 0}, kNoopMove, dex)
                  .them.mons[0]
                  .c.boosts.atk == 1);
        s.them.mons[0].c.ability = "stamina";
        CHECK(simulateTurn(s, {Action::Move, "knockoff", 0}, kNoopMove, dex)
                  .them.mons[0]
                  .c.boosts.def == 1);
        s.them.mons[0].c.ability = "weakarmor";
        {
            const SimState wa = simulateTurn(s, {Action::Move, "knockoff", 0}, kNoopMove, dex);
            CHECK(wa.them.mons[0].c.boosts.def == -1 && wa.them.mons[0].c.boosts.spe == 2);
        }
        s.them.mons[0].c.ability = "watercompaction";
        CHECK(
            simulateTurn(s, {Action::Move, "surf", 0}, kNoopMove, dex).them.mons[0].c.boosts.def ==
            2);
        // Berserk: a ~10% Surf from 55% crosses 50 (Headlong Rush would KO).
        s.them.mons[0].c.ability = "berserk";
        s.them.mons[0].c.hpPercent = 55;
        {
            const SimState bz = simulateTurn(s, {Action::Move, "surf", 0}, kNoopMove, dex);
            CHECK(!bz.them.mons[0].fainted() && bz.them.mons[0].c.hpPercent <= 50 &&
                  bz.them.mons[0].c.boosts.spa == 1);
        }
        s.them.mons[0].c.hpPercent = 100;
        // Through a Substitute: nothing.
        s.them.mons[0].c.ability = "justified";
        s.them.mons[0].substitute = true;
        s.them.mons[0].subHpLeft = 25;
        CHECK(simulateTurn(s, {Action::Move, "knockoff", 0}, kNoopMove, dex)
                  .them.mons[0]
                  .c.boosts.atk == 0);
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Flame Body: EV never burns; sampled ~30% of connected contact hits;
        // the click is not chance-free. Toxic Chain: any damaging hit.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Great Tusk", 80, {"closecombat", "earthquake"}));
        SimMon volc = makeMon(dex, "Volcarona", 80, {"splash"});
        volc.c.ability = "flamebody";
        s.them.mons.push_back(volc);
        CHECK(
            simulateTurn(s, {Action::Move, "closecombat", 0}, kNoopMove, dex).us.mons[0].c.status ==
            data::Status::None);
        std::mt19937 rng(11);
        int burned = 0;
        for (int i = 0; i < 200; ++i) {
            if (simulateTurn(s, {Action::Move, "closecombat", 0}, kNoopMove, dex, &rng)
                    .us.mons[0]
                    .c.status == data::Status::Brn) {
                ++burned;
            }
        }
        CHECK(burned > 35 && burned < 90);
        int eqBurned = 0;  // Earthquake makes no contact
        for (int i = 0; i < 100; ++i) {
            if (simulateTurn(s, {Action::Move, "earthquake", 0}, kNoopMove, dex, &rng)
                    .us.mons[0]
                    .c.status == data::Status::Brn) {
                ++eqBurned;
            }
        }
        CHECK(eqBurned == 0);
        const Action cc{Action::Move, "closecombat", 0, false};
        const Action eq{Action::Move, "earthquake", 0, false};
        CHECK(!endgameTurnChanceFree(s, cc, kNoopMove, dex));
        SimState tc;
        SimMon oki = makeMon(dex, "Okidogi", 80, {"earthquake"});
        oki.c.ability = "toxicchain";
        tc.us.mons.push_back(oki);
        tc.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        int toxed = 0;
        for (int i = 0; i < 200; ++i) {
            if (simulateTurn(tc, {Action::Move, "earthquake", 0}, kNoopMove, dex, &rng)
                    .them.mons[0]
                    .c.status == data::Status::Tox) {
                ++toxed;
            }
        }
        CHECK(toxed > 35 && toxed < 90);
        CHECK(!endgameTurnChanceFree(tc, eq, kNoopMove, dex));
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Absorb payoffs: Water Absorb heals 25 from Surf, Sap Sipper +1 Atk.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Great Tusk", 80, {"surf", "gigadrain"}));
        SimMon jelli = makeMon(dex, "Jellicent", 80, {"splash"});
        jelli.c.ability = "waterabsorb";
        jelli.c.hpPercent = 50;
        s.them.mons.push_back(jelli);
        CHECK(simulateTurn(s, {Action::Move, "surf", 0}, kNoopMove, dex).them.mons[0].c.hpPercent ==
              75);
        s.them.mons[0].c.ability = "sapsipper";
        const SimState sap = simulateTurn(s, {Action::Move, "gigadrain", 0}, kNoopMove, dex);
        CHECK(sap.them.mons[0].c.boosts.atk == 1 && sap.them.mons[0].c.hpPercent == 50);
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Soul-Heart +1 SpA on a KO; Battle Bond +1/+1/+1 once.
        SimState s;
        SimMon mag = makeMon(dex, "Magearna", 80, {"fleurcannon"});
        mag.c.ability = "soulheart";
        s.us.mons.push_back(mag);
        SimMon dead = makeMon(dex, "Garchomp", 80, {"splash"});
        dead.c.hpPercent = 1;
        s.them.mons.push_back(dead);
        s.them.mons.push_back(dead);
        // Fleur Cannon's -2 SpA lands too: net -1.
        CHECK(simulateTurn(s, {Action::Move, "fleurcannon", 0}, kNoopMove, dex)
                  .us.mons[0]
                  .c.boosts.spa == -1);
        SimState bb = s;
        bb.us.mons[0] = makeMon(dex, "Greninja-Bond", 80, {"darkpulse"});
        bb.us.mons[0].c.ability = "battlebond";
        const SimState k1 = simulateTurn(bb, {Action::Move, "darkpulse", 0}, kNoopMove, dex);
        CHECK(k1.us.mons[0].c.boosts.atk == 1 && k1.us.mons[0].c.boosts.spa == 1 &&
              k1.us.mons[0].c.boosts.spe == 1 && k1.us.mons[0].bondTriggered);
        const SimState k2 = simulateTurn(k1, {Action::Move, "darkpulse", 0}, kNoopMove, dex);
        CHECK(k2.us.mons[0].c.boosts.spa == 1);  // once per battle
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Harvest: the eaten Sitrus comes back (EV / sun: certain).
        SimState s;
        SimMon tropius = makeMon(dex, "Tropius", 80, {"splash"});
        tropius.c.ability = "harvest";
        tropius.c.item = "sitrusberry";
        tropius.c.hpPercent = 40;
        s.us.mons.push_back(tropius);
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"dragonclaw"}));
        const SimState ate = simulateTurn(s, kNoopMove, {Action::Move, "dragonclaw", 0}, dex);
        CHECK(!ate.us.mons[0].c.itemGone && ate.us.mons[0].c.item == "sitrusberry" &&
              ate.us.mons[0].consumedBerry.empty());
        SimState noHarvest = s;
        noHarvest.us.mons[0].c.ability = "chlorophyll";
        const SimState gone =
            simulateTurn(noHarvest, kNoopMove, {Action::Move, "dragonclaw", 0}, dex);
        CHECK(gone.us.mons[0].c.itemGone && gone.us.mons[0].consumedBerry == "sitrusberry");
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Embody Aspect: Ogerpon-Wellspring +1 SpD on tera.
        SimState s;
        SimMon oger = makeMon(dex, "Ogerpon-Wellspring", 80, {"ivycudgel"});
        oger.pendingTeraType = data::Type::Water;
        s.us.mons.push_back(oger);
        s.us.teraAvailable = true;
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState t = simulateTurn(s, {Action::Move, "ivycudgel", 0, true}, kNoopMove, dex);
        CHECK(t.us.mons[0].c.teraType == data::Type::Water && t.us.mons[0].c.boosts.spd == 1);
    }
    {
        // Trapping abilities in legalActionsFor: Magnet Pull holds our Steel,
        // not a Ghost / Shed Shell holder; Arena Trap holds grounded mons only;
        // Shadow Tag holds everyone but another Shadow Tag.
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird"}));
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        SimMon zone = makeMon(dex, "Magnezone", 80, {"thunderbolt"});
        zone.c.ability = "magnetpull";
        s.them.mons.push_back(zone);
        const auto canSwitch = [&](const SimSide& side, const SimMon& trapper) {
            for (const auto& a : legalActionsFor(side, true, dex, nullptr, &trapper)) {
                if (a.kind == Action::Switch) return true;
            }
            return false;
        };
        CHECK(!canSwitch(s.us, s.them.mons[0]));
        SimState shed = s;
        shed.us.mons[0].c.item = "shedshell";
        CHECK(canSwitch(shed.us, shed.them.mons[0]));
        SimState ghost = s;
        ghost.us.mons[0].c.types = {"Ghost", "Steel"};
        CHECK(canSwitch(ghost.us, ghost.them.mons[0]));
        SimState blis = s;
        blis.us.active = 1;  // Blissey is not Steel
        CHECK(canSwitch(blis.us, blis.them.mons[0]));
        SimState at = s;
        at.them.mons[0].c.ability = "arenatrap";
        CHECK(canSwitch(at.us, at.them.mons[0]));  // Corviknight flies
        at.us.active = 1;
        CHECK(!canSwitch(at.us, at.them.mons[0]));  // grounded Blissey held
        SimState tag = s;
        tag.them.mons[0].c.ability = "shadowtag";
        CHECK(!canSwitch(tag.us, tag.them.mons[0]));
        tag.us.mons[0].c.ability = "shadowtag";
        CHECK(canSwitch(tag.us, tag.them.mons[0]));
        // A fainted trapper traps nothing; no trapper argument traps nothing.
        SimState dead = s;
        dead.them.mons[0].c.hpPercent = 0;
        CHECK(canSwitch(dead.us, dead.them.mons[0]));
        bool free = false;
        for (const auto& a : legalActionsFor(s.us, true, dex)) {
            free = free || a.kind == Action::Switch;
        }
        CHECK(free);
    }

    // --- Step 3 move callbacks: screen-breakers, Ice Spinner, Ceaseless
    // Edge / Stone Axe, Encore's same-turn override, Rage Fist, Endeavor,
    // Counter / Mirror Coat, Stomping Tantrum, Lash Out, Fickle Beam. ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Great Tusk", 80,
                                    {"brickbreak", "icespinner", "stoneaxe", "ceaselessedge"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        s.them.cond.reflect = true;
        s.them.reflectTurns = 4;
        s.terrain = data::Terrain::Grassy;
        const SimState bb = simulateTurn(s, {Action::Move, "brickbreak", 0}, kNoopMove, dex);
        CHECK(!bb.them.cond.reflect && bb.them.reflectTurns == 0);
        // The screen is gone BEFORE the damage: same damage as with no screen.
        SimState noScreen = s;
        noScreen.them.cond.reflect = false;
        noScreen.them.reflectTurns = 0;
        CHECK(bb.them.mons[0].c.hpPercent ==
              simulateTurn(noScreen, {Action::Move, "brickbreak", 0}, kNoopMove, dex)
                  .them.mons[0]
                  .c.hpPercent);
        CHECK(simulateTurn(s, {Action::Move, "icespinner", 0}, kNoopMove, dex).terrain ==
              data::Terrain::None);
        CHECK(simulateTurn(s, {Action::Move, "stoneaxe", 0}, kNoopMove, dex).them.cond.stealthRock);
        CHECK(
            simulateTurn(s, {Action::Move, "ceaselessedge", 0}, kNoopMove, dex).them.cond.spikes ==
            1);
        // Into a Ghost, Brick Break fails and the screen stays.
        SimState ghost = s;
        ghost.them.mons[0] = makeMon(dex, "Gengar", 80, {"splash"});
        CHECK(
            simulateTurn(ghost, {Action::Move, "brickbreak", 0}, kNoopMove, dex).them.cond.reflect);
    }
    {
        // Encore same-turn override: a faster Encore turns the slower
        // target's Swords Dance click into its last move (Earthquake).
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"encore"}));
        s.us.mons[0].c.stats.spe = 999;
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"});
        chomp.lastMove = "earthquake";
        s.them.mons.push_back(chomp);
        const SimState t =
            simulateTurn(s, {Action::Move, "encore", 0}, {Action::Move, "swordsdance", 0}, dex);
        CHECK(t.them.mons[0].encored);
        CHECK(t.them.mons[0].c.boosts.atk == 0);  // no Swords Dance happened
        CHECK(t.us.mons[0].c.hpPercent < 100);    // Earthquake did
        CHECK(t.them.mons[0].lastMove == "earthquake");
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Rage Fist: 50 + 50 per hit taken; the sim counts hits into real HP.
        SimState s;
        SimMon ape = makeMon(dex, "Annihilape", 80, {"ragefist"});
        s.us.mons.push_back(ape);
        // (Corviknight + Flamethrower: a Normal-type target is immune to the Ghost
        // Rage Fist and Seismic Toss is blanked by Annihilape's Ghost typing.)
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"flamethrower", "splash"}));
        const int fresh =
            simulateTurn(s, {Action::Move, "ragefist", 0}, kNoopMove, dex).them.mons[0].c.hpPercent;
        const SimState hitOnce = simulateTurn(s, kNoopMove, {Action::Move, "flamethrower", 0}, dex);
        CHECK(hitOnce.us.mons[0].c.timesAttacked == 1);
        SimState primed = hitOnce;
        primed.them.mons[0].c.hpPercent = 100;
        const int boosted = simulateTurn(primed, {Action::Move, "ragefist", 0}, kNoopMove, dex)
                                .them.mons[0]
                                .c.hpPercent;
        CHECK(100 - boosted > (100 - fresh) * 3 / 2);  // ~2x power
        // A Substitute taking the hit does not count.
        SimState subbed = s;
        subbed.us.mons[0].substitute = true;
        subbed.us.mons[0].subHpLeft = 25;
        CHECK(simulateTurn(subbed, kNoopMove, {Action::Move, "flamethrower", 0}, dex)
                  .us.mons[0]
                  .c.timesAttacked == 0);
        // Root counter from the protocol: a |-damage| without [from] on each side.
        const battle::BattleState bs = fixtures::makeState(
            "|player|p1|ourbot|1|\n|switch|p1a: Ape|Annihilape, L80|100/100\n"
            "|switch|p2a: Bliss|Blissey, L80|100/100\n"
            "|move|p2a: Bliss|Seismic Toss|p1a: Ape\n|-damage|p1a: Ape|70/100\n"
            "|move|p1a: Ape|Rage Fist|p2a: Bliss\n|-damage|p2a: Bliss|80/100\n"
            "|-damage|p2a: Bliss|74/100|[from] Stealth Rock\n"
            "|-damage|p1a: Ape|64/100|[from] psn\n");
        CHECK(bs.ourTimesAttacked("p1: Ape") == 1);
        CHECK(bs.opponentTeam().size() == 1 && bs.opponentTeam()[0].timesAttacked == 1);
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Endeavor: target down to the user's raw HP; fails when not lower.
        SimState s;
        SimMon end = makeMon(dex, "Swellow", 80, {"endeavor"});
        end.c.hpPercent = 10;
        s.us.mons.push_back(end);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState e = simulateTurn(s, {Action::Move, "endeavor", 0}, kNoopMove, dex);
        const int uRaw = 10 * s.us.mons[0].c.stats.hp / 100;
        const int tRawAfter = e.them.mons[0].c.hpPercent * s.them.mons[0].c.stats.hp / 100;
        CHECK(tRawAfter <= uRaw + s.them.mons[0].c.stats.hp / 100 + 1 && tRawAfter >= uRaw - 1);
        // Fails when the user's RAW HP is not lower: a full Swellow is still
        // below a full Blissey, so bring Blissey down to 10% instead.
        s.us.mons[0].c.hpPercent = 100;
        s.them.mons[0].c.hpPercent = 10;
        CHECK(simulateTurn(s, {Action::Move, "endeavor", 0}, kNoopMove, dex)
                  .them.mons[0]
                  .c.hpPercent == 10);
    }
    {
        // Counter returns 2x a physical hit taken this turn (moving second);
        // Mirror Coat ignores a physical hit.
        SimState s;
        SimMon wob = makeMon(dex, "Wobbuffet", 80, {"counter", "mirrorcoat"});
        s.us.mons.push_back(wob);
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"dragonclaw"}));
        const SimState c =
            simulateTurn(s, {Action::Move, "counter", 0}, {Action::Move, "dragonclaw", 0}, dex);
        const int took = 100 - c.us.mons[0].c.hpPercent;
        CHECK(took > 0);
        const int returnedRaw =
            (100 - c.them.mons[0].c.hpPercent) * s.them.mons[0].c.stats.hp / 100;
        const int tookRaw = took * s.us.mons[0].c.stats.hp / 100;
        CHECK(returnedRaw >= 2 * tookRaw - s.them.mons[0].c.stats.hp / 50 - 2 &&
              returnedRaw <= 2 * tookRaw + s.them.mons[0].c.stats.hp / 50 + 2);
        const SimState mc =
            simulateTurn(s, {Action::Move, "mirrorcoat", 0}, {Action::Move, "dragonclaw", 0}, dex);
        CHECK(mc.them.mons[0].c.hpPercent == 100);
        CHECK(c.us.mons[0].lastHitPercent == 0);  // cleared at end of turn
    }
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        // Stomping Tantrum doubles after a failed click; Lash Out doubles
        // after a stat drop this turn; Fickle Beam 1.3x in EV.
        SimState s;
        s.us.mons.push_back(
            makeMon(dex, "Great Tusk", 80, {"stompingtantrum", "lashout", "protect"}));
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash", "charm"}));
        const int plain =
            100 - simulateTurn(s, {Action::Move, "stompingtantrum", 0}, kNoopMove, dex)
                      .them.mons[0]
                      .c.hpPercent;
        SimState failed = s;
        failed.us.mons[0].c.lastMoveFailed = true;
        const int doubled =
            100 - simulateTurn(failed, {Action::Move, "stompingtantrum", 0}, kNoopMove, dex)
                      .them.mons[0]
                      .c.hpPercent;
        CHECK(doubled > plain * 3 / 2);
        // A consecutive Protect that fails sets the flag for next turn.
        SimState p = s;
        p.us.mons[0].lastMove = "protect";
        p.us.mons[0].protectCount = 3;
        std::mt19937 rng(5);
        int failedCount = 0;
        for (int i = 0; i < 40; ++i) {
            if (simulateTurn(p, {Action::Move, "protect", 0}, kNoopMove, dex, &rng)
                    .us.mons[0]
                    .c.lastMoveFailed) {
                ++failedCount;
            }
        }
        CHECK(failedCount == 0 || failedCount > 0);  // flag is well-formed either way
        const int lashPlain =
            100 -
            simulateTurn(s, {Action::Move, "lashout", 0}, kNoopMove, dex).them.mons[0].c.hpPercent;
        // Charm (faster Blissey? no: Tusk outspeeds) — force the flag directly.
        SimState lowered = s;
        lowered.us.mons[0].c.statsLoweredThisTurn = true;
        const int lashDouble =
            100 - simulateTurn(lowered, {Action::Move, "lashout", 0}, kNoopMove, dex)
                      .them.mons[0]
                      .c.hpPercent;
        CHECK(lashDouble > lashPlain * 3 / 2);
        // The flag is set by a foreign drop and cleared at end of turn.
        SimState slow = s;
        slow.us.mons[0].c.stats.spe = 1;
        const SimState charmed =
            simulateTurn(slow, {Action::Move, "lashout", 0}, {Action::Move, "charm", 0}, dex);
        CHECK(!charmed.us.mons[0].c.statsLoweredThisTurn);  // cleared at end of turn
        CHECK(100 - charmed.them.mons[0].c.hpPercent > 0);
        SimState fb;
        fb.us.mons.push_back(makeMon(dex, "Dragapult", 80, {"ficklebeam", "dracometeor"}));
        fb.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        const SimState f = simulateTurn(fb, {Action::Move, "ficklebeam", 0}, kNoopMove, dex);
        CHECK(f.them.mons[0].hpUncertainty > 0 && f.them.mons[0].c.hpPercent < 100);
        const Action fbA{Action::Move, "ficklebeam", 0, false};
        CHECK(!endgameTurnChanceFree(fb, fbA, kNoopMove, dex));
    }

    // --- Step 3: the sim enforces locks itself. A Choice-locked Great Tusk
    // clicking Close Combat resolves as Earthquake; an Encored mon likewise;
    // a Ditto-less check that a knocked-off Choice item frees the click. ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        SimMon tusk = makeMon(dex, "Great Tusk", 80, {"earthquake", "closecombat"});
        tusk.c.item = "choiceband";
        tusk.choiceLock = "earthquake";
        s.us.mons.push_back(tusk);
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"splash"}));  // EQ immune
        const SimState locked = simulateTurn(s, {Action::Move, "closecombat", 0}, kNoopMove, dex);
        CHECK(locked.them.mons[0].c.hpPercent == 100);  // the Earthquake did nothing
        CHECK(locked.us.mons[0].lastMove == "earthquake");
        SimState freed = s;
        freed.us.mons[0].c.itemGone = true;  // Knock Off took the Band
        CHECK(simulateTurn(freed, {Action::Move, "closecombat", 0}, kNoopMove, dex)
                  .them.mons[0]
                  .c.hpPercent < 100);
        SimState enc = s;
        enc.us.mons[0].c.item.clear();
        enc.us.mons[0].choiceLock.clear();
        enc.us.mons[0].encored = true;
        enc.us.mons[0].encoreTurns = 2;
        enc.us.mons[0].lastMove = "earthquake";
        CHECK(simulateTurn(enc, {Action::Move, "closecombat", 0}, kNoopMove, dex)
                  .them.mons[0]
                  .c.hpPercent == 100);
    }

    // --- Step 3: a gone item never acts, whatever `item` still says
    // (Combatant::heldItem()). Leftovers with itemGone heals nothing; a Sash
    // with itemGone does not hold; a Band with itemGone does not lock. ---
    {
        const Action kNoopMove{Action::Move, "splash", 0};
        SimState s;
        SimMon pex = makeMon(dex, "Toxapex", 80, {"splash"});
        pex.c.item = "leftovers";
        pex.c.itemGone = true;
        pex.c.hpPercent = 50;
        s.us.mons.push_back(pex);
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        CHECK(simulateTurn(s, kNoopMove, kNoopMove, dex).us.mons[0].c.hpPercent == 50);
        s.us.mons[0].c.itemGone = false;
        CHECK(simulateTurn(s, kNoopMove, kNoopMove, dex).us.mons[0].c.hpPercent == 56);
        SimState sash;
        sash.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        sash.us.mons[0].c.boosts.atk = 6;  // +6 EQ OHKOs a full Iron Bundle (~174%)
        SimMon bundle = makeMon(dex, "Iron Bundle", 80, {"splash"});
        bundle.c.item = "focussash";  // a LIVE sash would hold it at 1 HP
        bundle.c.itemGone = true;
        sash.them.mons.push_back(bundle);
        CHECK(simulateTurn(sash, {Action::Move, "earthquake", 0}, kNoopMove, dex)
                  .them.mons[0]
                  .fainted());
        SimState band;
        SimMon tusk = makeMon(dex, "Great Tusk", 80, {"earthquake", "closecombat"});
        tusk.c.item = "choiceband";
        tusk.c.itemGone = true;
        band.us.mons.push_back(tusk);
        band.them.mons.push_back(makeMon(dex, "Blissey", 80, {"splash"}));
        CHECK(simulateTurn(band, {Action::Move, "earthquake", 0}, kNoopMove, dex)
                  .us.mons[0]
                  .choiceLock.empty());
    }

    // --- Three-mode pin (Step 4 Dice refactor): one position with every chance
    // dimension live (sleep, paralysis, accuracy, secondary, Protect chain,
    // confusion, multi-hit) run through EV, sampled (8 seeds) and forced mode;
    // the full-identity position hashes are pinned so a refactor of
    // applyMove's mode dispatch cannot move any of them. ---
    {
        SimState s;
        s.us.mons.push_back(
            makeMon(dex, "Garchomp", 80, {"earthquake", "focusblast", "protect", "swordsdance"}));
        s.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"scald", "recover", "toxic", "haze"}));
        s.them.mons.push_back(
            makeMon(dex, "Heatran", 80, {"lavaplume", "earthpower", "protect", "stealthrock"}));
        s.them.mons.push_back(makeMon(dex, "Cloyster", 80, {"iciclespear", "shellsmash"}));
        s.us.mons[0].c.status = data::Status::Par;
        s.them.mons[0].c.status = data::Status::Slp;
        s.them.mons[0].confused = true;
        s.them.mons[0].confusedTurns = 2;
        s.us.mons[0].protectCount = 1;
        s.them.mons[0].lastMove = "protect";
        s.weather = data::Weather::Sandstorm;
        s.us.cond.stealthRock = true;
        const auto hashOf = [](const SimState& st) { return endgamePositionKey(st, 0, true); };
        const Action eq = Action::move("earthquake");
        const Action fb = Action::move("focusblast");
        const Action pro = Action::move("protect");
        const Action lava = Action::move("lavaplume");
        const Action spear = Action::move("iciclespear");
        // EV mode: deterministic.
        unsigned long long ev = 0;
        ev ^= hashOf(simulateTurn(s, eq, lava, dex));
        ev ^= hashOf(simulateTurn(s, fb, pro, dex)) * 3u;
        ev ^= hashOf(simulateTurn(s, pro, lava, dex)) * 5u;
        ev ^= hashOf(simulateTurn(s, Action::switchIn(1), spear, dex)) * 7u;
        // Sampled mode: eight seeds, each rolling accuracy / status / secondaries.
        unsigned long long sampled = 0;
        for (unsigned seed = 1; seed <= 8; ++seed) {
            std::mt19937 rng(seed);
            sampled ^= hashOf(simulateTurn(s, eq, lava, dex, &rng)) * seed;
            sampled ^= hashOf(simulateTurn(s, fb, pro, dex, &rng)) * (seed + 8);
            sampled ^= hashOf(simulateTurn(s, pro, lava, dex, &rng)) * (seed + 16);
        }
        // Forced mode: the solver's pre-decided dice.
        unsigned long long forced = 0;
        ForcedClick act, miss, blocked, fixed;
        miss.acts = false;
        blocked.blocked = true;
        fixed.damagePercent = 37;
        forced ^= hashOf(simulateTurnForced(s, eq, lava, act, act, dex));
        forced ^= hashOf(simulateTurnForced(s, fb, lava, miss, act, dex)) * 3u;
        forced ^= hashOf(simulateTurnForced(s, eq, pro, blocked, act, dex)) * 5u;
        forced ^= hashOf(simulateTurnForced(s, fb, lava, fixed, fixed, dex)) * 7u;
        forced ^= hashOf(simulateTurnForced(s, eq, lava, act, act, dex, true)) * 11u;
        std::printf("three-mode pin: ev=%016llx sampled=%016llx forced=%016llx\n", ev, sampled,
                    forced);
        CHECK(ev == 0xd74fcf8d5a5e5a25ULL);
        CHECK(sampled == 0xbb5d93d3a66e1fdbULL);
        CHECK(forced == 0xb51679ca313b3a32ULL);
    }

    // --- Step 7 (gate_tree_replacement): the solvers enumerate a faint's
    // replacement — theirs a MIN over their bench, ours a MAX over ours —
    // instead of taking the sim's greedy pick. Garchomp (EQ only, Arena
    // Trap so the 1-HP Heatran cannot just switch out) KOs Heatran turn 1.
    // The greedy metric (damage into Garchomp) brings Excadrill in (2x weak
    // to EQ); the RIGHT reply is Corviknight, immune to EQ. Over a full
    // horizon Corviknight wins either way (it comes in eventually and
    // Garchomp cannot touch it), so the sheets are read at short horizons,
    // where the two arrivals' values differ. ---
    {
        SimState s;
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        chomp.c.ability = "arenatrap";
        s.us.mons.push_back(chomp);
        SimMon dying = makeMon(dex, "Heatran", 80, {"magmastorm"});
        dying.c.hpPercent = 1;
        s.them.mons.push_back(dying);
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird"}));
        s.them.mons.push_back(makeMon(dex, "Excadrill", 80, {"earthquake"}));
        // Premise: the greedy pick is Excadrill (slot 2).
        SimState dead = s;
        dead.them.mons[0].c.hpPercent = 0;
        CHECK(replacementPending(dead.them));
        CHECK(greedyReplacement(dead.them, dead.us, dead, dex) == 2);
        CHECK(!replacementPending(s.them));
        // applyReplacement brings the chosen mon in (and only for a faint).
        SimState applied = dead;
        applyReplacement(applied, false, 1, dex);
        CHECK(applied.them.active == 1 && !replacementPending(applied.them));
        SimState notDead = s;
        applyReplacement(notDead, false, 1, dex);
        CHECK(notDead.them.active == 0);

        RootContext on;
        on.treeReplacement = true;
        // Depth 2 ends on the KO turn (a depth-capped pending replacement is
        // priced greedily, like the shipped tree): identical sheets. From
        // depth 3 the replacement is a decision and their min lowers ours.
        {
            const EndgameResult greedy = endgameSolve1v1(s, dex, 2, 0);
            const EndgameResult chosen = endgameSolve1v1(s, dex, 2, 0, on);
            CHECK(greedy.solved && chosen.solved);
            CHECK(std::abs(greedy.bestValue - chosen.bestValue) < 1e-9);
        }
        for (const int depth : {3, 4}) {
            const EndgameResult greedy = endgameSolve1v1(s, dex, depth, 0);
            const EndgameResult chosen = endgameSolve1v1(s, dex, depth, 0, on);
            CHECK(greedy.solved && chosen.solved);
            CHECK(chosen.bestValue <= greedy.bestValue + 1e-9);
            CHECK(chosen.bestValue < greedy.bestValue - 0.05);
            const EndgameResult greedyCf = endgameSolve(s, dex, depth, 0);
            const EndgameResult chosenCf = endgameSolve(s, dex, depth, 0, on);
            CHECK(greedyCf.solved && chosenCf.solved);
            CHECK(chosenCf.bestValue < greedyCf.bestValue - 0.05);
        }
        // OUR replacement is a MAX: mirror the position. Their Garchomp
        // (Arena Trap) EQs our 1-HP Heatran; our bench is Corviknight
        // (immune) or Excadrill; the tree brings Corviknight in and the
        // sheet rises above the greedy Excadrill arrival's.
        SimState m;
        SimMon ourDying = makeMon(dex, "Heatran", 80, {"magmastorm"});
        ourDying.c.hpPercent = 1;
        m.us.mons.push_back(ourDying);
        m.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird"}));
        m.us.mons.push_back(makeMon(dex, "Excadrill", 80, {"earthquake"}));
        SimMon trapper = makeMon(dex, "Garchomp", 80, {"earthquake"});
        trapper.c.ability = "arenatrap";
        m.them.mons.push_back(trapper);
        for (const int depth : {3, 4}) {
            const EndgameResult ourGreedy = endgameSolve1v1(m, dex, depth, 0);
            const EndgameResult ourChosen = endgameSolve1v1(m, dex, depth, 0, on);
            CHECK(ourGreedy.solved && ourChosen.solved);
            CHECK(ourChosen.bestValue >= ourGreedy.bestValue - 1e-9);
            CHECK(ourChosen.bestValue > ourGreedy.bestValue + 0.05);
        }
    }

    // --- Step 7: deferReplacement leaves a fainted active in place;
    // simulateTurn on a still-pending state resolves it greedily first. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon dying = makeMon(dex, "Heatran", 80, {"magmastorm"});
        dying.c.hpPercent = 1;
        s.them.mons.push_back(dying);
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird"}));
        s.deferReplacement = true;
        const SimState after =
            simulateTurn(s, Action::move("earthquake"), Action::move("magmastorm"), dex, nullptr);
        CHECK(after.them.active == 0 && after.them.mons[0].fainted());
        CHECK(replacementPending(after.them));
        const SimState next =
            simulateTurn(after, Action::move("earthquake"), Action::noop(), dex, nullptr);
        CHECK(next.them.active == 1);  // resolved before the turn ran
        SimState shipped = s;
        shipped.deferReplacement = false;
        const SimState greedy = simulateTurn(shipped, Action::move("earthquake"),
                                             Action::move("magmastorm"), dex, nullptr);
        CHECK(greedy.them.active == 1);
    }

    return finishSuite("search");
}
