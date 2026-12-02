#pragma once
// Test helpers for concurrency tests.
//
// Taken from my Day 4 TP (mdcd-software-design-playground,
// days/day04/tests/run_together.h), renamed to this project's style.
//
//   run_together / run_together_within   run a body on n threads that start
//                                        at the same moment
//   Background<T>                        run one call on another thread, so
//                                        the test can check whether it has
//                                        returned yet -- and what it returned
//   Gate                                 a door that threads wait at until
//                                        the test opens it
//   wait_until                           poll a condition, with a time limit

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace lsi_test {

inline void run_together(int thread_count, const std::function<void(int)>& body) {
    std::atomic<int> ready_count{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int thread_index = 0; thread_index < thread_count; ++thread_index) {
        threads.emplace_back([&, thread_index] {
            ready_count.fetch_add(1);
            while (!go.load()) std::this_thread::yield();
            body(thread_index);
        });
    }
    while (ready_count.load() < thread_count) std::this_thread::yield();
    go.store(true);
    for (auto& thread : threads) thread.join();
}

// Like run_together, for code that might deadlock: if the threads are still
// running after `seconds`, stop the whole test run with a message instead of
// hanging. (A deadlocked thread can't be stopped any other way.)
inline void run_together_within(int seconds, int thread_count,
                                const std::function<void(int)>& body) {
    std::promise<void> done;
    std::future<void> done_future = done.get_future();
    std::thread runner([&] {
        run_together(thread_count, body);
        done.set_value();
    });
    if (done_future.wait_for(std::chrono::seconds(seconds)) != std::future_status::ready) {
        std::fprintf(stderr,
                     "\nThreads still running after %d s -- deadlocked? "
                     "Stopping the test run.\n",
                     seconds);
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(1);
    }
    runner.join();
}

// One call running on its own thread, started right away.
//
//   Background<int> call([&] { return slow(); });
//   call.wait_for(100ms)   did the call return within 100 ms?
//   call.result()          its return value; rethrows what it threw. Stops
//                          the test run if still running after `seconds`.
//
// The destructor waits for the call to return (at most 10 s, then it stops
// the test run too), so a test must unblock its background calls first.
template <typename T>
class Background {
public:
    explicit Background(std::function<T()> function)
        : future_(promise_.get_future().share()) {
        thread_ = std::thread([this, function = std::move(function)] {
            try {
                promise_.set_value(function());
            } catch (...) {
                promise_.set_exception(std::current_exception());
            }
        });
    }

    Background(const Background&) = delete;
    Background& operator=(const Background&) = delete;

    bool wait_for(std::chrono::milliseconds duration) {
        return future_.wait_for(duration) == std::future_status::ready;
    }

    T result(int seconds = 10) {
        if (!wait_for(std::chrono::seconds(seconds))) give_up(seconds);
        return future_.get();
    }

    ~Background() {
        if (!wait_for(std::chrono::seconds(10))) give_up(10);
        thread_.join();
    }

private:
    [[noreturn]] static void give_up(int seconds) {
        std::fprintf(stderr,
                     "\nA call is still running after %d s -- deadlocked? "
                     "Stopping the test run.\n",
                     seconds);
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(1);
    }

    std::promise<T> promise_;
    std::shared_future<T> future_;  // shared: result() and the destructor both use it
    std::thread thread_;
};

// A door. Threads call wait(); the test calls open(). wait() gives up after
// 10 s so that a failing test never hangs on a closed gate.
class Gate {
public:
    void open() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        opened_.notify_all();
    }

    bool wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        return opened_.wait_for(lock, std::chrono::seconds(10), [&] { return open_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable opened_;
    bool open_ = false;
};

// Polls condition() every millisecond until it is true or `timeout` has
// passed. Returns whether condition() became true.
inline bool wait_until(const std::function<bool()>& condition, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

}  // namespace lsi_test
