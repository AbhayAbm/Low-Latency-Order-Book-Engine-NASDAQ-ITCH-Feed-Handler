#pragma once

// Builds MoldUDP64 downstream packets for tests. Written against the layout
// directly rather than by calling the decoder, so a disagreement between the
// two shows up as a failing test.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace mold_test {

using Bytes = std::vector<unsigned char>;

class Packet {
public:
    Packet(const char* session, std::uint64_t sequence, std::uint16_t count) {
        // 10 bytes of session, ASCII, space padded.
        char s[10];
        std::memset(s, ' ', sizeof(s));
        const std::size_t n = std::strlen(session);
        std::memcpy(s, session, n < 10 ? n : 10);
        out_.insert(out_.end(), s, s + 10);
        u64(sequence);
        u16(count);
    }

    // One message block: 2-byte big-endian length, then the data. The length
    // counts the data only.
    Packet& block(const Bytes& data) {
        u16(static_cast<std::uint16_t>(data.size()));
        out_.insert(out_.end(), data.begin(), data.end());
        return *this;
    }

    // A block whose stated length runs past the end of the packet.
    Packet& truncated_block(std::uint16_t claimed, std::size_t actual) {
        u16(claimed);
        out_.resize(out_.size() + actual, 0);
        return *this;
    }

    const Bytes& bytes() const { return out_; }
    const unsigned char* data() const { return out_.data(); }
    std::size_t size() const { return out_.size(); }

private:
    void u16(std::uint16_t v) {
        out_.push_back(static_cast<unsigned char>(v >> 8));
        out_.push_back(static_cast<unsigned char>(v));
    }
    void u64(std::uint64_t v) {
        for (int s = 56; s >= 0; s -= 8) out_.push_back(static_cast<unsigned char>(v >> s));
    }

    Bytes out_;
};

// Convenience: a packet carrying these messages, numbered from `sequence`.
inline Packet data_packet(const char* session, std::uint64_t sequence,
                          const std::vector<Bytes>& messages) {
    Packet p(session, sequence, static_cast<std::uint16_t>(messages.size()));
    for (const Bytes& m : messages) p.block(m);
    return p;
}

inline Packet heartbeat(const char* session, std::uint64_t next_sequence) {
    return Packet(session, next_sequence, 0x0000);
}

inline Packet end_of_session(const char* session, std::uint64_t sequence) {
    return Packet(session, sequence, 0xFFFF);
}

// Stated count but no blocks: a retransmission request, which travels
// upstream. A listener should never receive one.
inline Packet request(const char* session, std::uint64_t sequence,
                      std::uint16_t count) {
    return Packet(session, sequence, count);
}

inline Bytes msg(const std::string& s) { return Bytes(s.begin(), s.end()); }

}  // namespace mold_test
