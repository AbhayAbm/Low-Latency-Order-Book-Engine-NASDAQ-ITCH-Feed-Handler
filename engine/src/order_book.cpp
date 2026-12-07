#include "engine/order_book.hpp"

#include <algorithm>
#include <stdexcept>

namespace engine {

OrderBook::OrderBook(Tick base_tick, std::size_t tick_count, std::size_t max_orders)
    : base_tick_(base_tick),
      bids_(tick_count),
      asks_(tick_count),
      pool_(max_orders),
      index_(max_orders),
      bid_levels_(tick_count),
      ask_levels_(tick_count) {
    if (!LevelBitmap::fits(tick_count)) {
        // Past 262,144 levels the single level-2 word cannot address every
        // level-1 word. The & 63 in set() keeps the shift defined, so this
        // would not crash or trip a sanitizer -- level-1 word 64 would simply
        // share a summary bit with word 0, and emptying one could make tens of
        // thousands of levels invisible. Silently wrong is worse than loud.
        throw std::invalid_argument("tick_count exceeds LevelBitmap capacity");
    }
    // Hand out slots from the back, so the first orders use slot 0, 1, 2...
    // and stay near each other in memory.
    free_slots_.reserve(max_orders);
    for (std::size_t i = max_orders; i > 0; --i) {
        free_slots_.push_back(static_cast<std::uint32_t>(i - 1));
    }
}

bool OrderBook::in_range(Tick price) const {
    return price >= base_tick_ &&
           price < base_tick_ + static_cast<Tick>(bids_.size());
}

std::size_t OrderBook::index_of(Tick price) const {
    // in_range() must have been checked first. The subtraction is done in
    // signed arithmetic precisely so an out-of-range price yields a negative
    // number rather than wrapping to a huge unsigned one.
    return static_cast<std::size_t>(price - base_tick_);
}

bool OrderBook::add_resting(OrderId id, Side side, Tick price, Qty qty) {
    if (qty == 0 || !in_range(price)) {
        return false;
    }

    if (index_.contains(id)) {
        return false;
    }

    // The pool is a hard ceiling, not a soft one: growing it would move every
    // Order and dangle every prev/next link in the book.
    if (free_slots_.empty()) {
        return false;
    }

    const std::uint32_t slot = free_slots_.back();
    free_slots_.pop_back();
    index_.insert(id, slot);

    Order& o = pool_[slot];
    // The aggregate assignment also clears prev/next via the struct's {}
    // defaults. That matters here: this slot may have held a previous order,
    // and its stale links must not survive into the new one.
    o = Order{.id = id, .price = price, .qty = qty, .side = side};

    PriceLevel& level = (side == Side::Buy ? bids_ : asks_)[index_of(price)];

    // Append at the tail: newest order is last in line at this price.
    if (level.tail == nullptr) {
        // This level was empty, so it now appears in the bitmap.
        (side == Side::Buy ? bid_levels_ : ask_levels_).set(index_of(price));
        level.head = &o;
    } else {
        level.tail->next = &o;
        o.prev = level.tail;
    }
    level.tail = &o;
    level.total_qty = static_cast<Qty>(level.total_qty + qty);

    if (side == Side::Buy) {
        if (best_bid_ == kNoBid || price > best_bid_) {
            best_bid_ = price;
        }
    } else {
        if (best_ask_ == kNoAsk || price < best_ask_) {
            best_ask_ = price;
        }
    }

    return true;
}

void OrderBook::unlink(Order& o) {
    PriceLevel& level = (o.side == Side::Buy ? bids_ : asks_)[index_of(o.price)];

    // These two lines cover all four cases -- head, tail, middle, only element.
    // Read as: "patch my predecessor's forward link, unless I had no
    // predecessor, in which case I was the head."
    if (o.prev != nullptr) {
        o.prev->next = o.next;
    } else {
        level.head = o.next;
    }
    if (o.next != nullptr) {
        o.next->prev = o.prev;
    } else {
        level.tail = o.prev;
    }

    level.total_qty = static_cast<Qty>(level.total_qty - o.qty);

    // Only a now-empty level can change the best price, and only if it *was*
    // the best price.
    if (level.empty()) {
        (o.side == Side::Buy ? bid_levels_ : ask_levels_).clear(index_of(o.price));
        if (o.side == Side::Buy && o.price == best_bid_) {
            recompute_best_bid();
        } else if (o.side == Side::Sell && o.price == best_ask_) {
            recompute_best_ask();
        }
    }
}

bool OrderBook::remove_order(OrderId id) {
    // Removing is reducing by more than can possibly be there, so the two
    // share one implementation rather than two copies of the unlink dance.
    return reduce_order(id, std::numeric_limits<Qty>::max()).found;
}

Reduction OrderBook::reduce_order(OrderId id, Qty qty) {
    const std::uint32_t slot = index_.find(id);
    if (slot == OrderIndex::kEmpty) {
        return Reduction{};   // found stays false
    }

    Order& o = pool_[slot];
    // A resting order always holds at least one share -- add_resting rejects
    // zero and anything reaching zero here is removed -- so o.qty >= 1.
    const Qty take = std::min(qty, o.qty);

    const Reduction result{.found   = true,
                           .removed = take,
                           .price   = o.price,
                           .side    = o.side,
                           .emptied = (take == o.qty)};

    if (result.emptied) {
        unlink(o);                     // also fixes the level total and the bitmap
        index_.erase(id);
        free_slots_.push_back(slot);   // the slot is reusable immediately
    } else {
        // Quantity only. prev/next are untouched, so the order holds its
        // place in the queue.
        o.qty = static_cast<Qty>(o.qty - take);
        PriceLevel& level = (o.side == Side::Buy ? bids_ : asks_)[index_of(o.price)];
        level.total_qty = static_cast<Qty>(level.total_qty - take);
    }

    return result;
}

// ---------------------------------------------------------------- matching

Qty OrderBook::fill_level(OrderId taker_id, PriceLevel& level, Qty remaining,
                          std::vector<Trade>& trades) {
    Order* o = level.head;

    // head first: oldest order at this price has time priority.
    while (o != nullptr && remaining > 0) {
        // Save next BEFORE the order can be destroyed -- reading o->next after
        // the erase below would be a use-after-free.
        Order* const next = o->next;

        const Qty fill = std::min(remaining, o->qty);

        // The trade happens at the resting order's price, not the taker's.
        trades.push_back(Trade{.price = o->price,
                               .qty = fill,
                               .taker_id = taker_id,
                               .maker_id = o->id});
        remaining = static_cast<Qty>(remaining - fill);

        if (fill == o->qty) {
            // Fully filled: out of the list, out of the index, slot returned
            // to the pool. unlink() already subtracts its qty from the level.
            const OrderId dead = o->id;
            const auto dead_slot = static_cast<std::uint32_t>(o - pool_.data());
            unlink(*o);
            index_.erase(dead);
            free_slots_.push_back(dead_slot);
        } else {
            // Partially filled: keeps its place in the queue, so only the
            // quantities change.
            o->qty = static_cast<Qty>(o->qty - fill);
            level.total_qty = static_cast<Qty>(level.total_qty - fill);
        }

        o = next;
    }

    return remaining;
}

Qty OrderBook::match(OrderId taker_id, Side side, Tick limit, Qty qty,
                     std::vector<Trade>& trades) {
    Qty remaining = qty;

    if (side == Side::Buy) {
        // Buy: take the cheapest asks first, while they are at or below limit.
        // When a level empties, unlink() recomputes and best_ask_ moves up, so the
        // condition re-reads a fresh value each turn.
        while (remaining > 0 && best_ask_ != kNoAsk && best_ask_ <= limit) {
            remaining = fill_level(taker_id, asks_[index_of(best_ask_)], remaining, trades);
        }
    } else {
        // Sell: take the highest bids first, while they are at or above limit.
        while (remaining > 0 && best_bid_ != kNoBid && best_bid_ >= limit) {
            remaining = fill_level(taker_id, bids_[index_of(best_bid_)], remaining, trades);
        }
    }

    return remaining;
}

MatchResult OrderBook::submit_limit(OrderId id, Side side, Tick price, Qty qty,
                                    std::vector<Trade>& trades) {
    MatchResult result;
    if (qty == 0 || !in_range(price) || index_.contains(id)) {
        return result;  // accepted stays false
    }
    result.accepted = true;

    const Qty remaining = match(id, side, price, qty, trades);
    result.filled = static_cast<Qty>(qty - remaining);

    if (remaining > 0) {
        // Everything that could cross has crossed, so this cannot cross now.
        add_resting(id, side, price, remaining);
        result.resting = remaining;
    }

    return result;
}

MatchResult OrderBook::submit_market(OrderId id, Side side, Qty qty,
                                     std::vector<Trade>& trades) {
    MatchResult result;
    if (qty == 0 || index_.contains(id)) {
        return result;
    }
    result.accepted = true;

    // No price constraint: kNoAsk / kNoBid are the extremes, so every level on
    // the opposite side qualifies.
    const Tick limit = (side == Side::Buy) ? kNoAsk : kNoBid;

    const Qty remaining = match(id, side, limit, qty, trades);
    result.filled = static_cast<Qty>(qty - remaining);
    result.cancelled = remaining;  // nothing rests

    return result;
}

std::size_t OrderBook::depth(Side side, Tick* prices, Qty* qtys,
                             std::size_t max_levels) const {
    if (prices == nullptr || qtys == nullptr) return 0;

    const bool buy = (side == Side::Buy);
    const LevelBitmap& bm = buy ? bid_levels_ : ask_levels_;
    const std::vector<PriceLevel>& levels = buy ? bids_ : asks_;

    // Bids are best at the top of the window and asks at the bottom, so the
    // two sides start from opposite ends and walk in opposite directions.
    std::size_t at = buy ? bm.highest() : bm.lowest();
    std::size_t n = 0;
    while (n < max_levels && at != LevelBitmap::npos) {
        prices[n] = base_tick_ + static_cast<Tick>(at);
        qtys[n] = levels[at].total_qty;
        ++n;
        at = buy ? bm.highest_below(at) : bm.lowest_above(at);
    }
    return n;
}

void OrderBook::recompute_best_bid() {
    const std::size_t i = bid_levels_.highest();
    best_bid_ = (i == LevelBitmap::npos) ? kNoBid
                                         : base_tick_ + static_cast<Tick>(i);
}

void OrderBook::recompute_best_ask() {
    const std::size_t i = ask_levels_.lowest();
    best_ask_ = (i == LevelBitmap::npos) ? kNoAsk
                                         : base_tick_ + static_cast<Tick>(i);
}

const PriceLevel* OrderBook::level_at(Side side, Tick price) const {
    if (!in_range(price)) {
        return nullptr;
    }
    return &(side == Side::Buy ? bids_ : asks_)[index_of(price)];
}

Qty OrderBook::qty_at(Side side, Tick price) const {
    const PriceLevel* level = level_at(side, price);
    return level == nullptr ? 0U : level->total_qty;
}

}  // namespace engine
