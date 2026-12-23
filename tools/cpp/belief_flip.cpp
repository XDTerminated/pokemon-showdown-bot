// belief-flip: the Step 7 decision-flip metric on REAL positions
// (docs/internal/belief-state-2026-08-27.md "Live wiring"), computable before a
// paired run has logged worldSets.
//
// Walks corpus replays from both players' perspectives with the live
// BeliefTracker attached (the same protocol lines the bot would see), builds
// a Request for our side from what the replay reveals of it, and at every
// |turn| >= --turn-from runs the shipped (gate_belief OFF) MCTS root with K
// worlds. The K worlds' regret-matching mixes are then re-averaged by the
// belief's importance weight of each world's drawn sets,
//
//     w_k = prod over revealed mons of P_belief(role, item, ability) /
//                                     P_sampler(role, item, ability)
//
// (P_sampler = the reveal-only belief = what sampleRevealedSet draws), and
// the fraction of decisions whose top row changes is reported — the
// pre-registered band is 3-25%, read against the Dirichlet(8) noise floor.
// A world whose drawn set the belief puts at zero mass gets the floor 1e-3.
//
//   belief-flip <data dir> <corpus dir | files...> [--limit N] [--iters I]
//               [--worlds K] [--turn-from T] [--seed S]

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <random>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "battle/battle_state.h"
#include "battle/belief_tracker.h"
#include "battle/calc.h"
#include "battle/opponent_belief.h"
#include "battle/opponent_model.h"
#include "bot/agent/smart_agent.h"
#include "data/dex.h"
#include "protocol/message.h"
#include "replay_common.h"
#include "util/ids.h"

using nlohmann::json;

namespace {

struct Tally {
    long decisions = 0, flips = 0, evidence = 0, evidenceFlips = 0;
    long noiseFlips = 0;  // Dirichlet(8) control on the same decisions
    long worldsZero = 0, worlds = 0;
    double logRatioSum = 0;
    double maxSpread = 0;  // max over decisions of max(w)/min(w)
    long spreadOver3 = 0;
};

// P(role, item, ability) under a belief; -1 when no hypothesis matches.
double probOf(const battle::OpponentBelief& b, const bot::DecisionReadout::WorldSet& ws) {
    const std::vector<double> w = b.weights();
    for (size_t i = 0; i < w.size(); ++i) {
        const battle::BeliefHypothesis& h = b.hypotheses()[i];
        if (b.roleOf(h).name == ws.role && h.item == ws.item && h.ability == ws.ability) {
            return w[i];
        }
    }
    return -1;
}

std::string argmaxRow(const std::vector<bot::CandidateRow>& rows,
                      const std::vector<double>& weights) {
    std::string best;
    double bestMix = -1;
    for (const auto& r : rows) {
        double mix = 0;
        for (size_t w = 0; w < r.worlds.size() && w < weights.size(); ++w) {
            mix += r.worlds[w].mixProb * weights[w];
        }
        if (mix > bestMix) {
            bestMix = mix;
            best = r.key;
        }
    }
    return best;
}

class Walker {
public:
    Walker(const data::Dex& dex, Tally& tally, int iters, int worlds, int turnFrom, unsigned seed)
        : dex_(dex),
          tally_(tally),
          iters_(iters),
          worlds_(worlds),
          turnFrom_(turnFrom),
          seed_(seed) {}

    void run(const json& replay) {
        if (!replay.contains("players")) return;
        const auto& players = replay["players"];
        if (!players.is_array() || players.size() < 2) return;
        std::string userIds[2] = {util::toId(players[0].get<std::string>()),
                                  util::toId(players[1].get<std::string>())};
        if (userIds[0].empty() || userIds[1].empty() || userIds[0] == userIds[1]) return;
        const std::vector<protocol::Message> msgs = protocol::parseFrame(replay::logOf(replay));
        // Nicknames per side and species ("p1a: Nick" + details): the
        // request idents must carry the nickname the tracker sees on the
        // |switch| lines.
        std::map<std::string, std::string> nickOf[2];
        for (const auto& m : msgs) {
            if ((m.type == "switch" || m.type == "drag") && m.args.size() > 1) {
                const int side = replay::playerIndex({m.args[0].substr(0, 2)});
                if (side < 0) continue;
                const std::string species = battle::speciesFromDetails(m.args[1]);
                const size_t colon = m.args[0].find(": ");
                nickOf[side][species] =
                    colon == std::string::npos ? species : m.args[0].substr(colon + 2);
            }
        }
        for (int p = 0; p < 2; ++p) {
            battle::BattleState view;  // as player p
            view.setDex(&dex_);
            battle::BattleState mirror;  // as the other player: OUR mons as observed
            int side = -1;               // p's side index
            std::mt19937 rng(seed_ + static_cast<unsigned>(p));
            for (const auto& m : msgs) {
                if (m.type == "player" && m.args.size() > 1) {
                    const int s = replay::playerIndex(m.args);
                    if (s >= 0 && util::toId(m.args[1]) == userIds[p]) side = s;
                }
                if (m.type == "turn" && !m.args.empty() && side >= 0) {
                    const int turn = std::atoi(m.args[0].c_str());
                    if (turn >= turnFrom_) decide(view, mirror, nickOf[side], side, rng);
                }
                view.observe(m, userIds[p]);
                mirror.observe(m, userIds[1 - p]);
            }
        }
    }

private:
    void decide(battle::BattleState& view, const battle::BattleState& mirror,
                const std::map<std::string, std::string>& nicks, int side, std::mt19937& rng) {
        const battle::ObservedPokemon* ourActive = mirror.opponentActive();
        const battle::ObservedPokemon* theirActive = view.opponentActive();
        if (!ourActive || !theirActive || ourActive->fainted || theirActive->fainted) return;
        if (!ourActive->transformedInto.empty()) return;
        battle::Request req;
        const std::string sidePrefix = side == 0 ? "p1: " : "p2: ";
        for (const auto& mon : mirror.opponentTeam()) {
            if (mon.species.empty()) continue;
            battle::TeamSlot slot;
            const auto nick = nicks.find(mon.species);
            slot.ident = sidePrefix + (nick == nicks.end() ? mon.species : nick->second);
            slot.details = mon.details;
            const data::Species* sp = dex_.species(mon.species);
            battle::calc::Stats stats;
            if (sp) stats = battle::calc::estimateRandbatsStats(sp->baseStats, mon.level());
            slot.stats = {stats.atk, stats.def, stats.spa, stats.spd, stats.spe};
            const int maxHp = stats.hp > 0 ? stats.hp : 100;
            const int hp = mon.hpPercent();
            slot.condition = mon.fainted || hp <= 0
                                 ? "0 fnt"
                                 : std::to_string(std::max(1, maxHp * hp / 100)) + "/" +
                                       std::to_string(maxHp) +
                                       (mon.status.empty() ? "" : " " + mon.status);
            slot.active = &mon == ourActive;
            slot.item = mon.item;
            slot.ability = mon.ability;
            slot.moves = battle::sampleMoveset(mon, dex_, rng);  // seeded with the reveals
            if (slot.moves.empty()) continue;
            if (!mon.teraType.empty()) {
                slot.terastallized = true;
                slot.teraType = mon.teraType;
            }
            if (slot.active) {
                for (const auto& id : slot.moves) req.moves.push_back({id, 16, false});
            }
            req.team.push_back(std::move(slot));
        }
        if (req.team.empty() || req.moves.empty()) return;
        view.setRequest(req);  // the tracker's refresh point, like the manager

        bot::SmartAgentOptions ao;
        ao.useMcts = true;
        ao.sampleWorlds = worlds_;
        ao.searchIterations = iters_;
        ao.searchThreads = 1;
        ao.seed = rng();
        bot::SmartAgent agent(dex_, ao);
        agent.choose(req, view);
        const bot::DecisionReadout& r = agent.readout();
        if (!(r.stage == bot::Stage::Mcts || r.stage == bot::Stage::MctsMix)) return;
        if (r.worldSets.size() != static_cast<size_t>(worlds_) || r.candidates.empty()) return;

        // The belief's importance weight of every world's draws.
        std::vector<double> weights(worlds_, 1.0);
        bool any = false;
        for (int w = 0; w < worlds_; ++w) {
            double logw = 0;
            for (size_t i = 0; i < r.worldSets[w].size() && i < view.opponentTeam().size(); ++i) {
                const bot::DecisionReadout::WorldSet& ws = r.worldSets[w][i];
                const battle::OpponentBelief* full = view.beliefs().beliefAt(i);
                if (!full || ws.role.empty()) continue;
                battle::OpponentBelief sampler(view.opponentTeam()[i].species, dex_);
                sampler.onReveal(view.opponentTeam()[i]);
                const double pFull = probOf(*full, ws);
                const double pSampler = probOf(sampler, ws);
                if (pFull < 0 || pSampler <= 0) continue;  // a pinned / transformed draw
                ++tally_.worlds;
                if (pFull < 1e-9) ++tally_.worldsZero;
                logw += std::log(std::max(pFull, 1e-3) / pSampler);
            }
            weights[w] = std::exp(logw);
            if (std::fabs(logw) > 1e-6) any = true;
        }
        double sum = 0;
        for (double x : weights) sum += x;
        for (double& x : weights) x = x * worlds_ / sum;
        double lo = 1e9, hi = 0;
        for (double x : weights) {
            lo = std::min(lo, x);
            hi = std::max(hi, x);
        }
        const std::vector<double> uniform(worlds_, 1.0);
        const std::string base = argmaxRow(r.candidates, uniform);
        const std::string alt = argmaxRow(r.candidates, weights);
        ++tally_.decisions;
        if (base != alt) ++tally_.flips;
        if (any) {
            ++tally_.evidence;
            if (base != alt) ++tally_.evidenceFlips;
            tally_.logRatioSum += std::log(hi / lo);
            tally_.maxSpread = std::max(tally_.maxSpread, hi / lo);
            if (hi / lo > 3) ++tally_.spreadOver3;
        }
        // Noise control: Dirichlet(8) weights of the same decision.
        std::vector<double> noise(worlds_);
        std::gamma_distribution<double> gamma(8.0, 1.0);
        double nsum = 0;
        for (double& x : noise) {
            x = gamma(rng);
            nsum += x;
        }
        for (double& x : noise) x = x * worlds_ / nsum;
        if (argmaxRow(r.candidates, noise) != base) ++tally_.noiseFlips;
    }

    const data::Dex& dex_;
    Tally& tally_;
    int iters_, worlds_, turnFrom_;
    unsigned seed_;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
                     "usage: belief-flip <data dir> <corpus dir | files...> [--limit N] "
                     "[--iters I] [--worlds K] [--turn-from T] [--seed S]\n");
        return 2;
    }
    int limit = 40, iters = 300, worlds = 8, turnFrom = 3;
    unsigned seed = 1;
    std::vector<std::filesystem::path> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--limit" && i + 1 < argc)
            limit = std::atoi(argv[++i]);
        else if (a == "--iters" && i + 1 < argc)
            iters = std::atoi(argv[++i]);
        else if (a == "--worlds" && i + 1 < argc)
            worlds = std::atoi(argv[++i]);
        else if (a == "--turn-from" && i + 1 < argc)
            turnFrom = std::atoi(argv[++i]);
        else if (a == "--seed" && i + 1 < argc)
            seed = static_cast<unsigned>(std::atoi(argv[++i]));
        else
            inputs.emplace_back(a);
    }
    const data::Dex dex = data::Dex::load(argv[1]);
    std::vector<std::filesystem::path> files = replay::collectFiles(inputs);
    if (limit > 0 && static_cast<int>(files.size()) > limit) files.resize(limit);
    Tally tally;
    Walker walker(dex, tally, iters, worlds, turnFrom, seed);
    int done = 0;
    for (const auto& f : files) {
        try {
            walker.run(replay::load(f));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "skip %s: %s\n", f.string().c_str(), e.what());
        }
        if (++done % 10 == 0) std::fprintf(stderr, "%d/%zu replays\n", done, files.size());
    }
    const auto pct = [](long a, long b) { return b ? 100.0 * a / b : 0.0; };
    std::printf("replays %zu, mcts decisions %ld (K=%d, %d iterations)\n", files.size(),
                tally.decisions, worlds, iters);
    std::printf("belief reweight vs uniform: top row flips on %ld/%ld = %.1f%%\n", tally.flips,
                tally.decisions, pct(tally.flips, tally.decisions));
    std::printf(
        "  decisions with any belief evidence (weights != 1): %ld/%ld = %.1f%%, flips "
        "there %ld = %.1f%%\n",
        tally.evidence, tally.decisions, pct(tally.evidence, tally.decisions), tally.evidenceFlips,
        pct(tally.evidenceFlips, tally.evidence));
    std::printf(
        "  weight spread on evidence decisions: mean ln(max/min) %.3f, max %.1fx, "
        "spread > 3x on %ld\n",
        tally.evidence ? tally.logRatioSum / tally.evidence : 0.0, tally.maxSpread,
        tally.spreadOver3);
    std::printf("  worlds scored %ld, drawn sets the belief puts at ~0: %ld (%.1f%%)\n",
                tally.worlds, tally.worldsZero, pct(tally.worldsZero, tally.worlds));
    std::printf("Dirichlet(8) noise control: %ld/%ld = %.1f%% flips\n", tally.noiseFlips,
                tally.decisions, pct(tally.noiseFlips, tally.decisions));
    return 0;
}
