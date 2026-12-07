#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "feed/spsc_ring.hpp"

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace {

using feed::kCacheLine;
using feed::SpscRing;

// ------------------------------------------------------ single-threaded use

TEST(SpscRing, StartsEmpty) {
    SpscRing<std::uint64_t, 8> r;
    std::uint64_t out = 99;
    EXPECT_TRUE(r.empty_approx());
    EXPECT_EQ(r.size_approx(), 0u);
    EXPECT_FALSE(r.pop(out));
    EXPECT_EQ(out, 99u);              // pop must not touch out when it fails
}

TEST(SpscRing, PushThenPopReturnsTheValue) {
    SpscRing<std::uint64_t, 8> r;
    ASSERT_TRUE(r.push(42));
    EXPECT_EQ(r.size_approx(), 1u);

    std::uint64_t out = 0;
    ASSERT_TRUE(r.pop(out));
    EXPECT_EQ(out, 42u);
    EXPECT_TRUE(r.empty_approx());
}

TEST(SpscRing, PreservesOrder) {
    SpscRing<std::uint64_t, 8> r;
    for (std::uint64_t i = 0; i < 8; ++i) ASSERT_TRUE(r.push(i));

    for (std::uint64_t i = 0; i < 8; ++i) {
        std::uint64_t out = 0;
        ASSERT_TRUE(r.pop(out));
        EXPECT_EQ(out, i);            // first in, first out
    }
}

TEST(SpscRing, FullRingRefusesInsteadOfOverwriting) {
    SpscRing<std::uint64_t, 4> r;
    for (std::uint64_t i = 0; i < 4; ++i) ASSERT_TRUE(r.push(i));

    // Every slot is usable: the counters do not wrap, so full and empty are
    // distinguishable without sacrificing one.
    EXPECT_EQ(r.size_approx(), 4u);
    EXPECT_FALSE(r.push(999));
    EXPECT_FALSE(r.push(999));        // and it stays refused

    std::uint64_t out = 0;
    ASSERT_TRUE(r.pop(out));
    EXPECT_EQ(out, 0u);               // the oldest, not the one we tried to add
    EXPECT_TRUE(r.push(999));         // one slot freed, one push accepted
}

TEST(SpscRing, WrapsAroundManyTimes) {
    // The index is masked but the counters keep climbing, so this walks past
    // the end of the array repeatedly.
    SpscRing<std::uint64_t, 4> r;
    for (std::uint64_t i = 0; i < 1000; ++i) {
        ASSERT_TRUE(r.push(i)) << "at " << i;
        std::uint64_t out = 0;
        ASSERT_TRUE(r.pop(out)) << "at " << i;
        EXPECT_EQ(out, i);
    }
}

TEST(SpscRing, AlternatesBetweenFullAndEmpty) {
    SpscRing<std::uint64_t, 4> r;
    for (int round = 0; round < 50; ++round) {
        for (std::uint64_t i = 0; i < 4; ++i) ASSERT_TRUE(r.push(i));
        EXPECT_FALSE(r.push(99));
        for (std::uint64_t i = 0; i < 4; ++i) {
            std::uint64_t out = 0;
            ASSERT_TRUE(r.pop(out));
            EXPECT_EQ(out, i);
        }
        std::uint64_t out = 0;
        EXPECT_FALSE(r.pop(out));
    }
}

TEST(SpscRing, HoldsStructsNotJustIntegers) {
    struct Msg {
        std::uint64_t id;
        std::uint32_t qty;
        char type;
    };
    SpscRing<Msg, 8> r;
    ASSERT_TRUE(r.push(Msg{.id = 7001, .qty = 100, .type = 'A'}));

    Msg out{};
    ASSERT_TRUE(r.pop(out));
    EXPECT_EQ(out.id, 7001u);
    EXPECT_EQ(out.qty, 100u);
    EXPECT_EQ(out.type, 'A');
}

// ---------------------------------------------------------- the cache line

TEST(SpscRing, OurCacheLineConstantIsNotSmallerThanTheMachines) {
#if defined(__APPLE__)
    std::size_t line = 0;
    std::size_t len = sizeof(line);
    ASSERT_EQ(sysctlbyname("hw.cachelinesize", &line, &len, nullptr, 0), 0);
    // 128 on Apple Silicon, 64 on x86. Padding by less than the real line
    // size would leave the two indices sharing one, which is the bug this
    // constant exists to prevent.
    EXPECT_GE(kCacheLine, line) << "machine reports " << line;
#else
    GTEST_SKIP() << "no portable way to read the cache line size here";
#endif
}

TEST(SpscRing, TheTwoIndicesArePaddedApart) {
    // Indirect, because the members are private: if the two Side structs were
    // not padded to a cache line each, the object would be far smaller.
    using Ring = SpscRing<std::uint64_t, 8>;
    EXPECT_GE(sizeof(Ring), 2 * kCacheLine + 8 * sizeof(std::uint64_t));
    EXPECT_EQ(alignof(Ring), kCacheLine);
}

TEST(SpscRing, CapacityIsAStaticProperty) {
    EXPECT_EQ((SpscRing<std::uint64_t, 16>::capacity()), 16u);
    EXPECT_EQ((SpscRing<std::uint64_t, 1024>::capacity()), 1024u);
}

// --------------------------------------------------------------- concurrent

TEST(SpscRing, OneProducerAndOneConsumerLoseNothing) {
    // The point of the whole structure. A deliberately small ring so both the
    // full path and the empty path are hit many times.
    constexpr std::uint64_t kCount = 200000;
    auto ring = std::make_unique<SpscRing<std::uint64_t, 64>>();

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            while (!ring->push(i)) {
                std::this_thread::yield();   // full: wait for the consumer
            }
        }
    });

    std::uint64_t received = 0;
    std::uint64_t expected = 0;
    bool in_order = true;
    while (received < kCount) {
        std::uint64_t out = 0;
        if (ring->pop(out)) {
            if (out != expected) in_order = false;
            ++expected;
            ++received;
        } else {
            std::this_thread::yield();       // empty: wait for the producer
        }
    }
    producer.join();

    EXPECT_TRUE(in_order);                   // FIFO held across threads
    EXPECT_EQ(received, kCount);             // nothing lost, nothing duplicated
    EXPECT_TRUE(ring->empty_approx());
}

TEST(SpscRing, PayloadsSurviveTheHandoffIntact) {
    // A value that spans more than one word catches a missing release/acquire
    // pair: the index can become visible before the data it advertises.
    struct Payload {
        std::uint64_t a, b, c, d;
    };
    constexpr std::uint64_t kCount = 100000;
    auto ring = std::make_unique<SpscRing<Payload, 32>>();

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            const Payload p{i, i * 2, i * 3, i * 4};
            while (!ring->push(p)) std::this_thread::yield();
        }
    });

    std::uint64_t received = 0;
    std::uint64_t torn = 0;
    while (received < kCount) {
        Payload out{};
        if (ring->pop(out)) {
            if (out.b != out.a * 2 || out.c != out.a * 3 || out.d != out.a * 4) ++torn;
            ++received;
        } else {
            std::this_thread::yield();
        }
    }
    producer.join();

    EXPECT_EQ(torn, 0u);
    EXPECT_EQ(received, kCount);
}

TEST(SpscRing, ASlowConsumerDoesNotLoseTheProducersData) {
    // The scenario the ring exists for: the consumer stalls, the producer
    // keeps going, and the queue absorbs the difference.
    constexpr std::uint64_t kCount = 2000;
    auto ring = std::make_unique<SpscRing<std::uint64_t, 16>>();
    std::atomic<bool> producer_done{false};

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            while (!ring->push(i)) std::this_thread::yield();
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::vector<std::uint64_t> got;
    got.reserve(kCount);
    while (got.size() < kCount) {
        std::uint64_t out = 0;
        if (ring->pop(out)) {
            got.push_back(out);
            if (got.size() % 500 == 0) {
                // A deliberate stall, standing in for an OS pause.
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        } else if (!producer_done.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }
    producer.join();

    ASSERT_EQ(got.size(), kCount);
    for (std::uint64_t i = 0; i < kCount; ++i) EXPECT_EQ(got[i], i);
}

}  // namespace
