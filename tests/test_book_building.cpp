#include <gtest/gtest.h>

#include <limits>
#include <vector>

#include "engine/order_book.hpp"

namespace {

using engine::OrderBook;
using engine::Reduction;
using engine::Side;
using engine::Trade;

OrderBook make_book() { return OrderBook(1000, 200, 64); }

TEST(ReduceOrder, UnknownIdChangesNothing) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));

    const Reduction r = book.reduce_order(999, 10);
    EXPECT_FALSE(r.found);
    EXPECT_EQ(r.removed, 0u);
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 100u);
}

TEST(ReduceOrder, PartialReduceKeepsTheOrderAndShrinksTheLevel) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));

    const Reduction r = book.reduce_order(1, 30);
    EXPECT_TRUE(r.found);
    EXPECT_EQ(r.removed, 30u);
    EXPECT_FALSE(r.emptied);
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 70u);
    EXPECT_EQ(book.best_bid(), 1050);        // still there

    // and it can be reduced again -- ITCH cancels are cumulative
    const Reduction r2 = book.reduce_order(1, 20);
    EXPECT_EQ(r2.removed, 20u);
    EXPECT_FALSE(r2.emptied);
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 50u);
}

TEST(ReduceOrder, ReportsThePriceAndSideTheOrderWasRestingAt) {
    // An ITCH Order Executed message carries no price and an Order Replace
    // carries no side, so both have to come back out of the engine.
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1047, 100));
    ASSERT_TRUE(book.add_resting(2, Side::Sell, 1062, 100));

    const Reduction b = book.reduce_order(1, 10);
    EXPECT_EQ(b.price, 1047);
    EXPECT_EQ(b.side, Side::Buy);

    const Reduction s = book.reduce_order(2, 10);
    EXPECT_EQ(s.price, 1062);
    EXPECT_EQ(s.side, Side::Sell);
}

TEST(ReduceOrder, ReducingToExactlyZeroRemovesTheOrder) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));

    const Reduction r = book.reduce_order(1, 100);
    EXPECT_TRUE(r.emptied);
    EXPECT_EQ(r.removed, 100u);
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 0u);
    EXPECT_EQ(book.best_bid(), OrderBook::kNoBid);

    // the id is gone, so a second reduce finds nothing
    EXPECT_FALSE(book.reduce_order(1, 1).found);
    // and the slot came back, so the id can be reused
    EXPECT_TRUE(book.add_resting(1, Side::Buy, 1050, 5));
}

TEST(ReduceOrder, OverReducingClampsAndReportsWhatWasActuallyThere) {
    // A feed asking for more than the book holds is a data problem. Clamp,
    // but report the real figure so the caller can notice.
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 40));

    const Reduction r = book.reduce_order(1, 100);
    EXPECT_TRUE(r.found);
    EXPECT_EQ(r.removed, 40u);        // not 100
    EXPECT_TRUE(r.emptied);
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 0u);
}

TEST(ReduceOrder, ReducingByZeroIsANoOp) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));

    const Reduction r = book.reduce_order(1, 0);
    EXPECT_TRUE(r.found);
    EXPECT_EQ(r.removed, 0u);
    EXPECT_FALSE(r.emptied);          // 0 shares off a live order cannot kill it
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 100u);
}

TEST(ReduceOrder, PartialReduceDoesNotCostTimePriority) {
    // The reason exchanges distinguish a partial cancel from a replace: you
    // may shrink an order for free, but growing it sends you to the back.
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));   // first in line
    ASSERT_TRUE(book.add_resting(2, Side::Buy, 1050, 100));   // second

    book.reduce_order(1, 90);                                 // 1 shrinks to 10

    const engine::PriceLevel* level = book.level_at(Side::Buy, 1050);
    ASSERT_NE(level, nullptr);
    ASSERT_NE(level->head, nullptr);
    EXPECT_EQ(level->head->id, 1u);        // still at the front
    EXPECT_EQ(level->head->qty, 10u);
    ASSERT_NE(level->head->next, nullptr);
    EXPECT_EQ(level->head->next->id, 2u);

    // and matching proves it: a seller hits order 1 first
    std::vector<Trade> trades;
    book.submit_limit(3, Side::Sell, 1050, 15, trades);
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].maker_id, 1u);
    EXPECT_EQ(trades[0].qty, 10u);         // all that order 1 had left
    EXPECT_EQ(trades[1].maker_id, 2u);
    EXPECT_EQ(trades[1].qty, 5u);
}

TEST(ReduceOrder, EmptyingTheBestLevelMovesTheBestPrice) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));
    ASSERT_TRUE(book.add_resting(2, Side::Buy, 1040, 100));
    ASSERT_EQ(book.best_bid(), 1050);

    book.reduce_order(1, 100);
    EXPECT_EQ(book.best_bid(), 1040);      // bitmap found the next level down

    ASSERT_TRUE(book.add_resting(3, Side::Sell, 1070, 100));
    ASSERT_TRUE(book.add_resting(4, Side::Sell, 1080, 100));
    ASSERT_EQ(book.best_ask(), 1070);
    book.reduce_order(3, 100);
    EXPECT_EQ(book.best_ask(), 1080);
}

TEST(ReduceOrder, EmptyingOneOrderOfManyAtTheBestLeavesThePriceAlone) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));
    ASSERT_TRUE(book.add_resting(2, Side::Buy, 1050, 100));

    book.reduce_order(1, 100);
    EXPECT_EQ(book.best_bid(), 1050);      // order 2 still holds the level
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 100u);
}

TEST(ReduceOrder, RemoveOrderIsReduceByEverything) {
    // remove_order() delegates to reduce_order(), so the two must agree.
    OrderBook a = make_book();
    OrderBook b = make_book();
    ASSERT_TRUE(a.add_resting(1, Side::Buy, 1050, 100));
    ASSERT_TRUE(b.add_resting(1, Side::Buy, 1050, 100));

    EXPECT_TRUE(a.remove_order(1));
    const Reduction r = b.reduce_order(1, std::numeric_limits<engine::Qty>::max());
    EXPECT_TRUE(r.emptied);

    EXPECT_EQ(a.best_bid(), b.best_bid());
    EXPECT_EQ(a.qty_at(Side::Buy, 1050), b.qty_at(Side::Buy, 1050));
    EXPECT_FALSE(a.remove_order(1));
    EXPECT_FALSE(b.remove_order(1));
}

// ----------------------------------------------- the ITCH message sequences

TEST(BookBuilding, OrderExecutedThenDeletedIsTheNormalLifecycle) {
    // A, E (partial), E (partial), D -- what most orders look like in a feed.
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(7001, Side::Buy, 1050, 100));

    const Reduction e1 = book.reduce_order(7001, 40);   // E: 40 traded
    EXPECT_EQ(e1.removed, 40u);
    EXPECT_EQ(e1.price, 1050);                          // the trade price
    EXPECT_FALSE(e1.emptied);

    const Reduction e2 = book.reduce_order(7001, 30);   // E: 30 more
    EXPECT_EQ(e2.removed, 30u);
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 30u);

    EXPECT_TRUE(book.remove_order(7001));               // D: the rest cancelled
    EXPECT_EQ(book.best_bid(), OrderBook::kNoBid);
}

TEST(BookBuilding, OrderReplaceKeepsTheSideAndGoesToTheBackOfTheQueue) {
    // U carries no side and no symbol, and the new order loses priority.
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(7001, Side::Buy, 1050, 100));   // first in line
    ASSERT_TRUE(book.add_resting(7002, Side::Buy, 1050, 50));    // second

    // Replace 7001 with 7003, 150 shares, same price. The side has to come
    // from the dying order because the message does not carry it.
    const Reduction r = book.reduce_order(7001, std::numeric_limits<engine::Qty>::max());
    ASSERT_TRUE(r.emptied);
    EXPECT_EQ(r.side, Side::Buy);
    ASSERT_TRUE(book.add_resting(7003, r.side, 1050, 150));

    const engine::PriceLevel* level = book.level_at(Side::Buy, 1050);
    ASSERT_NE(level, nullptr);
    EXPECT_EQ(level->head->id, 7002u);          // 7002 is now first
    ASSERT_NE(level->head->next, nullptr);
    EXPECT_EQ(level->head->next->id, 7003u);    // the replacement is last
    EXPECT_EQ(book.qty_at(Side::Buy, 1050), 200u);
}

TEST(BookBuilding, ExecutedWithPriceReportsADifferentPriceThanTheBook) {
    // C executes at a price other than the display price. The book change is
    // identical to E -- only the price we would report differs.
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(7001, Side::Buy, 1050, 100));

    const Reduction r = book.reduce_order(7001, 100);
    EXPECT_EQ(r.price, 1050);          // where it rested
    EXPECT_TRUE(r.emptied);
    // A caller handling C would report 1047 (from the message) instead of
    // r.price, while the book effect above is unchanged.
    EXPECT_EQ(book.best_bid(), OrderBook::kNoBid);
}

// ------------------------------------------------------- depth snapshots

TEST(Depth, AnEmptyBookYieldsNothing) {
    OrderBook book = make_book();
    engine::Tick prices[8];
    engine::Qty qtys[8];
    EXPECT_EQ(book.depth(Side::Buy, prices, qtys, 8), 0u);
    EXPECT_EQ(book.depth(Side::Sell, prices, qtys, 8), 0u);
}

TEST(Depth, BidsDescendAndAsksAscendFromTheBest) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));
    ASSERT_TRUE(book.add_resting(2, Side::Buy, 1048, 200));
    ASSERT_TRUE(book.add_resting(3, Side::Buy, 1040, 300));
    ASSERT_TRUE(book.add_resting(4, Side::Sell, 1060, 400));
    ASSERT_TRUE(book.add_resting(5, Side::Sell, 1061, 500));
    ASSERT_TRUE(book.add_resting(6, Side::Sell, 1075, 600));

    engine::Tick prices[8];
    engine::Qty qtys[8];

    ASSERT_EQ(book.depth(Side::Buy, prices, qtys, 8), 3u);
    EXPECT_EQ(prices[0], 1050);  EXPECT_EQ(qtys[0], 100u);   // best bid first
    EXPECT_EQ(prices[1], 1048);  EXPECT_EQ(qtys[1], 200u);
    EXPECT_EQ(prices[2], 1040);  EXPECT_EQ(qtys[2], 300u);

    ASSERT_EQ(book.depth(Side::Sell, prices, qtys, 8), 3u);
    EXPECT_EQ(prices[0], 1060);  EXPECT_EQ(qtys[0], 400u);   // best ask first
    EXPECT_EQ(prices[1], 1061);  EXPECT_EQ(qtys[1], 500u);
    EXPECT_EQ(prices[2], 1075);  EXPECT_EQ(qtys[2], 600u);
}

TEST(Depth, QuantitiesAreTheLevelTotalNotOneOrder) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));
    ASSERT_TRUE(book.add_resting(2, Side::Buy, 1050, 250));

    engine::Tick prices[4];
    engine::Qty qtys[4];
    ASSERT_EQ(book.depth(Side::Buy, prices, qtys, 4), 1u);   // one level
    EXPECT_EQ(prices[0], 1050);
    EXPECT_EQ(qtys[0], 350u);                                 // both orders
}

TEST(Depth, StopsAtMaxLevels) {
    OrderBook book = make_book();
    for (engine::Tick p = 1050; p > 1040; --p) {
        ASSERT_TRUE(book.add_resting(static_cast<engine::OrderId>(p),
                                     Side::Buy, p, 10));
    }
    engine::Tick prices[3];
    engine::Qty qtys[3];
    ASSERT_EQ(book.depth(Side::Buy, prices, qtys, 3), 3u);
    EXPECT_EQ(prices[0], 1050);
    EXPECT_EQ(prices[2], 1048);        // only the top three
}

TEST(Depth, ReflectsReductionsAndRemovals) {
    OrderBook book = make_book();
    ASSERT_TRUE(book.add_resting(1, Side::Buy, 1050, 100));
    ASSERT_TRUE(book.add_resting(2, Side::Buy, 1048, 200));

    book.reduce_order(1, 100);          // empties the best level

    engine::Tick prices[4];
    engine::Qty qtys[4];
    ASSERT_EQ(book.depth(Side::Buy, prices, qtys, 4), 1u);
    EXPECT_EQ(prices[0], 1048);         // the emptied level is gone
    EXPECT_EQ(qtys[0], 200u);
}

}  // namespace
