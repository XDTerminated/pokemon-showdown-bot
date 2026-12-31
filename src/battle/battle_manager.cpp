#include "battle/battle_manager.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "battle/calc.h"
#include "battle/opponent_model.h"
#include "battle/request.h"
#include "net/login.h"
#include "util/ids.h"

namespace battle {

BattleManager::BattleManager(net::ShowdownClient& client, const Config& cfg, const data::Dex& dex)
    : dex_(dex),
      client_(client),
      userId_(util::toId(cfg.username)),
      format_(cfg.format),
      challengeUser_(cfg.challenge_user),
      acceptFrom_([&cfg] {
          std::vector<std::string> ids;
          for (const auto& u : cfg.accept_from) ids.push_back(util::toId(u));
          return ids;
      }()),
      maxBattles_(cfg.max_battles),
      concurrent_(std::max(1, cfg.concurrent_battles)),
      ladder_(cfg.ladder),
      setTimer_(cfg.set_timer),
      agentName_(cfg.agent),
      agentOptions_([&] {
          bot::SmartAgentOptions o;
          o.searchDepth = cfg.search_depth;
          o.useMcts = cfg.agent == "mcts";
          o.searchTimeMs = cfg.search_time_ms;
          o.sampleWorlds = cfg.sample_worlds;
          o.searchIterations = cfg.search_iterations;
          o.searchThreads = cfg.search_threads;
          o.gates = cfg.gates;
          o.seed = cfg.seed;
          return o;
      }()),
      effectiveAgent_(dex) {
    // Choice worker pool: one worker per concurrent battle so no room ever
    // waits behind another room's search (a queued decision would otherwise
    // pay the full search budget twice). Floor of 4 keeps headroom for
    // challenge bursts; cap of 8 matches the logical CPU count.
    const int workers = std::clamp(concurrent_, 4, 8);
    workers_.reserve(workers);
    for (int i = 0; i < workers; ++i) {
        workers_.emplace_back([this] { workerLoop(); });
    }
    retryThread_ = std::thread([this] { searchRetryLoop(); });
}

BattleManager::~BattleManager() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    choiceCv_.notify_all();
    retryCv_.notify_all();
    for (auto& t : workers_) t.join();
    if (retryThread_.joinable()) retryThread_.join();
}

void BattleManager::searchRetryLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        retryCv_.wait(lock, [this] { return stopping_ || searchRetryArmed_; });
        if (stopping_) return;
        // Sleep out the backoff. wait_until captures the deadline by value, so
        // a re-arm (later popup) that pushes searchRetryAt_ out must re-enter
        // the wait — otherwise the retry fires on the stale earlier deadline.
        while (!stopping_) {
            const auto deadline = searchRetryAt_;
            if (retryCv_.wait_until(lock, deadline, [this] { return stopping_; })) {
                return;
            }
            if (std::chrono::steady_clock::now() >= searchRetryAt_) break;
        }
        searchRetryArmed_ = false;
        if (pendingSearch_) {
            std::cout << "[battle] Search looked dropped (rate limit?); retrying...\n";
            pendingSearch_ = false;
            queueNext();
        }
    }
}

// Per-room agents: SmartAgent keeps per-battle state (turnsSinceSwitch_,
// lastDecision_, rng_), and one shared instance across concurrent games made
// a switch in game A block the next switch in game B ("switch churn").
std::shared_ptr<bot::SmartAgent> BattleManager::agentFor(const std::string& room) {
    auto it = smartAgents_.find(room);
    if (it == smartAgents_.end()) {
        bot::SmartAgentOptions opts = agentOptions_;
        // A configured seed gives every room its own derived seed (the k-th
        // agent of the process gets seed + k): reproducible per process, no
        // two rooms sharing a stream.
        if (opts.seed != 0) opts.seed += agentsCreated_;
        ++agentsCreated_;
        it = smartAgents_.emplace(room, std::make_shared<bot::SmartAgent>(dex_, opts)).first;
    }
    return it->second;
}

void BattleManager::onConnectionLost() {
    std::lock_guard<std::mutex> lock(mutex_);
    disconnected_ = true;
    // The session's server-side state dies with the socket: a queued search
    // and outstanding challenges are cancelled, an accepted challenge never
    // opens. Re-login re-issues whatever the refill logic still wants.
    pendingSearch_ = false;
    pendingAccept_ = false;
    pendingChallenge_ = false;
    pendingChallengeAt_ = {};
}

void BattleManager::onLoggedIn() {
    // Runs on the socket thread; pendingSearch_/pendingChallenge_/
    // lastSearchSent_ are read under mutex_ by tick() and the retry loop.
    std::lock_guard<std::mutex> lock(mutex_);
    if (logins_++ > 0) {
        // Re-login after a drop. The name may have merged back into the
        // server's still-alive user (then the rooms re-|init| on their own
        // and /join is a no-op) or landed on a fresh session (then /join
        // reclaims a battle that is still running); either way a room that
        // stays silent through the grace is gone and gets abandoned.
        disconnected_ = false;
        pendingSearch_ = false;
        pendingAccept_ = false;
        pendingChallenge_ = false;
        pendingChallengeAt_ = {};
        int liveRooms = 0;
        for (auto& [room, st] : battles_) {
            if (!st.started || st.over) continue;
            st.awaitingRestore = true;
            ++liveRooms;
            client_.sendGlobal("/join " + room);
        }
        std::cout << "[battle] Re-login after reconnect: " << liveRooms
                  << " live room(s) to restore; refilling to " << concurrent_ << "\n";
        if (liveRooms > 0) restoreDeadline_ = std::chrono::steady_clock::now() + reconnectGrace_;
        queueNext();
        return;
    }
    if (!challengeUser_.empty()) {
        std::cout << "[battle] Challenging " << challengeUser_ << " to " << format_ << "\n";
        client_.sendGlobal("/challenge " + challengeUser_ + ", " + format_);
        pendingChallenge_ = true;
        pendingChallengeAt_ = std::chrono::steady_clock::now();
    } else if (ladder_) {
        std::cout << "[battle] Searching for a " << format_ << " battle...\n";
        client_.sendGlobal("/search " + format_);
        pendingSearch_ = true;
        searchCancelled_ = false;
        lastSearchSent_ = std::chrono::steady_clock::now();
    } else {
        std::cout << "[battle] Waiting for incoming challenges (" << format_ << ")\n";
    }
}

void BattleManager::handleMessage(const protocol::Message& msg) {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        handleMessageLocked(msg);
    } catch (const std::exception& e) {
        std::cerr << "[battle] handleMessage threw (" << e.what() << "); dropping: " << msg.raw
                  << "\n";
    }
}

void BattleManager::handleMessageLocked(const protocol::Message& msg) {
    if (msg.room.rfind("battle-", 0) == 0) {
        handleBattleMessage(msg);
    } else if (msg.type == "updatesearch") {
        // Authoritative search state. A /search can be silently rejected
        // (popup), which would strand pendingSearch_ true and deadlock the
        // refill loop once all live games finish.
        const auto j = nlohmann::json::parse(protocol::joinArgs(msg.args), nullptr, false);
        if (!j.is_object()) return;
        const bool searching =
            j.contains("searching") && j["searching"].is_array() && !j["searching"].empty();
        // A match clears the search and lists its room BEFORE that room's
        // |init|: the search was consumed, not dropped. Searching again here
        // put one ladder game too many on the board.
        if (!searching && j.contains("games") && j["games"].is_object()) {
            for (const auto& [room, title] : j["games"].items()) {
                if (!battles_.count(room) && !closedRooms_.count(room)) return;
            }
        }
        // An empty-searching update that lands within 2s of our /search is
        // the server describing the state BEFORE our search reached it (the
        // login-time and game-end updates): acting on it re-issued the
        // search and drew an "already searching" popup.
        const bool staleEmpty = !searching && std::chrono::steady_clock::now() - lastSearchSent_ <
                                                  std::chrono::seconds(2);
        if (pendingSearch_ && !searching && !staleEmpty) {
            pendingSearch_ = false;
            queueNext();
        }
    } else if (msg.type == "popup" ||
               (msg.type == "pm" && msg.args.size() > 2 && msg.args[2].rfind("/error", 0) == 0)) {
        // The per-IP battle rate limit ("...limited to 12 battles every 3
        // minutes") rejects a /search with a popup and NO updatesearch — the
        // guard above never fires and pendingSearch_ strands true forever.
        // Arm the backoff retry on THAT text only; if an updatesearch DOES
        // clear the flag first, the retry no-ops. 65s keeps attempts ~3 per
        // 3-minute quota window. Any other popup (a /challenge to an offline
        // user, "already searching", a chat notice) is not a dropped search:
        // arming on all of them turned a harmless duplicate /search into a
        // 65s-period spam loop, and the 3-minute staleness net in queueNext
        // still catches a search dropped with no popup at all.
        const std::string text = protocol::joinArgs(msg.args);
        const bool rateLimited = text.find("limited to") != std::string::npos ||
                                 text.find("battles every") != std::string::npos;
        if (pendingSearch_ && ladder_ && rateLimited) {
            searchRetryAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(65);
            searchRetryArmed_ = true;
            retryCv_.notify_all();
        }
        // A popup while our /challenge is outstanding is almost always its
        // rejection (user offline, wrong format, rate limit) — the local
        // server sends no updatechallenges for it. Make sure the 45s expiry
        // in tick() is armed so the refill loop cannot strand.
        if (pendingChallenge_ && pendingChallengeAt_ == std::chrono::steady_clock::time_point{}) {
            pendingChallengeAt_ = std::chrono::steady_clock::now();
        }
    } else if (msg.type == "raw" && msg.raw.find("message-throttle-notice") != std::string::npos) {
        resendThrottledLocked();
    } else if (msg.type == "updatechallenges") {
        handleChallenges(protocol::joinArgs(msg.args));
    } else if (msg.type == "pm" && msg.args.size() >= 3 && msg.args[2] == "/challenge" &&
               !challengeUser_.empty() && pendingChallenge_ &&
               util::toId(msg.args[0]) == util::toId(challengeUser_)) {
        // Bare "/challenge" pm FROM the user we are challenging: our outgoing
        // challenge was resolved. The local server sends NO updatechallenges,
        // so this pm is the only rejection signal (on accept, |init| lands
        // right after and re-fills immediately; the delayed retry below is
        // then gated off by pendingChallenge_). Retry via tick() instead of
        // inline: an acceptor that rejects while busy would otherwise trade
        // instant reject/re-challenge messages with us in a tight loop.
        pendingChallenge_ = false;
        challengeRetryAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    } else if (msg.type == "pm" && msg.args.size() > 3 &&
               msg.args[2].rfind("/challenge ", 0) == 0) {
        // Modern challenge delivery: |pm| CHALLENGER|us|/challenge FORMAT|FORMAT|||
        const std::string challenger = util::toId(msg.args[0]);
        if (challenger == userId_) return;  // echo of our own outgoing challenge
        answerChallenge(challenger, msg.args[3]);
    }
}

// The throttle notice (in the room the message was for, or with no room) is
// the only trace of a silently dropped message.
void BattleManager::resendThrottledLocked() {
    // The victim is whatever we sent just
    // before it: resend the choices sent in the last 1.5s, not every
    // room's outstanding choice — a choice the server accepted 20s ago
    // (opponent still thinking) draws a "too late" rejection when resent,
    // and those cascaded into defaults that replaced searched moves.
    const auto now = std::chrono::steady_clock::now();
    for (auto& [room, st] : battles_) {
        if (st.over || st.pendingChoice.empty()) continue;
        if (now - st.pendingChoiceSent > std::chrono::milliseconds(1500)) continue;
        std::cerr << "[battle] " << room
                  << ": server throttle dropped a message; resending choice\n";
        st.pendingChoiceSent = now;
        client_.sendRoom(room, st.pendingChoice);
    }
}

void BattleManager::renameRoomLocked(const std::string& from, const std::string& to) {
    auto node = battles_.extract(from);
    if (node.empty()) return;
    std::cout << "[battle] " << from << " is now " << to << "\n";
    node.key() = to;
    battles_.insert(std::move(node));
    if (auto agent = smartAgents_.extract(from); !agent.empty()) {
        agent.key() = to;
        smartAgents_.insert(std::move(agent));
    }
    for (std::string& queued : choiceQueue_) {
        if (queued == from) queued = to;
    }
    renamed_[from] = to;  // a worker mid-search still knows the old name
    closedRooms_.insert(from);
}

void BattleManager::dropRoomLocked(const std::string& room) {
    // Not counted as played, no longer live, tombstoned so a straggler cannot
    // resurrect it. A worker mid-choose() finds it gone and drops the pick.
    const auto it = battles_.find(room);
    const bool live = it != battles_.end() && it->second.started && !it->second.over;
    if (live) endLive(it->second);
    smartAgents_.erase(room);
    battles_.erase(room);
    closedRooms_.insert(room);
    if (live) queueNext();
}

void BattleManager::requestStop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopRequested_ = true;
}

bool BattleManager::stopWanted() const {
    return stopRequested_ || std::ifstream("stop.grind").good();
}

bool BattleManager::drained() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopWanted() && live_.load() == 0 && !pendingAccept_ &&
           (!pendingSearch_ || (searchCancelled_ && std::chrono::steady_clock::now() -
                                                            lastSearchSent_ >
                                                        std::chrono::seconds(5)));
}

void BattleManager::handleBattleMessage(const protocol::Message& msg) {
    if (closedRooms_.count(msg.room)) return;  // tombstoned: left after the result
    if (msg.type == "noinit") {
        // |noinit|rename|NEWID|TITLE: a player hid the room. Anything else
        // (nonexistent, joinfailed): the room we tried to rejoin is gone.
        if (msg.args.size() > 1 && msg.args[0] == "rename") {
            renameRoomLocked(msg.room, msg.args[1]);
        } else {
            std::cerr << "[battle] " << msg.room << ": " << msg.raw << "; dropping the room\n";
            dropRoomLocked(msg.room);
        }
        return;
    }
    if (msg.type == "raw" && msg.raw.find("message-throttle-notice") != std::string::npos) {
        resendThrottledLocked();
        return;
    }
    auto& state = battles_[msg.room];
    // gate_belief: the room's state keeps a live belief per opponent mon
    // (needs the dex; idempotent). Off = the state never builds one.
    state.state.setSetData(&dex_);
    if (agentOptions_.gates.belief) state.state.setDex(&dex_);
    if (state.over) {
        // The |deinit| that answers our /leave is the last message a finished
        // room ever sends: drop its state and tombstone the name.
        if (msg.type == "deinit") {
            battles_.erase(msg.room);
            closedRooms_.insert(msg.room);
        }
        return;
    }

    state.lastRoomMsg = std::chrono::steady_clock::now();  // watchdog: room is alive
    state.awaitingRestore = false;                         // ...and survived the reconnect
    if (msg.type == "init" && state.started) {
        // Re-join after a reconnect: the server replays the whole battle log
        // after this second |init|. Observing it on top of the live state
        // doubled every counter (PP clicks, spikes layers, action log, turn
        // counters), so start from nothing — the replay rebuilds it. Same for
        // the turn-order scratch; the fresh |request| that follows the log
        // supplies ourEffSpeed again.
        std::cout << "[battle] Re-joined " << msg.room << "; replaying the log from scratch\n";
        state.state.reset();
        state.ourEffSpeed = 0;
        state.movesThisTurn = 0;
        state.firstMoverWasOpp = false;
        state.firstMoveId.clear();
        state.turnTainted = false;
    }
    state.state.observe(msg, userId_);
    observeTurnOrder(state, msg);

    if (msg.type == "init") {
        if (!state.started) {  // re-join after a reconnect fires |init| again
            state.started = true;
            live_.fetch_add(1);
            if (ladder_ && pendingAccept_) {
                state.unidentified = true;  // search or challenge? see identifyOpponent
            } else {
                pendingAccept_ = false;
                pendingSearch_ = false;     // the ladder search was consumed by this game
                pendingChallenge_ = false;  // ...or the outgoing challenge was
                pendingChallengeAt_ = {};
                queueNext();  // top back up to the concurrency target
            }
        }
        std::cout << "[battle] Started: " << msg.room << "\n";
        if (setTimer_) {
            client_.sendRoom(msg.room, "/timer on");  // don't let a stalling opponent hang us
        }
    } else if (msg.type == "player") {
        if (state.unidentified && msg.args.size() > 1) identifyOpponent(state, msg.args[1]);
    } else if (msg.type == "request") {
        // handleRequest clears the pending choice once it knows the request
        // is NEW: a reconnect re-delivers the current one (same rqid) and
        // that must not restart a search nor drop a choice already sent.
        const std::string json = protocol::joinArgs(msg.args);
        if (!json.empty()) handleRequest(state, msg.room, json);
    } else if (msg.type == "sentchoice") {
        // Reconnect only (server/room-battle.ts onConnect): the re-delivered
        // |request| is followed by "|sentchoice|<choice>" when the server
        // already holds our choice for it. Nothing is outstanding, so drop
        // the pending resend, and cancel any queued / in-flight choose() for
        // this rqid — its answer would only draw "too late".
        state.sentChoiceRqid = state.rqid;
        state.pendingChoice.clear();
        state.pendingChoiceRqid = -1;
        if (state.queuedRequest && state.queuedRequest->rqid == state.rqid) {
            state.queuedRequest.reset();
        }
        std::cout << "[battle] " << msg.room << ": server already holds our choice for rqid "
                  << state.rqid << "\n";
    } else if (msg.type == "error") {
        // |error| is the generic command-failure channel. Only fall back to
        // "default" for genuine choice rejections — a default sent after an
        // unrelated error would silently REPLACE a valid pending choice.
        const std::string err = protocol::joinArgs(msg.args);
        std::cerr << "[battle] " << msg.room << ": " << msg.raw << "\n";
        // Errors that mean our choice already STOOD (a duplicate /choose after
        // the server accepted the original) or that there was nothing to
        // choose at all: the position is resolved. Falling back to "default"
        // here REPLACED the searched move with a blind first-slot pick — the
        // watchdog's spurious resends corrupted 5 audited decisions this way.
        const bool alreadyResolved =
            err.find("too late to make a different move") != std::string::npos ||
            err.find("There's nothing to choose") != std::string::npos ||
            err.find("Can't undo") != std::string::npos ||
            err.find("not allowed to choose actions") != std::string::npos;
        if (alreadyResolved) {
            state.pendingChoice.clear();
            state.pendingChoiceRqid = -1;
        } else {
            // "[Unavailable choice]" is the server saying our request was
            // stale and it has RE-SENT it: sim/side.ts emitChoiceError emits
            // that prefix exactly when updateRequestForPokemon changed the
            // request, and then calls emitRequest(activeRequest, true) — a
            // fresh |request| (update:true) follows the error, and it carries
            // a NEW rqid: server/room-battle.ts stamps `++this.rqid` on every
            // |request| it relays, re-sent or not (the only same-rqid
            // re-delivery is a reconnect's onConnect). The
            // blind "/choose default" here raced that request: whichever the
            // server processed first stood, and default won often enough to
            // replace searched moves. Let the re-sent request drive a new
            // choose(); only a plain "[Invalid choice]" (nothing re-sent)
            // needs the default fallback.
            const bool unavailable = err.rfind("[Unavailable choice]", 0) == 0;
            if (unavailable) {
                state.pendingChoice.clear();  // the re-sent request supersedes it
                state.pendingChoiceRqid = -1;
            }
            const bool choiceError = err.rfind("[Invalid choice]", 0) == 0;
            if (choiceError && state.rqid > 0 && state.defaultedRqid != state.rqid) {
                state.defaultedRqid = state.rqid;
                state.pendingChoice = "/choose default|" + std::to_string(state.rqid);
                state.pendingChoiceRqid = state.rqid;
                state.pendingChoiceSent = std::chrono::steady_clock::now();
                client_.sendRoom(msg.room, state.pendingChoice);
            }
        }
    } else if (msg.type == "deinit") {
        // Room closed under us without a result (kick, expiry). Don't count it
        // as played, but stop tracking it as live and keep the run going.
        if (state.started && !state.over) {
            std::cerr << "[battle] Aborted without result: " << msg.room << "\n";
            state.over = true;
            endLive(state);
            queueNext();
        }
        smartAgents_.erase(msg.room);  // per-room agent is done either way
        battles_.erase(msg.room);      // `state` is dead past this line
        closedRooms_.insert(msg.room);
        return;
    } else if (msg.type == "win") {
        const bool won = !msg.args.empty() && util::toId(msg.args[0]) == userId_;
        if (won && !state.friendly) wins_.fetch_add(1);
        battleFinished(msg.room, won ? "WON" : "LOST");
    } else if (msg.type == "tie") {
        battleFinished(msg.room, "TIED");
    } else if (msg.type == "turn") {
        // The turn advanced: our previous choice was consumed.
        state.pendingChoice.clear();
        state.pendingChoiceRqid = -1;
        std::cout << "[battle] " << msg.room << ": turn " << protocol::joinArgs(msg.args) << "\n";
    }
}

// Choice watchdog, last resort only: the server throttle can eat a /choose
// without an |error| (5 of 32 audited losses timed out that way), but a
// too-eager resend is WORSE — the 15s version fired 42 times while the
// opponent was merely thinking, and the "[Invalid choice] Sorry, too late..."
// rejections it drew cascaded into defaults that replaced searched moves.
// Resend only when the whole room has gone silent (no message for 25s), the
// choice has been outstanding 45s, and we haven't already resent this rqid.
void BattleManager::tick() {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    // Delayed re-challenge after a rejection (see handleChallenges): fires at
    // most once per rejection, and queueNext() re-applies all the gates.
    if (challengeRetryAt_ != std::chrono::steady_clock::time_point{} && now >= challengeRetryAt_) {
        challengeRetryAt_ = {};
        queueNext();
    }
    // Rooms live at a connection drop that never answered the re-join.
    if (restoreDeadline_ != std::chrono::steady_clock::time_point{} && now >= restoreDeadline_) {
        restoreDeadline_ = {};
        abandonUnrestoredLocked();
    }
    if (disconnected_) return;  // nothing below can reach the server
    if (ladder_ && pendingSearch_) {
        if (stopWanted() && !searchCancelled_) {
            // Match made while this travels: drained() leaves it 5 s to open.
            std::cout << "[battle] Stopping; cancelling the ladder search\n";
            client_.sendGlobal("/cancelsearch");
            searchCancelled_ = true;
            lastSearchSent_ = now;
        } else if (now - lastSearchSent_ > std::chrono::seconds(180)) {
            queueNext();  // its staleness net; nothing else calls it while idle
        }
    }
    // An /accept whose |init| never came (challenger cancelled first) would
    // otherwise block every future accept — the room opens within seconds
    // when the accept is good, so 30s of silence means it is dead.
    if (pendingAccept_ && now - pendingAcceptAt_ > std::chrono::seconds(30)) {
        std::cerr << "[battle] Accepted challenge never opened a room; re-enabling accepts\n";
        pendingAccept_ = false;
    }
    // The mirror for our OUTGOING challenge: no |init|, no updatechallenges,
    // no rejection pm within 45s means the server swallowed it (target
    // offline, a popup we could not attribute). Expire it and re-challenge
    // through the usual delayed path.
    if (pendingChallenge_ && pendingChallengeAt_ != std::chrono::steady_clock::time_point{} &&
        now - pendingChallengeAt_ > std::chrono::seconds(45)) {
        std::cerr << "[battle] Outgoing challenge unanswered for 45s; re-challenging\n";
        pendingChallenge_ = false;
        pendingChallengeAt_ = {};
        challengeRetryAt_ = now + std::chrono::seconds(3);
    }
    for (auto& [room, state] : battles_) {
        if (state.over || state.pendingChoice.empty()) continue;
        if (now - state.lastRoomMsg < std::chrono::seconds(25)) continue;
        if (now - state.pendingChoiceSent < std::chrono::seconds(45)) continue;
        if (state.resentRqid == state.pendingChoiceRqid) continue;  // one resend max
        state.resentRqid = state.pendingChoiceRqid;
        std::cerr << "[battle] " << room << ": room silent and choice unanswered; resending "
                  << state.pendingChoice << "\n";
        state.pendingChoiceSent = now;
        client_.sendRoom(room, state.pendingChoice);
    }
}

void BattleManager::abandonUnrestoredLocked() {
    std::vector<std::string> dead;
    for (const auto& [room, st] : battles_) {
        if (st.started && !st.over && st.awaitingRestore) dead.push_back(room);
    }
    for (const auto& room : dead) {
        std::cerr << "[battle] " << room << ": not restored " << (reconnectGrace_.count() / 1000)
                  << "s after re-login; abandoning\n";
        dropRoomLocked(room);
    }
}

// Choice Scarf inference (foul-play's highest-value trick): if the opponent
// moved first at equal priority when their estimated max speed says they
// couldn't have, they hold a Scarf. Guarded against switches, |cant|, boosts,
// paralysis, weather-speed abilities, Booster Energy, and tailwind.
void BattleManager::observeTurnOrder(ActiveBattle& state, const protocol::Message& msg) {
    if (msg.type == "turn") {
        state.movesThisTurn = 0;
        state.turnTainted = false;
        return;
    }
    if (msg.type == "switch" || msg.type == "drag" || msg.type == "cant" || msg.type == "replace") {
        state.turnTainted = true;
        return;
    }
    if (msg.type != "move" || msg.args.size() < 2) return;

    ++state.movesThisTurn;
    const bool isOpp = !msg.args[0].empty() && msg.args[0][0] == 'p' &&
                       msg.args[0].substr(0, 2) != state.state.ourSide();
    if (state.movesThisTurn == 1) {
        state.firstMoverWasOpp = isOpp;
        state.firstMoveId = util::toId(msg.args[1]);
        return;
    }
    // The read requires opp-then-US: two consecutive opponent |move| lines
    // (Sleep Talk caller + callee, Dancer) prove nothing about speed and
    // were pinning phantom Scarves on Rest-Talk mons.
    if (state.movesThisTurn != 2 || state.turnTainted || !state.firstMoverWasOpp || isOpp ||
        state.ourEffSpeed <= 0) {
        return;
    }

    battle::ObservedPokemon* opp = state.state.opponentActiveMutable();
    if (!opp || !opp->item.empty()) return;
    // Both moves must be equal priority for turn order to reflect speed.
    const data::MoveData* first = dex_.move(state.firstMoveId);
    const data::MoveData* second = dex_.move(util::toId(msg.args[1]));
    if (!first || !second || first->priority != second->priority) return;

    // Conditions that legitimately explain them moving first (weather, Trick
    // Room, boosts, paralysis, Tailwind, Booster Energy, speed abilities,
    // terrain-sourced speed and Grassy Glide priority): skip the read. The
    // predicate lives in opponent_model so it is unit-tested (S12).
    if (battle::speedExplainedWithoutScarf(state.state, *opp, state.firstMoveId, dex_)) return;
    // gate_belief: the read is the belief's turn-order channel (a soft
    // factor per hypothesis against our exact speed, BeliefTracker), and the
    // root pins Scarf from P(Scarf) — no hard item write.
    if (agentOptions_.gates.belief) return;
    const battle::PredictedSet predicted = battle::predictSet(*opp, dex_);

    const data::Species* species = dex_.species(opp->species);
    if (!species) return;
    const auto stats = battle::calc::estimateRandbatsStats(species->baseStats, opp->level());
    if (stats.spe < state.ourEffSpeed && stats.spe * 3 / 2 >= state.ourEffSpeed) {
        bool scarfPossible = false;
        for (const auto& item : predicted.possibleItems) {
            if (item == "choicescarf") scarfPossible = true;
        }
        if (scarfPossible) {
            std::cout << "[battle] Inferred Choice Scarf on " << opp->species << "\n";
            // Through noteItem, like every other item reveal: originalItem
            // and the set-inference evidence path stay consistent (S12; a
            // bare `item` write left originalItem empty).
            battle::BattleState::noteItem(*opp, "choicescarf");
        }
    }
}

void BattleManager::handleRequest(ActiveBattle& state, const std::string& room,
                                  const std::string& json) {
    auto parsed = Request::parse(json);
    if (!parsed) return;
    // The state keeps our exact side (items, PP) for the root import.
    state.state.setRequest(*parsed);

    // A reconnect re-delivers the CURRENT request with its rqid unchanged
    // (server/room-battle.ts onConnect; every other |request| carries a new
    // rqid). If that rqid is already being searched, already answered, or
    // already held by the server (|sentchoice|), running choose() again
    // would only burn a 6 s search and draw "too late" — skip it. The
    // pending choice stays: if the server never got it, the watchdog resend
    // still covers it.
    if (parsed->rqid > 0 && parsed->rqid == state.rqid &&
        (state.choosing || state.pendingChoiceRqid == parsed->rqid ||
         state.sentChoiceRqid == parsed->rqid)) {
        std::cout << "[battle] " << room << ": request rqid " << parsed->rqid
                  << " re-delivered; already handled\n";
        return;
    }
    // A new request supersedes whatever we chose for the previous one.
    state.pendingChoice.clear();
    state.pendingChoiceRqid = -1;
    state.rqid = parsed->rqid;

    // Record our active's effective speed for the turn-order Scarf inference.
    for (const auto& slot : parsed->team) {
        if (!slot.active) continue;
        battle::calc::Combatant c;
        c.stats.spe = slot.stats.spe;
        c.boosts = state.state.ourBoosts();
        c.status = data::statusFromName(slot.statusToken());
        c.item = slot.item;
        c.ability = slot.ability;  // Slow Start halves it: a foe that outspeeds is no Scarf
        state.ourEffSpeed = battle::calc::effectiveSpeed(
            c, state.state.ourConditions().tailwind, data::weatherFromName(state.state.weather()));
    }

    // The cheap agents answer inline (microseconds). The search agents run for
    // seconds, so they are handed to the worker pool — running them here on
    // the websocket thread stalled every other concurrent battle's messages.
    if (agentName_ == "random" || agentName_ == "effective") {
        const std::string choice = agentName_ == "random"
                                       ? randomAgent_.choose(*parsed)
                                       : effectiveAgent_.choose(*parsed, state.state);
        if (choice.empty()) return;  // wait request — opponent is acting
        sendChoiceLocked(state, room, choice, parsed->rqid);
        return;
    }

    if (parsed->wait) return;  // nothing to choose; don't occupy a worker

    // Latest-request-wins: a newer |request| replaces any still-queued one
    // (the server superseded it). `choosing` keeps per-room ordering — at most
    // one choose() in flight per room, ever.
    state.queuedRequest = std::move(*parsed);
    if (!state.choosing) {
        state.choosing = true;
        choiceQueue_.push_back(room);
        choiceCv_.notify_one();
    }
}

void BattleManager::sendChoiceLocked(ActiveBattle& state, const std::string& room,
                                     const std::string& choice, int rqid) {
    state.pendingChoice = "/choose " + choice + "|" + std::to_string(rqid);
    state.pendingChoiceRqid = rqid;
    state.pendingChoiceSent = std::chrono::steady_clock::now();
    client_.sendRoom(room, state.pendingChoice);
}

void BattleManager::workerLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        choiceCv_.wait(lock, [&] { return stopping_ || !choiceQueue_.empty(); });
        if (stopping_) return;
        std::string room = choiceQueue_.front();
        choiceQueue_.pop_front();

        auto it = battles_.find(room);
        if (it == battles_.end()) continue;
        if (it->second.over || !it->second.queuedRequest) {
            it->second.choosing = false;
            continue;
        }
        battle::Request req = std::move(*it->second.queuedRequest);
        it->second.queuedRequest.reset();
        // Snapshot the observed state: the websocket thread keeps mutating the
        // live copy while the search runs, and the search must see one
        // consistent position.
        battle::BattleState snapshot = it->second.state;
        std::shared_ptr<bot::SmartAgent> agent = agentFor(room);

        lock.unlock();
        // The search must not take the process down: an exception out of
        // choose() (a dex lookup on an unexpected forme, a bad_alloc under
        // 8 worlds) is logged and the server's "default" choice sent instead
        // — one blind turn beats forfeiting every live battle.
        std::string choice;
        try {
            choice = agent->choose(req, snapshot);  // seconds of search
        } catch (const std::exception& e) {
            std::cerr << "[battle] " << room << ": choose() threw: " << e.what()
                      << "; choosing default\n";
            choice = "default";
        } catch (...) {
            std::cerr << "[battle] " << room << ": choose() threw a non-std exception; "
                      << "choosing default\n";
            choice = "default";
        }
        // Snapshot the agent's per-decision readouts NOW, while this worker
        // still holds the room's `choosing` claim: once it is released below
        // another worker may start the next choose() on this same agent.
        const bot::DecisionReadout readout = agent->readout();
        lock.lock();

        for (auto it2 = renamed_.find(room); it2 != renamed_.end(); it2 = renamed_.find(room)) {
            room = it2->second;
        }
        auto after = battles_.find(room);
        if (after == battles_.end()) continue;  // room vanished mid-search
        ActiveBattle& st = after->second;
        // Send only if this request is still the live one: a newer |request|
        // supersedes ours, a finished battle needs no choice at all, and a
        // reconnect's |sentchoice| means the server already holds one. The
        // rqid check and the send stay under the lock; the decision log and
        // the console line do not need it and are done after — the log's
        // JSON build plus a flushed file write sat under mutex_ on every
        // decision, stalling the websocket thread for every other room.
        bool sent = false;
        if (!st.over && st.rqid == req.rqid && st.sentChoiceRqid != req.rqid && !choice.empty()) {
            sendChoiceLocked(st, room, choice, req.rqid);
            sent = true;
        }
        if (st.queuedRequest && !st.over) {
            // A newer request arrived while we searched: keep the room claimed
            // and let a worker (maybe this one) pick it straight back up.
            choiceQueue_.push_back(room);
            choiceCv_.notify_one();
        } else {
            st.choosing = false;
        }
        if (sent) {
            lock.unlock();
            std::cout << "[decide] " << room << ": " << choice << " (" << readout.reason << ")\n";
            // Bank the decision for future ML: one JSONL line per choose().
            try {
                decisionLog_.logDecision(room, req, snapshot, choice, readout);
            } catch (const std::exception& e) {
                std::cerr << "[battle] " << room << ": decision not logged: " << e.what() << "\n";
            }
            lock.lock();
        }
    }
}

void BattleManager::handleChallenges(const std::string& json) {
    auto j = nlohmann::json::parse(json, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) return;

    // Outgoing-challenge sync (challenge_user mode), the analogue of the
    // updatesearch handling: a rejected/cancelled challenge reports
    // challengeTo:null, which would otherwise strand pendingChallenge_ and
    // deadlock the refill loop. The re-challenge is DELAYED via tick() rather
    // than sent inline — an opponent that rejects while busy would otherwise
    // trade instant reject/re-challenge messages with us in a tight loop.
    if (!challengeUser_.empty() && pendingChallenge_ && j.contains("challengeTo") &&
        j["challengeTo"].is_null()) {
        pendingChallenge_ = false;
        challengeRetryAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    }

    if (!j.contains("challengesFrom") || !j["challengesFrom"].is_object()) return;

    for (const auto& [user, format] : j["challengesFrom"].items()) {
        answerChallenge(util::toId(user), format.is_string() ? format.get<std::string>() : "");
    }
}

bool BattleManager::mayChallenge(const std::string& userId) const {
    return std::find(acceptFrom_.begin(), acceptFrom_.end(), userId) != acceptFrom_.end();
}

// Accept-only mode takes challenges up to the concurrency target, from anyone
// unless accept_from names people. On the ladder only the named people may
// challenge, and they get one game beside the ladder ones. pendingAccept_
// serializes the accepts: one /accept in flight until its |init| lands.
void BattleManager::answerChallenge(const std::string& user, const std::string& format) {
    bool open = false;
    if (ladder_) {
        open = mayChallenge(user) && friendlyLive_ == 0 && finished_.load() < maxBattles_ &&
               !stopWanted();
    } else {
        open = !stopWanted() && (acceptFrom_.empty() || mayChallenge(user)) &&
               live_.load() < concurrent_ &&
               finished_.load() + live_.load() < maxBattles_;
    }
    if (challengeUser_.empty() && format == format_ && open && !pendingAccept_) {
        std::cout << "[battle] Accepting challenge from " << user << "\n";
        pendingAccept_ = true;
        pendingAcceptAt_ = std::chrono::steady_clock::now();
        client_.sendGlobal("/accept " + user);
    } else {
        std::cout << "[battle] Rejecting challenge from " << user << " ("
                  << (format == format_ ? "busy or not accepting" : "wrong format") << ")\n";
        client_.sendGlobal("/reject " + user);
    }
}

void BattleManager::identifyOpponent(ActiveBattle& state, const std::string& name) {
    const std::string id = util::toId(name);
    if (id.empty() || id == userId_) return;
    state.unidentified = false;
    state.friendly = pendingAccept_ && mayChallenge(id);
    if (state.friendly) {
        pendingAccept_ = false;
        ++friendlyLive_;
    } else {
        pendingSearch_ = false;
    }
    queueNext();
}

void BattleManager::endLive(const ActiveBattle& state) {
    live_.fetch_sub(1);
    if (state.friendly) --friendlyLive_;
}

void BattleManager::battleFinished(const std::string& room, const std::string& result) {
    auto& state = battles_[room];
    if (state.over) return;
    state.over = true;
    if (state.started) endLive(state);

    if (state.friendly) {  // not a ladder game: outside the count and the target
        std::cout << "[battle] " << result << " " << room << " (accepted challenge)\n";
    } else {
        const int played = finished_.fetch_add(1) + 1;
        std::cout << "[battle] " << result << " " << room << " (" << wins_.load() << "/" << played
                  << " won, target " << maxBattles_ << ")\n";
    }
    if (agentName_ != "random" && agentName_ != "effective") {
        decisionLog_.logResult(room, result == "WON" ? "W" : result == "TIED" ? "T" : "L");
    }
    client_.sendRoom(room, "/savereplay");  // permanent record for post-game review
    client_.sendRoom(room, "/leave");
    smartAgents_.erase(room);
    queueNext();
}

void BattleManager::queueNext() {
    if (finished_.load() >= maxBattles_) return;
    // Graceful shutdown: a "stop.grind" file in the working directory stops
    // re-queuing so live games finish cleanly before the process exits.
    if (stopWanted()) {
        std::cout << "[battle] Stop requested; not queuing further battles\n";
        return;
    }
    if (!challengeUser_.empty()) {
        // Keep `concurrent_` games in flight. Showdown allows only ONE
        // outstanding challenge (any number of live battles), so wait until
        // |init| consumes it — the challenge twin of pendingSearch_.
        if (pendingChallenge_ || live_.load() >= concurrent_ ||
            finished_.load() + live_.load() >= maxBattles_) {
            return;
        }
        std::cout << "[battle] Challenging " << challengeUser_ << " again... (" << live_.load()
                  << " live)\n";
        client_.sendGlobal("/challenge " + challengeUser_ + ", " + format_);
        pendingChallenge_ = true;
        pendingChallengeAt_ = std::chrono::steady_clock::now();
    } else if (ladder_) {
        // Keep `concurrent_` games in flight. Showdown allows only one
        // outstanding ladder search, so wait until |init| consumes it.
        if (pendingSearch_) {
            // Staleness net for a search dropped with no popup at all: a real
            // queue wait rarely reaches 3 minutes, and the worst case of a
            // false positive is one duplicate /search ("already searching" —
            // filtered from the retry armer).
            if (std::chrono::steady_clock::now() - lastSearchSent_ < std::chrono::seconds(180)) {
                return;
            }
            std::cout << "[battle] Pending search stale (3 min); re-searching...\n";
            pendingSearch_ = false;
        }
        const int games = live_.load() - friendlyLive_;
        if (games >= concurrent_ || finished_.load() + games >= maxBattles_) {
            return;
        }
        std::cout << "[battle] Searching for the next battle... (" << live_.load() << " live)\n";
        client_.sendGlobal("/search " + format_);
        pendingSearch_ = true;
        searchCancelled_ = false;
        lastSearchSent_ = std::chrono::steady_clock::now();
    }
    // accept-only mode: just go idle and wait for the next challenge
}

}  // namespace battle
