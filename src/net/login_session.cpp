#include "net/login_session.h"

#include <chrono>
#include <iostream>
#include <utility>

namespace net {

LoginSession::LoginSession(int maxAttempts, int baseSeconds, std::string username, TrnFn sendTrn,
                           LoggedInFn onLoggedIn)
    : username_(std::move(username)),
      sendTrn_(std::move(sendTrn)),
      onLoggedIn_(std::move(onLoggedIn)) {
    retry_.maxAttempts = maxAttempts;
    retry_.baseSeconds = baseSeconds;
}

long long LoginSession::nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool LoginSession::schedule(const char* why) {
    retry_.urgent = logins_.load() > 0;
    const int delay = retry_.nextDelaySeconds();
    if (delay < 0) {
        std::cerr << "[login] " << why << "; giving up after " << retry_.attempts << " retries.\n";
        return false;
    }
    std::cout << "[login] " << why << "; retrying in " << delay << "s (attempt " << retry_.attempts
              << "/" << retry_.maxAttempts << ")\n";
    retryAtMs_ = nowMs() + 1000LL * delay;
    return true;
}

std::optional<std::string> LoginSession::due() {
    const long long at = retryAtMs_.load();
    if (at < 0 || nowMs() < at) return std::nullopt;
    retryAtMs_ = -1;
    std::lock_guard<std::mutex> lock(mutex_);
    return lastChallstr_;
}

void LoginSession::onConnectionLost() {
    loggedIn_ = false;
}

bool LoginSession::handleMessage(const protocol::Message& msg) {
    if (msg.type == "challstr") {
        loggedIn_ = false;  // a challstr means a fresh connection/handshake
        // The challstr itself contains '|', so rejoin the args.
        const std::string challstr = protocol::joinArgs(msg.args);
        std::cout << "[login] Received challstr, logging in as " << username_ << "...\n";
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lastChallstr_ = challstr;
        }
        retryAtMs_ = -1;  // a fresh handshake supersedes any pending retry
        if (!sendTrn_(challstr)) {
            // On a RECONNECT challstr this used to stop the process -- with
            // live battles that forfeited all of them over one failed HTTP
            // round trip. Schedule a retry instead; only an exhausted
            // budget gives up.
            std::lock_guard<std::mutex> lock(mutex_);
            return schedule("Could not obtain a login assertion");
        }
    } else if (msg.type == "updateuser") {
        // |updateuser|USER|NAMED|AVATAR|SETTINGS -- NAMED is "1" once we're logged in.
        const bool named = msg.args.size() > 1 && msg.args[1] == "1";
        if (named && !loggedIn_.load()) {
            loggedIn_ = true;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                retry_.reset();
            }
            retryAtMs_ = -1;
            const int n = logins_.fetch_add(1) + 1;
            std::cout << "[login] Logged in. Connection is fully up"
                      << (n > 1 ? " (re-login #" + std::to_string(n - 1) + ")" : "") << ".\n";
            if (onLoggedIn_) onLoggedIn_();
        }
    } else if (msg.type == "nametaken") {
        // |nametaken|NAME|MESSAGE. A ghost session from a previous process
        // keeps the name taken for minutes; retry with backoff unless the
        // rejection is permanent or the budget is spent.
        const std::string reason = protocol::joinArgs(msg.args, 1);
        std::cerr << "[login] Name rejected: " << msg.raw << "\n";
        std::lock_guard<std::mutex> lock(mutex_);
        if (LoginRetry::isPermanentRejection(reason)) {
            std::cerr << "[login] Giving up: permanent rejection.\n";
            return false;
        }
        return schedule("Name taken");
    }
    return true;
}

bool LoginSession::poll() {
    const std::optional<std::string> challstr = due();
    if (!challstr) return true;
    std::cout << "[login] Retrying /trn as " << username_ << "...\n";
    if (sendTrn_(*challstr)) return true;
    // Assertion fetch failed (network blip): treat as another rejection so
    // the backoff keeps pacing us.
    std::lock_guard<std::mutex> lock(mutex_);
    return schedule("Assertion fetch failed");
}

}  // namespace net
