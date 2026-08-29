#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

#include "net/login_retry.h"
#include "protocol/message.h"

namespace net {

// The login state machine (Step 4 Q14; moved out of main.cpp in round 2 so
// the reconnect path is testable without a socket). EVERY challstr -- the
// first one and the one a reconnected socket receives -- runs the full
// handshake again: challstr -> /trn -> |updateuser| NAMED -> onLoggedIn.
// The socket-thread handler only SCHEDULES a re-login (a |nametaken| or a
// failed assertion fetch); the main loop calls poll() and performs it
// (blocking HTTP is fine there -- nothing else happens while we are not
// logged in). Backoff comes from net::LoginRetry; a fresh challstr
// supersedes any pending retry.
class LoginSession {
public:
    // Sends "/trn" for the challstr; false = the assertion could not be
    // fetched (login server down, network blip) -> retried with backoff.
    using TrnFn = std::function<bool(const std::string& challstr)>;
    using LoggedInFn = std::function<void()>;  // once per successful handshake

    LoginSession(int maxAttempts, int baseSeconds, std::string username, TrnFn sendTrn,
                 LoggedInFn onLoggedIn);

    // Socket thread: |challstr|, |updateuser|, |nametaken|; everything else
    // is ignored. Returns false when the login budget is spent (the caller
    // stops the process).
    bool handleMessage(const protocol::Message& msg);
    // Socket thread: the connection dropped. The next challstr is a fresh
    // handshake even if the server had us NAMED before.
    void onConnectionLost();
    // Main loop (~200 ms): performs a due retry. False = budget spent.
    bool poll();

    bool loggedIn() const { return loggedIn_.load(); }
    int logins() const { return logins_.load(); }  // successful handshakes so far

private:
    static long long nowMs();
    bool schedule(const char* why);  // caller holds mutex_
    std::optional<std::string> due();

    std::mutex mutex_;  // guards retry_ + lastChallstr_
    LoginRetry retry_;
    std::string username_;
    TrnFn sendTrn_;
    LoggedInFn onLoggedIn_;
    std::string lastChallstr_;
    std::atomic<long long> retryAtMs_{-1};  // steady_clock ms; -1 = nothing pending
    // The server re-sends |updateuser| on idle-status changes, renames,
    // etc., so post-login actions run once per handshake.
    std::atomic<bool> loggedIn_{false};
    std::atomic<int> logins_{0};
};

}  // namespace net
