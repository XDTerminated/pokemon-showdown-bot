#include "net/send_queue.h"

#include <utility>

namespace net {

SendQueue::SendQueue(SendFn send, int spacingMs)
    : send_(std::move(send)),
      spacing_(spacingMs),
      // Backdate so the very first message goes out immediately.
      lastSend_(std::chrono::steady_clock::now() - spacing_),
      drain_([this] { drainLoop(); }) {}

SendQueue::~SendQueue() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;  // drainLoop still empties both queues before exiting
    }
    cv_.notify_all();
    if (drain_.joinable()) drain_.join();
}

void SendQueue::push(const std::string& text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // "room|/choose move 1|rqid" — battle choices must never wait behind
        // /search or replay housekeeping inside the server's 5-slot buffer.
        if (text.find("|/choose") != std::string::npos) {
            urgent_.push_back(text);
        } else {
            normal_.push_back(text);
        }
    }
    cv_.notify_all();
}

void SendQueue::flush() {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this] { return urgent_.empty() && normal_.empty() && !sendInFlight_; });
}

void SendQueue::drainLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        cv_.wait(lock, [this] { return stopping_ || !urgent_.empty() || !normal_.empty(); });
        if (urgent_.empty() && normal_.empty()) {
            if (stopping_) return;
            continue;
        }
        const auto nextAllowed = lastSend_ + spacing_;
        if (std::chrono::steady_clock::now() < nextAllowed) {
            cv_.wait_until(lock, nextAllowed);
            continue;  // re-evaluate: an urgent push may have arrived meanwhile
        }
        std::deque<std::string>& q = urgent_.empty() ? normal_ : urgent_;
        const std::string text = std::move(q.front());
        q.pop_front();
        lastSend_ = std::chrono::steady_clock::now();
        sendInFlight_ = true;
        lock.unlock();
        send_(text);  // outside the lock: the socket write can block
        lock.lock();
        sendInFlight_ = false;
        cv_.notify_all();  // flush()/destructor wait on the queues emptying
    }
}

}  // namespace net
