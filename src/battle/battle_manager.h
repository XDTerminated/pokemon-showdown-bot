#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "battle/battle_state.h"
#include "battle/request.h"
#include "bot/agent/effective_agent.h"
#include "bot/agent/random_agent.h"
#include "bot/agent/smart_agent.h"
#include "bot/decision_log.h"
#include "data/dex.h"
#include "net/showdown_client.h"
#include "protocol/message.h"
#include "util/big_thread.h"
#include "util/config.h"

namespace battle {

// Owns the battle lifecycle: queueing/accepting games, answering every
// server request with an agent choice, and tracking results.
// All handleMessage calls arrive on the websocket thread.
class BattleManager {
public:
    BattleManager(net::ShowdownClient& client, const Config& cfg, const data::Dex& dex);
    ~BattleManager();  // stops the choice worker pool

    // Called once per login handshake. First login: start searching or
    // challenging. A re-login after a connection drop (2026-08-28: both
    // paired-run bots reconnected fine but never searched again) instead
    // re-joins every room that was live at the drop -- a battle still
    // running server-side answers with |init| + its log -- forgets the
    // session's dead search/challenge/accept state, and refills to the
    // concurrency target through queueNext(). Rooms that stay silent past
    // the restore grace are abandoned from tick() (aborted, not counted).
    void onLoggedIn();
    // The socket closed under us (socket thread). The server drops a
    // disconnected user's search, challenges and pending accept.
    void onConnectionLost();
    // Test hook: how long a live room may stay silent after a re-login
    // before it is abandoned (default 20 s).
    void setReconnectGrace(std::chrono::milliseconds grace) { reconnectGrace_ = grace; }
    // Every server line. Runs under mutex_; an exception out of a handler
    // (a JSON shape surprise, a bad_alloc) is logged and the line dropped --
    // it must never unwind the websocket thread and take the process down
    // with live battles.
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
    // A stop (stop.grind or requestStop) was asked for and nothing is left in
    // flight: no game, no accepted challenge, no search that could still match.
    bool drained();
    // Finish the live games, start no more (what stop.grind does).
    void requestStop();
    bool idle() const { return live_.load() == 0; }  // no battles in flight

private:
    struct ActiveBattle {
        int rqid = 0;
        int defaultedRqid = -1;  // rqid we already fell back to /choose default for
        bool started = false;    // saw |init| (guards double-count on reconnect re-join)
        bool over = false;
        // Set on re-login for every room live at the drop; cleared by the
        // room's next message; still set at the restore deadline = abandon.
        bool awaitingRestore = false;
        // Ladder mode with accept_from: a room that opens while an /accept is
        // out may be that challenge or the ladder search. `unidentified` until
        // the opponent's |player| line says which; `friendly` = the challenge.
        bool unidentified = false;
        bool friendly = false;
        BattleState state;  // everything observed about this battle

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
        // rqid the server told us (|sentchoice|, reconnect re-delivery) it
        // already holds a choice for: no search, no send for it.
        int sentChoiceRqid = -1;

        // Turn-order observation for Choice Scarf inference.
        double ourEffSpeed = 0;  // our active's effective speed (from the request)
        int movesThisTurn = 0;   // 0/1/2 |move| lines seen this turn
        bool firstMoverWasOpp = false;
        std::string firstMoveId;   // the first mover's move (priority check)
        bool turnTainted = false;  // switch/|cant| this turn invalidates the read

        // Worker-pool bookkeeping (guarded by mutex_). `choosing` is true from
        // the moment the room is queued for a worker until the worker finishes
        // and no newer request is waiting — it guarantees at most ONE choose()
        // in flight per room. `queuedRequest` is the latest unanswered request;
        // a newer |request| simply replaces it (the old one is superseded).
        bool choosing = false;
        std::optional<battle::Request> queuedRequest;
    };

    void handleMessageLocked(const protocol::Message& msg);  // caller holds mutex_
    void handleBattleMessage(const protocol::Message& msg);
    // The SmartAgent for `room`, created on first use. Agents hold per-battle
    // state (switch-churn gate, last decision, rng), so sharing one across
    // concurrent games cross-contaminated them. shared_ptr: a worker mid-
    // choose() keeps the agent alive even if the room is erased under it.
    std::shared_ptr<bot::SmartAgent> agentFor(const std::string& room);
    void handleRequest(ActiveBattle& state, const std::string& room, const std::string& json);
    // Record + send "/choose CHOICE|rqid" for `room`. Caller must hold mutex_.
    void sendChoiceLocked(ActiveBattle& state, const std::string& room, const std::string& choice,
                          int rqid);
    // Choice worker: pops a room, snapshots its state, runs the (seconds-long)
    // search OUTSIDE the lock, then sends the result if it is still current.
    void workerLoop();
    void observeTurnOrder(ActiveBattle& state, const protocol::Message& msg);
    void handleChallenges(const std::string& json);
    void answerChallenge(const std::string& user, const std::string& format);
    [[nodiscard]] bool mayChallenge(const std::string& userId) const;
    void identifyOpponent(ActiveBattle& state, const std::string& name);
    void endLive(const ActiveBattle& state);  // the room is no longer in flight
    void battleFinished(const std::string& room, const std::string& resultLine);
    void resendThrottledLocked();
    void renameRoomLocked(const std::string& from, const std::string& to);
    // The room is gone without a result: free its slot. Caller holds mutex_.
    void dropRoomLocked(const std::string& room);
    [[nodiscard]] bool stopWanted() const;
    void queueNext();  // start the next battle if we still owe some
    // Restore grace expired: drop every room that never answered the
    // re-join (tombstoned like a |deinit| abort) and refill. Caller holds mutex_.
    void abandonUnrestoredLocked();

    // Declared first: the agents below take it in their constructors.
    const data::Dex& dex_;

    // handleMessage runs on the websocket thread, tick() on the main loop, and
    // the choice workers touch battles_/queues between searches: all of them
    // serialize on this. The search itself never runs under the lock.
    std::mutex mutex_;

    // Choice worker pool: MCTS/maximin searches run here instead of on the
    // websocket thread, so a long search no longer stalls message handling or
    // the other concurrent battles. choiceQueue_ holds room names; a room is
    // queued at most once (see ActiveBattle::choosing).
    std::deque<std::string> choiceQueue_;
    std::condition_variable choiceCv_;
    bool stopping_ = false;
    bool stopRequested_ = false;
    bool searchCancelled_ = false;  // /cancelsearch sent for the pending search
    std::unordered_map<std::string, std::string> renamed_;  // old room id -> new
    std::vector<util::BigThread> workers_;

    // Search-retry: a /search the server rejects with a POPUP (per-IP rate
    // limit: "limited to 12 battles every 3 minutes") sends NO updatesearch,
    // so pendingSearch_ strands true and the refill loop deadlocks the moment
    // no games are live — a two-account paired run starved one bot for hours
    // this way. A popup while a search is pending arms this timer; the retry
    // thread clears the stuck flag after the backoff and re-queues. The 65s
    // backoff keeps retries ~3 per quota window, never a hot loop (spamming
    // /search into a rate limit risks the IP).
    void searchRetryLoop();
    std::condition_variable retryCv_;
    std::chrono::steady_clock::time_point searchRetryAt_{};
    // When the last /search actually went out — queueNext treats a pending
    // search older than 3 minutes as silently dropped (no popup, no
    // updatesearch) and re-issues. Also the guard against the OPPOSITE
    // mistake: pendingSearch_ is set when /search is queued, before it
    // reaches the wire, and the server's login-time / game-end
    // |updatesearch|{"searching":[]} that lands inside that window is about
    // the PREVIOUS state -- clearing on it re-issued the search and drew an
    // "already searching" popup. Empty-searching updates within 2s of the
    // send are ignored.
    std::chrono::steady_clock::time_point lastSearchSent_{};
    bool searchRetryArmed_ = false;
    std::thread retryThread_;

    net::ShowdownClient& client_;
    std::string userId_;
    std::string format_;
    std::string challengeUser_;            // if set, challenge this user instead of laddering
    std::vector<std::string> acceptFrom_;  // if non-empty, only these userids may challenge;
                                           // on the ladder, one extra game for them
    int maxBattles_;
    int concurrent_;  // target number of simultaneous ladder games
    bool ladder_;
    bool setTimer_;                        // send /timer on at battle start (off for friendlies)
    std::string agentName_;                // "mcts" (default), "smart", "effective", "random"
    bot::SmartAgentOptions agentOptions_;  // per-room SmartAgent construction
    unsigned agentsCreated_ = 0;           // per-room seed derivation (config seed != 0)

    bot::RandomAgent randomAgent_;
    bot::EffectiveAgent effectiveAgent_;
    // Per-decision JSONL training log (decisions.jsonl in the working dir).
    bot::DecisionLog decisionLog_;
    std::map<std::string, std::shared_ptr<bot::SmartAgent>> smartAgents_;  // one per room
    std::unordered_map<std::string, ActiveBattle> battles_;
    // Rooms we have fully left (|deinit| after the result): their ActiveBattle
    // is erased so a 400-game grind doesn't carry 400 dead BattleStates, and
    // the name is tombstoned here so any late message for the room is ignored
    // exactly as `over` used to ignore it (never re-processed on a fresh entry).
    std::unordered_set<std::string> closedRooms_;
    std::atomic<int> finished_{0};
    std::atomic<int> live_{0};  // battles started but not yet over
    int friendlyLive_ = 0;      // of those, challenges taken beside the ladder (mutex_)
    // Reconnect bookkeeping (guarded by mutex_): logins_ tells a re-login
    // from the first one; disconnected_ mutes the choice watchdog (a resend
    // into a dead socket is lost, and after re-login the room may be gone);
    // restoreDeadline_ is when tick() abandons the rooms still awaitingRestore.
    int logins_ = 0;
    bool disconnected_ = false;
    std::chrono::milliseconds reconnectGrace_{20000};
    std::chrono::steady_clock::time_point restoreDeadline_{};
    bool pendingAccept_ = false;  // accepted a challenge whose room hasn't opened yet
    // When the /accept went out. A challenger who cancels before the room
    // opens leaves no |init| and no updatechallenges signal for OUR side, so
    // tick() expires a stale pendingAccept_ instead of stranding accept mode.
    std::chrono::steady_clock::time_point pendingAcceptAt_{};
    bool pendingSearch_ = false;  // /search sent, no |init| yet (server allows one)
    // /challenge sent, no |init| yet. Showdown allows ONE outstanding challenge
    // (but any number of live battles), so this mirrors pendingSearch_: cleared
    // by |init| (challenge consumed) or by updatechallenges reporting
    // challengeTo:null (rejected/cancelled — see challengeRetryAt_).
    bool pendingChallenge_ = false;
    // When the /challenge went out. A challenge the server swallows (target
    // offline, a popup with no updatechallenges) would strand
    // pendingChallenge_ exactly like a cancelled accept strands
    // pendingAccept_; tick() expires it after 45s and re-challenges via
    // challengeRetryAt_.
    std::chrono::steady_clock::time_point pendingChallengeAt_{};
    // When a challenge is rejected, re-challenge only after this instant (via
    // tick()). An immediate re-challenge against an acceptor that rejects
    // while busy would spin a tight reject/re-challenge message loop.
    std::chrono::steady_clock::time_point challengeRetryAt_{};
    // Read by the result line under mutex_ today, but a counter that a
    // future status probe may read from the main loop is cheaper atomic
    // than "remember to lock".
    std::atomic<int> wins_{0};
};

}  // namespace battle
