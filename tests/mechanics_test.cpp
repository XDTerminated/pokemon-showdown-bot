// One small scenario per rare mechanic in the turn simulator and the calc, each
// checked against what the real server does.
#include <cmath>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "battle/opponent_model.h"
#include "bot/search/endgame.h"
#include "bot/search/search.h"
#include "check.h"
#include "data/dex.h"
#include "fixtures.h"

using namespace bot::search;

namespace {

SimMon mon(const data::Dex& dex, const std::string& species, std::vector<std::string> moves,
           const char* ability = "", const char* item = "") {
    SimMon m = fixtures::makeSimMon(dex, species, 80, std::move(moves));
    m.c.ability = ability;
    m.c.item = item;
    return m;
}

SimState duel(SimMon us, SimMon them) {
    SimState s;
    s.us.mons.push_back(std::move(us));
    s.them.mons.push_back(std::move(them));
    return s;
}

SimState play(const SimState& s, const data::Dex& dex, const Action& ours,
              const Action& theirs = Action::noop(), std::mt19937* rng = nullptr) {
    return simulateTurn(s, ours, theirs, dex, rng);
}

SimMon& us(SimState& s) { return s.us.mons[s.us.active]; }
SimMon& them(SimState& s) { return s.them.mons[s.them.active]; }

}  // namespace

int main(int argc, char** argv) {
    std::optional<data::Dex> dexOpt = loadDexOrFail(argc, argv);
    if (!dexOpt) return 1;
    const data::Dex& dex = *dexOpt;
    const Action none = Action::noop();

    // --- Critical hits: the odds by stage, and that sampled turns roll them. ---
    {
        SimMon a = mon(dex, "Garchomp", {"dragonclaw", "stoneedge"});
        SimMon d = mon(dex, "Blissey", {"seismictoss"});
        const auto crit = [&](const char* move) {
            return battle::calc::critChance(a.c, d.c, *dex.move(move));
        };
        CHECK(std::abs(crit("dragonclaw") - 1.0 / 24) < 1e-9);
        CHECK(std::abs(crit("stoneedge") - 1.0 / 8) < 1e-9);
        a.c.item = "scopelens";
        CHECK(std::abs(crit("dragonclaw") - 1.0 / 8) < 1e-9);
        CHECK(std::abs(crit("stoneedge") - 1.0 / 2) < 1e-9);
        d.c.ability = "shellarmor";
        CHECK(crit("stoneedge") == 0.0);

        battle::calc::DamageContext ctx;
        d.c.ability = "";
        a.c.item = "";
        const auto& claw = *dex.move("dragonclaw");
        const auto plain = battle::calc::estimateDamage(a.c, d.c, claw, dex, ctx);
        ctx.crit = true;
        const auto big = battle::calc::estimateDamage(a.c, d.c, claw, dex, ctx);
        CHECK(std::abs(big.maxDamage / static_cast<double>(plain.maxDamage) - 1.5) < 0.03);

        const SimState s = duel(a, d);
        std::mt19937 rng(5);
        int over = 0;
        const int kTurns = 2400;
        for (int i = 0; i < kTurns; ++i) {
            SimState r = play(s, dex, Action::move("dragonclaw"), none, &rng);
            over += 100 - them(r).c.hpPercent > plain.maxPercent + 1;
        }
        CHECK(over > kTurns / 24 / 2 && over < kTurns / 24 * 2);
    }

    // --- Future Sight: aimed at the slot, so it hits whoever stands there. ---
    {
        SimState s = duel(mon(dex, "Slowking", {"futuresight", "scald"}),
                          mon(dex, "Toxapex", {"recover"}));
        s.them.mons.push_back(mon(dex, "Blissey", {"seismictoss"}));
        s.them.mons.push_back(mon(dex, "Umbreon", {"moonlight"}));
        const SimState t1 = play(s, dex, Action::move("futuresight"));
        const SimState t2 = play(t1, dex, none);
        CHECK(t2.them.mons[0].c.hpPercent == 100);
        SimState stay = play(t2, dex, none);
        CHECK(stay.them.mons[0].c.hpPercent < 100);
        SimState swap = play(t2, dex, none, Action::switchIn(1));
        CHECK(swap.them.mons[0].c.hpPercent == 100 && swap.them.mons[1].c.hpPercent < 100);
        SimState dark = play(t2, dex, none, Action::switchIn(2));
        CHECK(dark.them.mons[2].c.hpPercent == 100);  // Dark is immune
        // A leaf that still has it in the air is worth more to the user.
        SimState cleared = t2;
        cleared.us.futureSightPending = 0;
        CHECK(evaluate(t2, dex) > evaluate(cleared, dex));
    }

    // --- Flash Fire: the absorbed hit powers the holder's own Fire moves. ---
    {
        SimState s = duel(mon(dex, "Garchomp", {"flamethrower", "dragonclaw"}),
                          mon(dex, "Heatran", {"magmastorm"}, "flashfire"));
        SimState r = play(s, dex, Action::move("flamethrower"));
        CHECK(them(r).c.hpPercent == 100 && them(r).c.flashFire);
        const auto& fire = *dex.move("flamethrower");
        const auto plain = battle::calc::estimateDamage(them(s).c, us(s).c, fire, dex);
        const auto lit = battle::calc::estimateDamage(them(r).c, us(s).c, fire, dex);
        CHECK(std::abs(lit.maxDamage / static_cast<double>(plain.maxDamage) - 1.5) < 0.05);
    }

    // --- Destiny Bond: whoever KOs the bonded mon goes down with it. ---
    {
        SimState s = duel(mon(dex, "Gengar", {"destinybond"}),
                          mon(dex, "Garchomp", {"earthquake", "crunch"}));
        us(s).c.hpPercent = 10;
        us(s).c.stats.spe = 900;
        s.us.mons.push_back(mon(dex, "Blissey", {"seismictoss"}));
        s.them.mons.push_back(mon(dex, "Toxapex", {"recover"}));
        SimState r = play(s, dex, Action::move("destinybond"), Action::move("crunch"));
        CHECK(r.us.mons[0].fainted() && r.them.mons[0].fainted());
        // Used twice in a row it fails.
        us(s).lastMove = "destinybond";
        us(s).destinyBond = true;
        r = play(s, dex, Action::move("destinybond"), Action::move("crunch"));
        CHECK(r.us.mons[0].fainted() && !r.them.mons[0].fainted());
    }

    // --- Glaive Rush: double damage taken and no misses until it moves. ---
    {
        SimState s = duel(mon(dex, "Baxcalibur", {"glaiverush", "icebeam"}),
                          mon(dex, "Blissey", {"stoneedge"}));
        SimState r = play(s, dex, Action::move("glaiverush"));
        CHECK(us(r).c.glaiveRush);
        const auto& edge = *dex.move("stoneedge");
        const auto before = battle::calc::estimateDamage(them(s).c, us(s).c, edge, dex);
        const auto after = battle::calc::estimateDamage(them(s).c, us(r).c, edge, dex);
        CHECK(std::abs(after.maxDamage / static_cast<double>(before.maxDamage) - 2.0) < 0.05);
        const auto acc = [&](const SimMon& target) {
            return battle::calc::moveAccuracy(edge, data::Weather::None, them(s).c, target.c);
        };
        CHECK(acc(us(s)) < 1.0 && acc(us(r)) == 1.0);
        CHECK(!us(r = play(r, dex, Action::move("icebeam"))).c.glaiveRush);
    }

    // --- Contact and on-hit abilities. ---
    {
        const auto hit = [&](const char* ability, const char* move) {
            return play(duel(mon(dex, "Garchomp", {move}), mon(dex, "Blissey", {"recover"}, ability)),
                        dex, Action::move(move));
        };
        SimState r = hit("gooey", "dragonclaw");
        CHECK(us(r).c.boosts.spe == -1);
        r = hit("gooey", "earthquake");
        CHECK(us(r).c.boosts.spe == 0);
        r = hit("toxicdebris", "earthquake");
        CHECK(r.us.cond.toxicSpikes == 1);
        r = hit("electromorphosis", "dragonclaw");
        CHECK(them(r).c.charged);
        r = hit("seedsower", "dragonclaw");
        CHECK(r.terrain == data::Terrain::Grassy);
        // Cursed Body: 30% to disable the move that hit.
        const SimState s = duel(mon(dex, "Garchomp", {"dragonclaw", "earthquake"}),
                                mon(dex, "Blissey", {"recover"}, "cursedbody"));
        std::mt19937 rng(11);
        int disabled = 0;
        for (int i = 0; i < 1000; ++i) {
            SimState t = play(s, dex, Action::move("dragonclaw"), none, &rng);
            disabled += us(t).disabledMove == "dragonclaw";
        }
        CHECK(disabled > 230 && disabled < 370);
    }

    // --- Aftermath: 1/4 back when a contact move KOs. ---
    {
        SimState s = duel(mon(dex, "Garchomp", {"dragonclaw", "earthquake"}),
                          mon(dex, "Electrode", {"thunderbolt"}, "aftermath"));
        them(s).c.hpPercent = 5;
        SimState r = play(s, dex, Action::move("dragonclaw"));
        CHECK(us(r).c.hpPercent == 75);
        r = play(s, dex, Action::move("earthquake"));
        CHECK(us(r).c.hpPercent == 100);
    }

    // --- Synchronize passes the status back; Psychic Terrain stops Prankster. ---
    {
        SimState s = duel(mon(dex, "Whimsicott", {"thunderwave"}, "prankster"),
                          mon(dex, "Umbreon", {"moonlight"}, "synchronize"));
        them(s).c.types = {data::Type::Psychic};
        SimState r = play(s, dex, Action::move("thunderwave"));
        CHECK(them(r).c.status == data::Status::Par && us(r).c.status == data::Status::Par);
        // Two of them: one bounce, not an endless one.
        us(s).c.ability = "synchronize";
        r = play(s, dex, Action::move("thunderwave"));
        CHECK(them(r).c.status == data::Status::Par && us(r).c.status == data::Status::Par);
        us(s).c.ability = "prankster";
        s.terrain = data::Terrain::Psychic;
        r = play(s, dex, Action::move("thunderwave"));
        CHECK(them(r).c.status == data::Status::None);
    }

    // --- Dancer repeats the foe's dance. ---
    {
        SimState s = duel(mon(dex, "Garchomp", {"swordsdance"}),
                          mon(dex, "Oricorio", {"roost"}, "dancer"));
        SimState r = play(s, dex, Action::move("swordsdance"));
        CHECK(us(r).c.boosts.atk == 2 && them(r).c.boosts.atk == 2);
    }

    // --- Bad Dreams chips a sleeper; Unseen Fist goes through Protect. ---
    {
        SimState s = duel(mon(dex, "Darkrai", {"nastyplot"}, "baddreams"),
                          mon(dex, "Blissey", {"protect"}));
        them(s).c.status = data::Status::Slp;
        them(s).sleepTurns = 3;
        SimState r = play(s, dex, Action::move("nastyplot"));
        CHECK(them(r).c.hpPercent < 100);

        SimState p = duel(mon(dex, "Urshifu", {"wickedblow"}, "unseenfist"),
                          mon(dex, "Blissey", {"protect"}));
        r = play(p, dex, Action::move("wickedblow"), Action::move("protect"));
        CHECK(them(r).c.hpPercent < 100);
        us(p).c.ability = "";
        r = play(p, dex, Action::move("wickedblow"), Action::move("protect"));
        CHECK(them(r).c.hpPercent == 100);
    }

    // --- Formes: Palafin comes back a Hero, Terapagos turns Stellar. ---
    {
        SimState s = duel(mon(dex, "Palafin", {"jetpunch"}, "zerotohero"),
                          mon(dex, "Blissey", {"recover"}));
        s.us.mons.push_back(mon(dex, "Toxapex", {"recover"}));
        const int atk = us(s).c.stats.atk;
        const SimState r = play(s, dex, Action::switchIn(1));
        CHECK(r.us.mons[0].c.species == "Palafin-Hero");
        CHECK(r.us.mons[0].c.stats.atk > atk);

        SimState t = duel(mon(dex, "Terapagos-Terastal", {"terastarstorm"}, "terashell"),
                          mon(dex, "Blissey", {"recover"}));
        us(t).pendingTeraType = data::Type::Stellar;
        t.us.teraAvailable = true;
        t.weather = data::Weather::RainDance;
        SimState after = play(t, dex, Action::move("terastarstorm", true));
        CHECK(us(after).c.species == "Terapagos-Stellar");
        CHECK(after.weather == data::Weather::None);
    }

    // --- Aura Wheel follows Morpeko's forme. ---
    {
        const SimMon ghost = mon(dex, "Gengar", {"shadowball"});
        SimMon m = mon(dex, "Morpeko", {"aurawheel"}, "hungerswitch");
        const SimMon ground = mon(dex, "Garchomp", {"earthquake"});
        const auto& wheel = *dex.move("aurawheel");
        CHECK(battle::calc::estimateDamage(m.c, ground.c, wheel, dex).maxDamage == 0);
        m.c.species = "Morpeko-Hangry";
        CHECK(battle::calc::estimateDamage(m.c, ground.c, wheel, dex).maxDamage > 0);
        CHECK(battle::calc::estimateDamage(m.c, ghost.c, wheel, dex).effectivenessSteps == 1);
    }

    // --- Substitute: a multi-hit move goes on into the mon behind it. ---
    {
        SimState s = duel(mon(dex, "Iron Crown", {"tachyoncutter"}),
                          mon(dex, "Enamorus", {"moonblast"}));
        them(s).substitute = true;
        them(s).subHpLeft = 5;
        SimState r = play(s, dex, Action::move("tachyoncutter"));
        CHECK(!them(r).substitute && them(r).c.hpPercent < 100);
        // Pain Split and Yawn fail against one.
        SimState p = duel(mon(dex, "Dusknoir", {"painsplit", "yawn"}),
                          mon(dex, "Blissey", {"recover"}));
        us(p).c.hpPercent = 20;
        them(p).substitute = true;
        them(p).subHpLeft = 25;
        r = play(p, dex, Action::move("painsplit"));
        CHECK(us(r).c.hpPercent == 20);
        r = play(p, dex, Action::move("yawn"));
        CHECK(them(r).yawnTurns == 0);
    }

    // --- Parting Shot stays in when it lowers nothing. ---
    {
        SimState s = duel(mon(dex, "Incineroar", {"partingshot"}),
                          mon(dex, "Metagross", {"meteormash"}, "clearbody"));
        s.us.mons.push_back(mon(dex, "Toxapex", {"recover"}));
        CHECK(play(s, dex, Action::move("partingshot")).us.active == 0);
        them(s).c.ability = "";
        CHECK(play(s, dex, Action::move("partingshot")).us.active == 1);
        them(s).c.item = "whiteherb";  // lowered, then restored: still a switch
        CHECK(play(s, dex, Action::move("partingshot")).us.active == 1);
    }

    // --- An intact Ice Face still counts as a hit. ---
    {
        SimState s = duel(mon(dex, "Garchomp", {"knockoff", "uturn"}),
                          mon(dex, "Eiscue", {"bellydrum"}, "iceface", "sitrusberry"));
        s.us.mons.push_back(mon(dex, "Toxapex", {"recover"}));
        SimState r = play(s, dex, Action::move("knockoff"));
        CHECK(them(r).c.hpPercent == 100 && them(r).c.disguiseBusted && them(r).c.itemGone);
        CHECK(play(s, dex, Action::move("uturn")).us.active == 1);
        us(s).c.boosts.atk = -2;
        us(s).moves.push_back("bellydrum");
        r = play(s, dex, Action::move("bellydrum"));
        CHECK(us(r).c.boosts.atk == 6);  // from any stage
    }

    // --- Defiant answers every lowered stat; Liquid Ooze turns a drain round. ---
    {
        SimState s = duel(mon(dex, "Incineroar", {"partingshot"}),
                          mon(dex, "Gholdengo", {"recover"}, "competitive"));
        SimState r = play(s, dex, Action::move("partingshot"));
        CHECK(them(r).c.boosts.spa == 3);  // -1, then +2 for each of two drops
        SimState o = duel(mon(dex, "Sinistcha", {"gigadrain"}),
                          mon(dex, "Tentacruel", {"recover"}, "liquidooze"));
        r = play(o, dex, Action::move("gigadrain"));
        CHECK(us(r).c.hpPercent < 100);
    }

    // --- Grassy Terrain heals on its last turn, then ends; sand just ends. ---
    {
        SimState s = duel(mon(dex, "Garchomp", {"swordsdance"}), mon(dex, "Blissey", {"recover"}));
        us(s).c.hpPercent = 50;
        s.terrain = data::Terrain::Grassy;
        s.terrainTurns = 1;
        SimState r = play(s, dex, Action::move("swordsdance"));
        CHECK(us(r).c.hpPercent == 56 && r.terrain == data::Terrain::None);
        SimState w = duel(mon(dex, "Garchomp", {"swordsdance"}), mon(dex, "Blissey", {"recover"}));
        w.weather = data::Weather::Sandstorm;
        w.weatherTurns = 1;
        r = play(w, dex, Action::move("swordsdance"));
        CHECK(them(r).c.hpPercent == 100 && r.weather == data::Weather::None);
    }

    // --- Protosynthesis fixes its stat, stages counted, when it activates. ---
    {
        SimState s = duel(mon(dex, "Blissey", {"recover"}), mon(dex, "Toxapex", {"recover"}));
        s.us.mons.push_back(mon(dex, "Flutter Mane", {"moonblast", "calmmind"}, "protosynthesis",
                                "boosterenergy"));
        s.us.mons[1].c.stats.spe = s.us.mons[1].c.stats.spa + 5;
        const SimState fresh = play(s, dex, Action::switchIn(1));
        CHECK(fresh.us.mons[1].c.paradoxStat == 5);
        s.us.cond.stickyWeb = true;  // slowed before the Booster Energy fires
        const SimState webbed = play(s, dex, Action::switchIn(1));
        CHECK(webbed.us.mons[1].c.paradoxStat == 3);
        // Later stages do not move it; leaving the field clears it.
        const SimState later = play(fresh, dex, Action::move("calmmind"));
        CHECK(later.us.mons[1].c.paradoxStat == 5);
        CHECK(play(fresh, dex, Action::switchIn(0)).us.mons[1].c.paradoxStat == 0);
    }

    // --- The useless-move filter keeps what the simulator resolves. ---
    {
        RootContext ctx;
        ctx.trustSearch = true;
        const auto kept = [&](const SimState& s, const char* id, bool tera = false) {
            std::vector<Action> v = legalActionsFor(s.us, true, dex);
            filterUselessMoves(v, s, true, dex, ctx);
            for (const Action& a : v) {
                if (a.kind == Action::Move && a.moveId == id && a.tera == tera) return true;
            }
            return false;
        };
        // Tera Blast into a Ghost: nothing as Normal, a hit once terastallized.
        SimState s = duel(mon(dex, "Dragonite", {"terablast", "dragondance"}),
                          mon(dex, "Mismagius", {"shadowball"}, "levitate"));
        s.us.mons[0].pendingTeraType = data::Type::Flying;
        s.us.teraAvailable = true;
        CHECK(!kept(s, "terablast") && kept(s, "terablast", true));
        // Moves the calc prices at zero but the turn does not.
        s = duel(mon(dex, "Magnezone", {"mirrorcoat", "endeavor", "beatup", "splash"}),
                 mon(dex, "Milotic", {"surf"}));
        us(s).c.hpPercent = 30;
        CHECK(kept(s, "mirrorcoat") && kept(s, "endeavor") && kept(s, "beatup"));
        us(s).c.hpPercent = 100;
        them(s).c.hpPercent = 20;
        CHECK(!kept(s, "endeavor"));
        s = duel(mon(dex, "Magnezone", {"mirrorcoat", "splash"}),
                 mon(dex, "Kingambit", {"suckerpunch"}));
        CHECK(!kept(s, "mirrorcoat"));  // Psychic into Dark
        // A physical hit breaks the Ice Face, a second one lands.
        s = duel(mon(dex, "Garchomp", {"earthquake", "swordsdance"}),
                 mon(dex, "Eiscue", {"iciclecrash"}, "iceface"));
        CHECK(kept(s, "earthquake"));
        // Recover at full HP: a waste going first, not going second.
        s = duel(mon(dex, "Clodsire", {"recover", "earthquake"}),
                 mon(dex, "Garchomp", {"earthquake"}));
        us(s).c.stats.spe = 10;
        them(s).c.stats.spe = 300;
        CHECK(kept(s, "recover"));
        us(s).c.stats.spe = 400;
        CHECK(!kept(s, "recover"));
        // Healing Wish needs somebody to receive it.
        s = duel(mon(dex, "Jirachi", {"healingwish", "ironhead"}), mon(dex, "Milotic", {"surf"}));
        CHECK(!kept(s, "healingwish"));
        s.us.mons.push_back(mon(dex, "Garchomp", {"earthquake"}));
        CHECK(kept(s, "healingwish"));
    }

    // --- Recharge: one lost turn, no switching out of it, then free again. ---
    {
        SimState s = duel(mon(dex, "Slaking", {"gigaimpact", "earthquake"}),
                          mon(dex, "Milotic", {"recover"}));
        s.us.mons.push_back(mon(dex, "Garchomp", {"earthquake"}));
        us(s).mustRecharge = true;
        const auto v = legalActionsFor(s.us, true, dex);
        CHECK(v.size() == 1 && v[0].moveId.empty());
        SimState r = play(s, dex, none);
        CHECK(!us(r).mustRecharge && legalActionsFor(r.us, true, dex).size() == 3);
    }

    // --- Held in place: Spirit Shackle until its user leaves, No Retreat for
    // good, neither with the chip of a Whirlpool. ---
    {
        SimState s = duel(mon(dex, "Decidueye", {"spiritshackle"}),
                          mon(dex, "Garchomp", {"splash"}));
        s.us.mons.push_back(mon(dex, "Blissey", {"softboiled"}));
        s.them.mons.push_back(mon(dex, "Milotic", {"splash"}));
        SimState r = play(s, dex, Action::move("spiritshackle"));
        CHECK(legalActionsFor(r.them, true, dex).size() == 1);
        const int hp = them(r).c.hpPercent;
        r = play(r, dex, none);
        CHECK(them(r).c.hpPercent == hp && legalActionsFor(r.them, true, dex).size() == 1);
        r = play(r, dex, Action::switchIn(1));
        CHECK(legalActionsFor(r.them, true, dex).size() == 2);

        s = duel(mon(dex, "Falinks", {"noretreat"}), mon(dex, "Garchomp", {"splash"}));
        s.us.mons.push_back(mon(dex, "Blissey", {"softboiled"}));
        s.them.mons.push_back(mon(dex, "Milotic", {"splash"}));
        r = play(s, dex, Action::move("noretreat"));
        CHECK(us(r).c.boosts.spe == 1 && legalActionsFor(r.us, true, dex).size() == 1);
        r = play(r, dex, none, Action::switchIn(1));
        CHECK(legalActionsFor(r.us, true, dex).size() == 1);
    }

    // --- Healing Wish waits for a mon that needs it; a Shed Tail doll greets
    // the next one in. ---
    {
        SimState s = duel(mon(dex, "Milotic", {"splash"}), mon(dex, "Garchomp", {"splash"}));
        s.us.mons.push_back(mon(dex, "Blissey", {"softboiled"}));
        s.us.healingWishPending = true;
        SimState r = play(s, dex, Action::switchIn(1));
        CHECK(r.us.healingWishPending);
        s.us.mons[1].c.hpPercent = 10;
        r = play(s, dex, Action::switchIn(1));
        CHECK(us(r).c.hpPercent == 100 && !r.us.healingWishPending);
        s.us.healingWishPending = false;
        s.us.shedTailPending = true;
        r = play(s, dex, Action::switchIn(1));
        CHECK(us(r).substitute && us(r).subHp() == 25 && !r.us.shedTailPending);
    }

    // --- 1v1 solver: the slower click meets a burned (or boosted) foe. ---
    {
        RootContext ctx;
        ctx.trustSearch = true;
        SimState s =
            duel(mon(dex, "Mew", {"willowisp"}), mon(dex, "Garchomp", {"dragonclaw"}));
        us(s).c.stats.spe = 400;
        const auto claw = battle::calc::estimateDamage(them(s).c, us(s).c,
                                                       *dex.move("dragonclaw"), dex);
        us(s).c.hpPercent = static_cast<int>(claw.minPercent) - 3;
        // 85% burn it and live; an unburned claw always kills.
        const double v = endgameSolve1v1(s, dex, 1, 0, ctx).bestValue;
        CHECK(v > 0.3);

        // Asleep 1, 2 or 3 turns, two Seismic Tosses short of a win: one third.
        s = duel(mon(dex, "Breloom", {"spore", "seismictoss"}),
                 mon(dex, "Garchomp", {"dragonclaw"}));
        us(s).c.stats.spe = 400;
        us(s).c.hpPercent = 5;
        them(s).c.hpPercent = 60;
        const EndgameResult e = endgameSolve1v1(s, dex, 10, 0, ctx);
        CHECK(e.solved && std::abs(e.bestValue - 1.0 / 3) < 0.02);
    }

    // --- Battle state: the protocol lines behind these volatiles. ---
    {
        const std::string base =
            "|player|p1|ourbot|1|\n|player|p2|enemy|1|\n"
            "|switch|p1a: Us|Slowking, L80|100/100\n|switch|p2a: Foe|Heatran, L80|100/100\n";
        const auto timers = [&](const std::string& lines) {
            return fixtures::makeState(base + lines).opponentTeam()[0].timers;
        };
        CHECK(timers("|-start|p2a: Foe|ability: Flash Fire\n").flashFire);
        CHECK(timers("|-start|p2a: Foe|Charge|Thunderbolt|[from] ability: Wind Power\n").charged);
        CHECK(timers("|move|p2a: Foe|Destiny Bond|p2a: Foe\n"
                     "|-singlemove|p2a: Foe|Destiny Bond\n")
                  .destinyBond);
        CHECK(!timers("|-singlemove|p2a: Foe|Destiny Bond\n|move|p2a: Foe|Protect|p2a: Foe\n")
                   .destinyBond);
        CHECK(timers("|-start|p2a: Foe|protosynthesisspa\n").paradoxStat == 3);
        CHECK(timers("|-start|p2a: Foe|quarkdrivespe\n|-end|p2a: Foe|Quark Drive\n")
                  .paradoxStat == 0);
        CHECK(timers("|-singlemove|p2a: Foe|Glaive Rush|[silent]\n").glaiveRush);
        CHECK(timers("|-start|p2a: Foe|Disable|Magma Storm|[from] ability: Cursed Body\n")
                  .disabledMove == "magmastorm");
        CHECK(timers("|-formechange|p2a: Foe|Morpeko-Hangry\n").forme == "Morpeko-Hangry");
        const std::string bound = "|-activate|p2a: Foe|move: Whirlpool|[of] p1a: Us\n";
        CHECK(timers(bound + "|turn|2\n").trapTurns == 4 && timers(bound).trapDivisor == 8);
        CHECK(timers(bound + "|-end|p2a: Foe|Whirlpool|[partiallytrapped]\n").trapTurns == 0);
        CHECK(timers(bound + "|switch|p1a: New|Milotic, L80|100/100\n").trapTurns == 0);
        const std::string stay =
            "|-activate|p2a: Foe|trapped\n|-start|p2a: Foe|move: No Retreat\n";
        CHECK(timers(stay + "|switch|p1a: New|Milotic, L80|100/100\n").trapSelf);
        const auto wish = fixtures::makeState(base + "|move|p1a: Us|Healing Wish|p1a: Us\n"
                                                     "|faint|p1a: Us\n");
        CHECK(wish.ourHealingWish() && !wish.theirHealingWish() && !wish.ourTeraUsed());
        CHECK(!fixtures::makeState(base + "|move|p1a: Us|Healing Wish|p1a: Us\n|-fail|p1a: Us\n")
                   .ourHealingWish());
        CHECK(fixtures::makeState(base + "|-terastallize|p1a: Us|Fire\n|faint|p1a: Us\n")
                  .ourTeraUsed());
        const auto fs = fixtures::makeState(base + "|move|p2a: Foe|Future Sight|p1a: Us\n"
                                                   "|-start|p2a: Foe|move: Future Sight\n");
        CHECK(fs.theirFutureSightPending() == 3 && fs.theirFutureSightBy() == 0);
        CHECK(fs.theirFutureSightMove() == "futuresight");
    }

    // --- Opponent sets: the item follows from the moves, the stats from both. ---
    {
        std::mt19937 rng(3);
        const auto role = [&](const char* species, const char* name) -> const data::RandbatsRole& {
            const data::RandbatsRole* out = nullptr;
            for (const auto& r : dex.randbats(species)->roles) {
                if (r.name == name) out = &r;
            }
            CHECK(out != nullptr);
            return *out;
        };
        const battle::TeamDetails team;
        for (int i = 0; i < 50; ++i) {
            // Acrobatics comes with no item, a Trick Room set with no Speed.
            const auto g = battle::generateSet("Thundurus", role("Thundurus", "Fast Attacker"),
                                               {"acrobatics"}, "", "", team, dex, rng);
            CHECK(g.item.empty());
        }
        const int slow = battle::generatedStats("Calyrex-Ice", 72, {"trickroom", "glaciallance"},
                                                "asoneglastrier", "lifeorb", dex)
                             .spe;
        const int fast = battle::generatedStats("Calyrex-Ice", 72, {"glaciallance"},
                                                "asoneglastrier", "lifeorb", dex)
                             .spe;
        CHECK(slow == 77 && fast == 114);

        const std::string head =
            "|player|p1|ourbot|1|\n|player|p2|enemy|1|\n"
            "|switch|p1a: Us|Slowking, L80|100/100\n";
        battle::BattleState s;
        s.setSetData(&dex);
        const auto feed = [&](battle::BattleState& st, const std::string& lines) {
            for (const auto& m : protocol::parseFrame(">battle-gen9randombattle-1\n" + lines)) {
                st.observe(m, "ourbot");
            }
        };
        // Both Greninja formes show the same name.
        feed(s, head + "|switch|p2a: Greninja|Greninja, L80, M|100/100\n|turn|1\n");
        const auto abilities =
            battle::predictSet(*s.opponentActive(), dex).possibleAbilities;
        CHECK(abilities.size() == 2);
        // Two different moves in one stay: no Choice item in any world.
        feed(s, "|move|p2a: Greninja|Ice Beam|p1a: Us\n|turn|2\n"
                "|move|p2a: Greninja|Hydro Pump|p1a: Us\n|turn|3\n");
        CHECK(s.opponentActive()->noChoiceItem);
        for (int i = 0; i < 30; ++i) {
            CHECK(battle::sampleRevealedSet(*s.opponentActive(), dex, rng).item == "lifeorb");
        }
        // A move no Basculin has: the Zoroark behind it, and the teammate it
        // copies stays clean.
        feed(s, "|switch|p2a: Basculin|Basculin, L85, M|100/100\n"
                "|move|p2a: Basculin|Nasty Plot|p2a: Basculin\n"
                "|-damage|p2a: Basculin|60/100\n|turn|4\n");
        CHECK(s.opponentActive()->species == "Zoroark" ||
              s.opponentActive()->species == "Zoroark-Hisui");
        CHECK(s.opponentActive()->hpPercent() == 60 && s.opponentTeam().size() == 3);
        CHECK(s.opponentTeam()[1].species == "Basculin" && s.opponentTeam()[1].moves.empty());
        CHECK(s.opponentTeam()[1].hpPercent() == 100);
        feed(s, "|faint|p2a: Basculin\n|switch|p2a: Basculin|Basculin, L85, M|100/100\n");
        CHECK(s.opponentTeam()[2].fainted && s.opponentActive()->species == "Basculin");
        CHECK(!s.opponentActive()->fainted && s.opponentTeam().size() == 3);

        // A paralysed mon has spent its action: Taunt counts from next turn.
        battle::BattleState t = fixtures::makeState(
            ">battle-gen9randombattle-1\n" + head +
            "|switch|p2a: Foe|Milotic, L80|100/100 par\n|turn|1\n|turn|2\n"
            "|cant|p2a: Foe|par\n|move|p1a: Us|Taunt|p2a: Foe\n"
            "|-start|p2a: Foe|move: Taunt\n|turn|3\n");
        CHECK(t.opponentActive()->timers.tauntTurns == 3);
        // Our Pickpocket names its victim, a Ditto announces its copy.
        t = fixtures::makeState(
            ">battle-gen9randombattle-1\n" + head +
            "|switch|p2a: Foe|Cyclizar, L80|100/100\n"
            "|-enditem|p2a: Foe|Heavy-Duty Boots|[silent]|[from] ability: Pickpocket|[of] p2a: "
            "Foe\n");
        CHECK(t.opponentActive()->ability.empty());
    }

    return finishSuite("mechanics");
}
