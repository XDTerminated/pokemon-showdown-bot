#include "bot/eval/leaf_eval.h"

#include <algorithm>
#include <cassert>
#include <string>
#include <vector>

#include "bot/eval/leaf_net.h"

namespace bot::leafeval {

namespace {

using search::SimMon;
using search::SimSide;
using search::SimState;

// Positive/negative stage sums over the five battle stats, /6 — matches
// boosts_pm in tools/ml/distill_leaf.py.
void boostsPm(const battle::Boosts& b, double* up, double* dn) {
    int u = 0, d = 0;
    for (int v : {b.atk, b.def, b.spa, b.spd, b.spe}) {
        u += std::max(0, v);
        d += std::max(0, -v);
    }
    *up = u / 6.0;
    *dn = d / 6.0;
}

double hazScore(const battle::SideConditions& c) {
    return (2.0 * (c.stealthRock ? 1 : 0) + c.spikes + c.toxicSpikes +
            (c.stickyWeb ? 1 : 0)) / 5.0;
}

int aliveOurs(const SimSide& side) {
    int n = 0;
    for (const auto& m : side.mons) {
        if (!m.fainted()) ++n;
    }
    return n;
}

// Best type-chart multiplier of any of the attacker SPECIES' types into the
// defender SPECIES' types. Species (original) typing on both sides, exactly as
// the python used pokedex types — NOT the live (tera'd/typechanged) c.types.
double bestEff(const data::Species* a, const data::Species* d, const data::Dex& dex) {
    if (a == nullptr || d == nullptr) return 1.0;
    double best = 0.0;
    for (const auto& at : a->types) {
        best = std::max(best, dex.effectiveness(at, d->types));
    }
    return best;
}

}  // namespace

void buildFeatures(const SimState& s, const data::Dex& dex, double* f) {
    const SimMon& our = s.us.mons[s.us.active];
    const SimMon& opp = s.them.mons[s.them.active];
    const data::Species* spOur = our.c.species.empty() ? nullptr : dex.species(our.c.species);
    const data::Species* spOpp = opp.c.species.empty() ? nullptr : dex.species(opp.c.species);

    double buO, bdO, buP, bdP;
    boostsPm(our.c.boosts, &buO, &bdO);
    boostsPm(opp.c.boosts, &buP, &bdP);

    const int ourAlive = aliveOurs(s.us);
    const int oppAlive = aliveOurs(s.them) + s.them.hiddenCount;

    int k = 0;
    f[k++] = std::max(0, our.c.hpPercent) / 100.0;
    f[k++] = std::max(0, opp.c.hpPercent) / 100.0;
    f[k++] = our.c.status.empty() ? 0.0 : 1.0;
    f[k++] = opp.c.status.empty() ? 0.0 : 1.0;
    f[k++] = our.c.teraType.empty() ? 0.0 : 1.0;
    f[k++] = opp.c.teraType.empty() ? 0.0 : 1.0;
    f[k++] = buO;
    f[k++] = bdO;
    f[k++] = buP;
    f[k++] = bdP;
    f[k++] = ourAlive / 6.0;
    f[k++] = oppAlive / 6.0;
    f[k++] = (ourAlive - oppAlive) / 6.0;
    f[k++] = s.rootHidden / 6.0;
    f[k++] = hazScore(s.us.cond);
    f[k++] = hazScore(s.them.cond);
    f[k++] = std::min(s.turn, 40) / 40.0;
    f[k++] = s.us.teraUsed ? 1.0 : 0.0;
    f[k++] = s.them.teraUsed ? 1.0 : 0.0;
    f[k++] = bestEff(spOur, spOpp, dex) / 4.0;
    f[k++] = bestEff(spOpp, spOur, dex) / 4.0;
    for (const data::Species* sp : {spOur, spOpp}) {
        if (sp != nullptr) {
            f[k++] = sp->baseStats.hp / 180.0;
            f[k++] = sp->baseStats.atk / 180.0;
            f[k++] = sp->baseStats.def / 180.0;
            f[k++] = sp->baseStats.spa / 180.0;
            f[k++] = sp->baseStats.spd / 180.0;
            f[k++] = sp->baseStats.spe / 180.0;
        } else {
            for (int i = 0; i < 6; ++i) f[k++] = 80.0 / 180.0;
        }
    }
    for (const char* w : {"RainDance", "SunnyDay", "Sandstorm", "Snow"}) {
        f[k++] = s.weather == w ? 1.0 : 0.0;
    }
    for (const char* t :
         {"electricterrain", "grassyterrain", "psychicterrain", "mistyterrain"}) {
        f[k++] = s.terrain == t ? 1.0 : 0.0;
    }
    const double ev = std::clamp(search::evaluate(s, dex), -600.0, 600.0);
    f[k++] = ev / 200.0;
    static_assert(leafnet::kFeatures == 42, "feature count drifted from training");
    assert(k == leafnet::kFeatures && "leaf feature fill drifted from the exported net");
    (void)k;
}

double leafNetValue(const SimState& s, const data::Dex& dex) {
    double f[leafnet::kFeatures];
    buildFeatures(s, dex, f);
    return std::clamp(leafnet::forward(f) * 200.0, -600.0, 600.0);
}

}  // namespace bot::leafeval
