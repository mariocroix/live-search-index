#pragma once
// Bounded blocking queue from my Day 4 TP, reused here (renamed to the
// project's style, logic unchanged). Used between the searchers and the
// checker thread, and later between the refresh thread and the merger.

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace lsi {

template <typename T>
class BoundedBlockingQueue {
public:
    // Creates an empty queue that holds at most `capacity` items.
    explicit BoundedBlockingQueue(std::size_t capacity) : capacity_(capacity) {
        if (capacity == 0) {
            throw std::invalid_argument("BoundedBlockingQueue: capacity must be at least 1");
        }
    }

    // Adds a value at the back. Sleeps while the queue is full.
    // Returns false (and adds nothing) if the queue is closed.
    bool push(T value) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_full_.wait(lock, [this] { return closed_ || items_.size() < capacity_; });
        if (closed_) {
            return false;
        }
        items_.push_back(std::move(value));
        lock.unlock();
        not_empty_.notify_one();
        return true;
    }

    // Removes the value at the front. Sleeps while the queue is empty.
    // Returns nullopt once the queue is closed and nothing is left.
    std::optional<T> pop() {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this] { return closed_ || !items_.empty(); });
        if (items_.empty()) {
            return std::nullopt;
        }
        T value = std::move(items_.front());
        items_.pop_front();
        lock.unlock();
        not_full_.notify_one();
        return std::optional<T>{std::move(value)};
    }

    // Like push, but never waits: returns false right away if the queue is
    // full or closed.
    bool try_push(T value) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (closed_ || items_.size() == capacity_) {
            return false;
        }
        items_.push_back(std::move(value));
        lock.unlock();
        not_empty_.notify_one();
        return true;
    }

    // Like pop, but never waits: returns nullopt right away if the queue is empty.
    std::optional<T> try_pop() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (items_.empty()) {
            return std::nullopt;
        }
        T value = std::move(items_.front());
        items_.pop_front();
        lock.unlock();
        not_full_.notify_one();
        return std::optional<T>{std::move(value)};
    }

    // Marks the queue as closed and wakes up every thread sleeping in push
    // or pop. Items already inside can still be popped.
    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_) {
                return;
            }
            closed_ = true;
        }
        not_full_.notify_all();
        not_empty_.notify_all();
    }

    bool closed() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return closed_;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return items_.size();
    }

    std::size_t capacity() const { return capacity_; }

private:
    const std::size_t capacity_;
    std::deque<T> items_;
    std::condition_variable not_full_;   // producers wait here when the queue is full
    std::condition_variable not_empty_;  // consumers wait here when the queue is empty
    mutable std::mutex mutex_;
    bool closed_ = false;
};

}  // namespace lsi
