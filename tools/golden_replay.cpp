// golden-replay: a deterministic decision dump for behaviour-preserving
// refactors (master plan Step 2). Builds seeded synthetic positions from the
// randbats data, runs the evaluator, the maximin, both endgame solvers, the
// MCTS (fixed iterations, fixed seed) and the full SmartAgent pipeline
// (fixed iterations, seeded, MCTS engine) over them, and prints every root
// table and decision to a text file. Two builds of the tree are
// behaviour-identical iff their dumps are byte-identical:
//
//   golden-replay <data_dir> <out.txt> [--positions N] [--agent M] [--iters I]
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
#include "protocol/message.h"

using namespace bot;

namespace {

std::string key(const search::Action& a) {
    return a.kind == search::Action::Switch ? "s" + std::to_string(a.switchTo)
                                            : "m" + a.moveId + (a.tera ? "T" : "");
}

struct Gen {
    const data::Dex& dex;
    std::vector<std::string> ids;  // sorted randbats species ids
    std::mt19937 rng;

    Gen(const data::Dex& d, unsigned seed) : dex(d), rng(seed) {
        for (const auto& [id, set] : dex.allRandbats()) {
            if (dex.species(id) && !set.roles.empty()) ids.push_back(id);
        }
        std::sort(ids.begin(), ids.end());
    }
    int uni(int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); }
    bool coin(double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; }

    struct Pick {
        const data::Species* sp;
        const data::RandbatsSet* set;
        std::vector<std::string> moves;
    };
    Pick pick(int nMoves) {
        const std::string& id = ids[uni(0, static_cast<int>(ids.size()) - 1)];
        Pick p{dex.species(id), dex.randbats(id), {}};
        std::vector<std::string> pool = p.set->allMoves();
        std::shuffle(pool.begin(), pool.end(), rng);
        pool.resize(std::min<size_t>(pool.size(), nMoves));
        p.moves = pool;
        return p;
    }
    battle::Boosts boosts() {
        battle::Boosts b;
        if (coin(0.3)) b.atk = uni(-2, 3);
        if (coin(0.2)) b.spa = uni(-2, 3);
        if (coin(0.2)) b.def = uni(-1, 2);
        if (coin(0.2)) b.spe = uni(-1, 2);
        return b;
    }
    std::string status() {
        if (!coin(0.2)) return "";
        const char* s[] = {"brn", "par", "psn", "tox", "slp"};
        return s[uni(0, 4)];
    }
    search::SimMon simMon(bool active) {
        const Pick p = pick(uni(2, 4));
        search::SimMon m;
        m.c.level = p.set->level;
        m.c.species = p.sp->name;
        m.c.types = p.sp->types;
        m.c.stats = battle::calc::estimateRandbatsStats(p.sp->baseStats, p.set->level);
        m.c.nfe = p.sp->nfe;
        m.c.weightKg = p.sp->weightkg;
        m.c.hpPercent = coin(0.3) ? 100 : uni(3, 100);
        m.moves = p.moves;
        if (active) {
            m.c.boosts = boosts();
            m.c.status = status();
        }
        if (!p.set->roles[0].items.empty() && coin(0.5)) {
            m.c.item = p.set->roles[0].items[0];
            std::transform(m.c.item.begin(), m.c.item.end(), m.c.item.begin(), [](char ch) {
                return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
            });
            m.c.item.erase(std::remove(m.c.item.begin(), m.c.item.end(), ' '), m.c.item.end());
        }
        return m;
    }
    search::SimState simState() {
        search::SimState s;
        const int nu = uni(1, 3), nt = uni(1, 3);
        for (int i = 0; i < nu; ++i) s.us.mons.push_back(simMon(i == 0));
        for (int i = 0; i < nt; ++i) s.them.mons.push_back(simMon(i == 0));
        if (coin(0.3)) s.them.hiddenCount = uni(1, 2);
        if (coin(0.15)) s.us.cond.stealthRock = true;
        if (coin(0.15)) s.them.cond.stealthRock = true;
        if (coin(0.2)) s.us.teraAvailable = true;
        if (coin(0.1)) s.weather = "sunnyday";
        s.turn = uni(1, 30);
        return s;
    }
};

void dumpPolicy(std::FILE* f, const std::vector<mcts::PolicyEntry>& policy) {
    for (const auto& e : policy) {
        std::fprintf(f, "  %-24s w=%.0f avg=%.6f mix=%.6f\n", key(e.action).c_str(), e.weight,
                     e.avgScore, e.mixProb);
    }
}

battle::TeamSlot makeSlot(const data::Dex& dex, const std::string& species, int level,
                          std::vector<std::string> moves, int hpPercent, bool active) {
    battle::TeamSlot slot;
    slot.ident = "p1: " + species;
    slot.details = species + ", L" + std::to_string(level);
    battle::calc::Stats stats;
    if (const data::Species* s = dex.species(species)) {
        stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
    }
    slot.stats = {stats.atk, stats.def, stats.spa, stats.spd, stats.spe};
    const int maxHp = stats.hp > 0 ? stats.hp : 100;
    slot.condition = hpPercent <= 0
                         ? "0 fnt"
                         : std::to_string(maxHp * hpPercent / 100) + "/" + std::to_string(maxHp);
    slot.active = active;
    slot.moves = std::move(moves);
    return slot;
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
    for (int i = 3; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--positions")) positions = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--agent")) agentPositions = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--iters")) iters = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--bench")) benchThreads = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--benchpos")) benchPos = std::atoi(argv[i + 1]);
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
            std::fprintf(f, "  us %s hp=%d\n", m.c.species.c_str(), m.c.hpPercent);
        for (const auto& m : s.them.mons)
            std::fprintf(f, "  them %s hp=%d\n", m.c.species.c_str(), m.c.hpPercent);
        std::fprintf(f, "eval=%.6f census=%.6f\n", search::evaluate(s, dex),
                     search::activeSweepCensus(s, dex));
        std::mt19937 band(7u + k);
        const search::SearchResult mm = search::bestAction(s, dex, 2, &band);
        std::fprintf(f, "maximin %s v=%.6f bestMove=%s v=%.6f\n", key(mm.action).c_str(), mm.value,
                     mm.hasBestMove ? key(mm.bestMove).c_str() : "-", mm.bestMoveValue);
        const size_t total = s.us.mons.size() + s.them.mons.size();
        if (total <= 3 && s.them.hiddenCount == 0) {
            const search::EndgameResult r = search::endgameSolve1v1(s, dex, 24, 0);
            std::fprintf(f, "solve1v1 solved=%d\n", r.solved ? 1 : 0);
            for (const auto& e : r.entries) {
                std::fprintf(f, "  %-24s %.6f\n", key(e.action).c_str(), e.value);
            }
        } else if (s.us.mons.size() <= 2 && s.them.mons.size() <= 2 && s.them.hiddenCount == 0) {
            const search::EndgameResult r = search::endgameSolve(s, dex, 14, 0);
            std::fprintf(f, "solve2v2 solved=%d\n", r.solved ? 1 : 0);
            for (const auto& e : r.entries) {
                std::fprintf(f, "  %-24s %.6f\n", key(e.action).c_str(), e.value);
            }
        }
        mcts::SearchOptions o;
        o.maxIterations = iters;
        o.seed = 77u + static_cast<unsigned>(k);
        std::fprintf(f, "mcts\n");
        dumpPolicy(f, mcts::runSearch(s, dex, o));
    }

    // ---- Section B: agent-level positions (the whole choose() pipeline) ----
    for (int k = 0; k < agentPositions; ++k) {
        Gen g(dex, 5000u + static_cast<unsigned>(k));
        battle::Request req;
        const int nOurs = g.uni(1, 4);
        std::string frame = ">battle-gen9randombattle-golden" + std::to_string(k) + "\n";
        frame += "|player|p1|ourbot|169|\n";
        for (int i = 0; i < nOurs; ++i) {
            const Gen::Pick p = g.pick(4);
            const int hp =
                i == 0 ? (g.coin(0.3) ? 100 : g.uni(3, 100)) : (g.coin(0.15) ? 0 : g.uni(10, 100));
            req.team.push_back(makeSlot(dex, p.sp->name, p.set->level, p.moves, hp, i == 0));
            if (i == 0) {
                frame += "|switch|p1a: " + p.sp->name + "|" + p.sp->name + ", L" +
                         std::to_string(p.set->level) + "|100/100\n";
                for (const auto& mid : p.moves) req.moves.push_back({mid, mid, 16, false});
                if (g.coin(0.4) && !p.sp->types.empty()) req.teraType = p.sp->types[0];
            }
        }
        // A third of the positions reveal the whole opposing team with most
        // of it fainted: the endgame solvers only qualify at hidden == 0.
        const bool endgame = g.coin(0.33);
        const int nTheirs = endgame ? 6 : g.uni(1, 3);
        for (int i = 0; i < nTheirs; ++i) {
            const Gen::Pick p = g.pick(2);
            const std::string tag = "p2a: Foe" + std::to_string(i);
            frame += "|switch|" + tag + "|" + p.sp->name + ", L" + std::to_string(p.set->level) +
                     "|100/100\n";
            if (const data::MoveData* md = dex.move(p.moves[0]); md && g.coin(0.6)) {
                frame += "|move|" + tag + "|" + md->name + "|p1a: X\n";
            }
            if (i + 1 < nTheirs) {
                if (endgame ? i < 4 || g.coin(0.5) : g.coin(0.3)) {
                    frame += "|faint|" + tag + "\n";
                } else {
                    frame += "|-damage|" + tag + "|" + std::to_string(g.uni(5, 95)) + "/100\n";
                }
            } else {
                if (g.coin(0.6))
                    frame += "|-damage|" + tag + "|" + std::to_string(g.uni(3, 99)) + "/100\n";
                if (g.coin(0.25))
                    frame += "|-boost|" + tag + "|atk|" + std::to_string(g.uni(1, 3)) + "\n";
                if (g.coin(0.15)) frame += "|-boost|" + tag + "|spa|2\n";
            }
        }
        if (g.coin(0.2)) frame += "|-sidestart|p1: ourbot|move: Stealth Rock\n";
        frame += "|turn|" + std::to_string(g.uni(1, 25)) + "\n";
        battle::BattleState state;
        for (const auto& msg : protocol::parseFrame(frame)) state.observe(msg, "ourbot");

        SmartAgentOptions ao;
        ao.useMcts = true;
        ao.sampleWorlds = 2;
        ao.searchIterations = std::max(200, iters / 3);
        ao.searchThreads = 1;
        ao.seed = 900u + static_cast<unsigned>(k);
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
