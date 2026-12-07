#include <gtest/gtest.h>

#include <set>
#include <utility>
#include <vector>

#include "engine/order_book.hpp"

namespace engine {
namespace {

// Prices 9500..9599. Matches the worked example: bids at 98/99, asks at 101/102
// become ticks 9800/9900/10100 in a wider book; here we keep numbers small.
constexpr Tick kBase = 9500;
constexpr std::size_t kTicks = 100;

OrderBook make_book() { return OrderBook(kBase, kTicks); }

// Walks a price level head -> next and returns the ids in arrival order.
std::vector<OrderId> ids_at(const OrderBook& book, Side side, Tick price) {
    std::vector<OrderId> ids;
    const PriceLevel* level = book.level_at(side, price);
    if (level == nullptr) {
        return ids;
    }
    for (const Order* o = level->head; o != nullptr; o = o->next) {
        ids.push_back(o->id);
    }
    return ids;
}

// ---------------------------------------------------------------- empty book

TEST(OrderBook, StartsEmpty) {
    const OrderBook book = make_book();
    EXPECT_EQ(book.best_bid(), OrderBook::kNoBid);
    EXPECT_EQ(book.best_ask(), OrderBook::kNoAsk);
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 0U);
}

// ---------------------------------------------------------------- adding

TEST(OrderBook, AddRestingStoresQuantityAndBestPrice) {
    OrderBook book = make_book();
    EXPECT_TRUE(book.add_resting(1, Side::Buy, 9550, 100));

    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 100U);
    EXPECT_EQ(book.best_bid(), 9550);
    EXPECT_EQ(book.best_ask(), OrderBook::kNoAsk) << "a buy must not touch the ask side";
}

TEST(OrderBook, OrdersAtOnePriceKeepArrivalOrder) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    book.add_resting(2, Side::Buy, 9550, 50);
    book.add_resting(3, Side::Buy, 9550, 25);

    // head is oldest and fills first; new orders join at the tail.
    EXPECT_EQ(ids_at(book, Side::Buy, 9550), (std::vector<OrderId>{1, 2, 3}));
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 175U);
}

TEST(OrderBook, BestBidTracksHighestAndBestAskLowest) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9540, 10);
    book.add_resting(2, Side::Buy, 9550, 10);   // better bid
    book.add_resting(3, Side::Buy, 9530, 10);   // worse, must not win
    book.add_resting(4, Side::Sell, 9570, 10);
    book.add_resting(5, Side::Sell, 9560, 10);  // better ask
    book.add_resting(6, Side::Sell, 9580, 10);  // worse, must not win

    EXPECT_EQ(book.best_bid(), 9550);
    EXPECT_EQ(book.best_ask(), 9560);
}

// ---------------------------------------------------------------- rejections

TEST(OrderBook, RejectsBadInput) {
    OrderBook book = make_book();
    EXPECT_FALSE(book.add_resting(1, Side::Buy, 9550, 0))    << "zero quantity";
    EXPECT_FALSE(book.add_resting(2, Side::Buy, kBase - 1, 10)) << "price below range";
    EXPECT_FALSE(book.add_resting(3, Side::Buy, kBase + static_cast<Tick>(kTicks), 10))
        << "price above range";

    EXPECT_EQ(book.best_bid(), OrderBook::kNoBid) << "nothing should have landed";
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 0U);

    // A rejected add must not consume the id either. If validation ran after
    // insertion, the dead entry would still be sitting in the index and this
    // re-add would fail.
    EXPECT_TRUE(book.add_resting(1, Side::Buy, 9550, 100)) << "id 1 must still be free";
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 100U);
}

TEST(OrderBook, RejectsDuplicateId) {
    OrderBook book = make_book();
    EXPECT_TRUE(book.add_resting(1, Side::Buy, 9550, 100));
    EXPECT_FALSE(book.add_resting(1, Side::Buy, 9551, 50));

    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 100U) << "original must be untouched";
    EXPECT_EQ(book.qty_at(Side::Buy, 9551), 0U)   << "duplicate must not land anywhere";
}

TEST(OrderBook, RemoveUnknownIdIsRejected) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    EXPECT_FALSE(book.remove_order(999));
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 100U) << "the real order must survive";
}

TEST(OrderBook, RemoveTwiceIsRejectedTheSecondTime) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    EXPECT_TRUE(book.remove_order(1));
    EXPECT_FALSE(book.remove_order(1));
}

// ------------------------------------------------- the four unlink cases
// head / tail / middle / only-element. These are where linked-list bugs live,
// so each gets its own test with the surviving order list checked explicitly.

TEST(OrderBook, RemoveOnlyOrderEmptiesTheLevel) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    EXPECT_TRUE(book.remove_order(1));

    EXPECT_TRUE(ids_at(book, Side::Buy, 9550).empty());
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 0U);
    EXPECT_TRUE(book.level_at(Side::Buy, 9550)->empty());
    EXPECT_EQ(book.level_at(Side::Buy, 9550)->tail, nullptr) << "tail must be cleared too";
}

TEST(OrderBook, RemoveHead) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    book.add_resting(2, Side::Buy, 9550, 50);
    book.add_resting(3, Side::Buy, 9550, 25);

    EXPECT_TRUE(book.remove_order(1));
    EXPECT_EQ(ids_at(book, Side::Buy, 9550), (std::vector<OrderId>{2, 3}));
    EXPECT_EQ(book.level_at(Side::Buy, 9550)->head->prev, nullptr)
        << "new head must have no predecessor";
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 75U);
}

TEST(OrderBook, RemoveTail) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    book.add_resting(2, Side::Buy, 9550, 50);
    book.add_resting(3, Side::Buy, 9550, 25);

    EXPECT_TRUE(book.remove_order(3));
    EXPECT_EQ(ids_at(book, Side::Buy, 9550), (std::vector<OrderId>{1, 2}));
    EXPECT_EQ(book.level_at(Side::Buy, 9550)->tail->id, 2U);
    EXPECT_EQ(book.level_at(Side::Buy, 9550)->tail->next, nullptr)
        << "new tail must have no successor";
}

TEST(OrderBook, RemoveMiddle) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    book.add_resting(2, Side::Buy, 9550, 50);
    book.add_resting(3, Side::Buy, 9550, 25);

    EXPECT_TRUE(book.remove_order(2));
    EXPECT_EQ(ids_at(book, Side::Buy, 9550), (std::vector<OrderId>{1, 3}));

    // Check the list is intact in BOTH directions -- a one-sided unlink bug
    // would still pass a forward-only walk.
    const PriceLevel* level = book.level_at(Side::Buy, 9550);
    EXPECT_EQ(level->head->next->id, 3U);
    EXPECT_EQ(level->tail->prev->id, 1U);
}

// ------------------------------------------------- best price when a level empties

TEST(OrderBook, BestBidFallsToNextLevelWhenTheTopEmpties) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    book.add_resting(2, Side::Buy, 9540, 100);
    book.add_resting(3, Side::Buy, 9530, 100);
    ASSERT_EQ(book.best_bid(), 9550);

    EXPECT_TRUE(book.remove_order(1));
    EXPECT_EQ(book.best_bid(), 9540) << "must skip to the next non-empty level";

    EXPECT_TRUE(book.remove_order(2));
    EXPECT_EQ(book.best_bid(), 9530);

    EXPECT_TRUE(book.remove_order(3));
    EXPECT_EQ(book.best_bid(), OrderBook::kNoBid) << "empty side reports kNoBid";
}

TEST(OrderBook, BestAskRisesToNextLevelWhenTheTopEmpties) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Sell, 9560, 100);
    book.add_resting(2, Side::Sell, 9570, 100);
    ASSERT_EQ(book.best_ask(), 9560);

    EXPECT_TRUE(book.remove_order(1));
    EXPECT_EQ(book.best_ask(), 9570);

    EXPECT_TRUE(book.remove_order(2));
    EXPECT_EQ(book.best_ask(), OrderBook::kNoAsk);
}

TEST(OrderBook, BestPriceUnchangedWhenANonBestLevelEmpties) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    book.add_resting(2, Side::Buy, 9540, 100);

    EXPECT_TRUE(book.remove_order(2));
    EXPECT_EQ(book.best_bid(), 9550) << "removing a worse level must not move the best";
}

TEST(OrderBook, BestPriceUnchangedWhileTheBestLevelStillHasOrders) {
    OrderBook book = make_book();
    book.add_resting(1, Side::Buy, 9550, 100);
    book.add_resting(2, Side::Buy, 9550, 50);
    book.add_resting(3, Side::Buy, 9540, 100);

    EXPECT_TRUE(book.remove_order(1));
    EXPECT_EQ(book.best_bid(), 9550) << "level is not empty yet";
}

// ------------------------------------------------- conservation

// From the spec: resting + removed == submitted, at all times.
TEST(OrderBook, QuantityIsConserved) {
    OrderBook book = make_book();

    // The test records which (side, price) slots it used, so it can total the
    // book without the engine exposing its price range.
    std::set<std::pair<Side, Tick>> touched;
    Qty submitted = 0;

    for (OrderId id = 1; id <= 40; ++id) {
        const Side side = (id % 2 == 0) ? Side::Buy : Side::Sell;
        const Tick price = kBase + static_cast<Tick>(id % 10) * 3;
        const Qty qty = static_cast<Qty>(id * 7);
        ASSERT_TRUE(book.add_resting(id, side, price, qty));
        touched.insert({side, price});
        submitted = static_cast<Qty>(submitted + qty);
    }

    const auto total_resting = [&book, &touched]() {
        Qty sum = 0;
        for (const auto& [side, price] : touched) {
            sum = static_cast<Qty>(sum + book.qty_at(side, price));
        }
        return sum;
    };

    EXPECT_EQ(total_resting(), submitted);

    Qty removed = 0;
    for (OrderId id = 1; id <= 40; id += 3) {
        const Qty qty = static_cast<Qty>(id * 7);
        ASSERT_TRUE(book.remove_order(id));
        removed = static_cast<Qty>(removed + qty);
        EXPECT_EQ(static_cast<Qty>(total_resting() + removed), submitted)
            << "after removing id " << id;
    }
}

// ------------------------------------------------- object pool

// The pool is a hard ceiling. Growing it would move every Order and dangle
// every prev/next in the book, so adds are rejected instead.
TEST(OrderBook, RejectsOrdersOnceThePoolIsFull) {
    OrderBook book(kBase, kTicks, 3);   // room for exactly three orders

    EXPECT_TRUE(book.add_resting(1, Side::Buy, 9550, 10));
    EXPECT_TRUE(book.add_resting(2, Side::Buy, 9551, 10));
    EXPECT_TRUE(book.add_resting(3, Side::Buy, 9552, 10));
    EXPECT_FALSE(book.add_resting(4, Side::Buy, 9553, 10)) << "pool exhausted";

    EXPECT_EQ(book.qty_at(Side::Buy, 9553), 0U) << "rejected order must not land";
    EXPECT_EQ(book.best_bid(), 9552) << "and must not move the best price";
}

// A cancelled order's slot must become available again immediately, or a
// long-running book would leak slots until it stopped accepting orders.
TEST(OrderBook, CancelledSlotsAreReused) {
    OrderBook book(kBase, kTicks, 2);

    ASSERT_TRUE(book.add_resting(1, Side::Buy, 9550, 10));
    ASSERT_TRUE(book.add_resting(2, Side::Buy, 9551, 10));
    ASSERT_FALSE(book.add_resting(3, Side::Buy, 9552, 10)) << "full";

    ASSERT_TRUE(book.remove_order(1));
    EXPECT_TRUE(book.add_resting(3, Side::Buy, 9552, 10)) << "slot 1 freed";
    EXPECT_EQ(book.qty_at(Side::Buy, 9552), 10U);
}

// A slot handed back after a full fill must be reusable too -- that path goes
// through fill_level rather than remove_order.
TEST(OrderBook, FilledSlotsAreReturnedToThePool) {
    OrderBook book(kBase, kTicks, 2);
    std::vector<Trade> trades;

    ASSERT_TRUE(book.add_resting(1, Side::Sell, 9550, 100));
    ASSERT_TRUE(book.add_resting(2, Side::Sell, 9551, 100));
    ASSERT_FALSE(book.add_resting(3, Side::Sell, 9552, 100)) << "full";

    // Consumes order 1 entirely, which should hand its slot back.
    const MatchResult r = book.submit_limit(9, Side::Buy, 9550, 100, trades);
    ASSERT_EQ(r.filled, 100U);

    EXPECT_TRUE(book.add_resting(3, Side::Sell, 9552, 100))
        << "the filled order's slot must be reusable";
}

// Reusing a slot must not leave the previous order's links behind. This builds
// a list, tears it down, and rebuilds it in the same slots.
TEST(OrderBook, ReusedSlotsDoNotKeepStaleLinks) {
    OrderBook book(kBase, kTicks, 3);

    for (OrderId id = 1; id <= 3; ++id) {
        ASSERT_TRUE(book.add_resting(id, Side::Buy, 9550, 10));
    }
    ASSERT_EQ(ids_at(book, Side::Buy, 9550), (std::vector<OrderId>{1, 2, 3}));

    for (OrderId id = 1; id <= 3; ++id) {
        ASSERT_TRUE(book.remove_order(id));
    }
    ASSERT_TRUE(ids_at(book, Side::Buy, 9550).empty());

    // Same slots, different price, different order.
    for (OrderId id = 11; id <= 13; ++id) {
        ASSERT_TRUE(book.add_resting(id, Side::Sell, 9560, 10));
    }
    EXPECT_EQ(ids_at(book, Side::Sell, 9560), (std::vector<OrderId>{11, 12, 13}));
    EXPECT_EQ(book.level_at(Side::Sell, 9560)->head->prev, nullptr);
    EXPECT_EQ(book.level_at(Side::Sell, 9560)->tail->next, nullptr);
    EXPECT_TRUE(ids_at(book, Side::Buy, 9550).empty()) << "old level must stay empty";
}

}  // namespace
}  // namespace engine
