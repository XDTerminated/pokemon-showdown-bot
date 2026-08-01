#include "battle/battle_manager.h"

#include <iostream>

#include <nlohmann/json.hpp>

#include "battle/request.h"
#include "net/login.h"

namespace battle {

BattleManager::BattleManager(net::ShowdownClient& client, const std::string& username,
                             std::string format, std::string challengeUser, int maxBattles,
                             bool ladder)
    : client_(client),
      userId_(net::toUserId(username)),
      format_(std::move(format)),
      challengeUser_(std::move(challengeUser)),
      maxBattles_(maxBattles),
      ladder_(ladder) {}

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
    }
}

void BattleManager::handleBattleMessage(const protocol::Message& msg) {
    auto& state = battles_[msg.room];
    if (state.over) return;

    if (msg.type == "init") {
        std::cout << "[battle] Started: " << msg.room << "\n";
        client_.sendRoom(msg.room, "/timer on");  // don't let a stalling opponent hang us
    } else if (msg.type == "request") {
        const std::string json = protocol::joinArgs(msg.args);
        if (!json.empty()) handleRequest(msg.room, json);
    } else if (msg.type == "error") {
        // Bad/stale choice. Fall back to the server-picked legal action, once per rqid.
        std::cerr << "[battle] " << msg.room << ": " << msg.raw << "\n";
        if (state.defaultedRqid != state.rqid) {
            state.defaultedRqid = state.rqid;
            client_.sendRoom(msg.room, "/choose default|" + std::to_string(state.rqid));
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

    const std::string choice = agent_.choose(*parsed);
    if (choice.empty()) return;  // wait request — opponent is acting

    client_.sendRoom(room, "/choose " + choice + "|" + std::to_string(parsed->rqid));
}

void BattleManager::handleChallenges(const std::string& json) {
    auto j = nlohmann::json::parse(json, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.contains("challengesFrom")) return;

    for (const auto& [user, format] : j["challengesFrom"].items()) {
        if (format.is_string() && format.get<std::string>() == format_) {
            std::cout << "[battle] Accepting challenge from " << user << "\n";
            client_.sendGlobal("/accept " + user);
        } else {
            std::cout << "[battle] Rejecting challenge from " << user << " (wrong format)\n";
            client_.sendGlobal("/reject " + user);
        }
    }
}

void BattleManager::battleFinished(const std::string& room, const std::string& result) {
    auto& state = battles_[room];
    if (state.over) return;
    state.over = true;

    const int played = finished_.fetch_add(1) + 1;
    std::cout << "[battle] " << result << " " << room << " (" << wins_ << "/" << played
              << " won, target " << maxBattles_ << ")\n";
    client_.sendRoom(room, "/leave");

    if (played < maxBattles_ && challengeUser_.empty() && ladder_) {
        std::cout << "[battle] Searching for the next battle...\n";
        client_.sendGlobal("/search " + format_);
    }
}

}  // namespace battle
