#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace exchange::server {

// Mutex + condition-variable MPSC queue: any number of producer threads may
// push(); exactly one consumer thread is expected to pop(). shutdown() is the
// poison-pill mechanism -- it wakes every blocked pop(), but pop() still
// drains whatever was already queued (FIFO) before it starts returning
// nullopt, so shutdown never silently discards an item.
template <typename T>
class ThreadSafeQueue {
public:
    void push(T item) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (shutting_down_) return;
            queue_.push_back(std::move(item));
        }
        cv_.notify_one();
    }

    // Blocks until an item is available or the queue is shut down and empty.
    std::optional<T> pop() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return !queue_.empty() || shutting_down_; });
        if (queue_.empty()) return std::nullopt;
        T item = std::move(queue_.front());
        queue_.pop_front();
        return item;
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            shutting_down_ = true;
        }
        cv_.notify_all();
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<T> queue_;
    bool shutting_down_ = false;
};

}  // namespace exchange::server
