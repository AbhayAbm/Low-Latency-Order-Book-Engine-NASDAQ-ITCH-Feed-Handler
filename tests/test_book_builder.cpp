#include <gtest/gtest.h>

#include <vector>

#include "feed/book_builder.hpp"
#include "feed/itch_writer.hpp"

namespace {

using engine::OrderBook;
using engine::Side;
using engine::Trade;
using feed::BookBuilder;
using feed::BuilderConfig;
using itch_test::Writer;

// $100.05 in ITCH units (1/10000 dollar) -> tick 10005 at penny scale.
constexpr std::uint32_t kP10005 = 1000500;
constexpr std::uint32_t kP10000 = 1000000;   // $100.00 -> tick 10000
constexpr std::uint32_t kP10010 = 1001000;   // $100.10 -> tick 10010
constexpr std::uint16_t kAAPL = 7;

struct Feed {
    BookBuilder builder;
    std::vector<Trade> trades;
    std::size_t consumed{};

    explicit Feed(const BuilderConfig& cfg = {}) : builder(cfg) {}

    void feed(const Writer& w) {
        consumed = builder.run(w.data(), w.size(), trades);
    }
};

TEST(BookBuilder, PriceScalingTurnsItchUnitsIntoPennyTicks) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    Feed r;
    r.feed(w);

    ASSERT_EQ(r.consumed, w.size());
    const OrderBook* b = r.builder.book(kAAPL);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->best_bid(), 10005);          // $100.05 as whole pennies
    EXPECT_EQ(b->qty_at(Side::Buy, 10005), 100u);
    EXPECT_EQ(r.builder.stats().adds, 1u);
}

TEST(BookBuilder, StockDirectoryNamesTheSymbolAndStripsPadding) {
    Writer w;
    w.directory(kAAPL, 1, "AAPL");
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.builder.symbol(kAAPL), "AAPL");      // not "AAPL    "
    EXPECT_EQ(r.builder.symbol(999), "");
    EXPECT_EQ(r.builder.stats().directories, 1u);
}

TEST(BookBuilder, AddOrderWithMpidIsHandledLikeAnAdd) {
    Writer w;
    w.add_order_mpid(kAAPL, 1, 7001, 'S', 50, "AAPL", kP10010, "NSDQ");
    Feed r;
    r.feed(w);

    const OrderBook* b = r.builder.book(kAAPL);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->best_ask(), 10010);
    EXPECT_EQ(r.builder.stats().adds, 1u);
}

TEST(BookBuilder, TheNormalLifecycleAddExecuteExecuteDelete) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    w.executed(kAAPL, 2, 7001, 40, 900001);
    w.executed(kAAPL, 3, 7001, 30, 900002);
    w.del(kAAPL, 4, 7001);
    Feed r;
    r.feed(w);

    const auto& s = r.builder.stats();
    EXPECT_EQ(s.adds, 1u);
    EXPECT_EQ(s.executions, 2u);
    EXPECT_EQ(s.deletes, 1u);
    EXPECT_EQ(s.messages_applied, 4u);

    // Two trades, both at the resting price -- an E message carries no price.
    ASSERT_EQ(r.trades.size(), 2u);
    EXPECT_EQ(r.trades[0].price, 10005);
    EXPECT_EQ(r.trades[0].qty, 40u);
    EXPECT_EQ(r.trades[0].maker_id, 7001u);
    EXPECT_EQ(r.trades[1].qty, 30u);

    const OrderBook* b = r.builder.book(kAAPL);
    EXPECT_EQ(b->best_bid(), OrderBook::kNoBid);     // delete took the last 30
}

TEST(BookBuilder, CancelReducesWithoutEmittingATrade) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    w.cancel(kAAPL, 2, 7001, 30);
    w.cancel(kAAPL, 3, 7001, 20);                    // cumulative
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.builder.stats().cancels, 2u);
    EXPECT_TRUE(r.trades.empty());                   // a cancel is not a trade
    EXPECT_EQ(r.builder.book(kAAPL)->qty_at(Side::Buy, 10005), 50u);
}

TEST(BookBuilder, CancellingEverythingRemovesTheOrder) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    w.cancel(kAAPL, 2, 7001, 100);
    Feed r;
    r.feed(w);

    // "When the number of display shares for an order reaches zero, the order
    //  is dead and should be removed from the book."
    EXPECT_EQ(r.builder.book(kAAPL)->best_bid(), OrderBook::kNoBid);
    EXPECT_EQ(r.builder.stats().unknown_order_ids, 0u);
}

TEST(BookBuilder, ExecutedWithPriceReportsTheMessagePriceNotTheBookPrice) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);   // displayed $100.05
    w.executed_with_price(kAAPL, 2, 7001, 100, 900001, 'Y', kP10000);  // traded $100.00
    Feed r;
    r.feed(w);

    ASSERT_EQ(r.trades.size(), 1u);
    EXPECT_EQ(r.trades[0].price, 10000);             // from the message
    EXPECT_EQ(r.trades[0].qty, 100u);
    EXPECT_EQ(r.builder.book(kAAPL)->best_bid(), OrderBook::kNoBid);
}

TEST(BookBuilder, NonPrintableExecutionChangesTheBookButReportsNoTrade) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    w.executed_with_price(kAAPL, 2, 7001, 60, 900001, 'N', kP10000);
    Feed r;
    r.feed(w);

    // Those shares are reported later in a bulk print; counting them here
    // would double count. The book change still has to happen.
    EXPECT_TRUE(r.trades.empty());
    EXPECT_EQ(r.builder.stats().trades_non_printable, 1u);
    EXPECT_EQ(r.builder.stats().executions, 1u);
    EXPECT_EQ(r.builder.book(kAAPL)->qty_at(Side::Buy, 10005), 40u);
}

TEST(BookBuilder, ReplaceKeepsTheSideAndLosesTimePriority) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);   // first in line
    w.add_order(kAAPL, 2, 7002, 'B', 50,  "AAPL", kP10005);   // second
    w.replace(kAAPL, 3, 7001, 7003, 150, kP10005);            // no side in this message
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.builder.stats().replaces, 1u);
    const OrderBook* b = r.builder.book(kAAPL);
    const engine::PriceLevel* level = b->level_at(Side::Buy, 10005);
    ASSERT_NE(level, nullptr);
    ASSERT_NE(level->head, nullptr);
    EXPECT_EQ(level->head->id, 7002u);                        // 7002 moved up
    ASSERT_NE(level->head->next, nullptr);
    EXPECT_EQ(level->head->next->id, 7003u);                  // replacement at the back
    EXPECT_EQ(b->qty_at(Side::Buy, 10005), 200u);
    EXPECT_EQ(b->best_bid(), 10005);
}

TEST(BookBuilder, ReplaceCanMoveThePrice) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10000);
    w.replace(kAAPL, 2, 7001, 7002, 100, kP10010);
    Feed r;
    r.feed(w);

    const OrderBook* b = r.builder.book(kAAPL);
    EXPECT_EQ(b->qty_at(Side::Buy, 10000), 0u);
    EXPECT_EQ(b->qty_at(Side::Buy, 10010), 100u);
    EXPECT_EQ(b->best_bid(), 10010);
}

// ------------------------------------------------------------ bad input

TEST(BookBuilder, UnknownMessageTypesAreSkippedAndTheStreamContinues) {
    Writer w;
    w.trade_print(kAAPL, 1);                                  // 'P', we skip it
    w.add_order(kAAPL, 2, 7001, 'B', 100, "AAPL", kP10005);
    w.trade_print(kAAPL, 3);
    Feed r;
    r.feed(w);

    ASSERT_EQ(r.consumed, w.size());                          // the whole stream
    EXPECT_EQ(r.builder.stats().messages_unknown_type, 2u);
    EXPECT_EQ(r.builder.stats().adds, 1u);                    // the add still landed
}

TEST(BookBuilder, ALengthPrefixDisagreeingWithTheSpecIsRefused) {
    Writer w;
    w.with_wrong_length('A', kAAPL, 1, 40);                   // 'A' must be 36
    w.add_order(kAAPL, 2, 7001, 'B', 100, "AAPL", kP10005);
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.builder.stats().length_mismatches, 1u);
    EXPECT_EQ(r.builder.stats().adds, 1u);                    // recovered
}

TEST(BookBuilder, APartialMessageAtTheTailIsLeftUnconsumed) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    const std::size_t good = w.size();
    w.truncated_tail(36, 10);                                 // promises 36, gives 10
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.consumed, good);              // stopped before the partial one
    EXPECT_LT(r.consumed, w.size());
    EXPECT_EQ(r.builder.stats().adds, 1u);
}

TEST(BookBuilder, SubPennyDisplayPriceIsRejectedRatherThanRounded) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", 1000550);   // $100.055
    Feed r;
    r.feed(w);

    // Rounding would put two distinct prices on one level. Reg NMS Rule 612
    // forbids sub-penny display quotes above $1, so this should not occur in
    // real data -- the counter is how we would find out.
    EXPECT_EQ(r.builder.stats().display_price_not_a_tick, 1u);
    EXPECT_EQ(r.builder.stats().adds, 0u);
    EXPECT_EQ(r.builder.book(kAAPL), nullptr);                // no book created
}

TEST(BookBuilder, SubPennyExecutionPriceIsCountedButStillApplied) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    w.executed_with_price(kAAPL, 2, 7001, 100, 900001, 'Y', 1000250);   // $100.025
    Feed r;
    r.feed(w);

    // Midpoint and retail-improvement executions are legitimately sub-penny,
    // so this is expected rather than an error.
    EXPECT_EQ(r.builder.stats().exec_price_not_a_tick, 1u);
    EXPECT_EQ(r.builder.stats().executions, 1u);
    EXPECT_EQ(r.builder.book(kAAPL)->best_bid(), OrderBook::kNoBid);
}

TEST(BookBuilder, APriceOutsideTheSymbolsWindowIsRejected) {
    BuilderConfig cfg;
    cfg.min_tick_count = 64;                  // a deliberately narrow window
    cfg.window_fraction = 0.0001;             // so the derived count hits the floor
    Feed r(cfg);

    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);   // centres the window
    w.add_order(kAAPL, 2, 7002, 'B', 100, "AAPL", 2000000);   // $200, far outside
    r.feed(w);

    EXPECT_EQ(r.builder.stats().adds, 1u);
    EXPECT_EQ(r.builder.stats().price_out_of_window, 1u);
}

TEST(BookBuilder, MessagesForAnOrderWeNeverSawAreCounted) {
    Writer w;
    w.executed(kAAPL, 1, 7001, 10, 900001);   // no add came first
    w.cancel(kAAPL, 2, 7001, 10);
    w.del(kAAPL, 3, 7001);
    w.replace(kAAPL, 4, 7001, 7002, 10, kP10005);
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.builder.stats().unknown_order_ids, 4u);
    EXPECT_EQ(r.builder.stats().messages_applied, 0u);
    EXPECT_TRUE(r.trades.empty());
}

TEST(BookBuilder, ABadSideIsRejected) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'Z', 100, "AAPL", kP10005);
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.builder.stats().bad_side, 1u);
    EXPECT_EQ(r.builder.stats().adds, 0u);
}

TEST(BookBuilder, AnExecutionLargerThanTheOrderIsClampedAndCounted) {
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 40, "AAPL", kP10005);
    w.executed(kAAPL, 2, 7001, 100, 900001);                  // more than exists
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.builder.stats().over_reductions, 1u);
    ASSERT_EQ(r.trades.size(), 1u);
    EXPECT_EQ(r.trades[0].qty, 40u);                          // the real figure
}

// ------------------------------------------------------------ multi-symbol

TEST(BookBuilder, SymbolsAreIndependent) {
    constexpr std::uint16_t kMSFT = 12;
    Writer w;
    w.directory(kAAPL, 1, "AAPL");
    w.directory(kMSFT, 1, "MSFT");
    w.add_order(kAAPL, 2, 7001, 'B', 100, "AAPL", kP10005);
    w.add_order(kMSFT, 3, 7002, 'S', 200, "MSFT", kP10010);
    w.del(kAAPL, 4, 7001);
    Feed r;
    r.feed(w);

    EXPECT_EQ(r.builder.symbol(kAAPL), "AAPL");
    EXPECT_EQ(r.builder.symbol(kMSFT), "MSFT");
    EXPECT_EQ(r.builder.book(kAAPL)->best_bid(), OrderBook::kNoBid);   // deleted
    EXPECT_EQ(r.builder.book(kMSFT)->best_ask(), 10010);               // untouched
    EXPECT_EQ(r.builder.stats().messages_applied, 5u);
}

TEST(BookBuilder, AFullBookIsBuiltFromAStreamOfMixedMessages) {
    Writer w;
    w.directory(kAAPL, 1, "AAPL");
    w.add_order(kAAPL, 2, 1, 'B', 100, "AAPL", kP10000);
    w.add_order(kAAPL, 3, 2, 'B', 200, "AAPL", kP10005);
    w.add_order(kAAPL, 4, 3, 'S', 150, "AAPL", kP10010);
    w.cancel(kAAPL, 5, 2, 50);                 // 10005 down to 150
    w.executed(kAAPL, 6, 3, 100, 1);           // 10010 down to 50
    Feed r;
    r.feed(w);

    const OrderBook* b = r.builder.book(kAAPL);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->best_bid(), 10005);
    EXPECT_EQ(b->best_ask(), 10010);
    EXPECT_EQ(b->qty_at(Side::Buy, 10000), 100u);
    EXPECT_EQ(b->qty_at(Side::Buy, 10005), 150u);
    EXPECT_EQ(b->qty_at(Side::Sell, 10010), 50u);

    const auto& s = r.builder.stats();
    EXPECT_EQ(s.messages_seen, 6u);
    EXPECT_EQ(s.messages_applied, 6u);
    EXPECT_EQ(s.length_mismatches, 0u);
    EXPECT_EQ(s.unknown_order_ids, 0u);
    EXPECT_EQ(s.adds_rejected, 0u);
}

// ------------------------------------------- per-symbol scale and window

TEST(BookBuilder, ASymbolAboveADollarGetsPennyTicks) {
    Feed r;
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", 1000500);   // $100.05
    r.feed(w);

    EXPECT_EQ(r.builder.price_scale(kAAPL), 100);             // one tick = one penny
    EXPECT_EQ(r.builder.book(kAAPL)->best_bid(), 10005);      // $100.05 in pennies
}

TEST(BookBuilder, ASymbolBelowADollarGetsRawItchTicks) {
    // Reg NMS Rule 612 forbids sub-penny quotes only AT OR ABOVE $1, so a
    // sub-dollar symbol legitimately quotes in 1/100 of a cent. A penny tick
    // cannot represent that; a raw-unit tick can.
    Feed r;
    Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", 1234);      // $0.1234
    r.feed(w);

    EXPECT_EQ(r.builder.price_scale(kAAPL), 1);               // one tick = 1/10000 dollar
    EXPECT_EQ(r.builder.stats().display_price_not_a_tick, 0u);  // no longer rejected
    EXPECT_EQ(r.builder.stats().adds, 1u);
    EXPECT_EQ(r.builder.book(kAAPL)->best_bid(), 1234);
}

TEST(BookBuilder, SubPennyPricesOnASubDollarSymbolAreAllRepresentable) {
    Feed r;
    Writer w;
    w.add_order(kAAPL, 1, 1, 'B', 100, "AAPL", 1234);   // $0.1234
    w.add_order(kAAPL, 2, 2, 'B', 100, "AAPL", 1235);   // $0.1235 -- one unit apart
    w.add_order(kAAPL, 3, 3, 'B', 100, "AAPL", 1200);   // $0.1200
    r.feed(w);

    EXPECT_EQ(r.builder.stats().adds, 3u);
    EXPECT_EQ(r.builder.stats().display_price_not_a_tick, 0u);
    // All three are distinct levels; a penny scale would have merged them.
    EXPECT_EQ(r.builder.book(kAAPL)->qty_at(Side::Buy, 1234), 100u);
    EXPECT_EQ(r.builder.book(kAAPL)->qty_at(Side::Buy, 1235), 100u);
    EXPECT_EQ(r.builder.book(kAAPL)->qty_at(Side::Buy, 1200), 100u);
    EXPECT_EQ(r.builder.book(kAAPL)->best_bid(), 1235);
}

TEST(BookBuilder, AnExpensiveSymbolGetsAProportionallyWiderWindow) {
    // The second failure a real day exposed: a fixed level count is either
    // wasteful for a cheap symbol or too narrow for an expensive one.
    Feed r;
    Writer w;
    w.add_order(1, 1, 1, 'B', 100, "CHEAP", 500000);      // $50
    w.add_order(2, 2, 2, 'B', 100, "DEAR", 5000000);      // $500
    r.feed(w);

    ASSERT_EQ(r.builder.price_scale(1), 100);             // both at penny scale
    ASSERT_EQ(r.builder.price_scale(2), 100);

    // $50 gets about +/-$20; $500 gets about +/-$164. So $70 is inside the
    // cheap symbol's window and $600 is inside the dear one's...
    EXPECT_NE(r.builder.book(1)->level_at(Side::Buy, 6000), nullptr);    // $60
    EXPECT_NE(r.builder.book(2)->level_at(Side::Buy, 55000), nullptr);   // $550
    // ...but the cheap symbol does NOT get the dear one's reach.
    EXPECT_EQ(r.builder.book(1)->level_at(Side::Buy, 55000), nullptr);   // $550
}

TEST(BookBuilder, AVeryExpensiveSymbolIsClampedAndSaysSo) {
    // +/-25% of $5000 would want 262,144 ticks; max_tick_count caps it at
    // 65,536, which is +/-$327. That is ample for a symbol that moves a
    // percent or two a day, but it is a real limit and it is counted.
    Feed r;
    Writer w;
    w.add_order(1, 1, 1, 'B', 100, "DEAR", 50000000);     // $5000
    r.feed(w);

    EXPECT_EQ(r.builder.stats().ticks_clamped, 1u);
    EXPECT_NE(r.builder.book(1)->level_at(Side::Buy, 520000), nullptr);   // $5200
    EXPECT_EQ(r.builder.book(1)->level_at(Side::Buy, 600000), nullptr);   // $6000
}

TEST(BookBuilder, EachSymbolKeepsItsOwnScale) {
    Feed r;
    Writer w;
    w.add_order(1, 1, 1, 'B', 100, "PENNY", 1234);        // $0.1234 -> scale 1
    w.add_order(2, 2, 2, 'B', 100, "NORMAL", 1000500);    // $100.05 -> scale 100
    r.feed(w);

    EXPECT_EQ(r.builder.price_scale(1), 1);
    EXPECT_EQ(r.builder.price_scale(2), 100);
    EXPECT_EQ(r.builder.book(1)->best_bid(), 1234);
    EXPECT_EQ(r.builder.book(2)->best_bid(), 10005);
    EXPECT_EQ(r.builder.stats().adds, 2u);
}

TEST(BookBuilder, AScaleIsZeroUntilTheSymbolHasABook) {
    Feed r;
    EXPECT_EQ(r.builder.price_scale(kAAPL), 0);
    EXPECT_EQ(r.builder.book(kAAPL), nullptr);
}

}  // namespace\n