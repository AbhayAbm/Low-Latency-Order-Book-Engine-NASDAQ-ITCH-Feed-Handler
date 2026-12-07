#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "feed/itch.hpp"

// MoldUDP64, the transport NASDAQ wraps ITCH in for UDP delivery.
//
// Layout, cross-checked against the NASDAQ v1.00 specification and Wireshark's
// dissector (epan/dissectors/packet-moldudp64.c):
//
//   offset  0   session    10 bytes, ASCII
//   offset 10   sequence    8 bytes, big-endian -- the sequence number of the
//                           FIRST message in this packet; the rest follow on
//   offset 18   count       2 bytes, big-endian
//   offset 20   message blocks: [2-byte big-endian length][data] * count
//
// A message block's length counts the data only, not the two length bytes --
// so everything from offset 20 onward is exactly the stream layout that
// BookBuilder::run() already walks.
//
// The point of the protocol is the sequence number. UDP may drop, duplicate
// and reorder, and the sequence number is the only way to notice. Recovery
// proper means asking a separate retransmission server over TCP, which we have
// no counterpart for, so gaps here are counted and resynced rather than
// repaired -- loud, never silent.
namespace feed {

inline constexpr std::size_t  kMoldHeaderLen    = 20;
inline constexpr std::size_t  kMoldSessionLen   = 10;
inline constexpr std::uint16_t kMoldHeartbeat   = 0x0000;
inline constexpr std::uint16_t kMoldEndOfSession = 0xFFFF;

struct MoldHeader {
    const unsigned char* session{};   // 10 bytes, not null terminated
    std::uint64_t sequence{};
    std::uint16_t count{};
};

inline MoldHeader decode_mold_header(const unsigned char* p) {
    return MoldHeader{.session  = p,
                      .sequence = be64(p + kMoldSessionLen),
                      .count    = be16(p + kMoldSessionLen + 8)};
}

struct MoldStats {
    std::uint64_t packets{};
    std::uint64_t heartbeats{};
    std::uint64_t end_of_session{};
    std::uint64_t requests{};          // count > 0 but no blocks; we should never see one

    std::uint64_t messages_delivered{};
    std::uint64_t duplicates_skipped{};  // messages we had already seen

    // --- loss ---
    std::uint64_t gaps{};              // how many times a jump was seen
    std::uint64_t messages_missed{};   // total messages those jumps skipped

    // --- malformed ---
    std::uint64_t short_packets{};     // smaller than the 20-byte header
    std::uint64_t count_mismatches{};  // blocks found disagreed with the stated count
    std::uint64_t truncated_blocks{};  // a block ran past the end of the packet
    std::uint64_t session_changes{};   // the session id changed mid-stream
};

// Tracks one MoldUDP64 session: which sequence number comes next, and what was
// lost. Not thread safe -- it belongs to whichever thread consumes packets.
class MoldSession {
public:
    // Hands every message that is new and in order to fn(const unsigned char*,
    // std::size_t), in sequence order. Duplicates are dropped, gaps are
    // counted and skipped over.
    template <typename Fn>
    void on_packet(const unsigned char* p, std::size_t n, Fn&& fn) {
        ++stats_.packets;

        if (n < kMoldHeaderLen) {
            ++stats_.short_packets;
            return;
        }

        const MoldHeader h = decode_mold_header(p);
        note_session(h);

        if (h.count == kMoldEndOfSession) {
            ++stats_.end_of_session;
            return;
        }
        if (h.count == kMoldHeartbeat) {
            ++stats_.heartbeats;
            // A heartbeat states the NEXT expected sequence number. It is the
            // only way to learn that the last packet of a burst was lost:
            // nothing later arrives to reveal the hole.
            adopt_or_count_gap(h.sequence);
            return;
        }
        if (n == kMoldHeaderLen) {
            // Stated a message count but carried no blocks: that is a
            // retransmission request, which travels upstream. A listener
            // receiving one means something is misconfigured.
            ++stats_.requests;
            return;
        }

        // A jump forward means messages were lost. Count them before resyncing;
        // without a retransmission server there is nothing else to be done.
        adopt_or_count_gap(h.sequence);

        // Messages in this packet are numbered h.sequence, +1, +2 ... Anything
        // below expected_ has already been applied, so a packet may be wholly
        // old, wholly new, or overlap the boundary.
        std::size_t at = kMoldHeaderLen;
        std::uint64_t seq = h.sequence;
        std::uint16_t found = 0;

        while (found < h.count) {
            if (at + 2 > n) break;
            const std::size_t len = be16(p + at);
            if (at + 2 + len > n) {
                ++stats_.truncated_blocks;
                break;
            }
            ++found;

            if (seq < expected_) {
                ++stats_.duplicates_skipped;
            } else {
                fn(p + at + 2, len);
                ++stats_.messages_delivered;
                expected_ = seq + 1;
            }

            at += 2 + len;
            ++seq;
        }

        if (found != h.count) ++stats_.count_mismatches;
    }

    std::uint64_t expected() const { return expected_; }
    const MoldStats& stats() const { return stats_; }

    // The session id as a trimmed string, empty until a packet has arrived.
    const std::string& session() const { return session_; }

private:
    // Sequence numbers begin wherever the feed says they do -- MoldUDP64
    // numbers from 1, and a listener joining a live multicast group starts
    // mid-day at whatever is current. So the first sequence seen is adopted as
    // the baseline; only a jump after that is loss.
    void adopt_or_count_gap(std::uint64_t sequence) {
        if (!started_) {
            started_ = true;
            expected_ = sequence;
            return;
        }
        if (sequence > expected_) {
            ++stats_.gaps;
            stats_.messages_missed += sequence - expected_;
            expected_ = sequence;
        }
    }

    void note_session(const MoldHeader& h) {
        std::string s(reinterpret_cast<const char*>(h.session), kMoldSessionLen);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
        if (session_.empty()) {
            session_ = std::move(s);
        } else if (session_ != s) {
            // A different session means the feed restarted, so sequence
            // numbers begin again and the next one seen becomes the baseline.
            ++stats_.session_changes;
            session_ = std::move(s);
            expected_ = 0;
            started_ = false;
        }
    }

    std::uint64_t expected_{0};
    bool started_{false};
    std::string session_;
    MoldStats stats_;
};

}  // namespace feed
