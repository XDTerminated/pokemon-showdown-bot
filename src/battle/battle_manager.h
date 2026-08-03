#pragma once

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

#include "battle/battle_state.h"
#include "bot/decision_log.h"
#include "bot/effective_agent.h"
#include "bot/random_agent.h"
#include "bot/smart_agent.h"
#include "data/dex.h"
#include "net/showdown_client.h"
#include "protocol/message.h"
#include "util/config.h"

namespace battle {

// Owns the battle lifecycle: queueing/accepting games, answering every
// server request with an agent choice, and tracking results.
// All handleMessage calls arrive on the websocket thread.
class BattleManager {
public:
    BattleManager(net::ShowdownClient& client, const Config& cfg, const data::Dex& dex);

private:
    const data::Dex& dex_;

public:

    void onLoggedIn();  // called once per login: start searching or challenging
    void handleMessage(const protocol::Message& msg);
    // Called from the main loop (~200ms): last-resort resend of a /choose the
    // server has neither answered nor rejected. Fires only when the whole
    // room has been silent >= 25s AND the choice has been outstanding >= 45s,
    // at most ONCE per rqid — the 15s version resent while the opponent was
    // merely thinking (42 spurious resends; the "too late" errors they drew
    // cascaded into defaults that REPLACED searched moves 5 times).
    void tick();

    // Finished the configured number of battles AND nothing is still live —
    // never shut down mid-game, it forfeits for a real opponent.
    bool done() const { return finished_.load() >= maxBattles_ && live_.load() == 0; }
    bool idle() const { return live_.load() == 0; }  // no battles in flight

private:
    struct ActiveBattle {
        int rqid = 0;
        int defaultedRqid = -1;  // rqid we already fell back to /choose default for
        bool started = false;    // saw |init| (guards double-count on reconnect re-join)
        bool over = false;
        BattleState state;       // everything observed about this battle

        // Last "/choose ...|rqid" sent and still unanswered. Cleared by the
        // next |request| or |turn|; resent by tick() after prolonged room
        // silence (once per rqid) and immediately on a global |raw|
        // message-throttle-notice (the server ate the original).
        std::string pendingChoice;
        int pendingChoiceRqid = -1;
        std::chrono::steady_clock::time_point pendingChoiceSent{};
        // Watchdog inputs: when THIS room last produced any message, and the
        // rqid we already resent once (a second resend never helps — if the
        // first duplicate was rejected, the original is being processed).
        std::chrono::steady_clock::time_point lastRoomMsg{};
        int resentRqid = -1;

        // Turn-order observation for Choice Scarf inference.
        double ourEffSpeed = 0;      // our active's effective speed (from the request)
        int movesThisTurn = 0;       // 0/1/2 |move| lines seen this turn
        bool firstMoverWasOpp = false;
        std::string firstMoveId;     // the first mover's move (priority check)
        bool turnTainted = false;    // switch/|cant| this turn invalidates the read
    };

    void handleBattleMessage(const protocol::Message& msg);
    // The SmartAgent for `room`, created on first use. Agents hold per-battle
    // state (switch-churn gate, last decision, rng), so sharing one across
    // concurrent games cross-contaminated them.
    bot::SmartAgent& agentFor(const std::string& room);
    void handleRequest(const std::string& room, const std::string& json);
    void observeTurnOrder(ActiveBattle& state, const protocol::Message& msg);
    void handleChallenges(const std::string& json);
    void battleFinished(const std::string& room, const std::string& resultLine);
    void queueNext();  // start the next battle if we still owe some

    // handleMessage runs on the websocket thread, tick() on the main loop:
    // both walk battles_, so they serialize on this.
    std::mutex mutex_;

    net::ShowdownClient& client_;
    std::string userId_;
    std::string format_;
    std::string challengeUser_;  // if set, challenge this user instead of laddering
    std::vector<std::string> acceptFrom_;  // if non-empty, only these userids may challenge
    int maxBattles_;
    int concurrent_;  // target number of simultaneous ladder games
    bool ladder_;
    std::string agentName_;  // "smart" (default), "effective", "random"
    int searchDepth_;        // SmartAgent ctor args, kept for per-room creation
    int searchTimeMs_;
    int sampleWorlds_;

    bot::RandomAgent randomAgent_;
    bot::EffectiveAgent effectiveAgent_;
    // Per-decision JSONL training log (decisions.jsonl in the working dir).
    bot::DecisionLog decisionLog_;
    std::map<std::string, bot::SmartAgent> smartAgents_;  // one per room
    std::unordered_map<std::string, ActiveBattle> battles_;
    std::atomic<int> finished_{0};
    std::atomic<int> live_{0};   // battles started but not yet over
    bool pendingAccept_ = false;  // accepted a challenge whose room hasn't opened yet
    bool pendingSearch_ = false;  // /search sent, no |init| yet (server allows one)
    int wins_ = 0;
};

}  // namespace battle
