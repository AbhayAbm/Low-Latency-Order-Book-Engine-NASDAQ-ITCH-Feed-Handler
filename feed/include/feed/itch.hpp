#pragma once

#include <cstddef>
#include <cstdint>

// Decoder for NASDAQ TotalView-ITCH 5.0 messages.
//
// Every offset and length here comes from the 5.0 specification, section 1.
// The properties the decoder relies on, quoted:
//
//   "All integer fields are big endian (network byte order) binary encoded
//    numbers. Unless otherwise noted, they are unsigned."
//   "A field flagged as Price(4) has an implied 4 decimal places. The maximum
//    value of price(4) in TotalView ITCH is 200,000.0000"
//   "Timestamps are represented as nanoseconds since midnight"
//
// Zero-copy: every decode reads straight out of the caller's buffer and
// returns a small struct of fields. Nothing is allocated and nothing is
// copied beyond the fields themselves.
//
// Integers are assembled byte by byte rather than cast from the buffer.
// ITCH messages are not aligned, so reinterpret_cast to a uint32_t* would be
// undefined behaviour; the byte-wise version is well defined and compilers
// fold it into a single byte-reverse instruction.
namespace feed {

// The messages that affect the book, plus Stock Directory, which is the only
// place the locate code -> symbol mapping appears. Everything else in the feed
// is skipped by its length prefix.
enum class MsgType : char {
    StockDirectory         = 'R',
    AddOrder               = 'A',
    AddOrderMpid           = 'F',
    OrderExecuted          = 'E',
    OrderExecutedWithPrice = 'C',
    OrderCancel            = 'X',
    OrderDelete            = 'D',
    OrderReplace           = 'U',
};

// ---------------------------------------------------------- integer reads

inline std::uint16_t be16(const unsigned char* p) {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) << 8 | p[1]);
}

inline std::uint32_t be32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) << 24 |
           static_cast<std::uint32_t>(p[1]) << 16 |
           static_cast<std::uint32_t>(p[2]) << 8  |
           static_cast<std::uint32_t>(p[3]);
}

// Timestamps are six bytes, not eight, so there is no 48-bit integer type to
// read into. The value is returned widened to 64 bits.
inline std::uint64_t be48(const unsigned char* p) {
    return static_cast<std::uint64_t>(p[0]) << 40 |
           static_cast<std::uint64_t>(p[1]) << 32 |
           static_cast<std::uint64_t>(p[2]) << 24 |
           static_cast<std::uint64_t>(p[3]) << 16 |
           static_cast<std::uint64_t>(p[4]) << 8  |
           static_cast<std::uint64_t>(p[5]);
}

inline std::uint64_t be64(const unsigned char* p) {
    return static_cast<std::uint64_t>(be32(p)) << 32 | be32(p + 4);
}

// ------------------------------------------------------------------ header
// Common to every message: type 0, stock locate 1, tracking number 3,
// timestamp 5. Bodies begin at offset 11.
constexpr std::size_t kBodyOffset = 11;

struct Header {
    char          type{};
    std::uint16_t stock_locate{};   // which security, assigned daily
    std::uint16_t tracking_number{};
    std::uint64_t timestamp{};      // nanoseconds since midnight
};

inline Header decode_header(const unsigned char* m) {
    return Header{.type            = static_cast<char>(m[0]),
                  .stock_locate    = be16(m + 1),
                  .tracking_number = be16(m + 3),
                  .timestamp       = be48(m + 5)};
}

// The spec length of a message type, including the type byte itself. Zero
// means "not one we decode". Checking this against the stream's own length
// prefix turns an offset mistake into a loud error on the first real file.
inline std::size_t expected_length(char type) {
    switch (type) {
        case 'R': return 39;
        case 'A': return 36;
        case 'F': return 40;
        case 'E': return 31;
        case 'C': return 36;
        case 'X': return 23;
        case 'D': return 19;
        case 'U': return 35;
        default:  return 0;
    }
}

// ------------------------------------------------------------------ bodies
// Only the fields the book needs are decoded. Match numbers and MPIDs are
// carried because they cost nothing; everything else is left in the buffer.

struct AddOrder {
    std::uint64_t order_ref{};
    char          side{};        // 'B' buy, 'S' sell
    std::uint32_t shares{};
    const unsigned char* stock{};  // 8 bytes, left justified, space padded
    std::uint32_t price{};       // Price(4): 4 implied decimals
};

inline AddOrder decode_add_order(const unsigned char* m) {
    return AddOrder{.order_ref = be64(m + 11),
                    .side      = static_cast<char>(m[19]),
                    .shares    = be32(m + 20),
                    .stock     = m + 24,
                    .price     = be32(m + 32)};
}

struct OrderExecuted {
    std::uint64_t order_ref{};
    std::uint32_t shares{};
    std::uint64_t match_number{};
};

inline OrderExecuted decode_order_executed(const unsigned char* m) {
    return OrderExecuted{.order_ref    = be64(m + 11),
                         .shares       = be32(m + 19),
                         .match_number = be64(m + 23)};
}

struct OrderExecutedWithPrice {
    std::uint64_t order_ref{};
    std::uint32_t shares{};
    std::uint64_t match_number{};
    char          printable{};   // 'Y' counts toward time and sales, 'N' does not
    std::uint32_t price{};
};

inline OrderExecutedWithPrice decode_order_executed_with_price(const unsigned char* m) {
    return OrderExecutedWithPrice{.order_ref    = be64(m + 11),
                                  .shares       = be32(m + 19),
                                  .match_number = be64(m + 23),
                                  .printable    = static_cast<char>(m[31]),
                                  .price        = be32(m + 32)};
}

// A partial cancellation: shares to DEDUCT, not the new total.
struct OrderCancel {
    std::uint64_t order_ref{};
    std::uint32_t shares{};
};

inline OrderCancel decode_order_cancel(const unsigned char* m) {
    return OrderCancel{.order_ref = be64(m + 11), .shares = be32(m + 19)};
}

struct OrderDelete {
    std::uint64_t order_ref{};
};

inline OrderDelete decode_order_delete(const unsigned char* m) {
    return OrderDelete{.order_ref = be64(m + 11)};
}

// Cancel-replace. The original is removed entirely and a new order takes its
// place under a new reference number. Side and symbol are NOT in the message:
// "Firms should retain the side, stock symbol and MPID from the original Add
// Order message." Shares here is the new TOTAL, unlike OrderCancel.
struct OrderReplace {
    std::uint64_t old_order_ref{};
    std::uint64_t new_order_ref{};
    std::uint32_t shares{};
    std::uint32_t price{};
};

inline OrderReplace decode_order_replace(const unsigned char* m) {
    return OrderReplace{.old_order_ref = be64(m + 11),
                        .new_order_ref = be64(m + 19),
                        .shares        = be32(m + 27),
                        .price         = be32(m + 31)};
}

// Maps a stock locate code to its symbol. Only the two fields we need.
struct StockDirectory {
    const unsigned char* stock{};   // 8 bytes, space padded
    std::uint32_t round_lot_size{};
};

inline StockDirectory decode_stock_directory(const unsigned char* m) {
    return StockDirectory{.stock = m + 11, .round_lot_size = be32(m + 21)};
}

}  // namespace feed
