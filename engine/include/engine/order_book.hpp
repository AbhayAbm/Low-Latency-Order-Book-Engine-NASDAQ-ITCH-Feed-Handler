#pragma once

#include <cstddef>
#include <limits>
#include <vector>

#include "engine/level_bitmap.hpp"
#include "engine/order.hpp"
#include "engine/order_index.hpp"

namespace engine {

// One execution. The price is always the RESTING order's price: whoever was on
// the book first set the terms, and the incoming order accepted them.
//   maker = the resting order that was already there (provided liquidity)
//   taker = the incoming order that crossed the spread (took liquidity)
struct Trade {
    Tick    price{};
    Qty     qty{};
    OrderId taker_id{};
    OrderId maker_id{};
};

// What happened to one submitted order.
// Always: filled + resting + cancelled == the quantity submitted.
struct MatchResult {
    bool accepted{};   // false = rejected outright, nothing happened
    Qty  filled{};     // traded immediately
    Qty  resting{};    // left on the book (limit orders only)
    Qty  cancelled{};  // dropped unfilled (market orders only)
};

// What reduce_order() took off, and what the order looked like.
//
// price and side are reported because the caller often cannot know them. An
// ITCH Order Executed message carries no price (the trade happened at
// whatever price the order was resting at) and an Order Replace carries no
// side ("firms should retain the side ... from the original Add Order
// message"), so both have to be read off the order before it is modified.
struct Reduction {
    bool found{};     // false = the id was not on the book, nothing happened
    Qty  removed{};   // shares actually taken off, clamped to what was there
    Tick price{};     // the price it was resting at
    Side side{};      // which side of the book it was on
    bool emptied{};   // true = the order hit zero and was removed
};

// A single-symbol limit order book.
//
// Single-threaded by design: no locks anywhere, so the same sequence of calls
// always produces the same result.
//
// Storage layout:
//   pool_    owns every Order. Sized once and never resized, so &pool_[i] is
//            stable for the life of the book -- which is what makes it safe
//            for the linked lists below to hold raw Order*.
//   index_   maps OrderId -> pool slot. Flat, open-addressed, never grows.
//   bids_ /  one PriceLevel per tick, indexed by (price - base_tick). O(1) jump
//   asks_    to any price, at the cost of memory for the whole range.
class OrderBook {
public:
    // Empty-book markers. Chosen so price comparisons need no special case:
    // nothing is ever >= kNoAsk, and nothing is ever <= kNoBid.
    static constexpr Tick kNoBid = std::numeric_limits<Tick>::min();
    static constexpr Tick kNoAsk = std::numeric_limits<Tick>::max();

    // Covers prices [base_tick, base_tick + tick_count).
    //
    // max_orders fixes the object pool's capacity up front. It is a hard
    // ceiling: once that many orders are resting at once, further adds are
    // rejected rather than the pool growing. Growth is forbidden because the
    // price levels hold Order* into the pool, and a reallocation would move
    // every order and dangle every link.
    OrderBook(Tick base_tick, std::size_t tick_count,
              std::size_t max_orders = 1u << 16);

    // Appends an order at the back of its price level (last in line at that
    // price). Does no matching -- that arrives in Step 3.
    // Returns false if the price is out of range, qty is 0, or id already exists.
    bool add_resting(OrderId id, Side side, Tick price, Qty qty);

    // Removes an order entirely. Returns false if the id is unknown.
    bool remove_order(OrderId id);

    // Takes qty shares off an order, removing it only if that empties it.
    //
    // The order keeps its place in the queue: reducing size never costs time
    // priority, which is why an exchange lets you shrink an order but makes
    // you cancel and replace to grow one.
    //
    // qty is clamped to what is actually there, and the result reports what
    // was taken, so a caller can detect a feed that asks for more than the
    // book holds instead of silently losing the discrepancy.
    Reduction reduce_order(OrderId id, Qty qty);

    // --- matching mode: the engine decides trades ---

    // Trades against the opposite side while the price is acceptable, then
    // rests whatever is left. Trades are appended to `trades`.
    MatchResult submit_limit(OrderId id, Side side, Tick price, Qty qty,
                             std::vector<Trade>& trades);

    // Trades at any price until filled or the book runs dry. Nothing rests:
    // a market order has no price to rest at, so the remainder is cancelled.
    MatchResult submit_market(OrderId id, Side side, Qty qty,
                              std::vector<Trade>& trades);

    // --- book state: the engine's output, alongside the trade stream ---
    Tick best_bid() const { return best_bid_; }
    Tick best_ask() const { return best_ask_; }

    // Total resting quantity at one price, or 0 if out of range / empty.
    Qty qty_at(Side side, Tick price) const;

    // Writes up to max_levels (price, total quantity) pairs for one side,
    // starting at the best price and walking inward: bids descend, asks
    // ascend. Returns how many were written, which is fewer than max_levels
    // when the book is thinner than that.
    //
    // This is what a consumer of a book actually wants -- order-book
    // imbalance and depth charts need the top levels, not just the best one.
    // It walks via the bitmap, so the cost does not depend on how far apart
    // the levels are.
    std::size_t depth(Side side, Tick* prices, Qty* qtys,
                      std::size_t max_levels) const;

    // Read-only view of a price level, or nullptr if out of range.
    // Walk head -> next to see arrival order.
    const PriceLevel* level_at(Side side, Tick price) const;

private:
    bool in_range(Tick price) const;
    std::size_t index_of(Tick price) const;

    // Unlinks o from its price level and fixes total_qty and the best price.
    // Does not touch orders_; the caller decides when the Order dies.
    void unlink(Order& o);

    // Trades `qty` against the opposite side while it is priced at or better
    // than `limit`. Returns the quantity left unfilled.
    Qty match(OrderId taker_id, Side side, Tick limit, Qty qty,
              std::vector<Trade>& trades);

    // Consumes one price level from the head down. Returns what is left over.
    Qty fill_level(OrderId taker_id, PriceLevel& level, Qty remaining,
                   std::vector<Trade>& trades);

    // Recompute a cached best price from the bitmap after its level emptied.
    // Two loads and two clz instructions, regardless of the window width.
    void recompute_best_bid();
    void recompute_best_ask();

    Tick base_tick_;
    std::vector<PriceLevel> bids_;
    std::vector<PriceLevel> asks_;

    // Object pool. pool_ is sized once in the constructor and never resized,
    // so &pool_[i] is stable for the lifetime of the book and the intrusive
    // lists can hold raw Order*. free_slots_ is a stack of reusable indices:
    // adding pops one, removing pushes it back. Both are O(1) and neither
    // allocates after construction.
    std::vector<Order> pool_;
    std::vector<std::uint32_t> free_slots_;

    // id -> slot. Flat and open-addressed: no node per entry, no pointer
    // chase on lookup, and no rehashing because it never grows.
    OrderIndex index_;

    // Which price levels are non-empty. Maintained on the empty/non-empty
    // transitions only, so an add or cancel that does not change a level's
    // occupancy touches neither bitmap.
    LevelBitmap bid_levels_;
    LevelBitmap ask_levels_;

    Tick best_bid_{kNoBid};
    Tick best_ask_{kNoAsk};
};

}  // namespace engine
