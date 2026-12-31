#pragma once

#include <pthread.h>

#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <system_error>
#include <utility>

namespace util {

// std::thread with an 8 MB stack. macOS gives secondary threads 512 KB, and
// the endgame solver recurses up to 24 turns at about 17 KB a turn, so a
// search on a plain std::thread runs close to the guard page. Join before
// destruction, like std::thread.
class BigThread {
public:
    static constexpr size_t kStackBytes = size_t{8} << 20;

    explicit BigThread(std::function<void()> fn) {
        auto task = std::make_unique<std::function<void()>>(std::move(fn));
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, kStackBytes);
        const int err = pthread_create(&id_, &attr, &BigThread::run, task.get());
        pthread_attr_destroy(&attr);
        if (err != 0) throw std::system_error(err, std::generic_category(), "pthread_create");
        (void)task.release();  // run() owns it now
    }
    BigThread(BigThread&& other) noexcept
        : id_(other.id_), joinable_(std::exchange(other.joinable_, false)) {}
    BigThread(const BigThread&) = delete;
    BigThread& operator=(const BigThread&) = delete;
    BigThread& operator=(BigThread&&) = delete;
    ~BigThread() {
        if (joinable_) std::terminate();
    }
    void join() {
        pthread_join(id_, nullptr);
        joinable_ = false;
    }

private:
    static void* run(void* arg) {
        const std::unique_ptr<std::function<void()>> task(static_cast<std::function<void()>*>(arg));
        (*task)();
        return nullptr;
    }
    pthread_t id_{};
    bool joinable_ = true;
};

}  // namespace util
