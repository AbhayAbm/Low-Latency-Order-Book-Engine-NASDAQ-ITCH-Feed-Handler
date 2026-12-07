#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "engine/order_book.hpp"
#include "feed/itch.hpp"

namespace feed {

// The tick size and the price window are derived per symbol from the first
// price seen for it, rather than fixed for every symbol. Replaying a real
// NASDAQ day showed why a single global setting cannot work:
//
//   * 0.63% of display prices were not whole pennies, and every single one was
//     under $1 (the most expensive was $0.9999). Reg NMS Rule 612 forbids
//     sub-penny quotes only AT OR ABOVE $1, so sub-dollar symbols legitimately
//     quote in 1/100 of a cent and a penny tick cannot represent them.
//
//   * 7,741 adds fell outside a 4,096-penny ($40.96) window. A $500 symbol can
//     move further than $40 in a day; a $5 symbol never needs that much room.
//
// Both are the same mistake, so both get the same fix: a cheap symbol gets
// fine ticks over a narrow range, an expensive one coarse ticks over a wide
// range, and the array stays a sensible size either way.
struct BuilderConfig {
    // How much of its opening price a symbol's window should span, each way.
    // 1.0 means the array covers roughly zero to twice the opening price.
    //
    // Measured against a real NASDAQ day (1.39M adds across 64 symbols), by
    // how many adds fell outside the window:
    //
    //      +/-25%   7,907        +/-100%    496     <-- the knee
    //      +/-50%   2,155        +/-200%    304
    //                            +/-400%    201
    //
    // Past 100% the gain is small and symbols start hitting max_tick_count.
    // The remaining 496 are extreme movers; a production handler would
    // re-centre a symbol's window rather than reject, which this does not do.
    //
    // Width is not free: at this setting a $100 symbol needs 32,768 levels,
    // about 1.6 MB of level arrays. That is fine for a watched subset and
    // impossible for all ~8,700 symbols at once, which is what max_symbols is
    // for.
    double window_fraction = 1.0;

    // Bounds on the derived level count, so neither a penny stock wastes an
    // array nor one odd symbol takes the heap.
    std::size_t min_tick_count = 256;
    std::size_t max_tick_count = 65536;

    // Live orders per symbol. The engine never grows this, so a symbol busier
    // than its budget starts rejecting -- counted, never silent.
    std::size_t max_orders = 4096;

    // How many symbols get books at all. Zero means no limit.
    //
    // This is not an arbitrary cap. A real NASDAQ day names thousands of
    // symbols, and a book costs roughly tick_count * 24 * 2 bytes of level
    // arrays plus the pool and index -- about half a megabyte at the defaults.
    // Several thousand of those is gigabytes, most of it for symbols that
    // never trade. A real feed handler subscribes to a subset; this is that
    // subset, taken as the first N symbols seen. Symbols past the limit are
    // counted in symbols_not_watched and otherwise ignored.
    std::size_t max_symbols = 0;
};

// Every reason a message did not land, plus what did. These counters are the
// point: they turn assumptions about the feed into measurements.
struct BuilderStats {
    std::uint64_t messages_seen{};
    std::uint64_t messages_applied{};
    std::uint64_t messages_unknown_type{};   // a type we deliberately skip

    std::uint64_t adds{};
    std::uint64_t executions{};
    std::uint64_t cancels{};
    std::uint64_t deletes{};
    std::uint64_t replaces{};
    std::uint64_t directories{};

    std::uint64_t trades_emitted{};
    std::uint64_t trades_non_printable{};    // applied to the book, not reported

    // --- problems ---
    std::uint64_t length_mismatches{};       // prefix disagreed with the spec length
    std::uint64_t bad_side{};                // neither 'B' nor 'S'
    std::uint64_t display_price_not_a_tick{}; // A/F/U price not a whole tick
    std::uint64_t exec_price_not_a_tick{};   // C price not a whole tick (expected)
    std::uint64_t ticks_clamped{};           // the derived window hit a bound
    std::uint64_t price_out_of_window{};     // outside the symbol's price array
    std::uint64_t zero_shares{};             // an add for no shares at all
    std::uint64_t unknown_order_ids{};       // E/C/X/D/U for an id we never added
    std::uint64_t adds_rejected{};           // duplicate order reference, or the
                                             // symbol's pool is full -- the engine
                                             // does not distinguish the two
    std::uint64_t over_reductions{};         // asked for more shares than existed
    std::uint64_t symbols_not_watched{};     // adds for symbols past max_symbols
};

// Applies ITCH reports to one order book per symbol. No matching: NASDAQ
// already decided, so this only replays what it was told.
class BookBuilder {
public:
    explicit BookBuilder(const BuilderConfig& cfg = {});

    // Applies one message, body included, with its length as the stream gave
    // it. Returns false if the message was rejected or skipped; the reason is
    // always recorded in stats().
    bool apply(const unsigned char* msg, std::size_t len,
               std::vector<engine::Trade>& trades);

    // Walks a stream of 2-byte-big-endian-length-prefixed messages, the
    // layout of a NASDAQ ITCH day file. Returns the number of bytes consumed,
    // which is short of n if the tail is a partial message.
    std::size_t run(const unsigned char* data, std::size_t n,
                    std::vector<engine::Trade>& trades);

    // Null until the symbol's first Add Order has been seen.
    const engine::OrderBook* book(std::uint16_t stock_locate) const;

    // ITCH price units per tick for this symbol, or 0 if it has no book yet.
    // A caller converting a tick back to dollars needs it.
    engine::Tick price_scale(std::uint16_t stock_locate) const;

    // Empty until a Stock Directory message named this locate code. Trailing
    // spaces are stripped.
    std::string symbol(std::uint16_t stock_locate) const;

    const BuilderStats& stats() const { return stats_; }

private:
    // A symbol's book and the tick size chosen for it. scale is zero until
    // the symbol's first add decides it.
    struct Symbol {
        std::unique_ptr<engine::OrderBook> book;
        engine::Tick scale{0};
    };

    // ITCH units per tick for a price. A penny (100 units) is the legal
    // quoting increment at or above $1; below that, symbols quote in 1/100 of
    // a cent and need the finer tick. Depends only on which side of $1 the
    // price falls, so it can be answered before committing to a book.
    static engine::Tick scale_for_price(std::uint32_t itch_price) {
        return itch_price >= 10000 ? 100 : 1;        // 10000 units = $1.0000
    }

    // Creates the symbol's book on its first add, deriving the tick size and
    // the window from that price. Returns null when max_symbols is reached.
    Symbol* ensure_symbol(std::uint16_t locate, std::uint32_t first_price);

    // The symbol as it stands, or null if it has no book yet.
    Symbol* existing_symbol(std::uint16_t locate);

    // ITCH price -> engine tick, at that symbol's scale. ok is false when the
    // price is not a whole number of ticks, which would otherwise silently
    // collapse two distinct prices onto one level.
    static engine::Tick to_tick(std::uint32_t itch_price, engine::Tick scale,
                                bool& ok);

    bool on_add(const unsigned char* m, const Header& h);
    bool on_executed(const unsigned char* m, const Header& h,
                     std::vector<engine::Trade>& trades);
    bool on_executed_with_price(const unsigned char* m, const Header& h,
                                std::vector<engine::Trade>& trades);
    bool on_cancel(const unsigned char* m, const Header& h);
    bool on_delete(const unsigned char* m, const Header& h);
    bool on_replace(const unsigned char* m, const Header& h);
    bool on_directory(const unsigned char* m, const Header& h);

    BuilderConfig cfg_;
    std::size_t books_created_{0};
    // Indexed by stock locate code, grown on demand. The book is held by
    // unique_ptr so it never moves: its price levels hold raw Order* into its
    // own pool.
    std::vector<Symbol> symbols_;
    std::vector<std::string> names_;   // locate -> symbol, from 'R' messages
    BuilderStats stats_;
};

}  // namespace feed
