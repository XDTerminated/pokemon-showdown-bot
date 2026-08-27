// Sanity checks for the Dex data loader. The data directory comes from
// argv[1] (CMake passes the repo's data/) or ./data.
#include "data/dex.h"

#include <cmath>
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
    CHECK(pika && pika->types.size() == 1 && pika->types[0] == data::Type::Electric);
    CHECK(pika && pika->baseStats.spe == 90);
    const auto* tusk = dex.species("Great Tusk");
    CHECK(tusk && tusk->types.size() == 2 && tusk->types[0] == data::Type::Ground);

    // Move lookups.
    const auto* tbolt = dex.move("Thunderbolt");
    CHECK(tbolt && tbolt->basePower == 90 && tbolt->type == data::Type::Electric);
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
    CHECK(gastroEast && gastroEast->types.size() == 2 && gastroEast->types[0] == data::Type::Water);
    const auto* miniorGreen = dex.species("Minior-Green");
    CHECK(miniorGreen != nullptr && miniorGreen == dex.species("minior"));
    CHECK(miniorGreen && !miniorGreen->types.empty());
    // An id the dex does not carry at all still walks to its base.
    CHECK(dex.species("gastrodoneastnosuchforme") == dex.species("Gastrodon"));
    CHECK(dex.species("zzzz") == nullptr);

    // Type chart spot checks across every kind of interaction.
    CHECK(dex.effectiveness(data::Type::Electric, {"Water", "Flying"}) == 4.0);
    CHECK(dex.effectiveness(data::Type::Electric, {"Ground"}) == 0.0);
    CHECK(dex.effectiveness(data::Type::Fighting, {"Ghost"}) == 0.0);
    CHECK(dex.effectiveness(data::Type::Ice, {"Dragon", "Flying"}) == 4.0);
    CHECK(dex.effectiveness(data::Type::Fire, {"Water", "Rock"}) == 0.25);
    CHECK(dex.effectiveness(data::Type::Dragon, {"Fairy"}) == 0.0);
    CHECK(dex.effectiveness(data::Type::Poison, {"Steel"}) == 0.0);
    CHECK(dex.effectiveness(data::Type::Ghost, {"Normal"}) == 0.0);
    CHECK(dex.effectiveness(data::Type::Ground, {"Flying"}) == 0.0);
    CHECK(dex.effectiveness(data::Type::Psychic, {"Dark"}) == 0.0);
    CHECK(dex.effectiveness(data::Type::Bug, {"Fire", "Flying"}) == 0.25);
    CHECK(dex.effectiveness(data::Type::Steel, {"Fairy"}) == 2.0);
    CHECK(dex.effectiveness(data::Type::Fairy, {"Dragon", "Dark"}) == 4.0);
    CHECK(dex.effectiveness(data::Type::Water, {"Grass", "Dragon"}) == 0.25);
    CHECK(dex.effectiveness(data::Type::Normal, {"Ghost"}) == 0.0);
    CHECK(dex.effectiveness(data::Type::Rock, {"Fire", "Flying"}) == 4.0);
    CHECK(dex.effectiveness(data::Type::Grass, {"Water", "Ground"}) == 4.0);
    CHECK(dex.effectiveness(data::Type::Dark, {"Psychic"}) == 2.0);
    CHECK(dex.effectiveness(data::Type::Normal, {"Normal"}) == 1.0);

    // --- Step 3 loader fields: the flags the sim reads instead of id-lists,
    // the self-boost shapes the data encodes three ways, chance-gated self
    // boosts, confusion / random-status secondaries, per-role EV/IV. ---
    {
        const auto* sr = dex.move("stealthrock");
        CHECK(sr && sr->reflectable);
        const auto* eq = dex.move("earthquake");
        CHECK(eq && !eq->reflectable && !eq->charge && !eq->selfSwitch);
        const auto* ss = dex.move("sacredsword");
        CHECK(ss && ss->ignoreDefensive && !ss->ignoreAbility);
        const auto* sun = dex.move("sunsteelstrike");
        CHECK(sun && sun->ignoreAbility && !sun->ignoreDefensive);
        const auto* ut = dex.move("uturn");
        CHECK(ut && ut->selfSwitch);
        const auto* bp = dex.move("batonpass");
        CHECK(bp && bp->selfSwitch);  // "copyvolatile" is a string, still a self-switch
        const auto* prot = dex.move("protect");
        CHECK(prot && prot->stallingMove);
        const auto* roar = dex.move("roar");
        CHECK(roar && roar->forceSwitch && roar->bypassSub);
        const auto* mb = dex.move("meteorbeam");
        CHECK(mb && mb->charge && mb->selfBoostSpa == 0);  // charge-turn boost lives in the sim
        const auto* out = dex.move("outrage");
        CHECK(out && out->locksUser);
        const auto* fs = dex.move("firespin");
        CHECK(fs && fs->partialTrap);
        // Scale Shot: top-level "selfBoost" (+1 Spe / -1 Def), guaranteed.
        const auto* scale = dex.move("scaleshot");
        CHECK(scale && scale->selfBoostSpe == 1 && scale->selfBoostDef == -1 &&
              scale->selfBoostChance == 0);
        // Diamond Storm: self.chance 50 -> +2 Def at 0.5.
        const auto* ds = dex.move("diamondstorm");
        CHECK(ds && ds->selfBoostDef == 2 && ds->selfBoostChance == 0.5);
        // Fiery Dance / Meteor Mash: sub-100% secondary self boosts kept.
        const auto* fd = dex.move("fierydance");
        CHECK(fd && fd->selfBoostSpa == 1 && fd->selfBoostChance == 0.5);
        const auto* mm = dex.move("meteormash");
        CHECK(mm && mm->selfBoostAtk == 1 && std::abs(mm->selfBoostChance - 0.2) < 1e-9);
        // Guaranteed ones stay guaranteed (chance 0).
        const auto* rs = dex.move("rapidspin");
        CHECK(rs && rs->selfBoostSpe == 1 && rs->selfBoostChance == 0);
        // Confusion secondaries.
        const auto* hur = dex.move("hurricane");
        CHECK(hur && std::abs(hur->confusionChance - 0.3) < 1e-9);
        const auto* dp = dex.move("dynamicpunch");
        CHECK(dp && dp->confusionChance == 1.0);
        // Random-status pools.
        const auto* dc = dex.move("direclaw");
        CHECK(dc && dc->secondaryStatusPool.size() == 3 && dc->secondaryChance == 0.5 &&
              dc->secondaryStatus == data::Status::None);
        const auto* ta = dex.move("triattack");
        CHECK(ta && ta->secondaryStatusPool.size() == 3 &&
              std::abs(ta->secondaryChance - 0.2) < 1e-9);
        // Per-role EV / IV: Blissey's only role runs 0 Atk; Calyrex-Ice's
        // Wallbreaker runs 0 Spe while its Bulky Setup does not.
        const auto* bliss = dex.randbats("Blissey");
        CHECK(bliss && !bliss->roles.empty() && bliss->roles[0].evs.atk == 0 &&
              bliss->roles[0].ivs.atk == 0 && bliss->roles[0].evs.spe == 85 &&
              bliss->roles[0].ivs.hp == 31);
        const auto* caly = dex.randbats("Calyrex-Ice");
        bool sawZeroSpe = false, sawNeutralSpe = false;
        if (caly) {
            for (const auto& r : caly->roles) {
                if (r.evs.spe == 0 && r.ivs.spe == 0) sawZeroSpe = true;
                if (r.evs.spe == 85 && r.ivs.spe == 31) sawNeutralSpe = true;
            }
        }
        CHECK(sawZeroSpe && sawNeutralSpe);
    }

    return finishSuite("dex");
}
