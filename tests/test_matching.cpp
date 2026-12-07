#include <gtest/gtest.h>

#include <vector>

#include "engine/order_book.hpp"

namespace engine {
namespace {

constexpr Tick kBase = 9500;
constexpr std::size_t kTicks = 100;

OrderBook make_book() { return OrderBook(kBase, kTicks); }

// The core invariant of matching mode: the best bid can never reach the best
// ask. If it could, those two orders would have traded.
void expect_uncrossed(const OrderBook& book) {
    EXPECT_LT(book.best_bid(), book.best_ask())
        << "book is crossed: bid " << book.best_bid() << " >= ask " << book.best_ask();
}

std::vector<OrderId> ids_at(const OrderBook& book, Side side, Tick price) {
    std::vector<OrderId> ids;
    const PriceLevel* level = book.level_at(side, price);
    if (level == nullptr) return ids;
    for (const Order* o = level->head; o != nullptr; o = o->next) ids.push_back(o->id);
    return ids;
}

// ------------------------------------------------------------- no crossing

TEST(Matching, NonCrossingLimitOrderJustRests) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9560, 100);
    const MatchResult r = book.submit_limit(2, Side::Buy, 9550, 100, trades);

    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 0U);
    EXPECT_EQ(r.resting, 100U);
    EXPECT_TRUE(trades.empty()) << "9550 does not reach 9560";
    EXPECT_EQ(book.best_bid(), 9550);
    expect_uncrossed(book);
}

// ------------------------------------------------------------- simple fills

TEST(Matching, ExactFillRemovesTheRestingOrder) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 100);
    const MatchResult r = book.submit_limit(2, Side::Buy, 9550, 100, trades);

    EXPECT_EQ(r.filled, 100U);
    EXPECT_EQ(r.resting, 0U);
    ASSERT_EQ(trades.size(), 1U);
    EXPECT_EQ(trades[0].price, 9550);
    EXPECT_EQ(trades[0].qty, 100U);
    EXPECT_EQ(trades[0].maker_id, 1U) << "the resting order is the maker";
    EXPECT_EQ(trades[0].taker_id, 2U) << "the incoming order is the taker";

    EXPECT_EQ(book.qty_at(Side::Sell, 9550), 0U);
    EXPECT_EQ(book.best_ask(), OrderBook::kNoAsk) << "book is empty again";
}

// This is the price-improvement rule: the trade happens at the MAKER's price.
TEST(Matching, TradeExecutesAtTheRestingPriceNotTheIncomingPrice) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 100);
    book.submit_limit(2, Side::Buy, 9560, 100, trades);   // willing to pay 9560

    ASSERT_EQ(trades.size(), 1U);
    EXPECT_EQ(trades[0].price, 9550) << "taker gets the better price, not its own limit";
}

TEST(Matching, IncomingPartiallyFilledAndRemainderRests) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 40);
    const MatchResult r = book.submit_limit(2, Side::Buy, 9550, 100, trades);

    EXPECT_EQ(r.filled, 40U);
    EXPECT_EQ(r.resting, 60U);
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 60U);
    EXPECT_EQ(book.best_ask(), OrderBook::kNoAsk);
    expect_uncrossed(book);
}

TEST(Matching, RestingPartiallyFilledKeepsItsPlaceInTheQueue) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 100);
    book.add_resting(2, Side::Sell, 9550, 50);
    book.submit_limit(3, Side::Buy, 9550, 30, trades);

    EXPECT_EQ(book.qty_at(Side::Sell, 9550), 120U);
    EXPECT_EQ(ids_at(book, Side::Sell, 9550), (std::vector<OrderId>{1, 2}))
        << "a partial fill must not cost the maker its priority";
    EXPECT_EQ(book.level_at(Side::Sell, 9550)->head->qty, 70U);
}

// ------------------------------------------------------------- priority

TEST(Matching, FillsOldestOrderFirstAtTheSamePrice) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 50);   // first in
    book.add_resting(2, Side::Sell, 9550, 50);   // second
    book.add_resting(3, Side::Sell, 9550, 50);   // third

    book.submit_limit(9, Side::Buy, 9550, 120, trades);

    ASSERT_EQ(trades.size(), 3U);
    EXPECT_EQ(trades[0].maker_id, 1U);
    EXPECT_EQ(trades[1].maker_id, 2U);
    EXPECT_EQ(trades[2].maker_id, 3U);
    EXPECT_EQ(trades[0].qty, 50U);
    EXPECT_EQ(trades[1].qty, 50U);
    EXPECT_EQ(trades[2].qty, 20U) << "third order only partially filled";
    EXPECT_EQ(ids_at(book, Side::Sell, 9550), (std::vector<OrderId>{3}));
}

TEST(Matching, FillsBetterPriceFirstAcrossLevels) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9552, 50);   // worse for the buyer
    book.add_resting(2, Side::Sell, 9550, 50);   // best ask
    book.add_resting(3, Side::Sell, 9551, 50);

    book.submit_limit(9, Side::Buy, 9552, 150, trades);

    ASSERT_EQ(trades.size(), 3U);
    EXPECT_EQ(trades[0].price, 9550) << "cheapest first";
    EXPECT_EQ(trades[1].price, 9551);
    EXPECT_EQ(trades[2].price, 9552);
    EXPECT_EQ(book.best_ask(), OrderBook::kNoAsk);
}

TEST(Matching, StopsAtTheLimitPrice) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 50);
    book.add_resting(2, Side::Sell, 9551, 50);
    book.add_resting(3, Side::Sell, 9560, 50);   // beyond the limit

    const MatchResult r = book.submit_limit(9, Side::Buy, 9551, 200, trades);

    EXPECT_EQ(r.filled, 100U) << "must not pay more than 9551";
    EXPECT_EQ(r.resting, 100U);
    EXPECT_EQ(book.qty_at(Side::Sell, 9560), 50U) << "9560 untouched";
    EXPECT_EQ(book.best_bid(), 9551);
    expect_uncrossed(book);
}

TEST(Matching, SellSideWorksTheSameWayMirrored) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Buy, 9550, 50);
    book.add_resting(2, Side::Buy, 9552, 50);   // best bid -- hit first
    book.add_resting(3, Side::Buy, 9551, 50);

    const MatchResult r = book.submit_limit(9, Side::Sell, 9551, 120, trades);

    ASSERT_EQ(trades.size(), 2U);
    EXPECT_EQ(trades[0].price, 9552) << "highest bid first";
    EXPECT_EQ(trades[1].price, 9551);
    EXPECT_EQ(r.filled, 100U);
    EXPECT_EQ(r.resting, 20U);
    EXPECT_EQ(book.qty_at(Side::Buy, 9550), 50U) << "9550 is below the limit";
    expect_uncrossed(book);
}

// ------------------------------------------------------------- market orders

TEST(Matching, MarketOrderIgnoresPriceAndNeverRests) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 50);
    book.add_resting(2, Side::Sell, 9599, 50);   // far away -- still taken

    const MatchResult r = book.submit_market(9, Side::Buy, 100, trades);

    EXPECT_EQ(r.filled, 100U);
    EXPECT_EQ(r.resting, 0U);
    EXPECT_EQ(r.cancelled, 0U);
    EXPECT_EQ(trades[0].price, 9550);
    EXPECT_EQ(trades[1].price, 9599);
    EXPECT_EQ(book.best_bid(), OrderBook::kNoBid) << "a market order never rests";
}

TEST(Matching, MarketOrderRemainderIsCancelledNotRested) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 30);
    const MatchResult r = book.submit_market(9, Side::Buy, 100, trades);

    EXPECT_EQ(r.filled, 30U);
    EXPECT_EQ(r.cancelled, 70U);
    EXPECT_EQ(r.resting, 0U);
    EXPECT_EQ(book.best_bid(), OrderBook::kNoBid);
}

TEST(Matching, MarketOrderOnAnEmptyBookIsFullyCancelled) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    const MatchResult r = book.submit_market(9, Side::Buy, 100, trades);

    EXPECT_TRUE(r.accepted);
    EXPECT_EQ(r.filled, 0U);
    EXPECT_EQ(r.cancelled, 100U);
    EXPECT_TRUE(trades.empty());
}

// ------------------------------------------------------------- rejections

TEST(Matching, RejectsBadSubmissions) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    EXPECT_FALSE(book.submit_limit(1, Side::Buy, 9550, 0, trades).accepted) << "zero qty";
    EXPECT_FALSE(book.submit_limit(2, Side::Buy, kBase - 1, 10, trades).accepted)
        << "out of range";
    EXPECT_FALSE(book.submit_market(3, Side::Buy, 0, trades).accepted) << "zero qty";

    ASSERT_TRUE(book.add_resting(4, Side::Buy, 9550, 10));
    EXPECT_FALSE(book.submit_limit(4, Side::Buy, 9551, 10, trades).accepted)
        << "duplicate id";
    EXPECT_TRUE(trades.empty());
}

// ------------------------------------------------------------- invariants

TEST(Matching, QuantityIsConservedAcrossEverySubmission) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    for (OrderId id = 1; id <= 60; ++id) {
        const Side side = (id % 2 == 0) ? Side::Buy : Side::Sell;
        const Tick price = kBase + 40 + static_cast<Tick>(id % 7);
        const Qty qty = static_cast<Qty>(10 + (id % 5) * 11);

        const MatchResult r = (id % 9 == 0)
            ? book.submit_market(id, side, qty, trades)
            : book.submit_limit(id, side, price, qty, trades);

        ASSERT_TRUE(r.accepted) << "id " << id;
        EXPECT_EQ(static_cast<Qty>(r.filled + r.resting + r.cancelled), qty)
            << "filled + resting + cancelled must equal submitted, id " << id;
        expect_uncrossed(book);
    }

    EXPECT_FALSE(trades.empty()) << "the sequence should have produced trades";
}

TEST(Matching, BookStaysUncrossedUnderAlternatingAggression) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    // Deliberately submit buys above and sells below to force crossing.
    for (OrderId id = 1; id <= 40; ++id) {
        const bool buy = (id % 2 == 0);
        const Tick price = buy ? 9560 : 9555;
        book.submit_limit(id, buy ? Side::Buy : Side::Sell, price, 25, trades);
        expect_uncrossed(book);
    }
}

// ------------------------------------------------------------- cancel

// From the spec: a cancel for an unknown or already-filled id must be rejected.
TEST(Matching, CancelOfAFilledOrderIsRejected) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 100);
    book.submit_limit(2, Side::Buy, 9550, 100, trades);   // consumes order 1 entirely

    EXPECT_FALSE(book.remove_order(1)) << "order 1 was fully filled, it is gone";
    EXPECT_FALSE(book.remove_order(2)) << "order 2 filled on arrival and never rested";
}

TEST(Matching, CancelOfAPartiallyFilledOrderRemovesOnlyTheRemainder) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 100);
    book.submit_limit(2, Side::Buy, 9550, 30, trades);    // 70 left resting
    ASSERT_EQ(book.qty_at(Side::Sell, 9550), 70U);

    EXPECT_TRUE(book.remove_order(1)) << "a partially filled order is still cancellable";
    EXPECT_EQ(book.qty_at(Side::Sell, 9550), 0U);
    EXPECT_EQ(book.best_ask(), OrderBook::kNoAsk);
    EXPECT_FALSE(book.remove_order(1)) << "and not twice";
}

TEST(Matching, AMarketTakerIsNeverCancellable) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    book.add_resting(1, Side::Sell, 9550, 30);
    const MatchResult r = book.submit_market(9, Side::Buy, 100, trades);
    ASSERT_EQ(r.cancelled, 70U);

    EXPECT_FALSE(book.remove_order(9)) << "a market order never enters the index";
}

// Cross-checks the trade stream against the per-submission report: if a fill is
// recorded in one but not the other, these totals diverge.
TEST(Matching, TradeVolumeMatchesTheReportedFills) {
    OrderBook book = make_book();
    std::vector<Trade> trades;

    Qty reported_fills = 0;
    for (OrderId id = 1; id <= 50; ++id) {
        const bool buy = (id % 2 == 0);
        const Tick price = kBase + 45 + static_cast<Tick>(id % 5);
        const Qty qty = static_cast<Qty>(10 + (id % 4) * 13);
        const MatchResult r = book.submit_limit(id, buy ? Side::Buy : Side::Sell,
                                                price, qty, trades);
        ASSERT_TRUE(r.accepted);
        reported_fills = static_cast<Qty>(reported_fills + r.filled);
    }

    Qty trade_volume = 0;
    for (const Trade& t : trades) {
        trade_volume = static_cast<Qty>(trade_volume + t.qty);
        EXPECT_GT(t.qty, 0U) << "a zero-quantity trade should never be recorded";
        EXPECT_NE(t.maker_id, t.taker_id) << "an order must not trade with itself";
    }

    EXPECT_EQ(trade_volume, reported_fills);
    EXPECT_GT(trade_volume, 0U) << "the sequence should have produced trades";
}

}  // namespace
}  // namespace engine
