// MCTS engine sanity: policy prefers the winning line, budget respected.
#include "bot/search/mcts.h"
#include "bot/search/net_features.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

#include "check.h"
#include "data/dex.h"
#include "fixtures.h"

using namespace bot;

// Suite-local spelling of the shared builder (tests/fixtures.h).
static search::SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                              std::vector<std::string> moves) {
    return fixtures::makeSimMon(dex, species, level, std::move(moves));
}

int main(int argc, char** argv) {
    std::optional<data::Dex> dexOpt = loadDexOrFail(argc, argv);
    if (!dexOpt) return 1;
    data::Dex& dex = *dexOpt;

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
        std::printf("800 ms budget took %lld ms\n", static_cast<long long>(ms));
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

    // --- Regret matching at the root: the calibrated mix. ---
    {
        // Matching pennies (we win on a match): the only equilibrium is 50/50.
        const std::vector<double> mp = mcts::regretMatchRow({{1.0, 0.0}, {0.0, 1.0}});
        CHECK(mp.size() == 2);
        CHECK(std::abs(mp[0] - 0.5) < 0.05 && std::abs(mp[1] - 0.5) < 0.05);
        // A strictly dominated row gets ~no mass; the dominant one nearly all.
        const std::vector<double> dom = mcts::regretMatchRow({{0.8, 0.7}, {0.3, 0.2}});
        CHECK(dom[0] > 0.95 && dom[1] < 0.05);
        // Rock-paper-scissors-shaped 3x3: uniform.
        const std::vector<double> rps =
            mcts::regretMatchRow({{0.5, 0.0, 1.0}, {1.0, 0.5, 0.0}, {0.0, 1.0, 0.5}});
        for (double p : rps) CHECK(std::abs(p - 1.0 / 3.0) < 0.06);
        // Degenerate inputs never crash or NaN.
        CHECK(mcts::regretMatchRow({}).empty());
        const std::vector<double> one = mcts::regretMatchRow({{0.3, 0.9}});
        CHECK(one.size() == 1 && std::abs(one[0] - 1.0) < 1e-9);
    }
    {
        // Root policy carries a normalized mix alongside the visit shares.
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        const auto policy = mcts::runSearch(s, dex, 300);
        double mixSum = 0;
        for (const auto& e : policy) {
            CHECK(e.mixProb >= 0.0 && e.mixProb <= 1.0);
            mixSum += e.mixProb;
        }
        CHECK(std::abs(mixSum - 1.0) < 1e-6);
    }

    // --- A simultaneous last-mon double KO goes to the side that fainted
    // last: Explosion takes its user first, so at 1v1 it loses the game. ---
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Electrode", 80, {"explosion"}));
        search::SimMon target = makeMon(dex, "Heatran", 80, {"splash"});
        target.c.hpPercent = 10;
        s.them.mons.push_back(target);
        const auto policy = mcts::runSearch(s, dex, 300);
        bool seen = false;
        for (const auto& e : policy) {
            if (e.action.kind == search::Action::Move && e.action.moveId == "explosion" &&
                !e.action.tera) {
                seen = true;
                CHECK(e.avgScore < 0.1);
            }
        }
        CHECK(seen);
    }

    // --- Legality key: a Choice lock, an Encore, a charge, a Taunt each
    // change the fingerprint, and so does whatever the useless-move filter
    // reads (full HP); an HP change short of that does not. ---
    {
        search::SimState s;
        search::SimMon tusk = makeMon(dex, "Great Tusk", 80, {"earthquake", "closecombat"});
        tusk.c.item = "choiceband";
        s.us.mons.push_back(tusk);
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons[0].c.hpPercent = 70;
        const uint64_t base = mcts::legalityKey(s);
        search::SimState full = s;
        full.them.mons[0].c.hpPercent = 100;
        CHECK(mcts::legalityKey(full) != base);
        search::SimState hp = s;
        hp.them.mons[0].c.hpPercent = 40;
        CHECK(mcts::legalityKey(hp) == base);
        search::SimState lock = s;
        lock.us.mons[0].choiceLock = "earthquake";
        CHECK(mcts::legalityKey(lock) != base);
        search::SimState knocked = lock;
        knocked.us.mons[0].c.itemGone = true;
        CHECK(mcts::legalityKey(knocked) != mcts::legalityKey(lock));
        search::SimState taunt = s;
        taunt.them.mons[0].tauntTurns = 2;
        CHECK(mcts::legalityKey(taunt) != base);
        search::SimState charge = s;
        charge.us.mons[0].chargingMove = "earthquake";
        CHECK(mcts::legalityKey(charge) != base);
    }

    // --- Step 7 (gate_tree_replacement): a forced-choice node appears
    // exactly when a faint leaves a bench to choose from. Their Heatran at
    // 1 HP dies to EQ turn 1 with two living bench mons behind it. ---
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}));
        search::SimMon dying = makeMon(dex, "Heatran", 80, {"magmastorm"});
        dying.c.hpPercent = 1;
        s.them.mons.push_back(dying);
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird"}));
        s.them.mons.push_back(makeMon(dex, "Excadrill", 80, {"ironhead"}));
        search::RootContext on;
        on.treeReplacement = true;
        mcts::SearchStats st;
        mcts::SearchOptions o;
        o.maxIterations = 400;
        o.seed = 3;
        o.stats = &st;
        const auto policy = mcts::runSearch(s, dex, o, nullptr, on);
        CHECK(!policy.empty() && st.iterations == 400);
        CHECK(st.replacementNodes > 0);
        // Flag off: the greedy physics replace inside the turn, no such node.
        mcts::SearchStats off;
        o.stats = &off;
        (void)mcts::runSearch(s, dex, o, nullptr, search::kNoRoot);
        CHECK(off.replacementNodes == 0);
        // Flag on with NO bench (a true 1v1): the faint ends the game, no
        // replacement is owed, no forced-choice node.
        search::SimState lone = s;
        lone.them.mons.resize(1);
        mcts::SearchStats none;
        o.stats = &none;
        (void)mcts::runSearch(lone, dex, o, nullptr, on);
        CHECK(none.replacementNodes == 0);
        // The output policy stays keyed by move: no pivot rows here, and
        // the two moves plus nothing else.
        CHECK(policy.size() == 2);
    }

    // --- Step 7: a pivot's targets are rows of the tree (Action::pivotTo)
    // and fold back into ONE root row per move. ---
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Scizor", 80, {"uturn", "bulletpunch"}));
        s.us.mons.push_back(makeMon(dex, "Slowbro", 80, {"scald"}));
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));
        // (Heatran only sets rocks: a Magma Storm would KO Scizor before the
        // slower U-turn ever fires.)
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"stealthrock"}));
        const std::vector<search::Action> rows = search::expandPivotTargets(
            {search::Action::move("uturn"), search::Action::move("bulletpunch")}, s.us);
        CHECK(rows.size() == 3);
        CHECK(rows[0].moveId == "uturn" && rows[0].pivotTo == 1);
        CHECK(rows[1].moveId == "uturn" && rows[1].pivotTo == 2);
        CHECK(rows[2].moveId == "bulletpunch" && rows[2].pivotTo == -1);
        // Two targets, two canonical keys; the plain move a third.
        CHECK(mcts::canonicalActionKey(rows[0], s.us) != mcts::canonicalActionKey(rows[1], s.us));
        CHECK(mcts::canonicalActionKey(rows[0], s.us) !=
              mcts::canonicalActionKey(search::Action::move("uturn"), s.us));
        search::RootContext on;
        on.treeReplacement = true;
        mcts::SearchOptions o;
        o.maxIterations = 300;
        o.seed = 5;
        const auto policy = mcts::runSearch(s, dex, o, nullptr, on);
        int uturnRows = 0;
        double weight = 0;
        for (const auto& e : policy) {
            weight += e.weight;
            if (e.action.moveId == "uturn") ++uturnRows;
        }
        CHECK(uturnRows == 1);  // folded (tera rows: Scizor has no tera here)
        CHECK(std::abs(weight - 300.0) < 1e-9);
        // The sim honours the chosen target: U-turn into slot 2 brings
        // Blissey in, not the greedy Slowbro/Blissey pick.
        search::Action toBlissey = search::Action::move("uturn");
        toBlissey.pivotTo = 2;
        const search::SimState next =
            search::simulateTurn(s, toBlissey, search::Action::move("stealthrock"), dex, nullptr);
        CHECK(next.us.active == 2);
    }

    // --- Step 7 (gate_shared_tree): canonical keys do not depend on the
    // move-list order; the shared tree pools K worlds, is deterministic
    // under a seed, and skips union actions illegal in the drawn world. ---
    {
        search::SimState a;
        a.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}));
        a.us.mons.push_back(makeMon(dex, "Slowbro", 80, {"scald"}));
        a.them.mons.push_back(makeMon(dex, "Heatran", 80, {"earthpower"}));
        search::SimState b = a;
        // Disjoint sets: every union row is illegal in one world — and world
        // B's own click is the weak one, so a tree that ignored legality
        // would reach for world A's Earth Power there.
        b.them.mons[0].moves = {"flashcannon"};
        // Keys: a move by symbol (+ tera), a switch by the slot's species.
        CHECK(mcts::canonicalActionKey(search::Action::move("earthpower"), a.them) ==
              mcts::canonicalActionKey(search::Action::move("earthpower"), b.them));
        CHECK(mcts::canonicalActionKey(search::Action::move("earthpower", true), a.them) !=
              mcts::canonicalActionKey(search::Action::move("earthpower"), a.them));
        CHECK(mcts::canonicalActionKey(search::Action::switchIn(1), a.us) ==
              mcts::canonicalActionKey(search::Action::switchIn(1), b.us));
        search::SimState c = a;
        c.us.mons[1] = makeMon(dex, "Blissey", 80, {"seismictoss"});
        CHECK(mcts::canonicalActionKey(search::Action::switchIn(1), a.us) !=
              mcts::canonicalActionKey(search::Action::switchIn(1), c.us));

        search::RootContext ca, cb;
        mcts::SearchOptions o;
        o.maxIterations = 400;
        o.seed = 9;
        mcts::SearchStats st;
        o.stats = &st;
        int iters = 0;
        const auto p1 = mcts::runSharedSearch({&a, &b}, {&ca, &cb}, dex, o, &iters);
        CHECK(iters == 400 && st.iterations == 400);
        // Their union at the root has both moves; each world sees one —
        // the other is skipped for that world's iterations.
        CHECK(st.illegalSkips > 0);
        CHECK(st.illegalPicks == 0);  // never a pick the drawn world cannot make
        double weight = 0, mix = 0;
        for (const auto& e : p1) {
            weight += e.weight;
            mix += e.mixProb;
        }
        CHECK(std::abs(weight - 400.0) < 1e-9);  // all iterations pooled in one table
        CHECK(std::abs(mix - 1.0) < 1e-6);
        // Determinism: the same seed reproduces the table exactly.
        mcts::SearchStats st2;
        o.stats = &st2;
        const auto p2 = mcts::runSharedSearch({&a, &b}, {&ca, &cb}, dex, o, &iters);
        CHECK(p1.size() == p2.size());
        bool same = p1.size() == p2.size();
        for (size_t i = 0; same && i < p1.size(); ++i) {
            same = p1[i].weight == p2[i].weight && p1[i].avgScore == p2[i].avgScore &&
                   p1[i].mixProb == p2[i].mixProb;
        }
        CHECK(same);
        // Identical worlds: nothing is ever illegal.
        mcts::SearchStats st3;
        o.stats = &st3;
        (void)mcts::runSharedSearch({&a, &a}, {&ca, &ca}, dex, o, &iters);
        CHECK(st3.illegalSkips == 0);
        // K = 1 through the shared entry point IS runSearch (same seed, same
        // table): the per-world tree is the shared tree with one world.
        const auto single = mcts::runSearch(a, dex, o, nullptr, ca);
        const auto shared1 = mcts::runSharedSearch({&a}, {&ca}, dex, o, nullptr);
        bool eq = single.size() == shared1.size();
        for (size_t i = 0; eq && i < single.size(); ++i) {
            eq = single[i].weight == shared1[i].weight && single[i].mixProb == shared1[i].mixProb;
        }
        CHECK(eq);
        // Root-parallel replicas: the total iteration count is the budget
        // and a fixed seed still reproduces the merged table.
        o.threads = 2;
        o.stats = nullptr;
        int it2 = 0;
        const auto t1 = mcts::runSharedSearch({&a, &b}, {&ca, &cb}, dex, o, &it2);
        CHECK(it2 == 400);
        const auto t2 = mcts::runSharedSearch({&a, &b}, {&ca, &cb}, dex, o, nullptr);
        bool sameT = t1.size() == t2.size();
        for (size_t i = 0; sameT && i < t1.size(); ++i) {
            sameT = t1[i].weight == t2[i].weight && t1[i].mixProb == t2[i].mixProb;
        }
        CHECK(sameT);
        double wt = 0;
        for (const auto& e : t1) wt += e.weight;
        CHECK(std::abs(wt - 400.0) < 1e-9);
    }

    // --- Step 7 (gate_interior_rm): regret matching takes over the descent
    // once a node's table is populated; the root mix stays a distribution. ---
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        s.us.mons.push_back(makeMon(dex, "Slowbro", 80, {"scald"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        mcts::SearchOptions o;
        o.maxIterations = 600;
        o.seed = 21;
        o.interiorRm = true;
        mcts::SearchStats st;
        o.stats = &st;
        const auto policy = mcts::runSearch(s, dex, o);
        CHECK(st.interiorRmPicks > 0);
        double mix = 0;
        for (const auto& e : policy) mix += e.mixProb;
        CHECK(std::abs(mix - 1.0) < 1e-6);
        mcts::SearchStats off;
        o.interiorRm = false;
        o.stats = &off;
        (void)mcts::runSearch(s, dex, o);
        CHECK(off.interiorRmPicks == 0);
    }

    // --- regretMatchWorlds: one answer for every world. Each world alone
    // wants its own gamble; together the safe third row is best. ---
    {
        const std::vector<std::vector<std::vector<double>>> worlds = {{{1.0}, {0.0}, {0.7}},
                                                                      {{0.0}, {1.0}, {0.7}}};
        const auto mix = mcts::regretMatchWorlds(worlds, {1.0, 1.0});
        CHECK(mix.size() == 3 && mix[2] > 0.95);
        const auto sure = mcts::regretMatchWorlds(worlds, {1.0, 0.0});
        CHECK(sure[0] > 0.95);
        const std::vector<std::vector<double>> rps = {{0.5, 0.0, 1.0}, {1.0, 0.5, 0.0}, {0.0, 1.0, 0.5}};
        const auto a = mcts::regretMatchRow(rps), b = mcts::regretMatchWorlds({rps}, {1.0});
        for (size_t i = 0; i < 3; ++i) CHECK(std::abs(a[i] - b[i]) < 1e-9);

        // solveJointRoot: a row one world lacks is its worst there, and every
        // world ends up carrying the same full mix.
        std::vector<std::vector<mcts::PolicyEntry>> policies(2);
        const auto entry = [](const char* id) {
            mcts::PolicyEntry e;
            e.action = search::Action::move(id);
            return e;
        };
        policies[0] = {entry("a"), entry("c")};
        policies[1] = {entry("b"), entry("c")};
        mcts::solveJointRoot(policies, {{{1, 3}, {{1.0}, {0.7}}}, {{2, 3}, {{1.0}, {0.7}}}}, {1.0, 1.0});
        CHECK(policies[0].size() == 3 && policies[1].size() == 3);
        for (const auto& p : policies) {
            double sum = 0;
            for (const auto& e : p) sum += e.mixProb;
            CHECK(std::abs(sum - 1.0) < 1e-9);
        }
    }

    // --- gate_shared_informed: a distribution over legal rows. ---
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        s.us.mons.push_back(makeMon(dex, "Slowbro", 80, {"scald"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        search::SimState other = s;
        other.them.mons[0] = makeMon(dex, "Heatran", 80, {"lavaplume", "earthpower"});
        mcts::SearchOptions o;
        o.maxIterations = 800;
        o.seed = 5;
        o.informedOpponent = true;
        for (const int threads : {1, 2}) {
            o.threads = threads;
            mcts::SearchStats st;
            o.stats = &st;
            const search::RootContext c;
            const auto policy = mcts::runSharedSearch({&s, &other}, {&c, &c}, dex, o);
            double mix = 0, visits = 0;
            for (const auto& e : policy) mix += e.mixProb, visits += e.weight;
            CHECK(std::abs(mix - 1.0) < 1e-6);
            CHECK(std::abs(visits - 800.0) < 1e-9);
            CHECK(st.illegalPicks == 0);
        }
    }

    // --- netInput: the two sides trade places with the board, the bench order
    // survives an active that is not first, a fainted mon leaves no trace. ---
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Slowbro", 80, {"scald"}));
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        s.us.active = 1;
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        s.them.mons.push_back(makeMon(dex, "Slowbro", 80, {"scald"}));
        s.them.mons[1].c.hpPercent = 0;
        s.them.cond.stealthRock = true;
        const auto vocab = search::NetVocab::fromDex(dex);
        search::NetInput a, b;
        search::netInput(s, dex, vocab, a);
        search::SimState swapped = s;
        std::swap(swapped.us, swapped.them);
        search::netInput(swapped, dex, vocab, b);
        for (size_t i = 0; i < 6; ++i) {
            CHECK(a.ids[i] == b.ids[i + 6] && a.mon[i] == b.mon[i + 6] && a.pair[i] == b.pair[i + 6]);
            CHECK(a.ids[i + 6] == b.ids[i] && a.mon[i + 6] == b.mon[i] && a.pair[i + 6] == b.pair[i]);
        }
        CHECK(a.side[0] == b.side[1] && a.side[1] == b.side[0] && a.field == b.field);
        CHECK(a.side[1][0] == 1.0f && a.side[0][0] == 0.0f);
        CHECK(a.team[0] == 1 && a.team[1] == 0 && a.team[2] == -1);
        CHECK(vocab.species[a.ids[0][0]] == "garchomp" && vocab.moves[a.ids[0][3]] == "earthquake");
        CHECK(a.team[7] == -1 && a.ids[7][0] == 0 && a.mon[7][0] == 0.0f && a.pair[0][1][0] == 0.0f);
        CHECK(a.pair[0][0][0] > 1.0f);  // Earthquake into Heatran
        CHECK(vocab.speciesOf("Terapagos-Terastal") == vocab.speciesOf("Terapagos") &&
              vocab.speciesOf("Terapagos") > 0);
    }

    return finishSuite("mcts");
}
