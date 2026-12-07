#include "feed/book_builder.hpp"

#include <algorithm>
#include <limits>

namespace feed {

using engine::OrderBook;
using engine::Reduction;
using engine::Side;
using engine::Tick;
using engine::Trade;

BookBuilder::BookBuilder(const BuilderConfig& cfg) : cfg_(cfg) {}

// ------------------------------------------------------------- book access

BookBuilder::Symbol* BookBuilder::existing_symbol(std::uint16_t locate) {
    if (locate >= symbols_.size()) return nullptr;
    return symbols_[locate].book ? &symbols_[locate] : nullptr;
}

namespace {

// Smallest power of two at or above n, which keeps the level arrays a tidy
// size and the bitmap's word boundaries aligned with them.
std::size_t round_up_pow2(std::size_t n) {
    std::size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

}  // namespace

BookBuilder::Symbol* BookBuilder::ensure_symbol(std::uint16_t locate,
                                                std::uint32_t first_price) {
    if (locate >= symbols_.size()) {
        symbols_.resize(static_cast<std::size_t>(locate) + 1);
    }
    Symbol& sym = symbols_[locate];
    if (sym.book) return &sym;

    if (cfg_.max_symbols != 0 && books_created_ >= cfg_.max_symbols) {
        return nullptr;              // not subscribed
    }

    const Tick price = static_cast<Tick>(first_price);

    sym.scale = scale_for_price(first_price);

    // Cover roughly the opening price plus or minus window_fraction. An
    // expensive symbol genuinely needs more levels than a cheap one; giving
    // every symbol the same count either wastes memory or rejects prices.
    const double span = 2.0 * cfg_.window_fraction * static_cast<double>(price) /
                        static_cast<double>(sym.scale);
    std::size_t ticks = round_up_pow2(static_cast<std::size_t>(span) + 1);
    if (ticks < cfg_.min_tick_count) { ticks = cfg_.min_tick_count; ++stats_.ticks_clamped; }
    if (ticks > cfg_.max_tick_count) { ticks = cfg_.max_tick_count; ++stats_.ticks_clamped; }

    const Tick centre = price / sym.scale;
    const Tick base = centre - static_cast<Tick>(ticks / 2);

    sym.book = std::make_unique<OrderBook>(base, ticks, cfg_.max_orders);
    ++books_created_;
    return &sym;
}

const engine::OrderBook* BookBuilder::book(std::uint16_t locate) const {
    if (locate >= symbols_.size()) return nullptr;
    return symbols_[locate].book.get();
}

engine::Tick BookBuilder::price_scale(std::uint16_t locate) const {
    return locate < symbols_.size() ? symbols_[locate].scale : 0;
}

std::string BookBuilder::symbol(std::uint16_t locate) const {
    return locate < names_.size() ? names_[locate] : std::string{};
}

// ------------------------------------------------------------------ prices

Tick BookBuilder::to_tick(std::uint32_t itch_price, Tick scale, bool& ok) {
    const Tick p = static_cast<Tick>(itch_price);
    ok = (scale != 0) && (p % scale) == 0;
    return scale != 0 ? p / scale : 0;
}

// ---------------------------------------------------------------- handlers

bool BookBuilder::on_add(const unsigned char* m, const Header& h) {
    const AddOrder a = decode_add_order(m);

    Side side;
    if (a.side == 'B') {
        side = Side::Buy;
    } else if (a.side == 'S') {
        side = Side::Sell;
    } else {
        ++stats_.bad_side;
        return false;
    }

    if (a.shares == 0) {
        ++stats_.zero_shares;
        return false;
    }

    // The scale turns only on which side of $1 the price falls, so it can be
    // settled before any book is created -- which keeps a symbol whose very
    // first message is malformed from being given one.
    Symbol* known = existing_symbol(h.stock_locate);
    const Tick scale = known ? known->scale : scale_for_price(a.price);

    bool exact = false;
    const Tick tick = to_tick(a.price, scale, exact);
    if (!exact) {
        // Rejecting rather than rounding keeps two distinct prices from
        // collapsing onto one level. With a per-symbol scale this should be
        // rare: it means a symbol quoted finer than its opening price implied.
        ++stats_.display_price_not_a_tick;
        return false;
    }

    Symbol* sym = known ? known : ensure_symbol(h.stock_locate, a.price);
    if (sym == nullptr) {
        ++stats_.symbols_not_watched;
        return false;
    }
    OrderBook* b = sym->book.get();
    // level_at returns null exactly when the price is outside the window, so
    // that reason is separable. Whether a surviving failure is a duplicate
    // order reference or an exhausted pool, the engine does not say and
    // neither do we.
    if (b->level_at(side, tick) == nullptr) {
        ++stats_.price_out_of_window;
        return false;
    }
    if (!b->add_resting(a.order_ref, side, tick, a.shares)) {
        ++stats_.adds_rejected;
        return false;
    }

    ++stats_.adds;
    return true;
}

bool BookBuilder::on_executed(const unsigned char* m, const Header& h,
                              std::vector<Trade>& trades) {
    const OrderExecuted e = decode_order_executed(m);
    Symbol* sym = existing_symbol(h.stock_locate);
    OrderBook* b = sym ? sym->book.get() : nullptr;
    if (b == nullptr) {
        ++stats_.unknown_order_ids;
        return false;
    }

    const Reduction r = b->reduce_order(e.order_ref, e.shares);
    if (!r.found) {
        ++stats_.unknown_order_ids;
        return false;
    }
    if (r.removed != e.shares) ++stats_.over_reductions;

    // No price in this message: the trade happened at whatever price the
    // order was resting at, which is what reduce_order hands back.
    trades.push_back(Trade{.price    = r.price,
                           .qty      = r.removed,
                           .taker_id = 0,          // ITCH never names the taker
                           .maker_id = e.order_ref});
    ++stats_.trades_emitted;
    ++stats_.executions;
    return true;
}

bool BookBuilder::on_executed_with_price(const unsigned char* m, const Header& h,
                                         std::vector<Trade>& trades) {
    const OrderExecutedWithPrice c = decode_order_executed_with_price(m);
    Symbol* sym = existing_symbol(h.stock_locate);
    OrderBook* b = sym ? sym->book.get() : nullptr;
    if (b == nullptr) {
        ++stats_.unknown_order_ids;
        return false;
    }

    const Reduction r = b->reduce_order(c.order_ref, c.shares);
    if (!r.found) {
        ++stats_.unknown_order_ids;
        return false;
    }
    if (r.removed != c.shares) ++stats_.over_reductions;
    ++stats_.executions;

    // The book change is identical to an Order Executed. Only the reported
    // price differs -- and unlike a display price, this one is allowed to be
    // sub-penny, so it is counted rather than rejected.
    bool exact = false;
    const Tick exec_tick = to_tick(c.price, sym->scale, exact);
    if (!exact) ++stats_.exec_price_not_a_tick;

    // "Nasdaq recommends that firms ignore messages marked as non-printable
    //  to prevent double counting" -- the shares appear again in a later bulk
    //  print. The book change above still applies; only the report is skipped.
    if (c.printable != 'Y') {
        ++stats_.trades_non_printable;
        return true;
    }

    trades.push_back(Trade{.price    = exec_tick,
                           .qty      = r.removed,
                           .taker_id = 0,
                           .maker_id = c.order_ref});
    ++stats_.trades_emitted;
    return true;
}

bool BookBuilder::on_cancel(const unsigned char* m, const Header& h) {
    const OrderCancel x = decode_order_cancel(m);
    Symbol* sym = existing_symbol(h.stock_locate);
    OrderBook* b = sym ? sym->book.get() : nullptr;
    if (b == nullptr) {
        ++stats_.unknown_order_ids;
        return false;
    }

    // Shares to DEDUCT, not a new total, and cumulative across messages.
    const Reduction r = b->reduce_order(x.order_ref, x.shares);
    if (!r.found) {
        ++stats_.unknown_order_ids;
        return false;
    }
    if (r.removed != x.shares) ++stats_.over_reductions;

    ++stats_.cancels;
    return true;   // no trade: a cancellation is not an execution
}

bool BookBuilder::on_delete(const unsigned char* m, const Header& h) {
    const OrderDelete d = decode_order_delete(m);
    Symbol* sym = existing_symbol(h.stock_locate);
    OrderBook* b = sym ? sym->book.get() : nullptr;
    if (b == nullptr || !b->remove_order(d.order_ref)) {
        ++stats_.unknown_order_ids;
        return false;
    }
    ++stats_.deletes;
    return true;
}

bool BookBuilder::on_replace(const unsigned char* m, const Header& h) {
    const OrderReplace u = decode_order_replace(m);
    Symbol* sym = existing_symbol(h.stock_locate);
    OrderBook* b = sym ? sym->book.get() : nullptr;
    if (b == nullptr) {
        ++stats_.unknown_order_ids;
        return false;
    }

    bool exact = false;
    const Tick tick = to_tick(u.price, sym->scale, exact);
    if (!exact) {
        ++stats_.display_price_not_a_tick;
        return false;
    }

    // The side is not in this message: "firms should retain the side, stock
    // symbol and MPID from the original Add Order message". So the dying
    // order has to be read before it goes.
    const Reduction r = b->reduce_order(u.old_order_ref,
                                        std::numeric_limits<engine::Qty>::max());
    if (!r.found) {
        ++stats_.unknown_order_ids;
        return false;
    }

    // The replacement is a new order with a new id, so add_resting appends it
    // at the tail: a replace costs time priority, which is exactly why ITCH
    // has a separate message for it.
    if (b->level_at(r.side, tick) == nullptr) {
        // The original is already gone and the replacement cannot be placed,
        // so this symbol's book is now missing an order. Nothing can undo it;
        // the counter is the only honest response.
        ++stats_.price_out_of_window;
        return false;
    }
    if (!b->add_resting(u.new_order_ref, r.side, tick, u.shares)) {
        ++stats_.adds_rejected;
        return false;
    }

    ++stats_.replaces;
    return true;
}

bool BookBuilder::on_directory(const unsigned char* m, const Header& h) {
    const StockDirectory r = decode_stock_directory(m);
    if (h.stock_locate >= names_.size()) {
        names_.resize(static_cast<std::size_t>(h.stock_locate) + 1);
    }
    // "All alpha fields are ASCII fields which are left justified and padded
    //  on the right with spaces." Strip the padding once, here.
    std::string s(reinterpret_cast<const char*>(r.stock), 8);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    names_[h.stock_locate] = std::move(s);
    ++stats_.directories;
    return true;
}

// ------------------------------------------------------------------ dispatch

bool BookBuilder::apply(const unsigned char* msg, std::size_t len,
                        std::vector<Trade>& trades) {
    ++stats_.messages_seen;
    if (len < kBodyOffset) {
        ++stats_.length_mismatches;
        return false;
    }

    const Header h = decode_header(msg);
    const std::size_t want = expected_length(h.type);
    if (want == 0) {
        ++stats_.messages_unknown_type;
        return false;     // a type we skip; the prefix told us how far to jump
    }
    if (want != len) {
        // The stream's own length prefix disagrees with the spec layout, so
        // one of them is wrong and every offset below is suspect. Refuse
        // rather than decode garbage.
        ++stats_.length_mismatches;
        return false;
    }

    bool ok = false;
    switch (h.type) {
        case 'A':
        case 'F': ok = on_add(msg, h); break;              // F is A plus a field we ignore
        case 'E': ok = on_executed(msg, h, trades); break;
        case 'C': ok = on_executed_with_price(msg, h, trades); break;
        case 'X': ok = on_cancel(msg, h); break;
        case 'D': ok = on_delete(msg, h); break;
        case 'U': ok = on_replace(msg, h); break;
        case 'R': ok = on_directory(msg, h); break;
        default:  ++stats_.messages_unknown_type; return false;
    }

    if (ok) ++stats_.messages_applied;
    return ok;
}

std::size_t BookBuilder::run(const unsigned char* data, std::size_t n,
                             std::vector<Trade>& trades) {
    std::size_t at = 0;
    while (at + 2 <= n) {
        const std::size_t len = be16(data + at);
        if (at + 2 + len > n) break;      // a partial message at the tail
        apply(data + at + 2, len, trades);
        at += 2 + len;
    }
    return at;
}

}  // namespace feed
