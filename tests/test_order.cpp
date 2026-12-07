#include <gtest/gtest.h>

#include "engine/order.hpp"

namespace engine {

// A cache line is the smallest chunk the CPU moves between RAM and cache, so
// an Order that straddles two lines costs two fetches per fill instead of one.
// The line is 128 bytes on Apple Silicon (sysctl hw.cachelinesize) and 64 on
// x86-64. We hold Order to 64 so it fits a single line on either -- which
// matters because Milestones 7-8 run on Linux/x86.
//
// This is a budget, not a law. If a new field pushes Order past 64 bytes, this
// test fails so the cost is a decision rather than an accident.
TEST(Order, StaysWithin64ByteBudget) {
    EXPECT_LE(sizeof(Order), 64U) << "Order grew to " << sizeof(Order) << " bytes";
}

TEST(Order, DefaultsAreZeroed) {
    const Order o{};
    EXPECT_EQ(o.id, 0U);
    EXPECT_EQ(o.price, 0);
    EXPECT_EQ(o.qty, 0U);
    EXPECT_EQ(o.prev, nullptr);
    EXPECT_EQ(o.next, nullptr);
}

TEST(PriceLevel, StartsEmpty) {
    const PriceLevel lvl{};
    EXPECT_TRUE(lvl.empty());
    EXPECT_EQ(lvl.head, nullptr);
    EXPECT_EQ(lvl.tail, nullptr);
    EXPECT_EQ(lvl.total_qty, 0U);
}

}  // namespace engine
