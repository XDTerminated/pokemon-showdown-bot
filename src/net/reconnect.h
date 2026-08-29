#pragma once

#include <cstdint>

namespace net {

// Socket-level counterpart of LoginRetry. ixwebsocket reconnects on its own
// (enabled by default: every failed connect() emits an Error carrying the
// retry count and the wait before the next attempt, doubling from 1 ms to a
// 10 s cap, forever) -- so the schedule is the library's; this only counts
// it, decides when the budget is spent and tells the client whether an Open
// is the first connection or a recovery. Pure so the tests drive it without
// a socket.
//
// 2026-08-28 lesson: both paired-run bots DID reconnect and re-login after a
// DNS outage (7 connect errors, then Open/challstr/updateuser) -- the
// stall was downstream (docs/known-gaps.md "reconnect"). The tracker's job
// is to make that visible in the log: one line per retry with the wait, one
// "[net] Reconnected (attempt N)" on success.
struct ReconnectTracker {
    int maxRetries = 360;  // consecutive failed connects before giving up (0 = never)

    int failures = 0;  // failed connects since the last successful open
    bool everConnected = false;
    bool dropped = false;  // a live connection was lost and not yet re-established
    int reconnects = 0;    // successful recoveries so far

    struct Open {
        bool reconnected;  // false on the very first connection
        int attempt;       // 1 = the first try after the drop succeeded
    };

    Open onOpen() {
        const Open out{dropped, failures + 1};
        if (dropped) ++reconnects;
        everConnected = true;
        dropped = false;
        failures = 0;
        return out;
    }

    // The socket closed (any code): ixwebsocket will try to reconnect next.
    void onClose() {
        if (everConnected) dropped = true;
    }

    // A connect attempt failed. Returns true when the budget is spent -- the
    // caller disables the library's reconnection and lets the process exit.
    bool onError() {
        ++failures;
        return maxRetries > 0 && failures >= maxRetries;
    }
};

}  // namespace net
