#include "battle/battle_manager.h"

#include <algorithm>
#include <iostream>

#include <nlohmann/json.hpp>

#include "battle/request.h"
#include "net/login.h"

namespace battle {

BattleManager::BattleManager(net::ShowdownClient& client, const Config& cfg,
                             const data::Dex& dex)
    : client_(client),
      userId_(net::toUserId(cfg.username)),
      format_(cfg.format),
      challengeUser_(cfg.challenge_user),
      maxBattles_(cfg.max_battles),
      ladder_(cfg.ladder),
      agentName_(cfg.agent),
      acceptFrom_([&cfg] {
          std::vector<std::string> ids;
          for (const auto& u : cfg.accept_from) ids.push_back(net::toUserId(u));
          return ids;
      }()),
      effectiveAgent_(dex),
      smartAgent_(dex, cfg.search_depth) {}

void BattleManager::onLoggedIn() {
    if (!challengeUser_.empty()) {
        std::cout << "[battle] Challenging " << challengeUser_ << " to " << format_ << "\n";
        client_.sendGlobal("/challenge " + challengeUser_ + ", " + format_);
    } else if (ladder_) {
        std::cout << "[battle] Searching for a " << format_ << " battle...\n";
        client_.sendGlobal("/search " + format_);
    } else {
        std::cout << "[battle] Waiting for incoming challenges (" << format_ << ")\n";
    }
}

void BattleManager::handleMessage(const protocol::Message& msg) {
    if (msg.room.rfind("battle-", 0) == 0) {
        handleBattleMessage(msg);
    } else if (msg.type == "updatechallenges") {
        handleChallenges(protocol::joinArgs(msg.args));
    } else if (msg.type == "pm" && msg.args.size() > 3 &&
               msg.args[2].rfind("/challenge ", 0) == 0) {
        // Modern challenge delivery: |pm| CHALLENGER|us|/challenge FORMAT|FORMAT|||
        const std::string challenger = net::toUserId(msg.args[0]);
        if (challenger == userId_) return;  // echo of our own outgoing challenge
        const std::string format = msg.args[3];
        const bool acceptMode = challengeUser_.empty() && !ladder_;
        const bool idle = live_.load() == 0 && !pendingAccept_ && finished_.load() < maxBattles_;
        const bool allowed =
            acceptFrom_.empty() ||
            std::find(acceptFrom_.begin(), acceptFrom_.end(), challenger) != acceptFrom_.end();
        if (acceptMode && allowed && format == format_ && idle) {
            std::cout << "[battle] Accepting challenge from " << challenger << "\n";
            pendingAccept_ = true;
            client_.sendGlobal("/accept " + challenger);
        } else {
            std::cout << "[battle] Rejecting challenge from " << challenger << " ("
                      << (format == format_ ? "busy or not accepting" : "wrong format")
                      << ")\n";
            client_.sendGlobal("/reject " + challenger);
        }
    }
}

void BattleManager::handleBattleMessage(const protocol::Message& msg) {
    auto& state = battles_[msg.room];
    if (state.over) return;

    state.state.observe(msg, userId_);

    if (msg.type == "init") {
        if (!state.started) {  // re-join after a reconnect fires |init| again
            state.started = true;
            live_.fetch_add(1);
            pendingAccept_ = false;
        }
        std::cout << "[battle] Started: " << msg.room << "\n";
        client_.sendRoom(msg.room, "/timer on");  // don't let a stalling opponent hang us
    } else if (msg.type == "request") {
        const std::string json = protocol::joinArgs(msg.args);
        if (!json.empty()) handleRequest(msg.room, json);
    } else if (msg.type == "error") {
        // |error| is the generic command-failure channel. Only fall back to
        // "default" for genuine choice rejections — a default sent after an
        // unrelated error would silently REPLACE a valid pending choice.
        const std::string err = protocol::joinArgs(msg.args);
        std::cerr << "[battle] " << msg.room << ": " << msg.raw << "\n";
        const bool choiceError = err.rfind("[Invalid choice]", 0) == 0 ||
                                 err.rfind("[Unavailable choice]", 0) == 0;
        if (choiceError && state.rqid > 0 && state.defaultedRqid != state.rqid) {
            state.defaultedRqid = state.rqid;
            client_.sendRoom(msg.room, "/choose default|" + std::to_string(state.rqid));
        }
    } else if (msg.type == "deinit") {
        // Room closed under us without a result (kick, expiry). Don't count it
        // as played, but stop tracking it as live and keep the run going.
        if (state.started && !state.over) {
            std::cerr << "[battle] Aborted without result: " << msg.room << "\n";
            state.over = true;
            live_.fetch_sub(1);
            queueNext();
        }
    } else if (msg.type == "win") {
        const bool won = !msg.args.empty() && net::toUserId(msg.args[0]) == userId_;
        if (won) ++wins_;
        battleFinished(msg.room, won ? "WON" : "LOST");
    } else if (msg.type == "tie") {
        battleFinished(msg.room, "TIED");
    } else if (msg.type == "turn") {
        std::cout << "[battle] " << msg.room << ": turn " << protocol::joinArgs(msg.args) << "\n";
    }
}

void BattleManager::handleRequest(const std::string& room, const std::string& json) {
    auto parsed = Request::parse(json);
    if (!parsed) return;

    auto& state = battles_[room];
    state.rqid = parsed->rqid;

    const std::string choice = agentName_ == "random"
                                   ? randomAgent_.choose(*parsed)
                               : agentName_ == "effective"
                                   ? effectiveAgent_.choose(*parsed, state.state)
                                   : smartAgent_.choose(*parsed, state.state);
    if (choice.empty()) return;  // wait request — opponent is acting

    client_.sendRoom(room, "/choose " + choice + "|" + std::to_string(parsed->rqid));
}

void BattleManager::handleChallenges(const std::string& json) {
    auto j = nlohmann::json::parse(json, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.contains("challengesFrom")) return;

    // Only accept-only mode takes incoming challenges, and only one at a time —
    // otherwise a random challenger drags us into a second concurrent battle
    // (and done() would then let us disconnect mid-game from one of them).
    const bool acceptMode = challengeUser_.empty() && !ladder_;

    for (const auto& [user, format] : j["challengesFrom"].items()) {
        const bool rightFormat = format.is_string() && format.get<std::string>() == format_;
        const bool idle = live_.load() == 0 && !pendingAccept_ && finished_.load() < maxBattles_;
        if (acceptMode && rightFormat && idle) {
            std::cout << "[battle] Accepting challenge from " << user << "\n";
            pendingAccept_ = true;
            client_.sendGlobal("/accept " + user);
        } else {
            std::cout << "[battle] Rejecting challenge from " << user << " ("
                      << (rightFormat ? "busy or not accepting" : "wrong format") << ")\n";
            client_.sendGlobal("/reject " + user);
        }
    }
}

void BattleManager::battleFinished(const std::string& room, const std::string& result) {
    auto& state = battles_[room];
    if (state.over) return;
    state.over = true;
    if (state.started) live_.fetch_sub(1);

    const int played = finished_.fetch_add(1) + 1;
    std::cout << "[battle] " << result << " " << room << " (" << wins_ << "/" << played
              << " won, target " << maxBattles_ << ")\n";
    client_.sendRoom(room, "/leave");
    queueNext();
}

void BattleManager::queueNext() {
    if (finished_.load() >= maxBattles_) return;
    if (!challengeUser_.empty()) {
        std::cout << "[battle] Challenging " << challengeUser_ << " again...\n";
        client_.sendGlobal("/challenge " + challengeUser_ + ", " + format_);
    } else if (ladder_) {
        std::cout << "[battle] Searching for the next battle...\n";
        client_.sendGlobal("/search " + format_);
    }
    // accept-only mode: just go idle and wait for the next challenge
}

}  // namespace battle
