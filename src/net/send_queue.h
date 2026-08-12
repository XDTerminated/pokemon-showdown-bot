#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace net {

// Outbound rate limiter for the Showdown connection. The server throttles
// untrusted users to ~1 message per 600ms with a 5-message buffer; overflow is
// silently DISCARDED with only a |raw| "message-throttle-notice" (5 audited
// losses were /choose messages eaten that way). Every send flows through this
// queue: a drain thread spaces sends >= spacingMs apart, and /choose messages
// jump ahead of housekeeping (/search, /savereplay, /timer, /leave).
class SendQueue {
public:
    using SendFn = std::function<void(const std::string&)>;

    explicit SendQueue(SendFn send, int spacingMs = 650);
    ~SendQueue();  // flushes anything still queued (spaced) before stopping

    // Thread-safe enqueue; /choose payloads are classified as urgent.
    void push(const std::string& text);
    // Block until everything queued so far has gone out on the wire.
    void flush();

private:
    void drainLoop();

    SendFn send_;
    std::chrono::milliseconds spacing_;
    std::deque<std::string> urgent_;  // /choose: a dropped one times us out
    std::deque<std::string> normal_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
    // True while drainLoop has popped a message but not finished send_() —
    // the queues are empty in that window, and flush() must not return until
    // the message is actually on the wire.
    bool sendInFlight_ = false;
    std::chrono::steady_clock::time_point lastSend_;
    std::thread drain_;
};

}  // namespace net
