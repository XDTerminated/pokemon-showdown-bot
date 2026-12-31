#pragma once

#include <algorithm>
#include <atomic>
#include <exception>
#include <thread>
#include <vector>

#include "util/big_thread.h"

namespace util {

// Runs fn(i) for every i in [0, n) on up to `threads` threads (<= 1 runs
// inline on the caller's thread). Tasks must write their results into
// pre-sized per-index slots: the caller aggregates afterwards in whatever
// order it likes, so a parallel run is bit-identical to a serial one. The
// first exception thrown by any task is rethrown on the caller's thread
// after every worker has joined.
template <class F>
void parallelFor(int n, int threads, F&& fn) {
    if (n <= 0) return;
    threads = std::clamp(threads, 1, n);
    if (threads == 1) {
        for (int i = 0; i < n; ++i) fn(i);
        return;
    }
    std::atomic<int> next{0};
    std::exception_ptr error;
    std::atomic<bool> failed{false};
    const auto worker = [&] {
        while (true) {
            const int i = next.fetch_add(1);
            if (i >= n) return;
            try {
                fn(i);
            } catch (...) {
                if (!failed.exchange(true)) error = std::current_exception();
            }
        }
    };
    std::vector<BigThread> pool;
    pool.reserve(threads - 1);
    for (int t = 1; t < threads; ++t) pool.emplace_back(worker);
    worker();
    for (auto& th : pool) th.join();
    if (error) std::rethrow_exception(error);
}

// Threads to use for K independent tasks: an explicit count, or the
// machine's logical CPUs when the count is 0, clamped to [1, k].
inline int threadsFor(int configured, int k) {
    int t = configured > 0 ? configured : static_cast<int>(std::thread::hardware_concurrency());
    if (t <= 0) t = 1;
    return std::clamp(t, 1, std::max(1, k));
}

}  // namespace util
