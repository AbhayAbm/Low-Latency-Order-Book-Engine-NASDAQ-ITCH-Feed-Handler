#include <gtest/gtest.h>

#include <random>
#include <unordered_map>
#include <vector>

#include "engine/order_index.hpp"

namespace {

using engine::OrderIndex;

TEST(OrderIndex, FindOnEmptyTableReturnsEmpty) {
    OrderIndex idx(64);
    EXPECT_EQ(idx.find(1), OrderIndex::kEmpty);
    EXPECT_FALSE(idx.contains(1));
}

TEST(OrderIndex, InsertThenFind) {
    OrderIndex idx(64);
    idx.insert(42, 7);
    EXPECT_EQ(idx.find(42), 7u);
    EXPECT_TRUE(idx.contains(42));
}

TEST(OrderIndex, SlotZeroIsNotMistakenForEmpty) {
    // Empty is marked by the slot field, so slot 0 must still be findable.
    OrderIndex idx(64);
    idx.insert(99, 0);
    EXPECT_EQ(idx.find(99), 0u);
}

TEST(OrderIndex, IdZeroIsAValidKey) {
    OrderIndex idx(64);
    idx.insert(0, 5);
    EXPECT_EQ(idx.find(0), 5u);
}

TEST(OrderIndex, EraseRemovesTheKey) {
    OrderIndex idx(64);
    idx.insert(42, 7);
    idx.erase(42);
    EXPECT_EQ(idx.find(42), OrderIndex::kEmpty);
}

TEST(OrderIndex, EraseOfAbsentKeyIsHarmless) {
    OrderIndex idx(64);
    idx.insert(42, 7);
    idx.erase(1000);
    EXPECT_EQ(idx.find(42), 7u);
}

TEST(OrderIndex, SequentialIdsAllSurvive) {
    // The pool gates us at max_orders, so a full load must work.
    constexpr std::size_t kN = 1000;
    OrderIndex idx(kN);
    for (std::size_t i = 0; i < kN; ++i) {
        idx.insert(i + 1, static_cast<std::uint32_t>(i));
    }
    for (std::size_t i = 0; i < kN; ++i) {
        EXPECT_EQ(idx.find(i + 1), static_cast<std::uint32_t>(i)) << "id " << i + 1;
    }
}

TEST(OrderIndex, EraseDoesNotStrandLaterEntriesInTheSameProbeRun) {
    // The real risk of backward-shift deletion: removing an entry in the
    // middle of a collision chain must not make the entries behind it
    // unreachable. Insert many, delete every other one, check the rest.
    constexpr std::size_t kN = 1000;
    OrderIndex idx(kN);
    for (std::size_t i = 0; i < kN; ++i) {
        idx.insert(i + 1, static_cast<std::uint32_t>(i));
    }
    for (std::size_t i = 0; i < kN; i += 2) {
        idx.erase(i + 1);
    }
    for (std::size_t i = 0; i < kN; ++i) {
        if (i % 2 == 0) {
            EXPECT_EQ(idx.find(i + 1), OrderIndex::kEmpty) << "id " << i + 1;
        } else {
            EXPECT_EQ(idx.find(i + 1), static_cast<std::uint32_t>(i)) << "id " << i + 1;
        }
    }
}

TEST(OrderIndex, MatchesUnorderedMapUnderRandomChurn) {
    // Differential test. 200k random inserts/erases against the standard
    // library, which we trust. Any probe-run bug shows up as a divergence.
    constexpr std::size_t kCapacity = 2000;
    OrderIndex idx(kCapacity);
    std::unordered_map<engine::OrderId, std::uint32_t> ref;
    std::vector<engine::OrderId> live;

    std::mt19937_64 rng(12345);
    std::uniform_int_distribution<engine::OrderId> id_dist(0, 50000);

    for (int step = 0; step < 200000; ++step) {
        const bool do_erase = !live.empty() && (rng() % 2 == 0);
        if (do_erase) {
            const std::size_t k = rng() % live.size();
            const engine::OrderId id = live[k];
            live[k] = live.back();
            live.pop_back();
            idx.erase(id);
            ref.erase(id);
        } else if (ref.size() < kCapacity) {
            const engine::OrderId id = id_dist(rng);
            if (ref.contains(id)) continue;
            const auto slot = static_cast<std::uint32_t>(rng() % 100000);
            idx.insert(id, slot);
            ref.emplace(id, slot);
            live.push_back(id);
        }
    }

    // Every id the reference holds must be found, with the same slot.
    for (const auto& [id, slot] : ref) {
        ASSERT_EQ(idx.find(id), slot) << "id " << id;
    }
    // And nothing else must be findable.
    for (engine::OrderId id = 0; id <= 50000; ++id) {
        if (!ref.contains(id)) {
            ASSERT_EQ(idx.find(id), OrderIndex::kEmpty) << "id " << id;
        }
    }
}

}  // namespace
