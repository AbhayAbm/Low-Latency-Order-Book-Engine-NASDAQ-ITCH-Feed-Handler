#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "feed/itch.hpp"

namespace {

using namespace feed;

// ---- helpers that build messages the way the spec says, for comparison ----
// Written independently of the decoder: these append big-endian bytes, so a
// decoder that got an offset or a byte order wrong will disagree with them.

void put8(std::vector<unsigned char>& b, std::uint8_t v) { b.push_back(v); }

void put16(std::vector<unsigned char>& b, std::uint16_t v) {
    b.push_back(static_cast<unsigned char>(v >> 8));
    b.push_back(static_cast<unsigned char>(v));
}

void put32(std::vector<unsigned char>& b, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<unsigned char>(v >> s));
}

void put48(std::vector<unsigned char>& b, std::uint64_t v) {
    for (int s = 40; s >= 0; s -= 8) b.push_back(static_cast<unsigned char>(v >> s));
}

void put64(std::vector<unsigned char>& b, std::uint64_t v) {
    for (int s = 56; s >= 0; s -= 8) b.push_back(static_cast<unsigned char>(v >> s));
}

void put_stock(std::vector<unsigned char>& b, const char* sym) {
    // "All alpha fields are ASCII fields which are left justified and padded
    // on the right with spaces."
    char buf[8];
    std::memset(buf, ' ', sizeof(buf));
    const std::size_t n = std::strlen(sym);
    std::memcpy(buf, sym, n < 8 ? n : 8);
    b.insert(b.end(), buf, buf + 8);
}

void put_header(std::vector<unsigned char>& b, char type, std::uint16_t locate,
                std::uint16_t tracking, std::uint64_t ts) {
    put8(b, static_cast<std::uint8_t>(type));
    put16(b, locate);
    put16(b, tracking);
    put48(b, ts);
}

std::string stock_of(const unsigned char* p) { return std::string(p, p + 8); }

// Values chosen so every byte of every field is distinct: any shifted offset
// or flipped byte order changes the decoded number.
constexpr std::uint16_t kLocate   = 0x1234;
constexpr std::uint16_t kTracking = 0x5678;
constexpr std::uint64_t kTime     = 0x0000ABCDEF123456ull;   // fits 48 bits
constexpr std::uint64_t kRef      = 0x0102030405060708ull;
constexpr std::uint64_t kRef2     = 0x1112131415161718ull;
constexpr std::uint64_t kMatch    = 0x2122232425262728ull;
constexpr std::uint32_t kShares   = 0x0A0B0C0Du;
// The documented maximum of Price(4): 200,000.0000 decimal, 77359400 hex.
constexpr std::uint32_t kMaxPrice = 0x77359400u;

// --------------------------------------------------------- integer readers

TEST(Itch, BigEndianReaders) {
    const unsigned char b[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    EXPECT_EQ(be16(b), 0x0102u);
    EXPECT_EQ(be32(b), 0x01020304u);
    EXPECT_EQ(be48(b), 0x010203040506ull);
    EXPECT_EQ(be64(b), 0x0102030405060708ull);
}

TEST(Itch, PriceMaxFromTheSpecRoundTrips) {
    // "The maximum value of price(4) in TotalView ITCH is 200,000.0000
    //  (decimal, 77359400 hex)" -- so it must fit in 32 bits unsigned, and
    //  dividing by 10^4 must give 200000.
    std::vector<unsigned char> b;
    put32(b, kMaxPrice);
    EXPECT_EQ(be32(b.data()), 0x77359400u);
    EXPECT_EQ(be32(b.data()) / 10000u, 200000u);
}

// ----------------------------------------------------------------- header

TEST(Itch, HeaderFields) {
    std::vector<unsigned char> b;
    put_header(b, 'A', kLocate, kTracking, kTime);
    ASSERT_EQ(b.size(), kBodyOffset);          // the body starts right after

    const Header h = decode_header(b.data());
    EXPECT_EQ(h.type, 'A');
    EXPECT_EQ(h.stock_locate, kLocate);
    EXPECT_EQ(h.tracking_number, kTracking);
    EXPECT_EQ(h.timestamp, kTime);
}

TEST(Itch, ExpectedLengthsMatchTheSpec) {
    EXPECT_EQ(expected_length('R'), 39u);
    EXPECT_EQ(expected_length('A'), 36u);
    EXPECT_EQ(expected_length('F'), 40u);
    EXPECT_EQ(expected_length('E'), 31u);
    EXPECT_EQ(expected_length('C'), 36u);
    EXPECT_EQ(expected_length('X'), 23u);
    EXPECT_EQ(expected_length('D'), 19u);
    EXPECT_EQ(expected_length('U'), 35u);
    EXPECT_EQ(expected_length('S'), 0u);       // types we skip
    EXPECT_EQ(expected_length('P'), 0u);
    EXPECT_EQ(expected_length('\0'), 0u);
}

// ----------------------------------------------------------------- bodies

TEST(Itch, AddOrder) {
    std::vector<unsigned char> b;
    put_header(b, 'A', kLocate, kTracking, kTime);
    put64(b, kRef);          // 11
    put8(b, 'B');            // 19
    put32(b, kShares);       // 20
    put_stock(b, "AAPL");    // 24
    put32(b, kMaxPrice);     // 32
    ASSERT_EQ(b.size(), expected_length('A'));   // 36, independently derived

    const AddOrder a = decode_add_order(b.data());
    EXPECT_EQ(a.order_ref, kRef);
    EXPECT_EQ(a.side, 'B');
    EXPECT_EQ(a.shares, kShares);
    EXPECT_EQ(stock_of(a.stock), "AAPL    ");
    EXPECT_EQ(a.price, kMaxPrice);
}

TEST(Itch, AddOrderWithMpidHasTheSameBodyPlusAttribution) {
    std::vector<unsigned char> b;
    put_header(b, 'F', kLocate, kTracking, kTime);
    put64(b, kRef);
    put8(b, 'S');
    put32(b, kShares);
    put_stock(b, "MSFT");
    put32(b, kMaxPrice);
    b.insert(b.end(), {'N', 'S', 'D', 'Q'});     // 36: attribution
    ASSERT_EQ(b.size(), expected_length('F'));   // 40

    // F shares A's layout up to offset 36, so the same decoder must work.
    const AddOrder a = decode_add_order(b.data());
    EXPECT_EQ(a.order_ref, kRef);
    EXPECT_EQ(a.side, 'S');
    EXPECT_EQ(a.shares, kShares);
    EXPECT_EQ(stock_of(a.stock), "MSFT    ");
    EXPECT_EQ(a.price, kMaxPrice);
}

TEST(Itch, OrderExecuted) {
    std::vector<unsigned char> b;
    put_header(b, 'E', kLocate, kTracking, kTime);
    put64(b, kRef);          // 11
    put32(b, kShares);       // 19
    put64(b, kMatch);        // 23
    ASSERT_EQ(b.size(), expected_length('E'));   // 31

    const OrderExecuted e = decode_order_executed(b.data());
    EXPECT_EQ(e.order_ref, kRef);
    EXPECT_EQ(e.shares, kShares);
    EXPECT_EQ(e.match_number, kMatch);
}

TEST(Itch, OrderExecutedWithPrice) {
    std::vector<unsigned char> b;
    put_header(b, 'C', kLocate, kTracking, kTime);
    put64(b, kRef);          // 11
    put32(b, kShares);       // 19
    put64(b, kMatch);        // 23
    put8(b, 'N');            // 31  non-printable
    put32(b, kMaxPrice);     // 32
    ASSERT_EQ(b.size(), expected_length('C'));   // 36

    const OrderExecutedWithPrice c = decode_order_executed_with_price(b.data());
    EXPECT_EQ(c.order_ref, kRef);
    EXPECT_EQ(c.shares, kShares);
    EXPECT_EQ(c.match_number, kMatch);
    EXPECT_EQ(c.printable, 'N');
    EXPECT_EQ(c.price, kMaxPrice);
}

TEST(Itch, OrderCancel) {
    std::vector<unsigned char> b;
    put_header(b, 'X', kLocate, kTracking, kTime);
    put64(b, kRef);          // 11
    put32(b, kShares);       // 19
    ASSERT_EQ(b.size(), expected_length('X'));   // 23

    const OrderCancel x = decode_order_cancel(b.data());
    EXPECT_EQ(x.order_ref, kRef);
    EXPECT_EQ(x.shares, kShares);
}

TEST(Itch, OrderDelete) {
    std::vector<unsigned char> b;
    put_header(b, 'D', kLocate, kTracking, kTime);
    put64(b, kRef);          // 11
    ASSERT_EQ(b.size(), expected_length('D'));   // 19

    EXPECT_EQ(decode_order_delete(b.data()).order_ref, kRef);
}

TEST(Itch, OrderReplaceCarriesBothReferenceNumbers) {
    std::vector<unsigned char> b;
    put_header(b, 'U', kLocate, kTracking, kTime);
    put64(b, kRef);          // 11  original
    put64(b, kRef2);         // 19  new
    put32(b, kShares);       // 27
    put32(b, kMaxPrice);     // 31
    ASSERT_EQ(b.size(), expected_length('U'));   // 35

    const OrderReplace u = decode_order_replace(b.data());
    EXPECT_EQ(u.old_order_ref, kRef);
    EXPECT_EQ(u.new_order_ref, kRef2);
    EXPECT_NE(u.old_order_ref, u.new_order_ref);   // the two must not be swapped
    EXPECT_EQ(u.shares, kShares);
    EXPECT_EQ(u.price, kMaxPrice);
}

TEST(Itch, StockDirectory) {
    std::vector<unsigned char> b;
    put_header(b, 'R', kLocate, kTracking, kTime);
    put_stock(b, "TSLA");    // 11
    put8(b, 'Q');            // 19 market category
    put8(b, 'N');            // 20 financial status
    put32(b, 100);           // 21 round lot size
    b.resize(expected_length('R'), 0);           // 39: trailing fields unused
    ASSERT_EQ(b.size(), 39u);

    const StockDirectory r = decode_stock_directory(b.data());
    EXPECT_EQ(stock_of(r.stock), "TSLA    ");
    EXPECT_EQ(r.round_lot_size, 100u);
}

TEST(Itch, DecodingReadsTheCallersBufferWithoutCopying) {
    // The stock field is returned as a pointer into the message, so it must
    // track edits to the buffer rather than hold a snapshot.
    std::vector<unsigned char> b;
    put_header(b, 'A', kLocate, kTracking, kTime);
    put64(b, kRef);
    put8(b, 'B');
    put32(b, kShares);
    put_stock(b, "AAPL");
    put32(b, kMaxPrice);

    const AddOrder a = decode_add_order(b.data());
    ASSERT_EQ(stock_of(a.stock), "AAPL    ");
    b[24] = 'X';
    EXPECT_EQ(stock_of(a.stock), "XAPL    ");
    EXPECT_EQ(a.stock, b.data() + 24);
}

}  // namespace
