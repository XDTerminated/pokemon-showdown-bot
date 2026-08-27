// Sanity checks for the Dex data loader. The data directory comes from
// argv[1] (CMake passes the repo's data/) or ./data.
#include "data/dex.h"

#include <cstdio>
#include <string>

#include "check.h"

int main(int argc, char** argv) {
    std::optional<data::Dex> dexOpt = loadDexOrFail(argc, argv);
    if (!dexOpt) return 1;
    data::Dex& dex = *dexOpt;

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

    // Cosmetic formes ship without types in the client dex and resolve to
    // their typed base species. That prefix walk is memoized at load (F1) —
    // the alias table must be populated and must point at the RIGHT base:
    // the same Species the walk finds, by pointer.
    CHECK(dex.speciesAliasCount() > 0);
    const auto* gastroEast = dex.species("gastrodoneast");
    CHECK(gastroEast != nullptr && gastroEast == dex.species("Gastrodon"));
    CHECK(gastroEast && gastroEast->types.size() == 2 && gastroEast->types[0] == "Water");
    const auto* miniorGreen = dex.species("Minior-Green");
    CHECK(miniorGreen != nullptr && miniorGreen == dex.species("minior"));
    CHECK(miniorGreen && !miniorGreen->types.empty());
    // An id the dex does not carry at all still walks to its base.
    CHECK(dex.species("gastrodoneastnosuchforme") == dex.species("Gastrodon"));
    CHECK(dex.species("zzzz") == nullptr);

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

    return finishSuite("dex");
}
