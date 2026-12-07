#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "feed/book_builder.hpp"
#include "feed/moldudp64.hpp"
#include "feed/spsc_ring.hpp"
#include "feed/udp_receiver.hpp"

namespace feed {

// One UDP datagram, as received. 2 KB covers an Ethernet MTU payload (1472
// bytes) with room to spare, and the whole thing is a power of two so slots
// tile cache lines evenly.
struct RawPacket {
    std::uint16_t len{};
    unsigned char bytes[2046]{};
};
static_assert(sizeof(RawPacket) == 2048);

struct HandlerStats {
    std::uint64_t packets_received{};
    std::uint64_t receive_errors{};
    std::uint64_t truncated_packets{};   // a datagram larger than a slot

    // Our ring was full, so the book thread had fallen behind. The socket was
    // still drained -- the receive thread's behaviour must not depend on the
    // consumer's state -- but the data was discarded. MoldUDP64 will report
    // the resulting gap, and this says it was us rather than the network.
    std::uint64_t ring_full_drops{};
};

// Counted on the book thread, so kept apart from HandlerStats, which belongs
// to the receive thread. Two threads writing one struct would be a race, and
// the point of this whole design is that they never share mutable state.
struct ProcessStats {
    // Messages after which a book was found crossed. Non-zero means either a
    // message was misapplied or data was lost -- the MoldUDP64 gap count says
    // which.
    std::uint64_t crossed_books{};
};

// The whole pipeline, running on two threads:
//
//   receive thread:  recv() straight into a ring slot, publish
//   book thread:     read the slot in place, MoldUDP64, ITCH, book
//
// The split exists because UDP discards what you are not there to collect. The
// receive thread does one syscall per packet and nothing else, so it is almost
// never away from recv().
class FeedHandler {
public:
    struct Config {
        SocketConfig socket;
        BuilderConfig builder;

        // Check after every message that the touched symbol's book has not
        // crossed. A correctly rebuilt book cannot: if the best bid reached
        // the best ask, somebody would have traded. Two loads and a compare,
        // so it is cheap -- but it is on the book thread's hot path, hence a
        // switch rather than always on.
        bool check_invariants = false;
    };

    FeedHandler();
    ~FeedHandler();

    FeedHandler(const FeedHandler&) = delete;
    FeedHandler& operator=(const FeedHandler&) = delete;

    bool start(const Config& cfg, std::string& error);

    // Stops the receive thread, then lets the book thread drain what is still
    // in the ring before joining it, so a clean shutdown loses nothing.
    void stop();

    bool running() const { return started_; }

    // Each of these is owned by one thread while running, so reading them
    // then would be a data race. They are valid once stop() has returned, or
    // before start(). ThreadSanitizer is what keeps that honest.
    const HandlerStats& handler_stats() const { return hstats_; }
    const ProcessStats& process_stats() const { return pstats_; }
    const MoldStats& mold_stats() const { return mold_.stats(); }
    std::string mold_session() const { return mold_.session(); }
    std::uint64_t expected_sequence() const { return mold_.expected(); }
    const BuilderStats& builder_stats() const { return builder_.stats(); }
    const engine::OrderBook* book(std::uint16_t locate) const {
        return builder_.book(locate);
    }
    std::string symbol(std::uint16_t locate) const { return builder_.symbol(locate); }

    // Every trade the feed reported. Unbounded, so this suits a bounded run
    // rather than a trading day; milestone 9 replaces it with a real sink.
    const std::vector<engine::Trade>& trades() const { return trades_; }

    // Safe to read while running, unlike handler_stats(). A caller that needs
    // to wait for progress polls this rather than sleeping and hoping.
    std::uint64_t packets_received_live() const {
        return rx_live_.load(std::memory_order_acquire);
    }

    std::uint16_t local_port() const { return socket_.local_port(); }
    int granted_recv_buffer() const { return socket_.granted_recv_buffer(); }

private:
    void receive_loop();
    void process_loop();

    static constexpr std::size_t kRingSlots = 4096;   // 8 MB of packet buffer

    Config cfg_;
    UdpReceiver socket_;
    std::unique_ptr<SpscRing<RawPacket, kRingSlots>> ring_;

    MoldSession mold_;          // book thread only
    BookBuilder builder_;       // book thread only
    std::vector<engine::Trade> trades_;   // book thread only
    HandlerStats hstats_;       // receive thread only
    ProcessStats pstats_;       // book thread only

    std::thread rx_;
    std::thread proc_;
    std::atomic<std::uint64_t> rx_live_{0};   // readable while running
    std::atomic<bool> running_{false};
    std::atomic<bool> rx_done_{false};
    bool started_{false};
};

}  // namespace feed
