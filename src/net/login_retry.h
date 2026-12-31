#pragma once

#include <algorithm>
#include <cctype>
#include <string>

namespace net {

// Backoff schedule for |nametaken| rejections. On the ladder a name stays
// "taken" while the server holds a ghost session from a previous process
// (observed to clear in ~5-90 min); exiting on the first rejection cost five
// manual restarts across paired runs v5/v6. The schedule doubles from
// baseSeconds and caps at capSeconds; attempts beyond maxAttempts give up.
//
// Some rejections are permanent (the name got registered, or is banned) and
// retrying them is pointless; isPermanentRejection() classifies those from
// the server's message text. A namelock ("locked") is NOT permanent -- it
// expires on its own -- so it goes through the backoff like a ghost session.
struct LoginRetry {
    int maxAttempts = 24;  // 24 attempts at the schedule below spans ~3.5h
    int baseSeconds = 60;
    int capSeconds = 600;
    // Re-login with games running: the server forfeits them 60 s after the
    // drop, so the first retries come at 2, 5, 10 and 20 s.
    bool urgent = false;
    int attempts = 0;  // rejections seen since the last successful login

    // Delay before the next retry, or -1 when the attempt budget is spent.
    // Consumes one attempt.
    int nextDelaySeconds() {
        if (attempts >= maxAttempts) return -1;
        static constexpr int kUrgent[] = {2, 5, 10, 20};
        if (urgent && attempts < 4) return kUrgent[attempts++];
        // Capped: no overflow on long runs.
        const int shift = std::min(urgent ? attempts - 4 : attempts, 20);
        long long delay = static_cast<long long>(baseSeconds) << shift;
        ++attempts;
        return static_cast<int>(std::min<long long>(delay, capSeconds));
    }

    void reset() { attempts = 0; }

    static bool isPermanentRejection(const std::string& message) {
        std::string lower;
        lower.reserve(message.size());
        for (char c : message)
            lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return lower.find("registered") != std::string::npos ||
               lower.find("banned") != std::string::npos;
    }
};

}  // namespace net
