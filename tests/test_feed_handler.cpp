#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "feed/feed_handler.hpp"
#include "feed/itch_writer.hpp"
#include "feed/mold_writer.hpp"
#include "udp_sender.hpp"

namespace {

using feed::FeedHandler;
using mold_test::Bytes;

constexpr const char* kSess = "SESS01";
constexpr std::uint16_t kAAPL = 7;
constexpr std::uint32_t kP10005 = 1000500;   // $100.05 -> tick 10005

FeedHandler::Config loopback_config() {
    FeedHandler::Config cfg;
    cfg.socket.port = 0;                 // the kernel picks a free port
    cfg.socket.recv_timeout_ms = 50;
    return cfg;
}

// Splits an ITCH stream back into bare messages, so they can go into
// MoldUDP64 blocks.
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

// Waits until the receive thread has taken `want` packets off the socket.
// Polling an atomic beats sleeping and hoping, and keeps the test race free.
bool wait_for_packets(const FeedHandler& h, std::uint64_t want, int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (h.packets_received_live() >= want) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

TEST(FeedHandler, StartsAndStopsCleanlyWithNoTraffic) {
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(loopback_config(), err)) << err;
    EXPECT_TRUE(h.running());
    EXPECT_NE(h.local_port(), 0);
    h.stop();
    EXPECT_FALSE(h.running());

    EXPECT_EQ(h.handler_stats().packets_received, 0u);
    EXPECT_EQ(h.handler_stats().receive_errors, 0u);
    EXPECT_EQ(h.mold_stats().packets, 0u);
}

TEST(FeedHandler, StartingTwiceIsRefused) {
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(loopback_config(), err)) << err;
    EXPECT_FALSE(h.start(loopback_config(), err));
    EXPECT_EQ(err, "already started");
    h.stop();
}

TEST(FeedHandler, StopIsIdempotentAndTheDestructorStops) {
    std::string err;
    {
        FeedHandler h;
        ASSERT_TRUE(h.start(loopback_config(), err)) << err;
        h.stop();
        h.stop();                 // twice is harmless
    }                             // and the destructor on a running handler must too
    FeedHandler h2;
    ASSERT_TRUE(h2.start(loopback_config(), err)) << err;
    // no explicit stop: the destructor does it
}

TEST(FeedHandler, BuildsABookFromPacketsOffARealSocket) {
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(loopback_config(), err)) << err;

    itch_test::Writer w;
    w.directory(kAAPL, 1, "AAPL");
    w.add_order(kAAPL, 2, 7001, 'B', 100, "AAPL", kP10005);
    w.cancel(kAAPL, 3, 7001, 30);
    const std::vector<Bytes> m = split_itch(w);
    ASSERT_EQ(m.size(), 3u);

    udp_test::Sender s;
    ASSERT_TRUE(s.open("127.0.0.1", h.local_port()));
    ASSERT_TRUE(s.send(mold_test::data_packet(kSess, 1, {m[0], m[1]}).bytes()));
    ASSERT_TRUE(s.send(mold_test::data_packet(kSess, 3, {m[2]}).bytes()));

    ASSERT_TRUE(wait_for_packets(h, 2));
    h.stop();

    EXPECT_EQ(h.handler_stats().packets_received, 2u);
    EXPECT_EQ(h.handler_stats().ring_full_drops, 0u);
    EXPECT_EQ(h.mold_stats().messages_delivered, 3u);
    EXPECT_EQ(h.mold_stats().gaps, 0u);
    EXPECT_EQ(h.builder_stats().messages_applied, 3u);
    EXPECT_EQ(h.symbol(kAAPL), "AAPL");

    const engine::OrderBook* b = h.book(kAAPL);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->best_bid(), 10005);
    EXPECT_EQ(b->qty_at(engine::Side::Buy, 10005), 70u);   // 100 added, 30 cancelled
}

TEST(FeedHandler, ShutdownDrainsWhateverIsStillQueued) {
    // stop() must not abandon packets sitting in the ring: it halts the
    // receive thread first, then lets the book thread finish the backlog.
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(loopback_config(), err)) << err;

    itch_test::Writer w;
    for (std::uint64_t i = 1; i <= 200; ++i) {
        w.add_order(kAAPL, i, 7000 + i, 'B', 10, "AAPL", kP10005);
    }
    const std::vector<Bytes> m = split_itch(w);
    ASSERT_EQ(m.size(), 200u);

    udp_test::Sender s;
    ASSERT_TRUE(s.open("127.0.0.1", h.local_port()));
    for (std::size_t i = 0; i < m.size(); ++i) {
        ASSERT_TRUE(s.send(mold_test::data_packet(kSess, i + 1, {m[i]}).bytes()));
    }

    ASSERT_TRUE(wait_for_packets(h, 200));
    h.stop();

    EXPECT_EQ(h.handler_stats().packets_received, 200u);
    EXPECT_EQ(h.mold_stats().messages_delivered, 200u);
    EXPECT_EQ(h.builder_stats().adds, 200u);          // every one reached the book
    EXPECT_EQ(h.builder_stats().messages_applied, 200u);
}

TEST(FeedHandler, ADroppedPacketIsReportedByBothLayers) {
    // What the sequence number is for, now proved through a real socket:
    // never send the packet carrying the add, then send its cancel.
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(loopback_config(), err)) << err;

    itch_test::Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);   // sequence 1
    w.add_order(kAAPL, 2, 7002, 'B', 100, "AAPL", kP10005);   // sequence 2 -- dropped
    w.cancel(kAAPL, 3, 7002, 30);                             // sequence 3
    const std::vector<Bytes> m = split_itch(w);

    udp_test::Sender s;
    ASSERT_TRUE(s.open("127.0.0.1", h.local_port()));
    ASSERT_TRUE(s.send(mold_test::data_packet(kSess, 1, {m[0]}).bytes()));
    // sequence 2 deliberately never sent
    ASSERT_TRUE(s.send(mold_test::data_packet(kSess, 3, {m[2]}).bytes()));

    ASSERT_TRUE(wait_for_packets(h, 2));
    h.stop();

    EXPECT_EQ(h.mold_stats().gaps, 1u);
    EXPECT_EQ(h.mold_stats().messages_missed, 1u);
    // And the consequence is visible rather than silent: a cancel arrived for
    // an order the book never saw.
    EXPECT_EQ(h.builder_stats().unknown_order_ids, 1u);
    EXPECT_EQ(h.builder_stats().cancels, 0u);
}

TEST(FeedHandler, ADuplicatedPacketIsAppliedOnlyOnce) {
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(loopback_config(), err)) << err;

    itch_test::Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    const std::vector<Bytes> m = split_itch(w);

    udp_test::Sender s;
    ASSERT_TRUE(s.open("127.0.0.1", h.local_port()));
    const auto packet = mold_test::data_packet(kSess, 1, {m[0]});
    ASSERT_TRUE(s.send(packet.bytes()));
    ASSERT_TRUE(s.send(packet.bytes()));          // UDP may duplicate

    ASSERT_TRUE(wait_for_packets(h, 2));
    h.stop();

    EXPECT_EQ(h.handler_stats().packets_received, 2u);
    EXPECT_EQ(h.mold_stats().duplicates_skipped, 1u);
    EXPECT_EQ(h.builder_stats().adds, 1u);        // not two
    EXPECT_EQ(h.builder_stats().adds_rejected, 0u);
}

TEST(FeedHandler, ReorderedPacketsDoNotCorruptTheBook) {
    // UDP may deliver out of order. The later packet arriving first makes the
    // earlier one a duplicate, which is dropped rather than reapplied.
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(loopback_config(), err)) << err;

    itch_test::Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);   // sequence 1
    w.add_order(kAAPL, 2, 7002, 'S', 50, "AAPL", 1001000);    // sequence 2
    const std::vector<Bytes> m = split_itch(w);

    udp_test::Sender s;
    ASSERT_TRUE(s.open("127.0.0.1", h.local_port()));
    ASSERT_TRUE(s.send(mold_test::data_packet(kSess, 2, {m[1]}).bytes()));   // second first
    ASSERT_TRUE(s.send(mold_test::data_packet(kSess, 1, {m[0]}).bytes()));   // then first

    ASSERT_TRUE(wait_for_packets(h, 2));
    h.stop();

    // Sequence 2 arrived first and became the baseline, so 1 is behind it and
    // is discarded. That order is genuinely lost -- but it is counted, and
    // the book is consistent rather than scrambled.
    EXPECT_EQ(h.mold_stats().duplicates_skipped, 1u);
    EXPECT_EQ(h.builder_stats().adds, 1u);
    const engine::OrderBook* b = h.book(kAAPL);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->best_ask(), 10010);                    // the sell that arrived
    EXPECT_EQ(b->best_bid(), engine::OrderBook::kNoBid);
}

TEST(FeedHandler, ReportsTheBufferTheKernelGranted) {
    FeedHandler::Config cfg = loopback_config();
    cfg.socket.recv_buffer_bytes = 1024 * 1024;
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(cfg, err)) << err;
    EXPECT_EQ(h.granted_recv_buffer(), 1024 * 1024);
    h.stop();
}

TEST(FeedHandler, AZeroTimeoutIsOverriddenSoStopCannotHang) {
    // A blocking socket would leave the receive thread parked in recv()
    // forever, never noticing the stop flag.
    FeedHandler::Config cfg = loopback_config();
    cfg.socket.recv_timeout_ms = 0;
    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(cfg, err)) << err;
    h.stop();                      // would hang if the override were missing
    EXPECT_FALSE(h.running());
}

TEST(FeedHandler, WorksOverMulticastToo) {
    FeedHandler::Config cfg = loopback_config();
    cfg.socket.group = "239.255.42.100";
    cfg.socket.interface = "127.0.0.1";

    FeedHandler h;
    std::string err;
    ASSERT_TRUE(h.start(cfg, err)) << err;

    itch_test::Writer w;
    w.add_order(kAAPL, 1, 7001, 'B', 100, "AAPL", kP10005);
    const std::vector<Bytes> m = split_itch(w);

    udp_test::Sender s;
    ASSERT_TRUE(s.open(cfg.socket.group, h.local_port(), cfg.socket.interface));
    ASSERT_TRUE(s.send(mold_test::data_packet(kSess, 1, {m[0]}).bytes()));

    ASSERT_TRUE(wait_for_packets(h, 1));
    h.stop();

    EXPECT_EQ(h.builder_stats().adds, 1u);
    EXPECT_EQ(h.book(kAAPL)->best_bid(), 10005);
}

}  // namespace
