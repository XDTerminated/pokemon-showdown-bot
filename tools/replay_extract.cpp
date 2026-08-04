// replay-extract: turn downloaded Showdown replay JSONs into imitation-learning
// rows. One JSONL row per |move| / |switch| action per player, with the
// position snapshot taken BEFORE the action's message is applied.
//
// Usage: replay-extract [-o out.jsonl] <file.json | dir> ...
//   Directories are expanded to all *.json inside (non-recursive).
//   Rows go to -o (or stdout); stats go to stderr.
//
// Both teams are fully visible in a replay, so each player's OWN side is
// simply the OTHER player's BattleState opponent view: we run two
// BattleStates (one per player userid) over the same log and cross-read.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "battle/battle_state.h"
#include "bot/win_prob.h"  // hazardScore: 2*SR + spikes + tspikes + web
#include "protocol/message.h"
#include "util/ids.h"

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

struct Totals {
    long files = 0, parsed = 0, failed = 0, noWinner = 0;
    long rows = 0, moveRows = 0, switchRows = 0, forcedRows = 0;
    double ratingSum = 0.0;
    long ratingRows = 0;  // rows with a nonzero rating
};

std::string speciesFromDetails(const std::string& details) {
    size_t comma = details.find(',');
    return comma == std::string::npos ? details : details.substr(0, comma);
}

int positiveBoostSum(const battle::Boosts& b) {
    int s = 0;
    for (int v : {b.atk, b.def, b.spa, b.spd, b.spe}) s += std::max(0, v);
    return s;
}

// Player P's own side, as seen by the OTHER player's BattleState.
json ownActiveJson(const battle::BattleState& otherView, const battle::Boosts& ourBoosts) {
    for (const auto& mon : otherView.opponentTeam()) {
        if (mon.active) {
            return {{"species", mon.species},
                    {"hpPct", mon.hpPercent()},
                    {"status", mon.status},
                    {"boostsSum", positiveBoostSum(ourBoosts)}};
        }
    }
    // Between faint and replacement there is no active mon.
    return {{"species", ""}, {"hpPct", 0}, {"status", ""}, {"boostsSum", 0}};
}

json oppActiveJson(const battle::BattleState& myView) {
    if (const battle::ObservedPokemon* mon = myView.opponentActive()) {
        return {{"species", mon->species},
                {"hpPct", mon->hpPercent()},
                {"status", mon->status},
                {"boostsSum", positiveBoostSum(myView.opponentBoosts())}};
    }
    return {{"species", ""}, {"hpPct", 0}, {"status", ""}, {"boostsSum", 0}};
}

int aliveCount(const battle::BattleState& view, int teamSize) {
    int fainted = 0;
    for (const auto& mon : view.opponentTeam()) {
        if (mon.fainted) ++fainted;
    }
    return std::max(0, teamSize - fainted);
}

// Process one replay file; returns rows appended to `out` (already
// result-patched). Throws on malformed JSON / missing fields.
long processFile(const fs::path& path, std::ostream& out, Totals& tot) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open file");
    json replay = json::parse(in);  // throws on bad JSON

    const std::string replayId = replay.value("id", path.stem().string());
    const std::string log = replay.at("log").get<std::string>();
    const auto& players = replay.at("players");
    if (!players.is_array() || players.size() < 2) throw std::runtime_error("need 2 players");

    const std::string userIds[2] = {util::toId(players[0].get<std::string>()),
                                    util::toId(players[1].get<std::string>())};
    if (userIds[0].empty() || userIds[1].empty() || userIds[0] == userIds[1]) {
        throw std::runtime_error("bad player userids");
    }

    int topRating = 0;
    if (replay.contains("rating") && replay["rating"].is_number()) {
        topRating = replay["rating"].get<int>();
    }

    battle::BattleState state[2];
    int rating[2] = {0, 0};       // from |player|pX|name|avatar|rating
    int teamSize[2] = {6, 6};     // from |teamsize|; randbats default 6
    int sideToPlayer[2] = {0, 1}; // p1 -> player index, p2 -> player index
    int winner = -1;

    struct PendingRow {
        int player;
        json row;
    };
    std::vector<PendingRow> rows;

    for (const protocol::Message& msg : protocol::parseFrame(log)) {
        const auto& args = msg.args;

        if (msg.type == "player") {
            // |player|p1|username|avatar|rating  (also bare "|player|p1" on leave)
            if (args.size() > 1 && (args[0] == "p1" || args[0] == "p2")) {
                const int side = args[0] == "p1" ? 0 : 1;
                const std::string uid = util::toId(args[1]);
                for (int i = 0; i < 2; ++i) {
                    if (uid == userIds[i]) {
                        sideToPlayer[side] = i;
                        if (args.size() > 3) {
                            int r = std::atoi(args[3].c_str());
                            if (r > 0) rating[i] = r;
                        }
                    }
                }
            }
        } else if (msg.type == "teamsize") {
            if (args.size() > 1 && (args[0] == "p1" || args[0] == "p2")) {
                const int n = std::atoi(args[1].c_str());
                if (n > 0 && n <= 6) teamSize[sideToPlayer[args[0] == "p1" ? 0 : 1]] = n;
            }
        } else if (msg.type == "win") {
            if (!args.empty()) {
                const std::string uid = util::toId(args[0]);
                if (uid == userIds[0]) winner = 0;
                else if (uid == userIds[1]) winner = 1;
            }
        }

        // Emit the snapshot BEFORE this action's message mutates the states.
        const bool isAction = (msg.type == "move" || msg.type == "switch") &&
                              args.size() > 1 && args[0].size() >= 2 &&
                              args[0][0] == 'p' && (args[0][1] == '1' || args[0][1] == '2');
        if (isAction) {
            const int a = sideToPlayer[args[0][1] == '1' ? 0 : 1];  // actor
            const int o = 1 - a;
            const battle::BattleState& mine = state[a];    // a's view (opp = o)
            const battle::BattleState& theirs = state[o];  // o's view (opp = a) = a's own side

            // Pre-turn-1 |switch| lines are the server placing leads (randbats:
            // no team preview decision) — not player actions, skip them.
            const bool isLead = msg.type == "switch" && mine.turn() == 0;
            if (!isLead) {
                json action;
                if (msg.type == "move") {
                    action = {{"kind", "move"}, {"id", util::toId(args[1])}};
                    for (size_t i = 2; i < args.size(); ++i) {
                        if (args[i].find("[from]") != std::string::npos) {
                            action["forced"] = true;
                            break;
                        }
                    }
                } else {
                    action = {{"kind", "switch"},
                              {"id", util::toId(speciesFromDetails(args[1]))}};
                }

                json ourBench = json::array();
                json ourBenchDetail = json::array();
                for (const auto& mon : theirs.opponentTeam()) {
                    if (!mon.active && !mon.fainted) {
                        ourBench.push_back(mon.species);
                        ourBenchDetail.push_back({{"species", mon.species},
                                                  {"hpPct", mon.hpPercent()},
                                                  {"status", mon.status}});
                    }
                }
                json oppRevealed = json::array();
                json oppRevealedDetail = json::array();
                for (const auto& mon : mine.opponentTeam()) {
                    oppRevealed.push_back(mon.species);
                    if (!mon.active && !mon.fainted) {
                        oppRevealedDetail.push_back({{"species", mon.species},
                                                     {"hpPct", mon.hpPercent()},
                                                     {"status", mon.status}});
                    }
                }

                std::string oppLastMove;
                if (const auto* opp = mine.opponentActive()) oppLastMove = opp->lastMove;

                json stateJ = {
                    {"ourActive", ownActiveJson(theirs, mine.ourBoosts())},
                    {"oppActive", oppActiveJson(mine)},
                    {"ourAlive", aliveCount(theirs, teamSize[a])},
                    {"oppAlive", aliveCount(mine, teamSize[o])},
                    {"ourBench", std::move(ourBench)},
                    {"ourBenchDetail", std::move(ourBenchDetail)},
                    {"oppRevealed", std::move(oppRevealed)},
                    {"oppRevealedDetail", std::move(oppRevealedDetail)},
                    {"hazOur", bot::hazardScore(mine.ourConditions())},
                    {"hazOpp", bot::hazardScore(mine.opponentConditions())},
                    {"weather", mine.weather()},
                    {"ourLastMove", mine.ourLastMove()},
                    {"oppLastMove", oppLastMove},
                };

                json row = {
                    {"schema", 2},
                    {"replay", replayId},
                    {"player", a == sideToPlayer[0] ? "p1" : "p2"},
                    {"rating", 0},  // patched below once |player| ratings settle
                    {"turn", mine.turn()},
                    {"result", 0},  // patched below once |win| is seen
                    {"action", std::move(action)},
                    {"state", std::move(stateJ)},
                };
                rows.push_back({a, std::move(row)});
            }
        }

        state[0].observe(msg, userIds[0]);
        state[1].observe(msg, userIds[1]);
    }

    if (winner < 0) {
        ++tot.noWinner;  // tie / dead replay: no imitation label, skip file
        return 0;
    }

    long emitted = 0;
    for (auto& pr : rows) {
        const int r = rating[pr.player] > 0 ? rating[pr.player] : topRating;
        pr.row["rating"] = r;
        pr.row["result"] = pr.player == winner ? 1 : 0;
        out << pr.row.dump() << '\n';
        ++emitted;
        ++tot.rows;
        const std::string kind = pr.row["action"]["kind"].get<std::string>();
        if (kind == "move") ++tot.moveRows;
        else ++tot.switchRows;
        if (pr.row["action"].contains("forced")) ++tot.forcedRows;
        if (r > 0) {
            tot.ratingSum += r;
            ++tot.ratingRows;
        }
    }
    return emitted;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<fs::path> inputs;
    std::string outPath;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-o" && i + 1 < argc) {
            outPath = argv[++i];
        } else {
            inputs.emplace_back(arg);
        }
    }
    if (inputs.empty()) {
        std::fprintf(stderr, "usage: replay-extract [-o out.jsonl] <file.json|dir>...\n");
        return 2;
    }

    // Expand directories to their *.json files (sorted for reproducibility).
    std::vector<fs::path> files;
    for (const fs::path& p : inputs) {
        if (fs::is_directory(p)) {
            std::vector<fs::path> dirFiles;
            for (const auto& e : fs::directory_iterator(p)) {
                if (e.is_regular_file() && e.path().extension() == ".json") {
                    dirFiles.push_back(e.path());
                }
            }
            std::sort(dirFiles.begin(), dirFiles.end());
            files.insert(files.end(), dirFiles.begin(), dirFiles.end());
        } else {
            files.push_back(p);
        }
    }

    std::ofstream outFile;
    if (!outPath.empty()) {
        outFile.open(outPath, std::ios::binary);
        if (!outFile) {
            std::fprintf(stderr, "cannot open output %s\n", outPath.c_str());
            return 2;
        }
    }
    std::ostream& out = outPath.empty() ? std::cout : outFile;

    Totals tot;
    const bool perFile = files.size() <= 10;
    for (const fs::path& f : files) {
        ++tot.files;
        try {
            long n = processFile(f, out, tot);
            ++tot.parsed;
            if (perFile) {
                std::fprintf(stderr, "%s: %ld rows\n", f.filename().string().c_str(), n);
            }
        } catch (const std::exception& e) {
            ++tot.failed;
            std::fprintf(stderr, "PARSE FAIL %s: %s\n", f.filename().string().c_str(),
                         e.what());
        }
    }

    const long games = tot.parsed - tot.noWinner;
    std::fprintf(stderr,
                 "files=%ld parsed=%ld failed=%ld noWinner=%ld\n"
                 "rows=%ld games=%ld rows/game=%.1f\n"
                 "moves=%ld switches=%ld forced=%ld\n"
                 "meanRating=%.1f (over %ld rated rows)\n",
                 tot.files, tot.parsed, tot.failed, tot.noWinner, tot.rows, games,
                 games > 0 ? static_cast<double>(tot.rows) / games : 0.0, tot.moveRows,
                 tot.switchRows, tot.forcedRows,
                 tot.ratingRows > 0 ? tot.ratingSum / tot.ratingRows : 0.0, tot.ratingRows);
    return tot.failed > 0 ? 1 : 0;
}
