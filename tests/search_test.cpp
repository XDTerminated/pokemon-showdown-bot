// Sanity checks for the maximin turn-simulator search.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

#include "bot/search.h"
#include "data/dex.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

using namespace bot::search;

static SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                      std::vector<std::string> moves) {
    SimMon m;
    const data::Species* s = dex.species(species);
    m.c.level = level;
    if (s) {
        m.c.types = s->types;
        m.c.stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
    }
    m.moves = std::move(moves);
    return m;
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
        const SimState after = simulateTurn(s, {Action::Move, "earthquake", 0},
                                            {Action::Move, "magmastorm", 0}, dex);
        CHECK(after.them.mons[0].fainted());   // Heatran died to 4x EQ
        CHECK(after.them.active == 1);         // Toxapex replaced it
        CHECK(after.us.mons[0].c.hpPercent == 100);  // Garchomp outspeeds: no Magma Storm
    }

    // --- Regression: never click a status move that provably does nothing. ---
    // (Glare on an already-paralyzed target was live-observed pre-fix: maximin
    // flattening + a wide randomization band sampled the no-op.)
    {
        SimState s;
        SimMon serperior = makeMon(dex, "Serperior", 80, {"glare", "leafstorm", "substitute"});
        s.us.mons.push_back(serperior);
        SimMon target = makeMon(dex, "Azumarill", 80, {"playrough", "aquajet"});
        target.c.status = "par";  // already paralyzed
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

        const Action noop{Action::Move, "", 0, false};
        SimState after = simulateTurn(s, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(after.us.mons[1].c.status == "tox");  // 2 layers = badly poisoned

        s.us.cond.toxicSpikes = 1;
        after = simulateTurn(s, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(after.us.mons[1].c.status == "psn");  // 1 layer = regular poison

        s.us.cond.toxicSpikes = 2;
        after = simulateTurn(s, {Action::Switch, "", 2, false}, noop, dex);
        CHECK(after.us.mons[2].c.status.empty());   // Steel-type unaffected
        CHECK(after.us.cond.toxicSpikes == 2);

        after = simulateTurn(s, {Action::Switch, "", 3, false}, noop, dex);
        CHECK(after.us.mons[3].c.status.empty());
        CHECK(after.us.cond.toxicSpikes == 0);      // absorbed by grounded Poison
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
        s.them.mons[0].bodyPressThreat = true;
        const double withFlag = evaluate(s, dex);
        CHECK(withFlag <= noFlag - 100);  // +4 Body Press: census near its 130 cap
    }

    // --- Sweep census: continuous (fires at ZERO boosts on an unboosted
    // team-wide OHKO threat — the old offStages gate priced it at nothing),
    // boost-scaled from 30% up to full, capped at 130, +1 Spe counts as
    // boosted (the old /2 rounded it to zero), and the opponent's healthiest
    // BENCH mon is priced at 40% weight (9 losses had eval > +100 with the
    // sweeper still benched). The "harmless" twin (same state, threat's moves
    // cleared) isolates the census from every other eval term. ---
    {
        SimState s;  // three OHKO victims of an unboosted Garchomp
        for (int i = 0; i < 3; ++i) {
            s.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
        }
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimState harmless = s;
        harmless.them.mons[0].moves.clear();
        const double pen = evaluate(harmless, dex) - evaluate(s, dex);
        CHECK(pen >= 60);   // fires unboosted: 3 OHKO stakes at the 0.30 floor
        CHECK(pen <= 130);  // never past the cap

        // +2 Atk: same victims, scaled up to the cap.
        SimState boosted = s;
        boosted.them.mons[0].c.boosts.atk = 2;
        SimState boostedHarmless = boosted;
        boostedHarmless.them.mons[0].moves.clear();
        const double penBoosted =
            evaluate(boostedHarmless, dex) - evaluate(boosted, dex);
        CHECK(penBoosted > pen);
        CHECK(penBoosted <= 130);

        // +1 Spe alone counts as at least one stage (integer-division regression).
        SimState fast = s;
        fast.them.mons[0].c.boosts.spe = 1;
        SimState fastHarmless = fast;
        fastHarmless.them.mons[0].moves.clear();
        const double penFast = evaluate(fastHarmless, dex) - evaluate(fast, dex);
        CHECK(penFast >= pen * 1.4);

        // Benched sweeper behind a passive active: 40% of its census applies.
        SimState benched;
        for (int i = 0; i < 3; ++i) {
            benched.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));
        }
        benched.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        benched.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimState benchedHarmless = benched;
        benchedHarmless.them.mons[1].moves.clear();
        const double penBench =
            evaluate(benchedHarmless, dex) - evaluate(benched, dex);
        CHECK(penBench >= 25);  // 0.4 * the unboosted census
        CHECK(penBench <= 60);
    }

    // --- Free-setup penalty is post-boost only: -60 once the opponent's
    // active has boosted AND our best expected hit is under 25% of its
    // current HP; no anticipatory fee at zero boosts (that version fired on
    // every passive matchup and was reverted). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Pikachu", 80, {"thunderbolt"}));  // can't scratch
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"swordsdance", "earthquake"}));

        // Zero boosts: carrying Swords Dance changes nothing by itself.
        SimState noSd = s;
        noSd.them.mons[0].moves = {"earthquake"};
        CHECK(std::abs(evaluate(s, dex) - evaluate(noSd, dex)) < 10);

        // Post-boost: the eval drop for us (vs the same boost with an active
        // that CAN scratch them) must include the -60 fee.
        SimState boosted = s;
        boosted.them.mons[0].c.boosts.atk = 1;
        const double helplessDelta = evaluate(s, dex) - evaluate(boosted, dex);
        SimState armed = s;
        armed.us.mons[0] = makeMon(dex, "Greninja", 80, {"icebeam"});  // 4x: > 25%
        SimState armedBoosted = armed;
        armedBoosted.them.mons[0].c.boosts.atk = 1;
        const double armedDelta = evaluate(armed, dex) - evaluate(armedBoosted, dex);
        CHECK(helplessDelta - armedDelta >= 50);  // the fee fired only when helpless
    }

    // --- Toxic ramp: 6.25% x turns served (turn 3 = 18.75%), reset by
    // switching out so the sim can discover switching as a cure. ---
    {
        SimState s;
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        chomp.c.status = "tox";
        s.us.mons.push_back(chomp);
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"haze"}));
        const Action noop{Action::Move, "", 0, false};
        const SimState t1 = simulateTurn(s, noop, noop, dex);
        CHECK(t1.us.mons[0].c.hpPercent == 94);  // 6.25 -> 6
        const SimState t2 = simulateTurn(t1, noop, noop, dex);
        CHECK(t2.us.mons[0].c.hpPercent == 82);  // 12.5 -> 12
        const SimState t3 = simulateTurn(t2, noop, noop, dex);
        CHECK(t3.us.mons[0].c.hpPercent == 64);  // turn 3 tick 18.75 -> 18
        const SimState t4 = simulateTurn(t3, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(t4.us.mons[0].toxCounter == 0);    // switch-out resets the ramp
        const SimState t5 = simulateTurn(t4, {Action::Switch, "", 0, false}, noop, dex);
        CHECK(t5.us.mons[0].c.hpPercent == 58);  // fresh 6% tick, not 25%
    }

    // --- Leech Seed drains 12% AND credits the other side's active. ---
    {
        SimState s;
        SimMon seeded = makeMon(dex, "Blissey", 80, {"seismictoss"});
        seeded.leechSeed = true;
        s.us.mons.push_back(seeded);
        SimMon seeder = makeMon(dex, "Toxapex", 80, {"haze"});
        seeder.c.hpPercent = 50;
        s.them.mons.push_back(seeder);
        const Action noop{Action::Move, "", 0, false};
        const SimState after = simulateTurn(s, noop, noop, dex);
        CHECK(after.us.mons[0].c.hpPercent == 88);
        CHECK(after.them.mons[0].c.hpPercent == 62);  // seed drain credited
    }

    // --- Heal veto under a lethal ramp: Recover-class healing that can't
    // outpace tox ramp + Leech Seed + expected damage is a death loop. ---
    {
        SimState s;
        SimMon walled = makeMon(dex, "Blissey", 80, {"softboiled", "seismictoss"});
        walled.c.hpPercent = 60;
        walled.c.status = "tox";
        walled.toxCounter = 5;   // next tick 37.5%
        walled.leechSeed = true; // +12%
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
        CHECK(hasHeal(s));   // gain 40 > 6.25 tick: healing works again
    }

    // --- Substitute absorbs up to 25% before real HP; status moves fail
    // against it. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon pex = makeMon(dex, "Toxapex", 80, {"haze"});
        pex.substitute = true;
        s.them.mons.push_back(pex);
        const Action noop{Action::Move, "", 0, false};
        const Action eq{Action::Move, "earthquake", 0, false};
        const SimState withSub = simulateTurn(s, eq, noop, dex);
        s.them.mons[0].substitute = false;
        const SimState noSub = simulateTurn(s, eq, noop, dex);
        CHECK(!withSub.them.mons[0].substitute);  // the big hit broke the sub
        CHECK(withSub.them.mons[0].c.hpPercent == noSub.them.mons[0].c.hpPercent + 25);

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
        CHECK(afterWisp.them.mons[0].c.status.empty());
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
        const SimState after = simulateTurn(s, {Action::Move, "earthquake", 0, false},
                                            {Action::Move, "", 0, false}, dex);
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
        const Action noop{Action::Move, "", 0, false};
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
        const Action noop{Action::Move, "", 0, false};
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
        CHECK(hasSpore(s));   // plain target: Spore is fine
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
        CHECK(hasEncore(filtered(s)));   // damaging last move: Encore is fine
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
        const auto filtered = [&](const SimState& state) {
            std::vector<Action> actions = legalActionsFor(state.us, false, dex);
            filterUselessMoves(actions, state, true, dex);
            return actions;
        };
        CHECK(!hasRest(filtered(s)));  // healthy setup carrier: sleep = free turns
        s.them.mons[0].c.hpPercent = 40;
        CHECK(hasRest(filtered(s)));   // opponent below half: Rest is usable again
        s.them.mons[0].c.hpPercent = 100;
        s.them.mons[0].moves = {"hornleech"};
        CHECK(hasRest(filtered(s)));   // no setup move anywhere: fine
        s.them.mons[0].setupThreat = true;  // union has setup even if this set doesn't
        CHECK(!hasRest(filtered(s)));
    }

    // --- Regression: confused attackers pay the expected self-hit in the sim
    // (Outrage at +4 while confused killed our own sweeper from full). ---
    {
        SimState s;
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        chomp.confused = true;
        s.us.mons.push_back(chomp);
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"roost"}));  // EQ-immune
        const SimState after = simulateTurn(s, {Action::Move, "earthquake", 0, false},
                                            {Action::Move, "", 0, false}, dex);
        CHECK(after.us.mons[0].c.hpPercent < 100);  // expected confusion chip landed
    }

    // --- Depth-3 search completes in sane time. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "outrage", "swordsdance", "stoneedge"}));
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird", "roost", "defog", "bodypress"}));
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled", "seismictoss", "thunderwave", "stealthrock"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower", "flashcannon", "stealthrock"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf", "toxic", "recover", "haze"}));
        s.them.hiddenCount = 4;
        const auto start = std::chrono::steady_clock::now();
        bestAction(s, dex, 3);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
        std::printf("depth-3 search took %lld ms\n", static_cast<long long>(ms));
        CHECK(ms < 8000);
    }

    if (failures == 0) {
        std::printf("OK: all search checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
