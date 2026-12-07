#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "feed/book_builder.hpp"
#include "feed/moldudp64.hpp"
#include "feed/itch_writer.hpp"
#include "feed/mold_writer.hpp"

namespace {

using feed::MoldSession;
using mold_test::Bytes;
using mold_test::msg;

constexpr const char* kSess = "SESS01";

// Collects whatever the session hands over, as strings for easy comparison.
struct Sink {
    std::vector<std::string> got;
    void operator()(const unsigned char* p, std::size_t n) {
        got.emplace_back(reinterpret_cast<const char*>(p), n);
    }
};

// ------------------------------------------------------------------ header

TEST(MoldUdp64, HeaderFieldsAreAtTheRightOffsets) {
    // Values whose bytes all differ, so a shifted offset or flipped byte
    // order changes the result.
    const auto p = mold_test::data_packet(kSess, 0x0102030405060708ull, {msg("ab")});
    ASSERT_GE(p.size(), feed::kMoldHeaderLen);

    const feed::MoldHeader h = feed::decode_mold_header(p.data());
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(h.session), 10), "SESS01    ");
    EXPECT_EQ(h.sequence, 0x0102030405060708ull);
    EXPECT_EQ(h.count, 1u);
    EXPECT_EQ(p.size(), feed::kMoldHeaderLen + 2 + 2);   // header + len + "ab"
}

// ------------------------------------------------------------ normal flow

TEST(MoldUdp64, DeliversMessagesInOrder) {
    MoldSession s;
    Sink sink;
    const auto p = mold_test::data_packet(kSess, 1, {msg("one"), msg("two"), msg("three")});
    s.on_packet(p.data(), p.size(), sink);

    EXPECT_EQ(sink.got, (std::vector<std::string>{"one", "two", "three"}));
    EXPECT_EQ(s.stats().messages_delivered, 3u);
    EXPECT_EQ(s.expected(), 4u);               // 1,2,3 seen -> 4 next
    EXPECT_EQ(s.session(), "SESS01");          // padding stripped
    EXPECT_EQ(s.stats().gaps, 0u);
}

TEST(MoldUdp64, TheFirstSequenceSeenBecomesTheBaseline) {
    // A listener joining a live feed starts mid-day, and MoldUDP64 numbers
    // from 1 rather than 0. Neither may be reported as loss.
    MoldSession s;
    Sink sink;
    const auto p = mold_test::data_packet(kSess, 5'000'000, {msg("x")});
    s.on_packet(p.data(), p.size(), sink);

    EXPECT_EQ(s.stats().gaps, 0u);
    EXPECT_EQ(s.stats().messages_missed, 0u);
    EXPECT_EQ(s.expected(), 5'000'001u);
    EXPECT_EQ(sink.got.size(), 1u);
}

TEST(MoldUdp64, ConsecutivePacketsChainTogether) {
    MoldSession s;
    Sink sink;
    const auto a = mold_test::data_packet(kSess, 1, {msg("a"), msg("b")});
    const auto b = mold_test::data_packet(kSess, 3, {msg("c")});
    s.on_packet(a.data(), a.size(), sink);
    s.on_packet(b.data(), b.size(), sink);

    EXPECT_EQ(sink.got, (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_EQ(s.stats().gaps, 0u);
    EXPECT_EQ(s.expected(), 4u);
}

// --------------------------------------------------------------------- loss

TEST(MoldUdp64, AJumpForwardIsCountedAsLoss) {
    MoldSession s;
    Sink sink;
    const auto a = mold_test::data_packet(kSess, 1, {msg("a"), msg("b")});   // 1,2
    const auto b = mold_test::data_packet(kSess, 6, {msg("f")});             // 6
    s.on_packet(a.data(), a.size(), sink);
    s.on_packet(b.data(), b.size(), sink);

    EXPECT_EQ(s.stats().gaps, 1u);
    EXPECT_EQ(s.stats().messages_missed, 3u);      // 3, 4 and 5 never arrived
    EXPECT_EQ(sink.got, (std::vector<std::string>{"a", "b", "f"}));
    EXPECT_EQ(s.expected(), 7u);                   // resynced, not stuck
}

TEST(MoldUdp64, AHeartbeatRevealsLossAtTheEndOfABurst) {
    // Without heartbeats a lost final packet is invisible: nothing later
    // arrives to expose the hole.
    MoldSession s;
    Sink sink;
    const auto a = mold_test::data_packet(kSess, 1, {msg("a")});   // expect 2 next
    const auto hb = mold_test::heartbeat(kSess, 10);               // ...but 10 is next
    s.on_packet(a.data(), a.size(), sink);
    s.on_packet(hb.data(), hb.size(), sink);

    EXPECT_EQ(s.stats().heartbeats, 1u);
    EXPECT_EQ(s.stats().gaps, 1u);
    EXPECT_EQ(s.stats().messages_missed, 8u);      // 2 through 9
    EXPECT_EQ(s.expected(), 10u);
    EXPECT_EQ(sink.got.size(), 1u);                // a heartbeat carries no data
}

TEST(MoldUdp64, AHeartbeatInStepReportsNoLoss) {
    MoldSession s;
    Sink sink;
    const auto a = mold_test::data_packet(kSess, 1, {msg("a")});
    const auto hb = mold_test::heartbeat(kSess, 2);
    s.on_packet(a.data(), a.size(), sink);
    s.on_packet(hb.data(), hb.size(), sink);

    EXPECT_EQ(s.stats().heartbeats, 1u);
    EXPECT_EQ(s.stats().gaps, 0u);
    EXPECT_EQ(s.expected(), 2u);
}

// -------------------------------------------------- duplicates and overlap

TEST(MoldUdp64, AnExactDuplicateDeliversNothingTheSecondTime) {
    MoldSession s;
    Sink sink;
    const auto p = mold_test::data_packet(kSess, 1, {msg("a"), msg("b")});
    s.on_packet(p.data(), p.size(), sink);
    s.on_packet(p.data(), p.size(), sink);       // UDP may duplicate

    EXPECT_EQ(sink.got, (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(s.stats().duplicates_skipped, 2u);
    EXPECT_EQ(s.stats().messages_delivered, 2u);
    EXPECT_EQ(s.expected(), 3u);
    EXPECT_EQ(s.stats().gaps, 0u);               // a duplicate is not a gap
}

TEST(MoldUdp64, APartiallyOverlappingPacketDeliversOnlyTheNewMessages) {
    // The case that is easy to get wrong: part already applied, part new.
    MoldSession s;
    Sink sink;
    const auto a = mold_test::data_packet(kSess, 5, {msg("5"), msg("6"), msg("7")});
    const auto b = mold_test::data_packet(kSess, 7, {msg("7"), msg("8"), msg("9")});
    s.on_packet(a.data(), a.size(), sink);
    s.on_packet(b.data(), b.size(), sink);

    // 7 was already applied; only 8 and 9 are new.
    EXPECT_EQ(sink.got, (std::vector<std::string>{"5", "6", "7", "8", "9"}));
    EXPECT_EQ(s.stats().duplicates_skipped, 1u);
    EXPECT_EQ(s.stats().gaps, 0u);
    EXPECT_EQ(s.expected(), 10u);
}

// ------------------------------------------------------- special and broken

TEST(MoldUdp64, EndOfSessionIsRecordedAndCarriesNoMessages) {
    MoldSession s;
    Sink sink;
    const auto p = mold_test::end_of_session(kSess, 100);
    s.on_packet(p.data(), p.size(), sink);

    EXPECT_EQ(s.stats().end_of_session, 1u);
    EXPECT_TRUE(sink.got.empty());
    EXPECT_EQ(s.stats().gaps, 0u);            // 0xFFFF is a marker, not a count
}

TEST(MoldUdp64, ARetransmissionRequestIsRecognised) {
    // Count above zero but no blocks at all: that is an upstream request.
    MoldSession s;
    Sink sink;
    const auto p = mold_test::request(kSess, 50, 10);
    ASSERT_EQ(p.size(), feed::kMoldHeaderLen);
    s.on_packet(p.data(), p.size(), sink);

    EXPECT_EQ(s.stats().requests, 1u);
    EXPECT_TRUE(sink.got.empty());
}

TEST(MoldUdp64, APacketShorterThanTheHeaderIsRejected) {
    MoldSession s;
    Sink sink;
    const unsigned char junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    s.on_packet(junk, sizeof(junk), sink);

    EXPECT_EQ(s.stats().short_packets, 1u);
    EXPECT_TRUE(sink.got.empty());
}

TEST(MoldUdp64, ABlockRunningPastTheEndOfThePacketIsRefused) {
    MoldSession s;
    Sink sink;
    mold_test::Packet p(kSess, 1, 2);
    p.block(msg("ok"));
    p.truncated_block(100, 4);        // claims 100 bytes, supplies 4
    s.on_packet(p.data(), p.size(), sink);

    EXPECT_EQ(sink.got, (std::vector<std::string>{"ok"}));   // the good one landed
    EXPECT_EQ(s.stats().truncated_blocks, 1u);
    EXPECT_EQ(s.stats().count_mismatches, 1u);
}

TEST(MoldUdp64, AStatedCountThatDisagreesWithTheBlocksIsCounted) {
    MoldSession s;
    Sink sink;
    mold_test::Packet p(kSess, 1, 5);       // claims five
    p.block(msg("a")).block(msg("b"));      // carries two
    s.on_packet(p.data(), p.size(), sink);

    EXPECT_EQ(sink.got, (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(s.stats().count_mismatches, 1u);
}

TEST(MoldUdp64, AChangeOfSessionRestartsTheSequence) {
    // A feed restart numbers from the beginning again, so the old expectation
    // is meaningless and must not be reported as a huge gap.
    MoldSession s;
    Sink sink;
    const auto a = mold_test::data_packet("SESSA", 9000, {msg("a")});
    const auto b = mold_test::data_packet("SESSB", 1, {msg("b")});
    s.on_packet(a.data(), a.size(), sink);
    s.on_packet(b.data(), b.size(), sink);

    EXPECT_EQ(s.stats().session_changes, 1u);
    EXPECT_EQ(s.stats().gaps, 0u);
    EXPECT_EQ(s.session(), "SESSB");
    EXPECT_EQ(s.expected(), 2u);
    EXPECT_EQ(sink.got, (std::vector<std::string>{"a", "b"}));
}

TEST(MoldUdp64, AnEmptyPayloadWithAZeroCountIsJustAHeartbeat) {
    MoldSession s;
    Sink sink;
    const auto hb = mold_test::heartbeat(kSess, 1);
    ASSERT_EQ(hb.size(), feed::kMoldHeaderLen);
    s.on_packet(hb.data(), hb.size(), sink);

    EXPECT_EQ(s.stats().heartbeats, 1u);
    EXPECT_EQ(s.stats().requests, 0u);      // count 0 is a heartbeat, not a request
    EXPECT_EQ(s.stats().packets, 1u);
}

// --------------------------------------------- end to end: Mold over ITCH

// Splits an ITCH stream (each message preceded by its 2-byte length) back into
// bare message bodies, so they can be placed in MoldUDP64 blocks.
std::vector<Bytes> split_itch(const itch_test::Writer& w) {
    std::vector<Bytes> out;
    const unsigned char* p = w.data();
    std::size_t at = 0;
    while (at + 2 <= w.size()) {
        const std::size_t len = static_cast<std::size_t>(p[at]) << 8 | p[at + 1];
        if (at + 2 + len > w.size()) break;
        out.emplace_back(p + at + 2, p + at + 2 + len);
        at += 2 + len;
    }
    return out;
}

TEST(MoldOverItch, BuildsTheBookFromPacketisedItch) {
    constexpr std::uint16_t kAAPL = 7;
    constexpr std::uint32_t kP10005 = 1000500;   // $100.05 -> tick 10005

    itch_test::Writer w;
    w.directory(kAAPL, 1, "AAPL");
    w.add_order(kAAPL, 2, 7001, 'B', 100, "AAPL", kP10005);
    w.cancel(kAAPL, 3, 7001, 30);
    const std::vector<Bytes> messages = split_itch(w);
    ASSERT_EQ(messages.size(), 3u);

    // Two packets: the first carries two messages, the second one.
    const auto p1 = mold_test::data_packet(kSess, 1, {messages[0], messages[1]});
    const auto p2 = mold_test::data_packet(kSess, 3, {messages[2]});

    feed::MoldSession session;
    feed::BookBuilder builder;
    std::vector<engine::Trade> trades;
    auto deliver = [&](const unsigned char* m, std::size_t n) {
        builder.apply(m, n, trades);
    };
    session.on_packet(p1.data(), p1.size(), deliver);
    session.on_packet(p2.data(), p2.size(), deliver);

    EXPECT_EQ(session.stats().messages_delivered, 3u);
    EXPECT_EQ(session.stats().gaps, 0u);
    EXPECT_EQ(builder.stats().messages_applied, 3u);
    EXPECT_EQ(builder.symbol(kAAPL), "AAPL");

    const engine::OrderBook* b = builder.book(kAAPL);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->best_bid(), 10005);
    EXPECT_EQ(b->qty_at(engine::Side::Buy, 10005), 70u);   // 100 added, 30 cancelled
}

TEST(MoldOverItch, ALostPacketShowsUpInBothLayersRatherThanSilently) {
    // The whole reason the sequence number exists. Drop the packet carrying
    // the Add Order: Mold must report the gap, and the book must then reject
    // the cancel for an order it never saw.
    constexpr std::uint16_t kAAPL = 7;

    itch_test::Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", 1000500);
    w.cancel(kAAPL, 2, 7001, 30);
    const std::vector<Bytes> messages = split_itch(w);
    ASSERT_EQ(messages.size(), 2u);

    const auto lost    = mold_test::data_packet(kSess, 1, {messages[0]});   // never arrives
    const auto arrived = mold_test::data_packet(kSess, 2, {messages[1]});
    (void)lost;

    feed::MoldSession session;
    feed::BookBuilder builder;
    std::vector<engine::Trade> trades;
    auto deliver = [&](const unsigned char* m, std::size_t n) {
        builder.apply(m, n, trades);
    };
    // Establish a baseline first, otherwise sequence 2 is simply where we
    // joined and no loss has occurred.
    const auto first = mold_test::data_packet(kSess, 0, {messages[0]});
    session.on_packet(first.data(), first.size(), deliver);
    builder = feed::BookBuilder{};                 // forget that add
    session.on_packet(arrived.data(), arrived.size(), deliver);

    EXPECT_EQ(session.stats().gaps, 1u);
    EXPECT_EQ(session.stats().messages_missed, 1u);   // sequence 1 vanished
    // And the consequence is visible, not silent: a cancel for an unknown id.
    EXPECT_EQ(builder.stats().unknown_order_ids, 1u);
    EXPECT_EQ(builder.stats().cancels, 0u);
}

}  // namespace
