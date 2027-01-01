// golden-replay: a deterministic decision dump for behaviour-preserving
// refactors (master plan Step 2). Builds seeded synthetic positions from the
// randbats data, runs the evaluator, the maximin, both endgame solvers, the
// MCTS (fixed iterations, fixed seed) and the full SmartAgent pipeline
// (fixed iterations, seeded, MCTS engine) over them, and prints every root
// table and decision to a text file. Two builds of the tree are
// behaviour-identical iff their dumps are byte-identical:
//
//   golden-replay <data_dir> <out.txt> [--positions N] [--agent M] [--iters I]
//                 [--gates hand,tree,shared,rm,solverhidden,gko,finish]
//                 [--bench T [--benchpos K]]
//
// --gates: gate flags (docs/gates.md) turned ON for every stage that takes
// them — tree = gate_tree_replacement (solvers + MCTS), shared =
// gate_shared_tree, rm = gate_interior_rm (MCTS), solverhidden =
// gate_solver_hidden (the agent's stochastic-solver stage with an unrevealed
// opponent slot); and the heuristic stages fix36 retired: gko = gate_gko,
// finishrule / finishdiscipline / finish (both) = the finish rules, so
// `--gates hand` is the agent before 2026-12-22 and `--gates hand,gko,finish`
// the fix35 one. The flags-off dump is the
// behaviour pin of the shipped tree; a flags-on dump pins that flag's
// behaviour.
//
// The logged decisions.jsonl archive carries state summaries, not requests,
// so a replay of real positions is not reconstructible from it; this is the
// substitute the plan allows for. Positions are synthetic but exercise every
// pipeline stage (forced / gKO / finisher / sacks / solvers / MCTS / mix).

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/request.h"
#include "bot/agent/smart_agent.h"
#include "bot/search/endgame.h"
#include "bot/search/mcts.h"
#include "bot/search/search.h"
#include "data/dex.h"
#include "golden_positions.h"
#include "protocol/message.h"

using namespace bot;

namespace {

std::string key(const search::Action& a) {
    return a.kind == search::Action::Switch ? "s" + std::to_string(a.switchTo)
                                            : "m" + a.moveId.str() + (a.tera ? "T" : "");
}

using golden::Gen;  // the seeded position builders live in golden_positions.h

void dumpPolicy(std::FILE* f, const std::vector<mcts::PolicyEntry>& policy) {
    for (const auto& e : policy) {
        std::fprintf(f, "  %-24s w=%.0f avg=%.6f mix=%.6f\n", key(e.action).c_str(), e.weight,
                     e.avgScore, e.mixProb);
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
                     "usage: golden-replay <data_dir> <out.txt> [--positions N] "
                     "[--agent M] [--iters I]\n");
        return 2;
    }
    int positions = 300, agentPositions = 120, iters = 1500, benchThreads = 0, benchPos = 7;
    bool belief = false;  // --belief: gate_belief on for the agent positions (Step 7 pin)
    int seedOffset = 0;
    Gates gates;
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--belief")) {
            belief = true;
            continue;  // a bare flag
        }
        if (i + 1 >= argc) break;
        if (!std::strcmp(argv[i], "--gates")) {
            // Comma-separated names, each turning its flag ON.
            const std::string list = argv[i + 1];
            for (size_t pos = 0; pos <= list.size();) {
                const size_t comma = list.find(',', pos);
                const std::string name =
                    list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                if (name == "hand") gates = Gates::handRules();  // list it first
                if (name == "tree") gates.treeReplacement = true;
                if (name == "shared") gates.sharedTree = true;
                if (name == "informed") gates.sharedInformed = true;
                if (name == "joint") gates.jointRoot = true;
                if (name == "rm") gates.interiorRm = true;
                if (name == "solverhidden") gates.solverHidden = true;
                // fix36 retired stages ("finish" = both rules).
                if (name == "gko") gates.gko = true;
                if (name == "finishrule" || name == "finish") gates.finishRule = true;
                if (name == "finishdiscipline" || name == "finish") gates.finishDiscipline = true;
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
        }
        if (!std::strcmp(argv[i], "--positions")) positions = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--agent")) agentPositions = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--iters")) iters = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--bench")) benchThreads = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--benchpos")) benchPos = std::atoi(argv[i + 1]);
        // --seedoff N: shift the agent seeds (a same-model noise control for
        // the decision-flip metric: how many top rows change from the RNG
        // stream alone).
        if (!std::strcmp(argv[i], "--seedoff")) seedOffset = std::atoi(argv[i + 1]);
        ++i;
    }
    if (benchThreads > 0) positions = 0;  // --bench: only the one agent position
    data::Dex dex = data::Dex::load(argv[1]);
    std::FILE* f = std::fopen(argv[2], "wb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s\n", argv[2]);
        return 2;
    }

    // ---- Section A: search-level positions ----
    for (int k = 0; k < positions; ++k) {
        Gen g(dex, 1000u + static_cast<unsigned>(k));
        const search::SimState s = g.simState();
        std::fprintf(f, "# position %d\n", k);
        for (const auto& m : s.us.mons)
            std::fprintf(f, "  us %s hp=%d\n", m.c.species.str().c_str(), m.c.hpPercent);
        for (const auto& m : s.them.mons)
            std::fprintf(f, "  them %s hp=%d\n", m.c.species.str().c_str(), m.c.hpPercent);
        std::fprintf(f, "eval=%.6f census=%.6f\n", search::evaluate(s, dex),
                     search::activeSweepCensus(s, dex));
        std::mt19937 band(7u + k);
        search::RootContext ctx;
        ctx.treeReplacement = gates.treeReplacement;
        const search::SearchResult mm = search::bestAction(s, dex, 2, &band);
        std::fprintf(f, "maximin %s v=%.6f bestMove=%s v=%.6f\n", key(mm.action).c_str(), mm.value,
                     mm.hasBestMove ? key(mm.bestMove).c_str() : "-", mm.bestMoveValue);
        const size_t total = s.us.mons.size() + s.them.mons.size();
        if (total <= 3 && s.them.hiddenCount == 0) {
            const search::EndgameResult r = search::endgameSolve1v1(s, dex, 24, 0, ctx);
            std::fprintf(f, "solve1v1 solved=%d\n", r.solved ? 1 : 0);
            for (const auto& e : r.entries) {
                std::fprintf(f, "  %-24s %.6f\n", key(e.action).c_str(), e.value);
            }
        } else if (s.us.mons.size() <= 2 && s.them.mons.size() <= 2 && s.them.hiddenCount == 0) {
            const search::EndgameResult r = search::endgameSolve(s, dex, 14, 0, ctx);
            std::fprintf(f, "solve2v2 solved=%d\n", r.solved ? 1 : 0);
            for (const auto& e : r.entries) {
                std::fprintf(f, "  %-24s %.6f\n", key(e.action).c_str(), e.value);
            }
        }
        mcts::SearchOptions o;
        o.maxIterations = iters;
        o.seed = 77u + static_cast<unsigned>(k);
        o.interiorRm = gates.interiorRm;
        std::fprintf(f, "mcts\n");
        dumpPolicy(f, mcts::runSearch(s, dex, o, nullptr, ctx));
    }

    // ---- Section B: agent-level positions (the whole choose() pipeline) ----
    for (int k = 0; k < agentPositions; ++k) {
        Gen g(dex, 5000u + static_cast<unsigned>(k));
        battle::Request req;
        battle::BattleState state;
        golden::buildAgentPosition(g, dex, k, req, state);
        if (belief) {
            // gate_belief dump (Step 7): the state carries the live beliefs
            // (rebuilt from the same frame) and the agent samples from them.
            state.setDex(&dex);
            state.setRequest(req);
        }

        SmartAgentOptions ao;
        ao.gates.belief = belief;
        ao.useMcts = true;
        ao.sampleWorlds = 2;
        ao.searchIterations = std::max(200, iters / 3);
        ao.searchThreads = 1;
        ao.seed = 900u + static_cast<unsigned>(k + seedOffset);
        ao.gates = gates;
        ao.gates.belief = belief;
        if (benchThreads > 0 && k < benchPos) continue;
        if (benchThreads > 0) {
            // --bench T [--benchpos K]: one production-budget decision (6 s,
            // 8 worlds) on agent position K with T threads; wall clock to
            // stdout, per-world iterations via MCTS_ITER_LOG on stderr.
            ao.searchIterations = 0;
            ao.searchTimeMs = 6000;
            ao.sampleWorlds = 8;
            ao.searchThreads = benchThreads;
            SmartAgent bench(dex, ao);
            const auto t0 = std::chrono::steady_clock::now();
            const std::string choice = bench.choose(req, state);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
            int totalIterations = 0;
            for (int it : bench.readout().worldIterations) totalIterations += it;
            std::printf("bench threads=%d choice=%s reason=%s wall=%lldms iterations=%d\n",
                        benchThreads, choice.c_str(), bench.readout().reason.c_str(),
                        static_cast<long long>(ms), totalIterations);
            std::fclose(f);
            return 0;
        }
        SmartAgent agent(dex, ao);
        std::fprintf(f, "# agent %d\n", k);
        for (const auto& slot : req.team) {
            std::fprintf(f, "  us %s %s%s\n", slot.details.c_str(), slot.condition.c_str(),
                         slot.active ? " *" : "");
        }
        for (const auto& m : state.opponentTeam()) {
            std::fprintf(f, "  them %s hp=%d\n", m.species.c_str(), m.hpPercent());
        }
        const std::string choice = agent.choose(req, state);
        const DecisionReadout& r = agent.readout();
        std::fprintf(f, "choice=%s reason=%s v=%.6f d=%.6f pwin=%.6f tera=%d/%s\n", choice.c_str(),
                     r.reason.c_str(), r.v.value_or(0.0), r.d.value_or(0.0), r.pwin,
                     r.teraProposed ? 1 : 0, r.teraClause.c_str());
        std::fprintf(f, "stage=%s chosen=%s vetoed=", toString(r.stage), r.chosenKey.c_str());
        for (size_t i : r.vetoedSwitches) std::fprintf(f, "%zu,", i);
        std::fprintf(f, "\n");
        for (const auto& c : r.candidates) {
            std::fprintf(f, "  %-24s visits=%.0f mix=%.6f avg=%.6f |", c.key.c_str(), c.visits,
                         c.mixProb, c.avgScore);
            for (const auto& w : c.worlds) {
                std::fprintf(f, " %.0f/%.6f/%.6f", w.visits, w.avgScore, w.mixProb);
            }
            std::fprintf(f, "\n");
        }
    }
    std::fclose(f);
    std::printf("wrote %s (%d positions, %d agent positions)\n", argv[2], positions,
                agentPositions);
    return 0;
}
