// Part 0 smoke test: proves the toolchain works before any project code exists.
// - GoogleTest is fetched and linked,
// - the compiler really is in C++17 mode,
// - threads and atomics compile and link (Threads::Threads).

#include <gtest/gtest.h>

#include <atomic>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

TEST(Smoke, CompilerIsInCpp17Mode) {
    EXPECT_GE(__cplusplus, 201703L);
    std::optional<std::string_view> word = "queue";
    ASSERT_TRUE(word.has_value());
    EXPECT_EQ(*word, "queue");
}

TEST(Smoke, ThreadsAndAtomicsWork) {
    constexpr int thread_count = 4;
    constexpr int increments_per_thread = 100000;
    std::atomic<int> counter{0};

    std::vector<std::thread> threads;
    for (int thread_index = 0; thread_index < thread_count; ++thread_index) {
        threads.emplace_back([&counter] {
            for (int i = 0; i < increments_per_thread; ++i) {
                counter.fetch_add(1);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(counter.load(), thread_count * increments_per_thread);
}
