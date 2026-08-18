// Parity + behavior checks for the exported im2 opponent policy prior.
#include <cmath>
#include <cstdio>
#include <string>

#include "bot/eval/policy_net.h"
#include "bot/eval/policy_prior.h"
#include "data/dex.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

using namespace bot;

static search::SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                              std::vector<std::string> moves) {
    search::SimMon m;
    const data::Species* s = dex.species(species);
    m.c.level = level;
    m.c.species = species;
    if (s) {
        m.c.types = s->types;
        m.c.stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
    }
    m.moves = std::move(moves);
    return m;
}

int main(int argc, char** argv) {
    data::Dex dex = data::Dex::load(argc > 1 ? argv[1] : "data");

    // (a) Parity: the exported net reproduces the embedded reference vectors
    // (raw features -> score BEFORE row softmax) from im2_export.py.
    for (int k = 0; k < 5; ++k) {
        const double got = pn::policyScoreNet(&pn::kTestInputs[k * pn::kFeatures]);
        CHECK(std::abs(got - pn::kTestOutputs[k]) < 1e-6);
    }

    // (b) Behavioral: the opponent (Weavile) holds a 4x super-effective STAB
    // kill (Ice Beam vs Garchomp) next to a 0-damage status move into an
    // immune target (Thunder Wave vs Ground). A human clicks the kill; the
    // prior must rank it above the status move.
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Weavile", 80, {"icebeam", "thunderwave"}));
        std::vector<search::Action> theirs = {
            {search::Action::Move, "icebeam", 0, false},
            {search::Action::Move, "thunderwave", 0, false},
        };
        const auto p = policy::opponentActionPriors(s, theirs, dex);
        CHECK(p.size() == 2);
        CHECK(std::abs(p[0] + p[1] - 1.0) < 1e-9);
        CHECK(p[0] > p[1]);  // kill beats the do-nothing status click
        // 50/50 uniform blend floor: the model must never zero-out an action
        // (a pure softmax would push the status move far below 0.25).
        CHECK(p[1] >= 0.5 / 2.0 - 1e-12);
        CHECK(p[0] <= 0.5 + 0.5 / 2.0 + 1e-12);
    }

    // Switch priors stay well-defined: a bench candidate gets a probability
    // strictly inside the blend bounds alongside move candidates.
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons.push_back(makeMon(dex, "Weavile", 80, {"iceshard"}));
        s.them.mons.push_back(makeMon(dex, "Rotom-Wash", 80, {"hydropump"}));
        std::vector<search::Action> theirs = {
            {search::Action::Move, "iceshard", 0, false},
            {search::Action::Switch, "", 1, false},
        };
        const auto p = policy::opponentActionPriors(s, theirs, dex);
        CHECK(p.size() == 2);
        CHECK(std::abs(p[0] + p[1] - 1.0) < 1e-9);
        CHECK(p[0] > 0.0 && p[1] > 0.0);
    }

    // (c) Live-profile tendency reweight: the SAME position priced twice —
    // once with a heavy-pivot profile (observed 0.6 over 20 decisions;
    // shrunk = (8*0.152 + 0.6*20)/28 = 0.472, ratio 3.1 clamps to the 2.0
    // cap), once unprofiled. The switch rows must gain strictly more total
    // mass under the profile, and the 0.65/n uniform floor (applied AFTER
    // the reweight) must survive on every row.
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons.push_back(makeMon(dex, "Weavile", 80, {"iceshard", "swordsdance"}));
        s.them.mons.push_back(makeMon(dex, "Rotom-Wash", 80, {"hydropump"}));
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        std::vector<search::Action> theirs = {
            {search::Action::Move, "iceshard", 0, false},
            {search::Action::Move, "swordsdance", 0, false},
            {search::Action::Switch, "", 1, false},
            {search::Action::Switch, "", 2, false},
        };
        const auto base = policy::opponentActionPriors(s, theirs, dex);
        // Same softmax at the SAME >= 15-decision 0.5/0.5 blend, no rates:
        // isolates the reweight from the blend shift below.
        s.themProfile.decisions = 20;
        const auto base20 = policy::opponentActionPriors(s, theirs, dex);
        s.themProfile.pivotRate = 0.6;
        const auto prof = policy::opponentActionPriors(s, theirs, dex);
        CHECK(base.size() == 4 && prof.size() == 4);
        CHECK(std::abs(base[0] + base[1] + base[2] + base[3] - 1.0) < 1e-9);
        CHECK(std::abs(prof[0] + prof[1] + prof[2] + prof[3] - 1.0) < 1e-9);
        // Switch mass strictly up, move mass strictly down (mass conserves).
        CHECK(prof[2] + prof[3] > base20[2] + base20[3] + 1e-9);
        CHECK(prof[0] + prof[1] < base20[0] + base20[1] - 1e-9);
        // The blend floors: 0.65 uniform share of n=4 rows unprofiled, 0.5
        // share once >= 15 logged decisions shift the blend to 0.5/0.5.
        for (int i = 0; i < 4; ++i) {
            CHECK(prof[i] >= 0.5 / 4.0 - 1e-12);
            CHECK(base20[i] >= 0.5 / 4.0 - 1e-12);
            CHECK(base[i] >= 0.65 / 4.0 - 1e-12);
        }
        // The blend shift is EXACTLY a reweighting of the same softmax: undo
        // the 0.35/0.65 blend on base, reapply 0.5/0.5, land on base20.
        for (int i = 0; i < 4; ++i) {
            const double q = (base[i] - 0.65 * 0.25) / 0.35;  // raw softmax mass
            CHECK(std::abs(base20[i] - (0.5 * q + 0.5 * 0.25)) < 1e-9);
        }
        // Unknown rates (-1) leave the setup/status classes untouched: only
        // pivotRate was set, so a profile with ALL rates unknown (and too few
        // decisions for the blend shift) must reproduce the unprofiled
        // numbers exactly.
        search::SimState s2 = s;
        s2.themProfile = search::OpponentProfile{};
        s2.themProfile.decisions = 10;  // rates unset, below the 15-decision blend bar
        const auto same = policy::opponentActionPriors(s2, theirs, dex);
        for (int i = 0; i < 4; ++i) CHECK(std::abs(same[i] - base[i]) < 1e-12);
    }

    // (d) Threatened-context conditional pivot (the Mudsdale/Magnezone
    // exploit fix): a proven stayer-under-threat must lose MORE switch mass
    // than the v1 context-free clamp ever allowed.
    {
        // The shared definition itself: Heatran's pool carries Fire coverage
        // >= 2x into Ice/Dark; nothing in it is >= 2x into Dragon/Ground;
        // unknown species never threaten.
        CHECK(policy::speciesThreatens("Heatran", "Weavile", dex));
        CHECK(!policy::speciesThreatens("Heatran", "Garchomp", dex));
        CHECK(!policy::speciesThreatens("", "Weavile", dex));

        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons.push_back(makeMon(dex, "Weavile", 80, {"iceshard", "swordsdance"}));
        s.them.mons.push_back(makeMon(dex, "Rotom-Wash", 80, {"hydropump"}));
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        std::vector<search::Action> theirs = {
            {search::Action::Move, "iceshard", 0, false},
            {search::Action::Move, "swordsdance", 0, false},
            {search::Action::Switch, "", 1, false},
            {search::Action::Switch, "", 2, false},
        };
        const auto base = policy::opponentActionPriors(s, theirs, dex);

        // v1 exploit path: 0 voluntary switches over 12 decisions still keeps
        // half the population switch mass — (8*0.152/20)/0.152 = 0.4 hits the
        // context-free 0.5 clamp floor.
        search::SimState v1 = s;
        v1.themProfile.pivotRate = 0.0;
        v1.themProfile.decisions = 12;
        const auto pv1 = policy::opponentActionPriors(v1, theirs, dex);

        // Conditional path: the same stayer observed UNDER THREAT 12 times
        // gets the widened [0.3, 2.5] clamp — the shrunk ratio 8/(8+12) = 0.4
        // passes through, BELOW the old floor.
        search::SimState cond = v1;
        cond.themProfile.threatPivotRate = 0.0;
        cond.themProfile.threatDecisions = 12;
        const auto pc = policy::opponentActionPriors(cond, theirs, dex);

        CHECK(std::abs(pv1[0] + pv1[1] + pv1[2] + pv1[3] - 1.0) < 1e-9);
        CHECK(std::abs(pc[0] + pc[1] + pc[2] + pc[3] - 1.0) < 1e-9);
        const double swBase = base[2] + base[3];
        const double swV1 = pv1[2] + pv1[3];
        const double swCond = pc[2] + pc[3];
        CHECK(swV1 < swBase - 1e-9);   // v1 already discounts the stayer...
        CHECK(swCond < swV1 - 1e-9);   // ...the conditional read beats the old clamp
        CHECK(swCond < swBase - 1e-9);
        // decisions = 12 < 15: all three still on the 0.35/0.65 blend floor.
        for (int i = 0; i < 4; ++i) {
            CHECK(pc[i] >= 0.65 / 4.0 - 1e-12);
            CHECK(pv1[i] >= 0.65 / 4.0 - 1e-12);
        }

        // Evidence scaling: the same conditional rate over only 5 threatened
        // decisions keeps the narrow clamp and shallower shrink (8/13 = 0.62)
        // — strictly milder discount than the 12-observation read.
        search::SimState few = v1;
        few.themProfile.threatPivotRate = 0.0;
        few.themProfile.threatDecisions = 5;
        const auto pf = policy::opponentActionPriors(few, theirs, dex);
        CHECK(swCond < pf[2] + pf[3] - 1e-9);

        // Non-threatened context (Garchomp is not threatened by Heatran)
        // ignores the conditional rate entirely: global pivotRate unknown ->
        // exact no-op vs unprofiled.
        search::SimState nt;
        nt.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        nt.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        nt.them.mons.push_back(makeMon(dex, "Rotom-Wash", 80, {"hydropump"}));
        std::vector<search::Action> ntActs = {
            {search::Action::Move, "earthquake", 0, false},
            {search::Action::Move, "swordsdance", 0, false},
            {search::Action::Switch, "", 1, false},
        };
        const auto ntBase = policy::opponentActionPriors(nt, ntActs, dex);
        nt.themProfile.threatPivotRate = 0.0;
        nt.themProfile.threatDecisions = 12;
        nt.themProfile.decisions = 12;
        const auto ntProf = policy::opponentActionPriors(nt, ntActs, dex);
        for (int i = 0; i < 3; ++i) CHECK(std::abs(ntProf[i] - ntBase[i]) < 1e-12);
    }

    // (e) Stay-streak conditioning. P(they switch) peaks after a one-turn stay
    // and collapses once a mon has held the field, so the switch mass must be
    // ordered streak 1 > streak 0 > streak 7, with streak 0 itself BELOW the
    // pooled-rate baseline (multiplier 0.711 < 1).
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons.push_back(makeMon(dex, "Weavile", 80, {"iceshard", "swordsdance"}));
        s.them.mons.push_back(makeMon(dex, "Rotom-Wash", 80, {"hydropump"}));
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        std::vector<search::Action> theirs = {
            {search::Action::Move, "iceshard", 0, false},
            {search::Action::Move, "swordsdance", 0, false},
            {search::Action::Switch, "", 1, false},
            {search::Action::Switch, "", 2, false},
        };
        auto swMass = [&](int streak) {
            search::SimState t = s;
            t.themStayStreak = streak;
            const auto p = policy::opponentActionPriors(t, theirs, dex);
            CHECK(std::abs(p[0] + p[1] + p[2] + p[3] - 1.0) < 1e-9);
            for (int i = 0; i < 4; ++i) CHECK(p[i] >= 0.65 / 4.0 - 1e-12);
            return p[2] + p[3];
        };
        const double sw0 = swMass(0);
        const double sw1 = swMass(1);
        const double sw2 = swMass(2);
        const double sw7 = swMass(7);
        CHECK(sw1 > sw2 - 1e-12);   // 1.640 -> 1.356
        CHECK(sw2 > sw0 - 1e-12);   // 1.356 -> 0.711
        CHECK(sw0 > sw7 + 1e-9);    // 0.711 -> 0.310, the committed-mon case
        // Saturation: anything past 7 is the same bucket, never out of range.
        CHECK(std::abs(swMass(7) - swMass(40)) < 1e-12);
        CHECK(std::abs(swMass(7) - swMass(100000)) < 1e-12);
        // A negative streak can only mean "unset": multiplier exactly 1.0, and
        // no out-of-bounds read below index 0. 1.0 sits between the streak-0
        // (0.711) and streak-1 (1.640) multipliers, so the mass must too.
        search::SimState neg = s;
        neg.themStayStreak = -1;
        const auto pneg = policy::opponentActionPriors(neg, theirs, dex);
        const double swNeg = pneg[2] + pneg[3];
        CHECK(std::abs(pneg[0] + pneg[1] + pneg[2] + pneg[3] - 1.0) < 1e-9);
        CHECK(swNeg > sw0 + 1e-9);
        CHECK(swNeg < sw1 - 1e-9);
        // The default-constructed streak is 0 (a fresh mon), never -1.
        CHECK(search::SimState{}.themStayStreak == 0);

        // Composition with a per-opponent read: a heavy pivoter on a long
        // stay must still land BELOW the same pivoter freshly settled, i.e.
        // the streak genuinely moves the product and is not swallowed by the
        // profile clamp.
        auto swMassProf = [&](int streak, double pivot) {
            search::SimState t = s;
            t.themStayStreak = streak;
            t.themProfile.decisions = 20;
            t.themProfile.pivotRate = pivot;
            const auto p = policy::opponentActionPriors(t, theirs, dex);
            return p[2] + p[3];
        };
        CHECK(swMassProf(7, 0.6) < swMassProf(1, 0.6) - 1e-9);
        // ...and the clamp holds the product inside [0.2, 3.0]: even a proven
        // stayer on a long streak keeps the uniform floor.
        search::SimState ext = s;
        ext.themStayStreak = 7;
        ext.themProfile.decisions = 40;
        ext.themProfile.pivotRate = 0.0;
        const auto pext = policy::opponentActionPriors(ext, theirs, dex);
        for (int i = 0; i < 4; ++i) CHECK(pext[i] >= 0.5 / 4.0 - 1e-12);
    }

    // (f) Golden pins: full-precision opponentActionPriors outputs captured
    // from the pre-refactor implementation (before the feature builder moved
    // to policy_features.cpp). The shared builder must stay BIT-IDENTICAL for
    // live inference — these are exact-equality checks, not tolerances. If a
    // deliberate model/feature change lands, regenerate them (print each
    // prior with %.17g); never loosen them to a tolerance. The pins are tied
    // to the SHIPPED net + tables, so a deliberately regenerated policy_net.h
    // (tools/ml/export_policy_net.py) skips them via the bias fingerprint —
    // sections (a)-(e) still cover parity and behavior for any net.
    if (pn::kB2[0] != -0.208826631) {
        std::printf("golden pins skipped: non-shipped policy_net.h\n");
    } else {
        auto pin = [&](const search::SimState& s,
                       const std::vector<search::Action>& acts,
                       const std::vector<double>& want) {
            const auto p = policy::opponentActionPriors(s, acts, dex);
            CHECK(p.size() == want.size());
            for (size_t i = 0; i < p.size() && i < want.size(); ++i) {
                if (p[i] != want[i]) {
                    std::printf("FAIL golden[%zu]: got %.17g want %.17g\n", i, p[i],
                                want[i]);
                    ++failures;
                }
            }
        };

        {  // Plain move-only decision.
            search::SimState s;
            s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
            s.them.mons.push_back(
                makeMon(dex, "Weavile", 80, {"icebeam", "thunderwave"}));
            pin(s,
                {{search::Action::Move, "icebeam", 0, false},
                 {search::Action::Move, "thunderwave", 0, false}},
                {0.6491683064800744, 0.3508316935199256});
        }

        {  // Rich state: boosts, status, hazards, hidden mons, lastMoves,
           // turn, a tera variant and the "" placeholder move.
            search::SimState s;
            s.turn = 17;
            s.us.mons.push_back(
                makeMon(dex, "Heatran", 85, {"magmastorm", "earthpower"}));
            s.us.mons.push_back(makeMon(dex, "Rotom-Wash", 84, {"hydropump"}));
            s.them.mons.push_back(
                makeMon(dex, "Weavile", 80, {"iceshard", "swordsdance", "knockoff"}));
            s.them.mons.push_back(makeMon(dex, "Garchomp", 78, {"earthquake"}));
            s.them.mons.push_back(makeMon(dex, "Slowbro", 88, {"scald"}));
            s.us.mons[0].c.hpPercent = 63;
            s.us.mons[0].c.status = "brn";
            s.us.mons[0].c.boosts.spa = 2;
            s.us.mons[0].lastMove = "magmastorm";
            s.them.mons[0].c.hpPercent = 41;
            s.them.mons[0].c.boosts.atk = 2;
            s.them.mons[0].c.boosts.spe = 1;
            s.them.mons[0].lastMove = "knockoff";
            s.them.mons[1].c.hpPercent = 77;
            s.them.mons[1].c.status = "tox";
            s.them.mons[2].c.hpPercent = 100;
            s.them.hiddenCount = 2;
            s.them.cond.stealthRock = true;
            s.them.cond.spikes = 1;
            s.us.cond.stickyWeb = true;
            s.themStayStreak = 3;
            pin(s,
                {{search::Action::Move, "iceshard", 0, false},
                 {search::Action::Move, "swordsdance", 0, false},
                 {search::Action::Move, "knockoff", 0, false},
                 {search::Action::Move, "knockoff", 0, true},
                 {search::Action::Move, "", 0, false},
                 {search::Action::Switch, "", 1, false},
                 {search::Action::Switch, "", 2, false}},
                {0.10195930036554782, 0.099192857822071268, 0.24848356189634271,
                 0.24848356189634271, 0.098704498841531291, 0.10219616340550489,
                 0.10098005577265937});
        }

        {  // Profiled opponent, threatened context, stay streak.
            search::SimState s;
            s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
            s.them.mons.push_back(
                makeMon(dex, "Weavile", 80, {"iceshard", "swordsdance"}));
            s.them.mons.push_back(makeMon(dex, "Rotom-Wash", 80, {"hydropump"}));
            s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
            const std::vector<search::Action> acts = {
                {search::Action::Move, "iceshard", 0, false},
                {search::Action::Move, "swordsdance", 0, false},
                {search::Action::Switch, "", 1, false},
                {search::Action::Switch, "", 2, false}};
            pin(s, acts,
                {0.1702370668025405, 0.19490021144271025, 0.27607978285793605,
                 0.35878293889681317});
            s.themProfile.decisions = 20;
            s.themProfile.pivotRate = 0.6;
            s.themProfile.setupRate = 0.3;
            s.themProfile.statusRate = 0.05;
            pin(s, acts,
                {0.13058824287095955, 0.17180333134847839, 0.28907029383088295,
                 0.40853813194967914});
            s.themProfile.threatPivotRate = 0.0;
            s.themProfile.threatDecisions = 12;
            s.themStayStreak = 7;
            pin(s, acts,
                {0.14922375339796393, 0.32788172561012174, 0.22502913632803601,
                 0.29786538466387824});
        }
    }

    if (failures == 0) {
        std::printf("OK: policy prior checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
