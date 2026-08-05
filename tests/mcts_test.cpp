// MCTS engine sanity: policy prefers the winning line, budget respected.
#include <chrono>
#include <cstdio>
#include <string>

#include "bot/mcts.h"
#include "data/dex.h"

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

using namespace bot;

static search::SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                              std::vector<std::string> moves) {
    search::SimMon m;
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
    data::Dex dex = data::Dex::load(argc > 1 ? argv[1] : "data");

    // 4x-KO move should dominate the policy.
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        const auto start = std::chrono::steady_clock::now();
        auto policy = mcts::runSearch(s, dex, 800);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
        CHECK(ms < 2400);  // budget respected within slack
        double eq = 0, best = 0;
        for (const auto& e : policy) {
            best = std::max(best, e.weight);
            if (e.action.kind == search::Action::Move && e.action.moveId == "earthquake") {
                eq = e.weight;
            }
        }
        CHECK(eq == best && eq > 0);
    }

    // Typeless-forme fallback: Minior-Green resolves to Rock/Flying.
    {
        const data::Species* minior = dex.species("Minior-Green");
        CHECK(minior && !minior->types.empty());
        CHECK(dex.randbats("Minior-Green") != nullptr);
    }

    // Risk-aware backup: leaf values are calibrated win probabilities, so a
    // minority-chance game-WINNING gamble must outscore a "safe" line that
    // can never win. Both scenarios: our last Dragonite at 10% HP, late game,
    // vs a Sharpedo whose only move is Sucker Punch — lethal into us (27-32%)
    // when we click an attack, but it FAILS against a status click.
    //
    // Gamble scenario (Poison Heal Sharpedo at 53%): Extreme Speed (+2
    // priority, resolves before Sucker Punch) KOs on rolls >= 53 (~23%,
    // measured) for the WIN; lower rolls leave it alive and its sucker kills
    // us. A one-shot lottery: Poison Heal (+12/turn) closes the roll window
    // from the second turn on. avgScore must come out near the true 0.23.
    //
    // Stall scenario (full-HP Sharpedo, Protect only): sucker fails vs the
    // status click every turn, NOTHING ever changes, every line runs to the
    // depth cap in a LOST position. Calibrated leaves price it ~0.05; the old
    // sigmoid(eval - rootEval) leaf scored the unchanged position at exactly
    // 0.5 — a guaranteed coin flip forever — so the old backup ranked hiding
    // at pwin ~0 ABOVE the 23% lottery (observed live as Deoxys-Attack
    // clicking guaranteed-chip Extreme Speed at pwin 0.10 instead of the
    // 25% Psycho Boost through a paralyzed Sucker Punch carrier).
    {
        search::SimState gamble;
        gamble.turn = 40;
        gamble.us.mons.push_back(
            makeMon(dex, "Dragonite", 80, {"protect", "extremespeed"}));
        gamble.us.mons[0].c.hpPercent = 10;
        gamble.them.mons.push_back(makeMon(dex, "Sharpedo", 80, {"suckerpunch"}));
        gamble.them.mons[0].c.hpPercent = 53;
        gamble.them.mons[0].c.status = "psn";
        gamble.them.mons[0].c.ability = "poisonheal";
        const auto policy = mcts::runSearch(gamble, dex, 800);
        const mcts::PolicyEntry* protectE = nullptr;
        const mcts::PolicyEntry* speedE = nullptr;
        const mcts::PolicyEntry* top = nullptr;
        for (const auto& e : policy) {
            if (e.action.kind != search::Action::Move) continue;
            if (e.action.moveId == "protect") protectE = &e;
            if (e.action.moveId == "extremespeed") speedE = &e;
            if (!top || e.weight > top->weight) top = &e;
        }
        CHECK(protectE && speedE && top);

        search::SimState stall = gamble;
        stall.us.mons[0].moves = {"protect"};
        stall.them.mons[0].c.hpPercent = 100;
        stall.them.mons[0].c.status.clear();
        stall.them.mons[0].c.ability.clear();
        const auto stallPolicy = mcts::runSearch(stall, dex, 800);
        const mcts::PolicyEntry* stallE = nullptr;
        for (const auto& e : stallPolicy) {
            if (e.action.kind == search::Action::Move && e.action.moveId == "protect") {
                stallE = &e;
            }
        }
        CHECK(stallE);

        if (protectE && speedE && top && stallE) {
            // The gamble is the visit argmax and beats the in-scenario stall.
            CHECK(top->action.moveId == "extremespeed");
            CHECK(speedE->avgScore > protectE->avgScore);
            // avgScore is a calibrated probability: the roll lottery must land
            // near its true 0.23, not at an eval-squash value.
            CHECK(speedE->avgScore > 0.10 && speedE->avgScore < 0.40);
            // A lost stall must READ lost (old leaf: exactly 0.5)...
            CHECK(stallE->avgScore < 0.20);
            // ...so the 23% lottery outranks the never-wins stall. Under the
            // old leaf this margin FLIPS (0.23 vs 0.5): the search preferred
            // hiding in a lost position over the game-winning gamble.
            CHECK(speedE->avgScore > stallE->avgScore);
        }
    }

    if (failures == 0) {
        std::printf("OK: mcts checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
