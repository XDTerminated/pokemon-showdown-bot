// SendQueue: outbound spacing under the server throttle and /choose priority.
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "net/login_retry.h"
#include "net/send_queue.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

static void testLoginRetry() {
    net::LoginRetry r;
    r.baseSeconds = 60;
    r.capSeconds = 600;
    r.maxAttempts = 6;
    // Doubling from base, capped: 60,120,240,480,600,600 then exhausted.
    CHECK(r.nextDelaySeconds() == 60);
    CHECK(r.nextDelaySeconds() == 120);
    CHECK(r.nextDelaySeconds() == 240);
    CHECK(r.nextDelaySeconds() == 480);
    CHECK(r.nextDelaySeconds() == 600);
    CHECK(r.nextDelaySeconds() == 600);
    CHECK(r.attempts == 6);
    CHECK(r.nextDelaySeconds() == -1);
    CHECK(r.attempts == 6);  // exhaustion does not consume attempts
    r.reset();
    CHECK(r.nextDelaySeconds() == 60);  // a successful login restarts the schedule

    // maxAttempts = 0 means exit on the first rejection (old behavior).
    net::LoginRetry none;
    none.maxAttempts = 0;
    CHECK(none.nextDelaySeconds() == -1);

    // Very long runs must not overflow the shift.
    net::LoginRetry lng;
    lng.maxAttempts = 100;
    for (int i = 0; i < 99; ++i) lng.nextDelaySeconds();
    CHECK(lng.nextDelaySeconds() == 600);

    // Ghost-session rejections retry; registered/banned names do not.
    CHECK(!net::LoginRetry::isPermanentRejection("Someone is already using the name \"X\"."));
    CHECK(!net::LoginRetry::isPermanentRejection("You are already logged in as X."));
    CHECK(net::LoginRetry::isPermanentRejection("The name \"X\" is registered."));
    CHECK(net::LoginRetry::isPermanentRejection("You are BANNED from this server."));
    // A namelock expires on its own: retrying with backoff is the right call.
    CHECK(!net::LoginRetry::isPermanentRejection("Your name is locked."));
    CHECK(!net::LoginRetry::isPermanentRejection("You are namelocked."));
}

int main() {
    testLoginRetry();
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    std::vector<std::pair<std::string, Clock::time_point>> sent;
    const auto record = [&](const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex);
        sent.push_back({text, Clock::now()});
    };

    constexpr int kSpacingMs = 150;
    {
        net::SendQueue q(record, kSpacingMs);
        // First message goes out immediately (no artificial startup delay).
        q.push("|/search gen9randombattle");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        {
            std::lock_guard<std::mutex> lock(mutex);
            CHECK(sent.size() == 1);
        }
        // Housekeeping queued first, then a /choose: the choice must jump the line.
        q.push("room1|/timer on");
        q.push("room1|/savereplay");
        q.push("room1|/choose move 1|3");
        q.flush();  // blocks until everything went out
        // Destructor also flushes: push one more and let the queue die with it.
        q.push("room1|/leave");
    }

    CHECK(sent.size() == 5);
    if (sent.size() == 5) {
        CHECK(sent[0].first == "|/search gen9randombattle");
        CHECK(sent[1].first == "room1|/choose move 1|3");  // overtook the housekeeping
        CHECK(sent[2].first == "room1|/timer on");
        CHECK(sent[3].first == "room1|/savereplay");
        CHECK(sent[4].first == "room1|/leave");  // shutdown flushed it
        for (size_t i = 1; i < sent.size(); ++i) {
            const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(
                sent[i].second - sent[i - 1].second);
            CHECK(gap.count() >= kSpacingMs - 10);  // scheduler slack
        }
    }

    if (failures == 0) {
        std::printf("OK: all send-queue checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
