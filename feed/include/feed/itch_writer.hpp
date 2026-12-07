#pragma once

// Writes a NASDAQ ITCH 5.0 byte stream: each message preceded by its length
// as a 2-byte big-endian number, which is the layout of a NASDAQ day file.
//
// Written independently of the decoder, on purpose. The decoder reads fields
// at offsets; this appends them in order. If either has an offset wrong the
// two disagree and the tests fail.
//
// We have no real ITCH file to test against, so this is how the feed path is
// exercised end to end. It will also be what feeds the UDP tests in M8.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace itch_test {

class Writer {
public:
    const std::vector<unsigned char>& bytes() const { return out_; }
    const unsigned char* data() const { return out_.data(); }
    std::size_t size() const { return out_.size(); }

    void add_order(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                   char side, std::uint32_t shares, const char* sym,
                   std::uint32_t price) {
        std::vector<unsigned char> m;
        header(m, 'A', locate, ts);
        u64(m, ref);
        u8(m, static_cast<unsigned char>(side));
        u32(m, shares);
        alpha8(m, sym);
        u32(m, price);
        emit(m);
    }

    void add_order_mpid(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                        char side, std::uint32_t shares, const char* sym,
                        std::uint32_t price, const char* mpid) {
        std::vector<unsigned char> m;
        header(m, 'F', locate, ts);
        u64(m, ref);
        u8(m, static_cast<unsigned char>(side));
        u32(m, shares);
        alpha8(m, sym);
        u32(m, price);
        for (int i = 0; i < 4; ++i) u8(m, static_cast<unsigned char>(mpid[i]));
        emit(m);
    }

    void executed(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                  std::uint32_t shares, std::uint64_t match) {
        std::vector<unsigned char> m;
        header(m, 'E', locate, ts);
        u64(m, ref);
        u32(m, shares);
        u64(m, match);
        emit(m);
    }

    void executed_with_price(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                             std::uint32_t shares, std::uint64_t match,
                             char printable, std::uint32_t price) {
        std::vector<unsigned char> m;
        header(m, 'C', locate, ts);
        u64(m, ref);
        u32(m, shares);
        u64(m, match);
        u8(m, static_cast<unsigned char>(printable));
        u32(m, price);
        emit(m);
    }

    void cancel(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                std::uint32_t shares) {
        std::vector<unsigned char> m;
        header(m, 'X', locate, ts);
        u64(m, ref);
        u32(m, shares);
        emit(m);
    }

    void del(std::uint16_t locate, std::uint64_t ts, std::uint64_t ref) {
        std::vector<unsigned char> m;
        header(m, 'D', locate, ts);
        u64(m, ref);
        emit(m);
    }

    void replace(std::uint16_t locate, std::uint64_t ts, std::uint64_t old_ref,
                 std::uint64_t new_ref, std::uint32_t shares, std::uint32_t price) {
        std::vector<unsigned char> m;
        header(m, 'U', locate, ts);
        u64(m, old_ref);
        u64(m, new_ref);
        u32(m, shares);
        u32(m, price);
        emit(m);
    }

    void directory(std::uint16_t locate, std::uint64_t ts, const char* sym) {
        std::vector<unsigned char> m;
        header(m, 'R', locate, ts);
        alpha8(m, sym);
        m.resize(39, 0);          // the rest of the directory fields go unused
        emit(m);
    }

    // A message of a type we deliberately skip (Trade, non-cross).
    void trade_print(std::uint16_t locate, std::uint64_t ts) {
        std::vector<unsigned char> m;
        header(m, 'P', locate, ts);
        m.resize(44, 0);
        emit(m);
    }

    // Writes a length prefix that disagrees with the body, to exercise the
    // mismatch check.
    void with_wrong_length(char type, std::uint16_t locate, std::uint64_t ts,
                           std::size_t claimed) {
        std::vector<unsigned char> m;
        header(m, type, locate, ts);
        m.resize(claimed, 0);
        emit(m);
    }

    // A length prefix promising more bytes than follow.
    void truncated_tail(std::size_t claimed, std::size_t actual) {
        u16(out_, static_cast<std::uint16_t>(claimed));
        out_.resize(out_.size() + actual, 0);
    }

private:
    static void u8(std::vector<unsigned char>& b, unsigned char v) { b.push_back(v); }

    static void u16(std::vector<unsigned char>& b, std::uint16_t v) {
        b.push_back(static_cast<unsigned char>(v >> 8));
        b.push_back(static_cast<unsigned char>(v));
    }

    static void u32(std::vector<unsigned char>& b, std::uint32_t v) {
        for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<unsigned char>(v >> s));
    }

    static void u48(std::vector<unsigned char>& b, std::uint64_t v) {
        for (int s = 40; s >= 0; s -= 8) b.push_back(static_cast<unsigned char>(v >> s));
    }

    static void u64(std::vector<unsigned char>& b, std::uint64_t v) {
        for (int s = 56; s >= 0; s -= 8) b.push_back(static_cast<unsigned char>(v >> s));
    }

    // Left justified, right padded with spaces, per the spec's Data Types.
    static void alpha8(std::vector<unsigned char>& b, const char* sym) {
        char buf[8];
        std::memset(buf, ' ', sizeof(buf));
        const std::size_t n = std::strlen(sym);
        std::memcpy(buf, sym, n < 8 ? n : 8);
        b.insert(b.end(), buf, buf + 8);
    }

    static void header(std::vector<unsigned char>& b, char type,
                       std::uint16_t locate, std::uint64_t ts) {
        u8(b, static_cast<unsigned char>(type));
        u16(b, locate);
        u16(b, 0);          // tracking number, unused
        u48(b, ts);
    }

    void emit(const std::vector<unsigned char>& m) {
        u16(out_, static_cast<std::uint16_t>(m.size()));
        out_.insert(out_.end(), m.begin(), m.end());
    }

    std::vector<unsigned char> out_;
};

}  // namespace itch_test
