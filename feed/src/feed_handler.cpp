#include "feed/feed_handler.hpp"

#include <utility>

namespace feed {

FeedHandler::FeedHandler()
    : ring_(std::make_unique<SpscRing<RawPacket, kRingSlots>>()) {}

FeedHandler::~FeedHandler() { stop(); }

bool FeedHandler::start(const Config& cfg, std::string& error) {
    if (started_) {
        error = "already started";
        return false;
    }

    Config local = cfg;
    if (local.socket.recv_timeout_ms <= 0) {
        // Without a timeout the receive thread blocks in recv() forever and
        // never notices the stop flag, so stop() would hang. A blocking
        // socket is not an option here, whatever the caller asked for.
        local.socket.recv_timeout_ms = 100;
    }

    if (!socket_.open(local.socket, error)) return false;
    cfg_ = local;

    builder_ = BookBuilder(local.builder);
    mold_ = MoldSession{};
    trades_.clear();
    hstats_ = HandlerStats{};
    pstats_ = ProcessStats{};
    rx_live_.store(0, std::memory_order_release);

    running_.store(true, std::memory_order_release);
    rx_done_.store(false, std::memory_order_release);
    started_ = true;

    proc_ = std::thread([this] { process_loop(); });
    rx_ = std::thread([this] { receive_loop(); });
    return true;
}

void FeedHandler::stop() {
    if (!started_) return;

    // Stop receiving first, and only then tell the book thread that no more
    // packets can arrive -- so it drains whatever is still queued instead of
    // abandoning it.
    running_.store(false, std::memory_order_release);
    if (rx_.joinable()) rx_.join();
    rx_done_.store(true, std::memory_order_release);
    if (proc_.joinable()) proc_.join();

    socket_.close();
    started_ = false;
}

void FeedHandler::receive_loop() {
    // Used only when the ring is full. The socket still has to be drained --
    // if the receive thread stopped reading whenever the consumer fell
    // behind, the two would be coupled again and the kernel buffer would
    // overflow, which is the failure this whole design exists to avoid.
    unsigned char scratch[sizeof(RawPacket::bytes)];

    while (running_.load(std::memory_order_acquire)) {
        RawPacket* slot = ring_->reserve();
        unsigned char* dst = (slot != nullptr) ? slot->bytes : scratch;

        bool truncated = false;
        const long n = socket_.receive(dst, sizeof(RawPacket::bytes), &truncated);
        if (n == 0) continue;                     // timed out, check the flag again
        if (n < 0) {
            ++hstats_.receive_errors;
            continue;
        }

        ++hstats_.packets_received;
        rx_live_.fetch_add(1, std::memory_order_release);
        if (truncated) ++hstats_.truncated_packets;

        if (slot == nullptr) {
            ++hstats_.ring_full_drops;
            continue;                             // drained, but discarded
        }

        slot->len = static_cast<std::uint16_t>(n);
        ring_->commit();
    }
}

void FeedHandler::process_loop() {
    auto deliver = [this](const unsigned char* m, std::size_t len) {
        builder_.apply(m, len, trades_);
        if (!cfg_.check_invariants) return;

        // Every ITCH message carries its stock locate at offset 1, so the
        // symbol to check is known without decoding the body.
        if (len < kBodyOffset) return;
        const std::uint16_t locate = be16(m + 1);
        const engine::OrderBook* b = builder_.book(locate);
        if (b == nullptr) return;
        const engine::Tick bid = b->best_bid();
        const engine::Tick ask = b->best_ask();
        if (bid != engine::OrderBook::kNoBid &&
            ask != engine::OrderBook::kNoAsk && bid >= ask) {
            ++pstats_.crossed_books;
        }
    };

    while (true) {
        const RawPacket* p = ring_->peek();
        if (p == nullptr) {
            // rx_done_ is set only after the receive thread has been joined,
            // so once it is true no further push can begin. Peeking again
            // after reading it therefore sees the final state -- without that
            // second look, a packet pushed between the first peek and the
            // flag read would be abandoned.
            if (rx_done_.load(std::memory_order_acquire) &&
                ring_->peek() == nullptr) {
                break;
            }
            std::this_thread::yield();
            continue;
        }

        // Read in place: the slot is the buffer recv() wrote into, so nothing
        // is copied between the kernel and the book.
        mold_.on_packet(p->bytes, p->len, deliver);
        ring_->consume();
    }
}

}  // namespace feed
