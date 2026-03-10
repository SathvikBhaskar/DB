#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <thread>
#include <atomic>
#include <vector>

// ──────────────────────────────────────────────
// Sanity test: verifies the entire toolchain works
// ──────────────────────────────────────────────

TEST(SanityTest, CompilerVersion) {
    // Verify C++20 features work
    auto identity = []<typename T>(T val) { return val; };
    EXPECT_EQ(identity(42), 42);
    EXPECT_EQ(identity(std::string("ignis")), "ignis");
}

TEST(SanityTest, ThreadingWorks) {
    std::atomic<int> counter{0};
    constexpr int NUM_THREADS = 4;
    constexpr int INCREMENTS = 1000;

    std::vector<std::jthread> threads;
    for (int i = 0; i < NUM_THREADS; ++i) {
        threads.emplace_back([&counter]() {
            for (int j = 0; j < INCREMENTS; ++j) {
                counter.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    threads.clear();  // join all

    EXPECT_EQ(counter.load(), NUM_THREADS * INCREMENTS);
}

TEST(SanityTest, SpdlogWorks) {
    EXPECT_NO_THROW({
        spdlog::info("Ignis sanity test: spdlog is operational");
    });
}
