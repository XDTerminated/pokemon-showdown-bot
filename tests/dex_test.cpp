// Sanity checks for the Dex data loader. Run from the repo root (CMake sets
// the working directory) so "data/" resolves.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "data/dex.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

int main(int argc, char** argv) {
    const std::string dataDir = argc > 1 ? argv[1] : "data";
    data::Dex dex;
    try {
        dex = data::Dex::load(dataDir);
    } catch (const std::exception& e) {
        std::printf("FAIL could not load dex: %s\n", e.what());
        return 1;
    }

    // Rough size expectations — catches an empty/truncated download.
    CHECK(dex.speciesCount() > 1000);
    CHECK(dex.moveCount() > 800);
    CHECK(dex.randbatsCount() > 400);

    // Species lookups, by display name and id, including tricky names.
    const auto* pika = dex.species("Pikachu");
    CHECK(pika && pika->types.size() == 1 && pika->types[0] == "Electric");
    CHECK(pika && pika->baseStats.spe == 90);
    const auto* tusk = dex.species("Great Tusk");
    CHECK(tusk && tusk->types.size() == 2 && tusk->types[0] == "Ground");

    // Move lookups.
    const auto* tbolt = dex.move("Thunderbolt");
    CHECK(tbolt && tbolt->basePower == 90 && tbolt->type == "Electric");
    CHECK(tbolt && tbolt->category == data::MoveCategory::Special);
    const auto* aerial = dex.move("aerialace");
    CHECK(aerial && aerial->accuracy == -1);  // "accuracy": true -> can't miss
    const auto* protect = dex.move("Protect");
    CHECK(protect && protect->category == data::MoveCategory::Status);
    CHECK(protect && protect->priority == 4);

    // Randbats sets: every set has a level and at least one role with moves,
    // and every referenced move id exists in the move data.
    const auto* pikaSet = dex.randbats("Pikachu");
    CHECK(pikaSet && pikaSet->level >= 70 && !pikaSet->roles.empty());
    if (pikaSet) {
        bool hasVoltTackle = false;
        for (const auto& m : pikaSet->allMoves()) {
            if (m == "volttackle") hasVoltTackle = true;
            CHECK(dex.move(m) != nullptr);
        }
        CHECK(hasVoltTackle);
    }

    // Empty id: both lookups walk shrinking prefixes to reach a base species
    // from a forme, and `id.size() - 1` on an empty id underflows to SIZE_MAX
    // (substr then throws). Reachable through predictSet on a mon whose
    // species we never learned.
    CHECK(dex.species("") == nullptr);
    CHECK(dex.randbats("") == nullptr);

    // Type chart spot checks across every kind of interaction.
    CHECK(dex.effectiveness("Electric", {"Water", "Flying"}) == 4.0);
    CHECK(dex.effectiveness("Electric", {"Ground"}) == 0.0);
    CHECK(dex.effectiveness("Fighting", {"Ghost"}) == 0.0);
    CHECK(dex.effectiveness("Ice", {"Dragon", "Flying"}) == 4.0);
    CHECK(dex.effectiveness("Fire", {"Water", "Rock"}) == 0.25);
    CHECK(dex.effectiveness("Dragon", {"Fairy"}) == 0.0);
    CHECK(dex.effectiveness("Poison", {"Steel"}) == 0.0);
    CHECK(dex.effectiveness("Ghost", {"Normal"}) == 0.0);
    CHECK(dex.effectiveness("Ground", {"Flying"}) == 0.0);
    CHECK(dex.effectiveness("Psychic", {"Dark"}) == 0.0);
    CHECK(dex.effectiveness("Bug", {"Fire", "Flying"}) == 0.25);
    CHECK(dex.effectiveness("Steel", {"Fairy"}) == 2.0);
    CHECK(dex.effectiveness("Fairy", {"Dragon", "Dark"}) == 4.0);
    CHECK(dex.effectiveness("Water", {"Grass", "Dragon"}) == 0.25);
    CHECK(dex.effectiveness("Normal", {"Ghost"}) == 0.0);
    CHECK(dex.effectiveness("Rock", {"Fire", "Flying"}) == 4.0);
    CHECK(dex.effectiveness("Grass", {"Water", "Ground"}) == 4.0);
    CHECK(dex.effectiveness("Dark", {"Psychic"}) == 2.0);
    CHECK(dex.effectiveness("Normal", {"Normal"}) == 1.0);

    if (failures == 0) {
        std::printf("OK: all dex checks passed (%zu species, %zu moves, %zu randbats sets)\n",
                    dex.speciesCount(), dex.moveCount(), dex.randbatsCount());
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
