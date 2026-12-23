// policy-featurize: replay-extract schema-2 imitation rows (JSONL) -> the im2
// policy net's per-candidate 47-feature training rows, using the EXACT
// feature builder live inference uses (bot/eval/policy_features.cpp) so the
// train and serve featurizers can never drift apart again.
//
// Usage:
//   policy-featurize --rows archive/ml/imitation_rows_v3.jsonl --data-dir data
//                    -o features.jsonl --tables tables.json [--train-pct 80]
//
// Candidate set per decision, mirroring what live inference scores (the live
// bot scores THEIR actions over the randbats role-union pool + revealed
// bench; a replay row's actor moveset is likewise unknown, so the pool union
// IS the honest candidate space):
//   - every move id in the acting species' randbats role-union pool
//     (dex.randbats(species)->allMoves(), role order), then
//   - one switch per ourBenchDetail entry (row order: revealed teammates
//     first with observed HP/status, then never-revealed roster mons at
//     100%/no status).
// The chosen action must resolve to one of those candidates.
//
// Split: deterministic FNV-1a 64-bit hash of the replay id, mod 100 <
// train-pct (default 80) -> train. Whole replays land on one side so a
// game's decisions can never straddle the split.
//
// Two passes over the eligible rows:
//   1. Population prior tables from TRAIN rows' CHOSEN actions only:
//      species|m|moveid / species|s|targetid counts (sp_act, thresholded at
//      count >= 5 like the exported header), species decision totals
//      (sp_tot), switch-target popularity (sw_pop), move popularity
//      (mv_pop) — the last three unthresholded.
//   2. Feature emission with those tables. TRAIN rows get the leave-one-out
//      debias: the row's own contribution (1 count on its chosen sp_act
//      pair, 1 on its species' sp_tot, 1 on its chosen action's
//      sw_pop/mv_pop) is subtracted before the pr_* features are computed,
//      clamped at 0. The >= 5 threshold is applied to the TABLE (exactly the
//      lookup live inference performs against the baked header); LOO then
//      subtracts from the retrieved value. Held-out rows use the tables
//      as-is — the serve-time semantics.
//
// Dropped rows (counted on stderr): forced actions (rule-compelled, not
// reads), rows with no active species (mid-faint snapshots), actors with no
// randbats entry (Zoroark-disguise artifacts, transformed mons), chosen
// moves outside the pool union (Struggle, called moves, Ditto/Zoroark
// attribution), chosen switch targets missing from the bench.
//
// Output row JSON (one per eligible decision):
//   {"replay": id, "rating": n, "split": "train"|"test", "chosen": idx,
//    "cands": [action ids...], "feats": [[47 floats]...]}
// Tables JSON: {"sp_act": {...}, "sp_tot": {...}, "sw_pop": {...},
//               "mv_pop": {...}, "meta": {...}} for the exporter.

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "bot/eval/policy_features.h"
#include "data/dex.h"
#include "util/ids.h"

using nlohmann::json;
using namespace bot;

namespace {

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

struct BenchMon {
    std::string species;  // display name from the row
    std::string sid;      // toId
    int hpPct = 100;
    std::string status;
};

// One eligible decision, parsed once and reused by both passes.
struct Row {
    std::string replay;
    int rating = 0;
    bool train = false;
    policy::DecisionView view;
    std::vector<std::string> poolMoves;  // move candidates (ids, pool order)
    std::vector<BenchMon> bench;         // switch candidates (row order)
    bool chosenIsSwitch = false;
    std::string chosenId;  // move id, or switch target species id
    int chosenIdx = -1;    // into poolMoves + bench
};

// Train-split count tables (pass 1 output).
class TrainTables final : public policy::PriorTables {
public:
    std::unordered_map<std::string, int> spAct;  // thresholded at kThreshold
    std::unordered_map<std::string, int> spTotM, swPopM, mvPopM;
    static constexpr int kThreshold = 5;

    static std::string key(const std::string& sp, const std::string& act, bool sw) {
        return sp + (sw ? "|s|" : "|m|") + act;
    }
    int spActCount(const std::string& sp, const std::string& act, bool sw) const override {
        auto it = spAct.find(key(sp, act, sw));
        return it == spAct.end() ? 0 : it->second;
    }
    int spTot(const std::string& sp) const override {
        auto it = spTotM.find(sp);
        return it == spTotM.end() ? 0 : it->second;
    }
    int swPop(const std::string& sp) const override {
        auto it = swPopM.find(sp);
        return it == swPopM.end() ? 0 : it->second;
    }
    int mvPop(const std::string& mv) const override {
        auto it = mvPopM.find(mv);
        return it == mvPopM.end() ? 0 : it->second;
    }
};

// Leave-one-out view of the train tables for ONE train row: subtracts the
// row's own contribution from every count it incremented, clamped at 0.
class LooTables final : public policy::PriorTables {
public:
    LooTables(const TrainTables& base, const Row& row)
        : base_(base),
          sp_(util::toId(row.view.actSpecies)),
          act_(row.chosenId),
          isSw_(row.chosenIsSwitch) {}

    int spActCount(const std::string& sp, const std::string& act, bool sw) const override {
        int c = base_.spActCount(sp, act, sw);
        if (sp == sp_ && sw == isSw_ && act == act_) --c;
        return c < 0 ? 0 : c;
    }
    int spTot(const std::string& sp) const override {
        int c = base_.spTot(sp);
        if (sp == sp_) --c;
        return c < 0 ? 0 : c;
    }
    int swPop(const std::string& sp) const override {
        int c = base_.swPop(sp);
        if (isSw_ && sp == act_) --c;
        return c < 0 ? 0 : c;
    }
    int mvPop(const std::string& mv) const override {
        int c = base_.mvPop(mv);
        if (!isSw_ && mv == act_) --c;
        return c < 0 ? 0 : c;
    }

private:
    const TrainTables& base_;
    std::string sp_, act_;
    bool isSw_;
};

struct Drops {
    long forced = 0, noActive = 0, noRandbats = 0, moveNotInPool = 0, switchNotInBench = 0,
         badSchema = 0;
};

}  // namespace

int main(int argc, char** argv) {
    std::string rowsPath, dataDir = "data", outPath, tablesPath;
    int trainPct = 80;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--rows")
            rowsPath = next("--rows");
        else if (arg == "--data-dir")
            dataDir = next("--data-dir");
        else if (arg == "-o")
            outPath = next("-o");
        else if (arg == "--tables")
            tablesPath = next("--tables");
        else if (arg == "--train-pct")
            trainPct = std::atoi(next("--train-pct").c_str());
        else {
            std::fprintf(stderr, "unknown arg %s\n", arg.c_str());
            std::exit(2);
        }
    }
    if (rowsPath.empty() || outPath.empty() || tablesPath.empty()) {
        std::fprintf(stderr,
                     "usage: policy-featurize --rows rows.jsonl --data-dir data "
                     "-o features.jsonl --tables tables.json [--train-pct 80]\n");
        return 2;
    }
    if (trainPct <= 0 || trainPct >= 100) {
        std::fprintf(stderr, "--train-pct must be in (0, 100)\n");
        return 2;
    }

    const data::Dex dex = data::Dex::load(dataDir);

    std::ifstream in(rowsPath, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot open %s\n", rowsPath.c_str());
        return 2;
    }

    // Parse + filter once; both passes run over `rows`.
    std::vector<Row> rows;
    Drops drops;
    long total = 0, trainRows = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        ++total;
        json j = json::parse(line);
        if (j.value("schema", 0) != 2) {
            ++drops.badSchema;
            continue;
        }
        const json& action = j.at("action");
        if (action.value("forced", false)) {
            ++drops.forced;
            continue;
        }
        const json& st = j.at("state");
        const json& ourA = st.at("ourActive");
        const std::string actSpecies = ourA.value("species", "");
        if (actSpecies.empty()) {
            ++drops.noActive;
            continue;
        }
        const std::string actSid = util::toId(actSpecies);
        const data::RandbatsSet* rb = dex.randbats(actSid);
        if (rb == nullptr) {
            ++drops.noRandbats;
            continue;
        }

        Row r;
        r.replay = j.value("replay", "");
        r.rating = j.value("rating", 0);
        r.train = fnv1a64(r.replay) % 100 < static_cast<uint64_t>(trainPct);

        const json& oppA = st.at("oppActive");
        r.view.actSpecies = actSpecies;
        r.view.actHpPct = ourA.value("hpPct", 100);
        r.view.actStatus = ourA.value("status", "");
        r.view.actBoostSum = ourA.value("boostsSum", 0);
        r.view.actLastMove = st.value("ourLastMove", "");
        r.view.oppSpecies = oppA.value("species", "");
        r.view.oppHpPct = oppA.value("hpPct", 100);
        r.view.oppBoostSum = oppA.value("boostsSum", 0);
        r.view.oppLastMove = st.value("oppLastMove", "");
        r.view.actAlive = st.value("ourAlive", 6);
        r.view.oppAlive = st.value("oppAlive", 6);
        r.view.turn = j.value("turn", 0);
        r.view.hazAct = st.value("hazOur", 0.0);
        r.view.hazOpp = st.value("hazOpp", 0.0);

        r.poolMoves = rb->allMoves();
        for (const json& b : st.value("ourBenchDetail", json::array())) {
            BenchMon bm;
            bm.species = b.value("species", "");
            bm.sid = util::toId(bm.species);
            bm.hpPct = b.value("hpPct", 100);
            bm.status = b.value("status", "");
            r.bench.push_back(std::move(bm));
        }

        r.chosenIsSwitch = action.value("kind", "") == "switch";
        r.chosenId = util::toId(action.value("id", ""));
        if (r.chosenIsSwitch) {
            for (size_t i = 0; i < r.bench.size(); ++i) {
                if (r.bench[i].sid == r.chosenId) {
                    r.chosenIdx = static_cast<int>(r.poolMoves.size() + i);
                    break;
                }
            }
            if (r.chosenIdx < 0) {
                ++drops.switchNotInBench;
                continue;
            }
        } else {
            for (size_t i = 0; i < r.poolMoves.size(); ++i) {
                if (r.poolMoves[i] == r.chosenId) {
                    r.chosenIdx = static_cast<int>(i);
                    break;
                }
            }
            if (r.chosenIdx < 0) {
                ++drops.moveNotInPool;
                continue;
            }
        }
        if (r.train) ++trainRows;
        rows.push_back(std::move(r));
    }

    // Pass 1: train-split prior tables from chosen actions.
    TrainTables tables;
    long pairsTotal = 0;
    {
        std::unordered_map<std::string, int> rawSpAct;
        for (const Row& r : rows) {
            if (!r.train) continue;
            const std::string sp = util::toId(r.view.actSpecies);
            ++rawSpAct[TrainTables::key(sp, r.chosenId, r.chosenIsSwitch)];
            ++tables.spTotM[sp];
            if (r.chosenIsSwitch)
                ++tables.swPopM[r.chosenId];
            else
                ++tables.mvPopM[r.chosenId];
        }
        pairsTotal = static_cast<long>(rawSpAct.size());
        for (const auto& [k, c] : rawSpAct) {
            if (c >= TrainTables::kThreshold) tables.spAct.emplace(k, c);
        }
    }

    // Pass 2: features.
    std::ofstream out(outPath, std::ios::binary);
    if (!out) {
        std::fprintf(stderr, "cannot open output %s\n", outPath.c_str());
        return 2;
    }
    std::string buf;
    char head[128];
    char num[40];
    double f[policy::kFeatureCount];
    for (const Row& r : rows) {
        const policy::DecisionContext ctx = policy::makeDecisionContext(r.view, dex);
        const LooTables loo(tables, r);
        const policy::PriorTables& t = r.train ? static_cast<const policy::PriorTables&>(loo)
                                               : static_cast<const policy::PriorTables&>(tables);

        buf.clear();
        buf += "{\"replay\":";
        buf += json(r.replay).dump();
        std::snprintf(head, sizeof head, ",\"rating\":%d,\"split\":\"%s\",\"chosen\":%d", r.rating,
                      r.train ? "train" : "test", r.chosenIdx);
        buf += head;
        buf += ",\"cands\":[";
        bool first = true;
        for (const std::string& m : r.poolMoves) {
            if (!first) buf += ',';
            first = false;
            buf += json("m:" + m).dump();
        }
        for (const BenchMon& b : r.bench) {
            if (!first) buf += ',';
            first = false;
            buf += json("s:" + b.sid).dump();
        }
        buf += "],\"feats\":[";
        first = true;
        auto emit = [&]() {
            if (!first) buf += ',';
            first = false;
            buf += '[';
            for (int i = 0; i < policy::kFeatureCount; ++i) {
                if (i) buf += ',';
                std::snprintf(num, sizeof num, "%.9g", f[i]);
                buf += num;
            }
            buf += ']';
        };
        // One view reused across the loop: a fresh CandidateView per
        // iteration trips GCC's std::string -Wmaybe-uninitialized at -O3.
        policy::CandidateView moveCand;
        moveCand.isSwitch = false;
        for (const std::string& m : r.poolMoves) {
            moveCand.moveId = m;
            policy::candidateFeatures(ctx, moveCand, dex, t, f);
            emit();
        }
        policy::CandidateView switchCand;  // reused: see moveCand above
        switchCand.isSwitch = true;
        for (const BenchMon& b : r.bench) {
            switchCand.tgtSpecies = b.species;
            switchCand.tgtHpPct = b.hpPct;
            switchCand.tgtStatus = b.status;
            policy::candidateFeatures(ctx, switchCand, dex, t, f);
            emit();
        }
        buf += "]}\n";
        out << buf;
    }
    out.close();

    // Tables for the exporter.
    {
        json meta = {{"threshold", TrainTables::kThreshold},
                     {"pairs_kept", tables.spAct.size()},
                     {"pairs_total", pairsTotal},
                     {"train_rows", trainRows},
                     {"rows_emitted", rows.size()},
                     {"train_pct", trainPct}};
        json tj = {{"sp_act", tables.spAct},
                   {"sp_tot", tables.spTotM},
                   {"sw_pop", tables.swPopM},
                   {"mv_pop", tables.mvPopM},
                   {"meta", std::move(meta)}};
        std::ofstream tout(tablesPath, std::ios::binary);
        if (!tout) {
            std::fprintf(stderr, "cannot open tables %s\n", tablesPath.c_str());
            return 2;
        }
        tout << tj.dump(1) << '\n';
    }

    std::fprintf(stderr,
                 "rows=%ld emitted=%ld (train=%ld test=%ld)\n"
                 "dropped: forced=%ld noActive=%ld noRandbats=%ld "
                 "moveNotInPool=%ld switchNotInBench=%ld badSchema=%ld\n"
                 "sp_act pairs: %zu kept of %ld (>= %d)\n",
                 total, static_cast<long>(rows.size()), trainRows,
                 static_cast<long>(rows.size()) - trainRows, drops.forced, drops.noActive,
                 drops.noRandbats, drops.moveNotInPool, drops.switchNotInBench, drops.badSchema,
                 tables.spAct.size(), pairsTotal, TrainTables::kThreshold);
    return 0;
}
