// selfplay: a full-game driver over the internal turn model (master plan Step
// 8 / architecture review 4a). Two agents play gen9randombattle games from
// team generation to the last faint, every turn resolved by the SAMPLED-mode
// simulator (`search::simulateTurn` with an rng), each agent seeing only what
// a real game reveals: its own side comes from a synthetic |request|, the
// opponent's side from a synthetic protocol stream (|switch|, |move|,
// |-damage|, |-status|, |-boost|, |faint|, hazards, weather, ...) fed to a
// BattleState exactly as the live bot's would be. Each agent runs its own
// world sampling and its own search on top of that view, so nothing here is
// oracle knowledge.
//
//   selfplay --data <dir> --games N --seed S [--agent-a mcts|smart|random]
//            [--agent-b ...] [--iterations K] [--worlds W] [--time-ms T]
//            [--threads T] [--max-turns 200] [--quick] [--verbose]
//            [--iterations-b K] (B searches K per world, for scaling curves)
//            [--dump-game I] [--gates-a LIST] [--gates-b LIST] [--endgame N]
//
// --endgame N: two identical quick agents play until N mons are left alive in
// total, then A and B take over. Every position is played twice with the sides
// traded, so a small endgame edge shows up in far fewer games.
//
// --gates-a / --gates-b: comma-separated gate flags to turn ON for that agent
// (docs/gates.md): the Step 7 search flags tree (gate_tree_replacement),
// shared (gate_shared_tree), rm (gate_interior_rm), solverhidden
// (gate_solver_hidden), and the heuristic stages retired by fix36 — gko
// (gate_gko), finishrule (gate_finish_rule), finishdiscipline
// (gate_finish_discipline), finish = both finish rules. Empty = the shipped
// defaults; `gko,finish` = the fix35 behaviour.
//
// Deterministic under (seed, iterations > 0): game g uses rng seed(S, g),
// agent A seed(S, g) + 1, agent B seed(S, g) + 2, and the per-thread schedule
// does not touch any of them, so `--threads 8` and `--threads 1` produce the
// same record. Prints the W-L-T record with an exact two-sided binomial p
// (ties dropped) and the throughput; `--quick` is the ctest smoke mode.
//
// What it measures: a regression gate for search / evaluation / simulator
// changes ("did the new build stop beating the old one under the same
// model?"). It cannot see the exploitability axis (humans adapt; the pool and
// this driver do not), and it inherits every simulator gap listed in
// docs/internal/audit-2026-08-26.md — a change that fixes the model can read as a
// loss here. Known driver artifacts: post-faint / post-pivot replacements
// are first brought in greedily by the simulator and then overridden by the
// agent's pick (a greedy Intimidate / weather entry that was overridden
// still happened); item reveals are approximated (Leftovers / Life Orb / Air
// Balloon announce, the rest stay hidden until consumed).
//
// Team generation: battle::sampleHiddenTeam with nothing revealed — the
// world sampler's port of the generator's team rules (species prior per
// family, type / weakness caps, one SR + one Web setter, <= 1 Tera Blast).
// Not the generator itself: role weights, level tables and the per-species
// move-pool quirks are as good as data/gen9randombattle.json.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/opponent_model.h"
#include "battle/request.h"
#include "bot/agent/smart_agent.h"
#include "bot/search/learned_eval.h"
#include "bot/search/net_features.h"
#include "bot/search/value_net.h"
#include "bot/search/search.h"
#include "bot/search/search_internal.h"
#include "data/dex.h"
#include "util/big_thread.h"
#include "protocol/message.h"

using namespace bot;

namespace {

struct Options {
    std::string dataDir = "data";
    std::string dumpNet;   // --dump-net FILE: whole positions for the value network, plus
                           // FILE.json with the layout (tools/ml/train_net.py)
    std::string dumpEval;  // --dump-eval FILE: position features + result, for fit_eval.py
    int games = 100;
    unsigned seed = 1;
    int firstGame = 0;  // --first-game N: play games N.. of the seed's schedule
    std::string agentA = "mcts";
    std::string agentB = "mcts";
    std::string gatesA;  // Step 7 flags for A (see the header comment)
    std::string gatesB;
    int iterations = 300;  // per world; 0 = wall clock (timeMs)
    int iterationsB = 0;   // --iterations-b: B's own count (0 = same as A)
    int worldsB = 0;  // --worlds-b: B's sampled worlds (0 = same as A)
    int worlds = 2;
    int timeMs = 0;
    int threads = 1;
    int maxTurns = 200;
    bool quick = false;
    bool verbose = false;
    int endgame = 0;   // --endgame N: A and B only take over at <= N living mons
    int dumpGame = -1;  // print this game's protocol stream to stderr
};

unsigned gameSeed(unsigned seed, int game) {
    return seed * 1000003u + static_cast<unsigned>(game) * 7919u + 17u;
}

// --- team generation ------------------------------------------------------

search::SimMon fromSampled(const battle::SampledOpponent& s, const data::Dex& dex) {
    search::SimMon m;
    m.c.level = s.level;
    m.c.species = s.species;
    if (const data::Species* sp = dex.species(s.species)) {
        m.c.types = sp->types;
        m.c.stats = battle::calc::estimateRandbatsStats(sp->baseStats, s.level);
        m.c.nfe = sp->nfe;
        m.c.weightKg = sp->weightkg;
    }
    m.c.ability = s.ability;
    m.c.item = s.item;
    m.c.itemGone = s.item.empty();
    m.moves = s.moves;
    m.pendingTeraType = data::typeFromName(s.teraType);
    return m;
}

search::SimSide makeTeam(const data::Dex& dex, std::mt19937& rng) {
    search::SimSide side;
    for (const auto& s : battle::sampleHiddenTeam({}, 6, dex, rng)) {
        side.mons.push_back(fromSampled(s, dex));
    }
    side.teraAvailable = !side.mons.empty();
    return side;
}

// --- protocol rendering -----------------------------------------------------

std::string moveName(const data::Dex& dex, const std::string& id) {
    const data::MoveData* md = dex.move(id);
    return md ? md->name : id;
}
std::string itemName(const data::Dex& dex, const std::string& id) {
    const data::ItemData* it = dex.item(id);
    return it ? it->name : id;
}
std::string abilityName(const data::Dex& dex, const std::string& id) {
    const data::AbilityData* ab = dex.ability(id);
    return ab ? ab->name : id;
}

// Abilities the server announces on entry (the opponent learns them for free).
bool announcedOnEntry(const std::string& ability) {
    static const char* const kList[] = {
        "intimidate",    "pressure",        "moldbreaker",     "teravolt",      "turboblaze",
        "unnerve",       "drought",         "drizzle",         "sandstream",    "snowwarning",
        "electricsurge", "grassysurge",     "psychicsurge",    "mistysurge",    "orichalcumpulse",
        "hadronengine",  "supremeoverlord", "protosynthesis",  "quarkdrive",    "airlock",
        "cloudnine",     "frisk",           "screencleaner",   "intrepidsword", "dauntlessshield",
        "slowstart",     "imposter",        "neutralizinggas", "comatose",      "vesselofruin",
        "swordofruin",   "tabletsofruin",   "beadsofruin",     "desolateland",  "primordialsea",
        "deltastream",   "anticipation",    "forewarn",        "download",      "trace",
        "aurabreak",     "darkaura",        "fairyaura",       "zerotohero"};
    for (const char* a : kList) {
        if (ability == a) return true;
    }
    return false;
}

std::string condition(const search::SimMon& m) {
    if (m.fainted()) return "0 fnt";
    std::string c = std::to_string(std::max(1, m.c.hpPercent)) + "/100";
    if (m.c.status != data::Status::None) c += " " + std::string(data::statusName(m.c.status));
    return c;
}

// --- the driver ---------------------------------------------------------------

// --dump-net record: int16 words, every non-id one an IEEE half. Written and
// described (netLayout) in one place so the trainer never guesses an offset.
constexpr size_t kPolicySlots = 13;  // 4 moves, the same 4 with tera, bench slots 1-5

int16_t half(float v) {
    uint32_t b;
    std::memcpy(&b, &v, 4);
    const uint32_t sign = (b >> 16) & 0x8000u;
    const int exp = static_cast<int>((b >> 23) & 0xFF) - 112;
    uint32_t h;
    if (exp <= 0) {
        h = sign;  // below 6e-5: zero
    } else if (exp >= 31) {
        h = sign | 0x7BFFu;  // largest finite half
    } else {
        h = (static_cast<uint32_t>(exp) << 10) | ((b >> 13) & 0x3FFu);
        h += (b >> 12) & 1u;  // round half up
        h |= sign;
    }
    const uint16_t u = static_cast<uint16_t>(h);
    int16_t out;
    std::memcpy(&out, &u, 2);
    return out;
}

struct NetRow {
    search::NetInput in;
    // Per side: the search's value and win chance (NaN-free: 0 / -1 = none),
    // then visit share and mix per policy slot, seen from that side.
    std::array<float, 2> v{}, pwin{{-1, -1}};
    std::array<std::array<float, kPolicySlots * 2>, 2> policy{};
};

nlohmann::json netLayout(const search::NetVocab& vocab) {
    nlohmann::json j;
    size_t at = 0;
    const auto block = [&](const char* name, std::vector<size_t> shape) {
        j["blocks"][name] = {{"at", at}, {"shape", shape}};
        size_t n = 1;
        for (const size_t d : shape) n *= d;
        at += n;
    };
    block("game", {2});
    block("ids", {search::kNetSlots, search::kNetIds});
    block("mon", {search::kNetSlots, search::kNetMon});
    block("pair", {search::kNetSlots, 6, search::kNetPair});
    block("side", {2, search::kNetSide});
    block("field", {search::kNetField});
    block("result", {1});
    block("v", {2});
    block("pwin", {2});
    block("policy", {2, kPolicySlots, 2});
    j["words"] = at;
    j["mon_names"] = search::kNetMonNames;
    j["pair_names"] = search::kNetPairNames;
    j["side_names"] = search::kNetSideNames;
    j["field_names"] = search::kNetFieldNames;
    j["species"] = vocab.species;
    j["abilities"] = vocab.abilities;
    j["items"] = vocab.items;
    j["moves"] = vocab.moves;
    return j;
}

void writeNetRow(std::FILE* f, int game, float result, const NetRow& r) {
    std::vector<int16_t> w;
    w.reserve(1400);
    w.push_back(static_cast<int16_t>(game & 0x7FFF));
    w.push_back(static_cast<int16_t>(game >> 15));
    for (const auto& ids : r.in.ids) w.insert(w.end(), ids.begin(), ids.end());
    const auto put = [&](const auto& xs) {
        for (const float x : xs) w.push_back(half(x));
    };
    for (const auto& m : r.in.mon) put(m);
    for (const auto& row : r.in.pair) {
        for (const auto& p : row) put(p);
    }
    for (const auto& s : r.in.side) put(s);
    put(r.in.field);
    w.push_back(half(result));
    put(r.v);
    put(r.pwin);
    for (const auto& p : r.policy) put(p);
    std::fwrite(w.data(), sizeof(int16_t), w.size(), f);
}

struct Player {
    std::unique_ptr<SmartAgent> smart;
    std::mt19937 rng;  // "random" agent
    bool isRandom = false;

    std::string choose(const battle::Request& req, const battle::BattleState& state) {
        if (smart) return smart->choose(req, state);
        // Uniform over the legal clicks, like RandomAgent but seeded.
        std::vector<std::string> options;
        if (!req.forceSwitch) {
            for (size_t i = 0; i < req.moves.size(); ++i) {
                if (!req.moves[i].disabled) options.push_back("move " + std::to_string(i + 1));
            }
        }
        for (size_t i = 0; i < req.team.size(); ++i) {
            if (!req.team[i].active && !req.team[i].fainted()) {
                options.push_back("switch " + std::to_string(i + 1));
            }
        }
        if (options.empty()) return "default";
        return options[std::uniform_int_distribution<size_t>(0, options.size() - 1)(rng)];
    }
};

// "tree,shared,rm,solverhidden,gko,finishrule,finishdiscipline,finish" ->
// the gate flags, each named flag set to true (unknown names are fatal).
Gates gatesFrom(const std::string& list) {
    Gates g;
    size_t pos = 0;
    while (pos <= list.size() && !list.empty()) {
        const size_t comma = list.find(',', pos);
        const std::string name =
            list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (name == "hand") {  // the old rules; list it first
            g = Gates::handRules();
        } else if (name == "tree") {
            g.treeReplacement = true;
        } else if (name == "shared") {
            g.sharedTree = true;
        } else if (name == "informed") {
            g.sharedInformed = true;
        } else if (name == "joint") {
            g.jointRoot = true;
        } else if (name == "rm") {
            g.interiorRm = true;
        } else if (name == "solverhidden") {
            g.solverHidden = true;
        } else if (name == "gko") {
            g.gko = true;
        } else if (name == "finishrule") {
            g.finishRule = true;
        } else if (name == "finishdiscipline") {
            g.finishDiscipline = true;
        } else if (name == "finish") {
            g.finishRule = g.finishDiscipline = true;
        } else if (name == "lean") {
            g.leanEval = true;
        } else if (name == "opptera") {
            g.oppTera = true;
        } else if (name == "noprior") {
            g.uniformPrior = true;
        } else if (name == "searchrep") {
            g.searchReplacement = true;
        } else if (name == "belief") {
            g.belief = true;
        } else if (name == "visitpick") {
            g.visitPick = true;
        } else if (name == "trust") {
            g.trustSearch = true;
        } else if (name == "teradear") {
            g.teraDear = true;
        } else if (name == "firm") {
            g.firmPick = true;
        } else if (name == "ourpuct") {
            g.ourPuct = true;
        } else if (name == "abs") {
            g.rootCentre = 0.0;
        } else if (name == "learned") {
            g.learnedEval = true;
        } else if (name == "half") {
            g.rootCentre = 0.5;
        } else if (name == "explore") {
            g.rootExplore = true;
        } else if (name == "sleep") {
            g.sleepOdds = true;
        } else if (name.rfind("net=", 0) == 0) {  // net=FILE: one load per process
            static std::mutex m;
            static std::map<std::string, std::shared_ptr<const search::ValueNet>> loaded;
            std::lock_guard<std::mutex> lock(m);
            auto& net = loaded[name.substr(4)];
            if (!net) net = search::ValueNet::load(name.substr(4));
            g.net = net;
        } else if (name == "plan") {
            g.planEval = true;
        } else if (name.rfind("c=", 0) == 0) {
            g.puct = std::atof(name.c_str() + 2);
        } else if (name.rfind("fpu=", 0) == 0) {
            g.fpu = std::atof(name.c_str() + 4);
        } else if (name.rfind("us=", 0) == 0) {
            g.ourPrior = std::atof(name.c_str() + 3);
        } else if (name.rfind("them=", 0) == 0) {
            g.theirPrior = std::atof(name.c_str() + 5);
        } else if (name.rfind("steep=", 0) == 0) {
            g.leafScale = std::atof(name.c_str() + 6);
        } else if (name == "nosolver") {
            g.solverDepth = -1;
        } else if (name.rfind("deep", 0) == 0) {  // deep8 = gate_solver_depth 8
            g.solverDepth = std::atoi(name.c_str() + 4);
        } else if (name == "raw") {  // play what the search says
            g.priorityFinisher = g.rootSwitchVeto = g.scoredSack = false;
            g.antiChurn = g.teraRewrite = g.withdrawBlock = false;
        } else if (!name.empty()) {
            std::fprintf(stderr,
                         "unknown gate flag '%s' "
                         "(hand|tree|shared|rm|solverhidden|gko|finishrule|finishdiscipline|finish|lean|opptera|noprior|searchrep|belief|visitpick|trust|teradear|firm|ourpuct|abs|learned|half|explore|sleep|nosolver|deepN|plan|c=X|fpu=X|us=X|them=X|steep=X|raw)\n",
                         name.c_str());
            std::exit(2);
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return g;
}

Player makePlayer(const std::string& kind, const data::Dex& dex, const Options& opt, unsigned seed,
                  const std::string& gates) {
    Player p;
    if (kind == "random") {
        p.isRandom = true;
        p.rng.seed(seed);
        return p;
    }
    SmartAgentOptions ao;
    ao.useMcts = kind != "smart";
    ao.searchDepth = 2;
    ao.sampleWorlds = opt.worlds;
    ao.searchIterations = opt.iterations;
    ao.searchTimeMs = opt.timeMs > 0 ? opt.timeMs : 2000;
    ao.searchThreads = 1;
    ao.seed = seed;
    ao.gates = gatesFrom(gates);
    p.smart = std::make_unique<SmartAgent>(dex, ao);
    return p;
}

struct GameResult {
    int winner = -1;  // 0 = A, 1 = B, -1 = tie / turn cap
    int turns = 0;
    int decisions = 0;
    int exceptions = 0;
    int overrides = 0;  // agent replacement picks that differed from the greedy one
};

class Game {
public:
    // `seed` is separate from `index` so that --endgame can play one game twice.
    Game(const data::Dex& dex, const Options& opt, int index, unsigned seed, Player& a, Player& b)
        : dex_(dex), opt_(opt), index_(index), rng_(seed) {
        players_[0] = &a;
        players_[1] = &b;
    }
    // --endgame: these two take over at the first turn with <= opt.endgame
    // living mons in total.
    void handOver(Player& a, Player& b) {
        closers_[0] = &a;
        closers_[1] = &b;
    }

    const std::vector<search::EvalFeatures>& evalRows() const { return evalRows_; }
    const std::vector<search::PlanFeatures>& planRows() const { return planRows_; }
    const std::vector<NetRow>& netRows() const { return netRows_; }
    void recordNet(const search::NetVocab& vocab) { netVocab_ = &vocab; }

    GameResult play() {
        truth_.us = makeTeam(dex_, rng_);
        truth_.them = makeTeam(dex_, rng_);
        for (int s = 0; s < 2; ++s) {
            const search::SimSide& side = sideOf(truth_, s);
            pp_[s].assign(side.mons.size(), {});
            for (size_t i = 0; i < side.mons.size(); ++i) {
                names_[s].push_back(side.mons[i].c.species.str());
                for (const auto& mv : side.mons[i].moves) {
                    const data::MoveData* md = dex_.move(mv);
                    pp_[s][i].push_back(md ? std::max(1, md->maxPp()) : 8);
                }
            }
        }
        std::string start = "|player|p1|botA|1|\n|player|p2|botB|1|\n";
        for (int s = 0; s < 2; ++s) {
            start += switchLine(s, sideOf(truth_, s).active);
            start += entryLines(s, sideOf(truth_, s).active);
        }
        feed(start);
        // Lead entry effects (Intimidate, weather setters, Booster Energy)
        // are not applied to the sampled start state: applySwitch is
        // internal to the simulator and the prelude only runs it for a
        // switch action. Leads enter clean (documented limitation).
        GameResult r;
        int turn = 1;
        while (turn <= opt_.maxTurns) {
            feed("|turn|" + std::to_string(turn) + "\n");
            if (closers_[0]) {
                int living = 0;
                for (const auto* side : {&truth_.us, &truth_.them}) {
                    for (const auto& m : side->mons) living += !m.fainted();
                }
                if (living <= opt_.endgame) {
                    std::copy(closers_, closers_ + 2, players_);
                    closers_[0] = nullptr;
                }
            }
            if (!opt_.dumpEval.empty()) {
                evalRows_.push_back(search::evalFeatures(truth_, dex_));
                planRows_.push_back(search::planFeatures(truth_, dex_));
            }
            if (netVocab_) {
                netRows_.emplace_back();
                search::netInput(truth_, dex_, *netVocab_, netRows_.back().in);
            }
            search::Action acts[2];
            for (int s = 0; s < 2; ++s) {
                const battle::Request req = makeRequest(s, false);
                acts[s] = decide(s, req, r);
                if (netVocab_) recordDecision(s, netRows_.back());
            }
            const search::SimState pre = truth_;
            truth_ = search::simulateTurn(pre, acts[0], acts[1], dex_, &rng_);
            ++r.turns;
            std::string lines;
            size_t expected[2];
            bool replaced[2] = {false, false};
            for (int s = 0; s < 2; ++s) {
                const search::SimSide& preS = sideOf(pre, s);
                const search::SimSide& postS = sideOf(truth_, s);
                expected[s] =
                    acts[s].kind == search::Action::Switch ? acts[s].switchTo : preS.active;
                replaced[s] = postS.active != expected[s];
                // Chosen switches resolve first.
                if (acts[s].kind == search::Action::Switch && expected[s] != preS.active) {
                    lines += switchLine(s, expected[s], &preS.mons[expected[s]]);
                    lines += entryLines(s, expected[s]);
                }
            }
            for (int s = 0; s < 2; ++s) {
                const search::SimSide& preS = sideOf(pre, s);
                const search::SimSide& postS = sideOf(truth_, s);
                const search::SimMon& actor = postS.mons[expected[s]];
                const search::SimMon& preActor = preS.mons[expected[s]];
                if (acts[s].kind == search::Action::Move) {
                    if (acts[s].tera && preActor.c.teraType == data::Type::None &&
                        actor.c.teraType != data::Type::None) {
                        lines += "|-terastallize|" + ident(s, expected[s]) + "|" +
                                 std::string(data::typeName(actor.c.teraType)) + "\n";
                    }
                    const bool acted = actor.lastMove == acts[s].moveId ||
                                       (actor.fainted() && !preActor.fainted());
                    if (acted) {
                        // The target is whoever the other side had on the
                        // field once its own switch (if any) resolved.
                        lines += "|move|" + ident(s, expected[s]) + "|" +
                                 moveName(dex_, acts[s].moveId.str()) + "|" +
                                 ident(1 - s, expected[1 - s]) + "\n";
                        // Life Orb announces itself on a damaging hit.
                        const data::MoveData* md = dex_.move(acts[s].moveId);
                        if (actor.c.item == "lifeorb" && md &&
                            md->category != data::MoveCategory::Status) {
                            lines += "|-item|" + ident(s, expected[s]) + "|Life Orb\n";
                        }
                    }
                    // PP is spent on every click that was not a full status loss.
                    spendPp(s, expected[s], acts[s].moveId);
                }
            }
            // State diffs for every mon that was not brought in by the
            // simulator's greedy replacement (those are settled below).
            for (int s = 0; s < 2; ++s) {
                const search::SimSide& preS = sideOf(pre, s);
                const search::SimSide& postS = sideOf(truth_, s);
                for (size_t i = 0; i < postS.mons.size(); ++i) {
                    if (replaced[s] && i == postS.active) continue;
                    const bool arrived = i == expected[s] && i != preS.active;
                    lines +=
                        diffLines(s, i, preS.mons[i], postS.mons[i], arrived, i == expected[s]);
                }
            }
            lines += fieldLines(pre, truth_);
            feed(lines);

            // Replacements: the simulator brought in its greedy pick; the
            // agent now sees the post-turn state and makes the real choice.
            search::Action repl[2];
            bool override[2] = {false, false};
            for (int s = 0; s < 2; ++s) {
                repl[s].kind = search::Action::Move;
                repl[s].moveId = "";
                if (!replaced[s]) continue;
                search::SimSide& postS = sideOf(truth_, s);
                const search::SimSide& preS = sideOf(pre, s);
                const search::SimMon& left = postS.mons[expected[s]];
                const bool faint = left.fainted();
                const bool pivot = !faint && acts[s].kind == search::Action::Move &&
                                   search::isPivotMove(acts[s].moveId) &&
                                   left.lastMove == acts[s].moveId;
                if (!faint && !pivot) continue;  // dragged out (phaze): no choice
                const size_t greedy = postS.active;
                const battle::Request req = makeRequest(s, true);
                const search::Action pick = decide(s, req, r);
                if (pick.kind != search::Action::Switch || pick.switchTo == greedy) continue;
                // Undo the greedy arrival as far as the state allows: a mon
                // benched all turn is exactly its pre-turn self.
                if (greedy != preS.active) postS.mons[greedy] = preS.mons[greedy];
                repl[s].kind = search::Action::Switch;
                repl[s].switchTo = pick.switchTo;
                override[s] = true;
                ++r.overrides;
            }
            if (override[0] || override[1]) {
                truth_ = search::applyTurnPrelude(truth_, repl[0], repl[1], dex_);
            }
            std::string arrivals;
            for (int s = 0; s < 2; ++s) {
                if (!replaced[s]) continue;
                const search::SimSide& postS = sideOf(truth_, s);
                // (the faint line itself came out of diffLines above)
                arrivals += switchLine(s, postS.active);
                arrivals += entryLines(s, postS.active);
                const search::SimMon& in = postS.mons[postS.active];
                arrivals += boostLines(s, postS.active, battle::Boosts{}, in.c.boosts);
            }
            feed(arrivals);

            const bool aAlive = search::sideAlive(truth_.us);
            const bool bAlive = search::sideAlive(truth_.them);
            if (!aAlive || !bAlive) {
                r.winner = aAlive == bAlive ? -1 : (aAlive ? 0 : 1);
                break;
            }
            ++turn;
        }
        r.decisions = decisions_;
        r.exceptions = exceptions_;
        return r;
    }

private:
    static search::SimSide& sideOf(search::SimState& s, int side) {
        return side == 0 ? s.us : s.them;
    }
    static const search::SimSide& sideOf(const search::SimState& s, int side) {
        return side == 0 ? s.us : s.them;
    }
    std::string ident(int side, size_t idx) const {
        return "p" + std::to_string(side + 1) +
               "a: " + names_[side][idx];
    }
    std::string sideIdent(int side) const {
        return "p" + std::to_string(side + 1) + ": " + (side == 0 ? "botA" : "botB");
    }
    std::string switchLine(int side, size_t idx, const search::SimMon* asOf = nullptr) const {
        const search::SimMon& m = asOf ? *asOf : sideOf(truth_, side).mons[idx];
        return "|switch|" + ident(side, idx) + "|" + m.c.species.str() + ", L" +
               std::to_string(m.c.level) + "|" + condition(m) + "\n";
    }
    std::string entryLines(int side, size_t idx) const {
        const search::SimMon& m = sideOf(truth_, side).mons[idx];
        std::string out;
        if (m.baseAbility == "trace") {
            const search::SimSide& foes = sideOf(truth_, 1 - side);
            out += "|-ability|" + ident(side, idx) + "|" +
                   abilityName(dex_, m.c.ability.str()) + "|Trace|[from] ability: Trace|[of] " +
                   ident(1 - side, foes.active) + "\n";
        } else if (announcedOnEntry(m.c.ability.str())) {
            out +=
                "|-ability|" + ident(side, idx) + "|" + abilityName(dex_, m.c.ability.str()) + "\n";
        }
        if (m.c.item == "airballoon") out += "|-item|" + ident(side, idx) + "|Air Balloon\n";
        return out;
    }
    std::string boostLines(int side, size_t idx, const battle::Boosts& a,
                           const battle::Boosts& b) const {
        std::string out;
        const std::pair<const char*, std::pair<int, int>> stats[] = {{"atk", {a.atk, b.atk}},
                                                                     {"def", {a.def, b.def}},
                                                                     {"spa", {a.spa, b.spa}},
                                                                     {"spd", {a.spd, b.spd}},
                                                                     {"spe", {a.spe, b.spe}}};
        for (const auto& [name, v] : stats) {
            const int d = v.second - v.first;
            if (d == 0) continue;
            out += std::string(d > 0 ? "|-boost|" : "|-unboost|") + ident(side, idx) + "|" + name +
                   "|" + std::to_string(std::abs(d)) + "\n";
        }
        return out;
    }
    std::string diffLines(int side, size_t idx, const search::SimMon& a, const search::SimMon& b,
                          bool arrived, bool onField) const {
        std::string out;
        const std::string id = ident(side, idx);
        if (!a.fainted() && b.fainted()) {
            out += "|-damage|" + id + "|0 fnt\n|faint|" + id + "\n";
            return out;
        }
        if (b.fainted()) return out;
        if (a.c.hpPercent != b.c.hpPercent || a.c.status != b.c.status) {
            out += std::string(b.c.hpPercent < a.c.hpPercent ? "|-damage|" : "|-heal|") + id + "|" +
                   condition(b) + "\n";
            if (b.c.hpPercent > a.c.hpPercent && onField &&
                (b.c.item == "leftovers" || b.c.item == "blacksludge")) {
                out += "|-item|" + id + "|" + itemName(dex_, b.c.item.str()) + "\n";
            }
        }
        if (a.c.status != b.c.status) {
            if (b.c.status == data::Status::None)
                out +=
                    "|-curestatus|" + id + "|" + std::string(data::statusName(a.c.status)) + "\n";
            else
                out += "|-status|" + id + "|" + std::string(data::statusName(b.c.status)) + "\n";
        }
        if (onField) {
            out += boostLines(side, idx, arrived ? battle::Boosts{} : a.c.boosts, b.c.boosts);
            const bool subA = !arrived && a.substitute, seedA = !arrived && a.leechSeed;
            const bool confA = !arrived && a.confused, encA = !arrived && a.encored;
            const auto vol = [&](bool was, bool now, const char* what) {
                if (was == now) return;
                out += std::string(now ? "|-start|" : "|-end|") + id + "|" + what + "\n";
            };
            vol(subA, b.substitute, "Substitute");
            vol(seedA, b.leechSeed, "move: Leech Seed");
            vol(confA, b.confused, "confusion");
            vol(encA, b.encored, "Encore");
        }
        if (!a.c.item.empty() && a.c.item != b.c.item) {
            out += "|-enditem|" + id + "|" + itemName(dex_, a.c.item.str()) + "\n";
        }
        return out;
    }
    std::string fieldLines(const search::SimState& a, const search::SimState& b) const {
        std::string out;
        for (int s = 0; s < 2; ++s) {
            const battle::SideConditions& x = sideOf(a, s).cond;
            const battle::SideConditions& y = sideOf(b, s).cond;
            const std::string sid = sideIdent(s);
            const auto flag = [&](bool was, bool now, const char* name) {
                if (was == now) return;
                out += std::string(now ? "|-sidestart|" : "|-sideend|") + sid + "|move: " + name +
                       "\n";
            };
            flag(x.stealthRock, y.stealthRock, "Stealth Rock");
            flag(x.stickyWeb, y.stickyWeb, "Sticky Web");
            flag(x.reflect, y.reflect, "Reflect");
            flag(x.lightScreen, y.lightScreen, "Light Screen");
            flag(x.auroraVeil, y.auroraVeil, "Aurora Veil");
            flag(x.tailwind, y.tailwind, "Tailwind");
            const auto layers = [&](int was, int now, const char* name) {
                if (now < was) out += "|-sideend|" + sid + "|move: " + name + "\n";
                for (int k = std::max(0, now > was ? was : now); k < now; ++k) {
                    out += "|-sidestart|" + sid + "|move: " + name + "\n";
                }
            };
            layers(x.spikes, y.spikes, "Spikes");
            layers(x.toxicSpikes, y.toxicSpikes, "Toxic Spikes");
        }
        if (a.weather != b.weather) {
            out += "|-weather|" +
                   (b.weather == data::Weather::None ? std::string("none")
                                                     : std::string(data::weatherName(b.weather))) +
                   "\n";
        }
        if (a.terrain != b.terrain) {
            if (a.terrain != data::Terrain::None) {
                out += "|-fieldend|move: " + std::string(data::terrainName(a.terrain)) + "\n";
            }
            if (b.terrain != data::Terrain::None) {
                out += "|-fieldstart|move: " + std::string(data::terrainName(b.terrain)) + "\n";
            }
        }
        if ((a.trickRoomTurns > 0) != (b.trickRoomTurns > 0)) {
            out += std::string(b.trickRoomTurns > 0 ? "|-fieldstart|" : "|-fieldend|") +
                   "move: Trick Room\n";
        }
        return out;
    }

    void feed(const std::string& lines) {
        if (lines.empty()) return;
        if (opt_.dumpGame == index_) std::fputs(lines.c_str(), stderr);
        for (const protocol::Message& msg : protocol::parseFrame(lines)) {
            view_[0].observe(msg, "bota");
            view_[1].observe(msg, "botb");
        }
    }

    void spendPp(int side, size_t idx, data::MoveId moveId) {
        const search::SimSide& s = sideOf(truth_, side);
        for (size_t j = 0; j < s.mons[idx].moves.size() && j < pp_[side][idx].size(); ++j) {
            if (s.mons[idx].moves[j] == moveId && pp_[side][idx][j] > 0) --pp_[side][idx][j];
        }
    }

    battle::Request makeRequest(int side, bool forceSwitch) const {
        const search::SimSide& s = sideOf(truth_, side);
        battle::Request r;
        r.forceSwitch = forceSwitch;
        for (size_t i = 0; i < s.mons.size(); ++i) {
            const search::SimMon& m = s.mons[i];
            battle::TeamSlot slot;
            slot.ident = "p" + std::to_string(side + 1) + ": " + names_[side][i];
            slot.details = m.c.species.str() + ", L" + std::to_string(m.c.level);
            const int maxHp = std::max(1, m.c.stats.hp);
            if (m.fainted()) {
                slot.condition = "0 fnt";
            } else {
                const int cur =
                    std::max(1, static_cast<int>(std::lround(maxHp * m.c.hpPercent / 100.0)));
                slot.condition = std::to_string(cur) + "/" + std::to_string(maxHp);
                if (m.c.status != data::Status::None) {
                    slot.condition += " " + std::string(data::statusName(m.c.status));
                }
            }
            slot.active = i == s.active;
            slot.moves = data::names(m.moves);
            slot.item = m.c.itemGone ? std::string() : m.c.item.str();
            slot.ability = m.c.ability.str();
            slot.baseAbility = m.baseAbility.empty() ? slot.ability : m.baseAbility.str();
            slot.teraType = std::string(data::typeName(
                m.c.teraType == data::Type::None ? m.pendingTeraType : m.c.teraType));
            slot.terastallized = m.c.teraType != data::Type::None;
            slot.stats = {m.c.stats.atk, m.c.stats.def, m.c.stats.spa, m.c.stats.spd,
                          m.c.stats.spe};
            r.team.push_back(std::move(slot));
        }
        if (forceSwitch) return r;
        const search::SimMon& active = s.mons[s.active];
        if (active.mustRecharge) {
            r.moves.push_back({"recharge", 1, false});
            return r;
        }
        bool anyUsable = false;
        for (size_t j = 0; j < active.moves.size(); ++j) {
            const data::MoveId id = active.moves[j];
            const data::MoveData* md = dex_.move(id);
            const int left = j < pp_[side][s.active].size() ? pp_[side][s.active][j] : 1;
            bool disabled = left <= 0;
            if (!active.choiceLock.empty() && id != active.choiceLock) disabled = true;
            if (active.encoreTurns > 0 && !active.lastMove.empty() && id != active.lastMove) {
                disabled = true;
            }
            if (active.tauntTurns > 0 && md && md->category == data::MoveCategory::Status) {
                disabled = true;
            }
            anyUsable = anyUsable || !disabled;
            r.moves.push_back({id.str(), std::max(0, left), disabled});
        }
        if (!anyUsable) r.moves = {{"struggle", 1, false}};
        if (s.teraAvailable && !s.teraUsed && active.pendingTeraType != data::Type::None) {
            r.teraType = std::string(data::typeName(active.pendingTeraType));
        }
        return r;
    }

    // Ask the side's agent and translate its "/choose" payload into a legal
    // sim action (an illegal or unparsable answer falls back to the first
    // usable move / first living bench mon).
    search::Action decide(int side, const battle::Request& req, GameResult& r) {
        std::string choice;
        try {
            choice = players_[side]->choose(req, view_[side]);
        } catch (const std::exception& e) {
            ++exceptions_;
            if (opt_.verbose)
                std::fprintf(stderr, "game %d: choose() threw: %s\n", index_, e.what());
        }
        ++decisions_;
        const search::SimSide& s = sideOf(truth_, side);
        search::Action a;
        if (choice.rfind("switch ", 0) == 0) {
            const int n = std::atoi(choice.c_str() + 7) - 1;
            if (n >= 0 && n < static_cast<int>(s.mons.size()) && !s.mons[n].fainted() &&
                static_cast<size_t>(n) != s.active) {
                a.kind = search::Action::Switch;
                a.switchTo = static_cast<size_t>(n);
                return a;
            }
        } else if (!req.forceSwitch && choice.rfind("move ", 0) == 0) {
            const int n = std::atoi(choice.c_str() + 5) - 1;
            if (n >= 0 && n < static_cast<int>(req.moves.size()) && !req.moves[n].disabled) {
                a.kind = search::Action::Move;
                a.moveId = req.moves[n].id;
                a.tera = choice.find("terastallize") != std::string::npos && !req.teraType.empty();
                return a;
            }
        }
        (void)r;
        if (req.forceSwitch) {
            for (size_t i = 0; i < s.mons.size(); ++i) {
                if (i != s.active && !s.mons[i].fainted()) {
                    a.kind = search::Action::Switch;
                    a.switchTo = i;
                    return a;
                }
            }
        }
        a.kind = search::Action::Move;
        a.moveId = "struggle";
        for (const auto& mo : req.moves) {
            if (!mo.disabled) {
                a.moveId = mo.id;
                break;
            }
        }
        return a;
    }

    // What the side's search thought of this turn, in the record's slots.
    void recordDecision(int side, NetRow& row) const {
        if (!players_[side]->smart) return;
        const DecisionReadout& out = players_[side]->smart->readout();
        row.v[side] = static_cast<float>(std::clamp(out.v.value_or(0.0), -2000.0, 2000.0));
        row.pwin[side] = out.v ? static_cast<float>(out.pwin) : -1.0f;
        const search::SimSide& s = sideOf(truth_, side);
        const auto& moves = s.mons[s.active].moves;
        double visits = 0, mix = 0;
        for (const auto& c : out.candidates) visits += c.visits, mix += c.mixProb;
        for (const auto& c : out.candidates) {
            size_t slot = kPolicySlots;
            if (c.key[0] == 's') {
                const int team = std::atoi(c.key.c_str() + 1);
                for (size_t k = 1; k < 6; ++k) {
                    if (row.in.team[side * 6 + k] == team) slot = 7 + k;
                }
            } else {
                for (size_t k = 0; k < std::min<size_t>(4, moves.size()); ++k) {
                    if (c.key == "m" + moves[k].str()) slot = k;
                    if (c.key == "m" + moves[k].str() + "T") slot = 4 + k;
                }
            }
            if (slot >= kPolicySlots) continue;  // Struggle and the like
            auto& p = row.policy[side];
            if (visits > 0) p[slot * 2] += static_cast<float>(c.visits / visits);
            if (mix > 0) p[slot * 2 + 1] += static_cast<float>(c.mixProb / mix);
        }
    }

    const data::Dex& dex_;
    const Options& opt_;
    int index_;
    std::mt19937 rng_;
    search::SimState truth_;
    battle::BattleState view_[2];
    std::vector<std::vector<int>> pp_[2];
    std::vector<std::string> names_[2];  // as first sent out: a forme change keeps its name
    Player* players_[2] = {nullptr, nullptr};
    Player* closers_[2] = {nullptr, nullptr};
    int decisions_ = 0;
    int exceptions_ = 0;
    std::vector<search::EvalFeatures> evalRows_;
    std::vector<search::PlanFeatures> planRows_;
    const search::NetVocab* netVocab_ = nullptr;
    std::vector<NetRow> netRows_;
};

// Exact two-sided binomial p (p0 = 0.5): sum of every point probability no
// larger than the observed one, in log space so n = 1000 does not underflow.
double binomialP(int wins, int n) {
    if (n <= 0) return 1.0;
    std::vector<double> logPmf(n + 1);
    for (int k = 0; k <= n; ++k) {
        logPmf[k] = std::lgamma(n + 1.0) - std::lgamma(k + 1.0) - std::lgamma(n - k + 1.0) +
                    n * std::log(0.5);
    }
    const double obs = logPmf[wins];
    double p = 0;
    for (int k = 0; k <= n; ++k) {
        if (logPmf[k] <= obs + 1e-9) p += std::exp(logPmf[k]);
    }
    return std::min(1.0, p);
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const auto next = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", flag);
                std::exit(2);
            }
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--data"))
            opt.dataDir = next("--data");
        else if (!std::strcmp(argv[i], "--games"))
            opt.games = std::atoi(next("--games"));
        else if (!std::strcmp(argv[i], "--seed"))
            opt.seed = static_cast<unsigned>(std::strtoul(next("--seed"), nullptr, 10));
        else if (!std::strcmp(argv[i], "--agent-a"))
            opt.agentA = next("--agent-a");
        else if (!std::strcmp(argv[i], "--agent-b"))
            opt.agentB = next("--agent-b");
        else if (!std::strcmp(argv[i], "--gates-a"))
            opt.gatesA = next("--gates-a");
        else if (!std::strcmp(argv[i], "--gates-b"))
            opt.gatesB = next("--gates-b");
        else if (!std::strcmp(argv[i], "--iterations"))
            opt.iterations = std::atoi(next("--iterations"));
        else if (!std::strcmp(argv[i], "--iterations-b"))
            opt.iterationsB = std::atoi(next("--iterations-b"));
        else if (!std::strcmp(argv[i], "--worlds"))
            opt.worlds = std::atoi(next("--worlds"));
        else if (!std::strcmp(argv[i], "--worlds-b"))
            opt.worldsB = std::atoi(next("--worlds-b"));
        else if (!std::strcmp(argv[i], "--time-ms"))
            opt.timeMs = std::atoi(next("--time-ms"));
        else if (!std::strcmp(argv[i], "--threads"))
            opt.threads = std::atoi(next("--threads"));
        else if (!std::strcmp(argv[i], "--max-turns"))
            opt.maxTurns = std::atoi(next("--max-turns"));
        else if (!std::strcmp(argv[i], "--endgame"))
            opt.endgame = std::atoi(next("--endgame"));
        else if (!std::strcmp(argv[i], "--dump-game"))
            opt.dumpGame = std::atoi(next("--dump-game"));
        else if (!std::strcmp(argv[i], "--first-game"))
            opt.firstGame = std::atoi(next("--first-game"));
        else if (!std::strcmp(argv[i], "--dump-net"))
            opt.dumpNet = next("--dump-net");
        else if (!std::strcmp(argv[i], "--dump-eval"))
            opt.dumpEval = next("--dump-eval");
        else if (!std::strcmp(argv[i], "--quick"))
            opt.quick = true;
        else if (!std::strcmp(argv[i], "--verbose"))
            opt.verbose = true;
        else {
            std::fprintf(stderr,
                         "usage: selfplay --data <dir> [--games N] [--seed S] [--agent-a K] "
                         "[--agent-b K] [--iterations I] [--worlds W] [--time-ms T] "
                         "[--threads T] [--max-turns N] [--quick] [--verbose] [--dump-game I] [--first-game N] "
                         "[--gates-a LIST] [--gates-b LIST]\n"
                         "  agent kinds: mcts (default), smart (maximin), random\n");
            return 2;
        }
    }
    if (opt.quick) {
        opt.games = 3;
        opt.iterations = 50;
        opt.worlds = 2;
        opt.threads = 2;
        opt.timeMs = 0;
    }
    if (opt.timeMs > 0) opt.iterations = 0;
    if (opt.threads <= 0) opt.threads = static_cast<int>(std::thread::hardware_concurrency());
    if (opt.threads <= 0) opt.threads = 1;
    for (const std::string* k : {&opt.agentA, &opt.agentB}) {
        if (*k != "mcts" && *k != "smart" && *k != "random") {
            std::fprintf(stderr, "unknown agent kind %s\n", k->c_str());
            return 2;
        }
    }
    data::Dex dex;
    try {
        dex = data::Dex::load(opt.dataDir);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "cannot load dex from %s: %s\n", opt.dataDir.c_str(), e.what());
        return 2;
    }

    std::printf(
        "selfplay: A(%s%s%s) vs B(%s%s%s) games=%d seed=%u iterations=%d worlds=%d time_ms=%d "
        "threads=%d max_turns=%d\n",
        opt.agentA.c_str(), opt.gatesA.empty() ? "" : "+", opt.gatesA.c_str(), opt.agentB.c_str(),
        opt.gatesB.empty() ? "" : "+", opt.gatesB.c_str(), opt.games, opt.seed, opt.iterations,
        opt.worlds, opt.timeMs, opt.threads, opt.maxTurns);
    std::fflush(stdout);

    std::vector<GameResult> results(opt.games);
    std::FILE* evalOut = nullptr;
    if (!opt.dumpEval.empty() && !(evalOut = std::fopen(opt.dumpEval.c_str(), "wb"))) {
        std::fprintf(stderr, "cannot write %s\n", opt.dumpEval.c_str());
        return 2;
    }
    std::FILE* netOut = nullptr;
    search::NetVocab vocab;
    if (!opt.dumpNet.empty()) {
        vocab = search::NetVocab::fromDex(dex);
        std::FILE* layout = std::fopen((opt.dumpNet + ".json").c_str(), "wb");
        netOut = std::fopen(opt.dumpNet.c_str(), "wb");
        if (!layout || !netOut) {
            std::fprintf(stderr, "cannot write %s\n", opt.dumpNet.c_str());
            return 2;
        }
        const std::string text = netLayout(vocab).dump();
        std::fwrite(text.data(), 1, text.size(), layout);
        std::fclose(layout);
    }
    std::atomic<int> nextGame{0};
    std::mutex printMutex;
    const auto t0 = std::chrono::steady_clock::now();
    auto worker = [&]() {
        for (;;) {
            const int g = nextGame.fetch_add(1);
            if (g >= opt.games) return;
            // --endgame plays every position twice, A and B trading sides.
            const bool swapped = opt.endgame > 0 && g % 2 == 1;
            const unsigned gs = gameSeed(opt.seed, opt.firstGame + (opt.endgame > 0 ? g / 2 : g));
            Player a = makePlayer(opt.agentA, dex, opt, gs + 1, opt.gatesA);
            Options optB = opt;
            if (opt.iterationsB > 0) optB.iterations = opt.iterationsB;
            if (opt.worldsB > 0) optB.worlds = opt.worldsB;
            Player b = makePlayer(opt.agentB, dex, optB, gs + 2, opt.gatesB);
            Options fast = opt;  // the openers: quick, and the same on both sides
            fast.iterations = 300;
            fast.worlds = 4;
            fast.timeMs = 0;
            Player openA = makePlayer("mcts", dex, fast, gs + 3, "");
            Player openB = makePlayer("mcts", dex, fast, gs + 4, "");
            Game game(dex, opt, g, gs, opt.endgame > 0 ? openA : a, opt.endgame > 0 ? openB : b);
            if (opt.endgame > 0) game.handOver(swapped ? b : a, swapped ? a : b);
            if (netOut) game.recordNet(vocab);
            results[g] = game.play();
            if (swapped && results[g].winner >= 0) results[g].winner = 1 - results[g].winner;
            if (netOut) {
                const int w = results[g].winner;
                std::lock_guard<std::mutex> lock(printMutex);
                for (const NetRow& row : game.netRows()) {
                    writeNetRow(netOut, opt.firstGame + g, w == 0 ? 1.0f : w == 1 ? 0.0f : 0.5f, row);
                }
            }
            if (evalOut) {
                // One record per turn: game id, A's result, then the features.
                std::lock_guard<std::mutex> lock(printMutex);
                const float head[2] = {static_cast<float>(g),
                                       results[g].winner == 0   ? 1.0f
                                       : results[g].winner == 1 ? 0.0f
                                                                : 0.5f};
                for (size_t i = 0; i < game.evalRows().size(); ++i) {
                    const search::EvalFeatures& row = game.evalRows()[i];
                    const search::PlanFeatures& plan = game.planRows()[i];
                    std::fwrite(head, sizeof(float), 2, evalOut);
                    std::fwrite(row.data(), sizeof(float), row.size(), evalOut);
                    std::fwrite(plan.data(), sizeof(float), plan.size(), evalOut);
                }
            }
            if (opt.verbose) {
                std::lock_guard<std::mutex> lock(printMutex);
                const GameResult& r = results[g];
                std::printf("game %d: %s in %d turns (%d decisions, %d overrides, %d exceptions)\n",
                            g,
                            r.winner == 0   ? "A"
                            : r.winner == 1 ? "B"
                                            : "tie",
                            r.turns, r.decisions, r.overrides, r.exceptions);
                std::fflush(stdout);
            }
        }
    };
    std::vector<util::BigThread> pool;
    for (int t = 1; t < opt.threads; ++t) pool.emplace_back(worker);
    worker();
    for (auto& t : pool) t.join();
    if (evalOut) std::fclose(evalOut);
    if (netOut && (std::ferror(netOut) | std::fclose(netOut)) != 0) {
        std::fprintf(stderr, "writing %s failed (disk full?)\n", opt.dumpNet.c_str());
        return 1;
    }
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    int w = 0, l = 0, ties = 0, turns = 0, decisions = 0, exceptions = 0, overrides = 0;
    for (const GameResult& r : results) {
        if (r.winner == 0)
            ++w;
        else if (r.winner == 1)
            ++l;
        else
            ++ties;
        turns += r.turns;
        decisions += r.decisions;
        exceptions += r.exceptions;
        overrides += r.overrides;
    }
    const int n = w + l;
    if (opt.endgame > 0) {
        // Same start, sides traded: only pairs that one of them wins from both
        // sides say anything, and they are the sign test.
        int sweepA = 0, sweepB = 0;
        for (int g = 0; g + 1 < opt.games; g += 2) {
            const int x = results[g].winner, y = results[g + 1].winner;
            const int margin = (x == 0) - (x == 1) + (y == 0) - (y == 1);
            sweepA += margin > 0;
            sweepB += margin < 0;
        }
        std::printf("pairs: %d, better for A %d, better for B %d, p=%.4f\n", opt.games / 2, sweepA,
                    sweepB, binomialP(sweepA, sweepA + sweepB));
    }
    std::printf(
        "result: A %d-%d-%d (W-L-T)  WR=%.1f%%  p=%.4f (two-sided exact binomial, ties "
        "dropped)\n",
        w, l, ties, n > 0 ? 100.0 * w / n : 0.0, binomialP(w, n));
    std::printf("avg turns=%.1f  decisions=%d  replacement overrides=%d  choose() exceptions=%d\n",
                opt.games > 0 ? static_cast<double>(turns) / opt.games : 0.0, decisions, overrides,
                exceptions);
    std::printf("wall=%.1fs  games/min=%.1f  decisions/s=%.1f\n", secs,
                secs > 0 ? 60.0 * opt.games / secs : 0.0, secs > 0 ? decisions / secs : 0.0);
    if (opt.quick) {
        const bool ok = exceptions == 0 && turns > 0;
        std::printf("%s selfplay-smoke\n", ok ? "OK" : "FAIL");
        return ok ? 0 : 1;
    }
    return 0;
}
