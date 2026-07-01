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
//
// max_size == 0 (the default) means unbounded, matching push()'s original
// behavior. A nonzero max_size only affects try_push(): push() itself always
// accepts an item unconditionally (used by producers that must never be
// turned away, e.g. matching-engine order submission); try_push() is for
// producers that need to detect "the consumer can't keep up" and react
// (e.g. disconnect a slow subscriber) rather than growing without bound.
template <typename T>
class ThreadSafeQueue {
public:
    ThreadSafeQueue() = default;
    explicit ThreadSafeQueue(std::size_t max_size) : max_size_(max_size) {}

    void push(T item) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (shutting_down_) return;
            queue_.push_back(std::move(item));
        }
        cv_.notify_one();
    }

    // Never blocks. Returns false without enqueuing if the queue is shut
    // down, or if max_size was set and the queue is already at capacity.
    bool try_push(T item) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (shutting_down_) return false;
            if (max_size_ != 0 && queue_.size() >= max_size_) return false;
            queue_.push_back(std::move(item));
        }
        cv_.notify_one();
        return true;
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

    // Never blocks. Returns nullopt immediately if nothing is queued right
    // now -- for consumers that live on a shared I/O thread and must not
    // stall waiting for the next item.
    std::optional<T> try_pop() {
        std::lock_guard<std::mutex> lock(mutex_);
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
    std::size_t max_size_ = 0;
};

}  // namespace exchange::server
