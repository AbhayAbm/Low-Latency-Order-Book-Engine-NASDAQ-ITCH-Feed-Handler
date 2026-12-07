#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace engine {

// Which price levels are non-empty, as a three-level bitmap.
//
// Level 0 holds one bit per price level. Each bit of level 1 says "that word
// of level 0 has at least one bit set", and each bit of the single level-2
// word says the same about a word of level 1. Finding the best price is then
// three loads and three count-leading-zero instructions, whatever the width
// of the price window.
//
// This is not about the mean. A linear scan of the price array costs 0.07
// steps per operation on the simulated stream, because half of all rescans
// find a non-empty level on their first step. It is about the worst case,
// which was hundreds of steps and grew with the window width.
//
// Capacity: one level-2 word indexes 64 level-1 words, each indexing 64
// level-0 words of 64 bits -- 64^3 = 262,144 price levels. fits() must be
// checked before construction: beyond that limit the & 63 masks keep every
// shift defined but make level-1 word 64 alias word 0, which is a silent
// wrong answer rather than a crash.
class LevelBitmap {
public:
    static constexpr std::size_t npos = std::numeric_limits<std::size_t>::max();
    static constexpr std::size_t kMaxLevels = 64 * 64 * 64;

    explicit LevelBitmap(std::size_t level_count)
        : l0_(words_for(level_count), 0), l1_(words_for(l0_.size()), 0) {}

    static bool fits(std::size_t level_count) { return level_count <= kMaxLevels; }

    void set(std::size_t i) {
        const std::size_t w0 = i >> 6;
        const std::size_t w1 = w0 >> 6;
        l0_[w0] |= bit(i & 63);
        l1_[w1] |= bit(w0 & 63);
        l2_ |= bit(w1 & 63);
    }

    void clear(std::size_t i) {
        const std::size_t w0 = i >> 6;
        l0_[w0] &= ~bit(i & 63);
        // A summary bit only drops once the level below it is completely empty.
        if (l0_[w0] != 0) return;
        const std::size_t w1 = w0 >> 6;
        l1_[w1] &= ~bit(w0 & 63);
        if (l1_[w1] != 0) return;
        l2_ &= ~bit(w1 & 63);
    }

    // Highest set bit, i.e. the best bid. npos if nothing is set.
    std::size_t highest() const {
        if (l2_ == 0) return npos;
        const std::size_t w1 = top(l2_);
        const std::size_t w0 = (w1 << 6) + top(l1_[w1]);
        return (w0 << 6) + top(l0_[w0]);
    }

    // Lowest set bit, i.e. the best ask. npos if nothing is set.
    std::size_t lowest() const {
        if (l2_ == 0) return npos;
        const std::size_t w1 = bottom(l2_);
        const std::size_t w0 = (w1 << 6) + bottom(l1_[w1]);
        return (w0 << 6) + bottom(l0_[w0]);
    }

    // Nearest set bit strictly below i, or npos. Walking the book outward
    // from the best price needs this: highest() answers only the first step.
    //
    // Same three loads as highest(), with a mask at each level to discard the
    // bits at or above i. The cost does not depend on how far the next level
    // is, which is the whole point -- a tick-by-tick walk would reintroduce
    // the linear scan this bitmap replaced.
    std::size_t highest_below(std::size_t i) const {
        if (i == 0) return npos;
        const std::size_t j = i - 1;          // the highest position allowed
        const std::size_t w0 = j >> 6;
        if (w0 >= l0_.size()) return highest();   // i is past the end

        // Within j's own word, keep only bits at or below j.
        if (const std::uint64_t word = l0_[w0] & bits_up_to(j & 63); word != 0) {
            return (w0 << 6) + top(word);
        }
        // Otherwise the highest non-empty level-0 word strictly below w0.
        const std::size_t w1 = w0 >> 6;
        if (const std::uint64_t s = l1_[w1] & bits_below(w0 & 63); s != 0) {
            const std::size_t found = (w1 << 6) + top(s);
            return (found << 6) + top(l0_[found]);
        }
        // Otherwise the highest non-empty level-1 word strictly below w1.
        if (const std::uint64_t s2 = l2_ & bits_below(w1); s2 != 0) {
            const std::size_t w1f = top(s2);
            const std::size_t found = (w1f << 6) + top(l1_[w1f]);
            return (found << 6) + top(l0_[found]);
        }
        return npos;
    }

    // Nearest set bit strictly above i, or npos. The mirror of the above.
    std::size_t lowest_above(std::size_t i) const {
        const std::size_t j = i + 1;
        const std::size_t w0 = j >> 6;
        if (w0 >= l0_.size()) return npos;

        if (const std::uint64_t word = l0_[w0] & bits_from(j & 63); word != 0) {
            return (w0 << 6) + bottom(word);
        }
        const std::size_t w1 = w0 >> 6;
        if (const std::uint64_t s = l1_[w1] & bits_above(w0 & 63); s != 0) {
            const std::size_t found = (w1 << 6) + bottom(s);
            return (found << 6) + bottom(l0_[found]);
        }
        if (const std::uint64_t s2 = l2_ & bits_above(w1); s2 != 0) {
            const std::size_t w1f = bottom(s2);
            const std::size_t found = (w1f << 6) + bottom(l1_[w1f]);
            return (found << 6) + bottom(l0_[found]);
        }
        return npos;
    }

private:
    static std::uint64_t bit(std::size_t n) { return std::uint64_t{1} << n; }

    // Bit masks. Each is written to avoid shifting by 64, which is undefined.
    static std::uint64_t bits_up_to(std::size_t b) {      // bits 0..b
        return b >= 63 ? ~std::uint64_t{0} : (bit(b + 1) - 1);
    }
    static std::uint64_t bits_below(std::size_t b) {       // bits 0..b-1
        return b == 0 ? 0 : (bit(b) - 1);
    }
    static std::uint64_t bits_from(std::size_t b) {        // bits b..63
        return ~std::uint64_t{0} << b;
    }
    static std::uint64_t bits_above(std::size_t b) {       // bits b+1..63
        return b >= 63 ? 0 : (~std::uint64_t{0} << (b + 1));
    }
    static std::size_t words_for(std::size_t bits) { return (bits + 63) / 64; }

    // Index of the highest / lowest set bit of a non-zero word.
    static std::size_t top(std::uint64_t w) {
        return 63 - static_cast<std::size_t>(std::countl_zero(w));
    }
    static std::size_t bottom(std::uint64_t w) {
        return static_cast<std::size_t>(std::countr_zero(w));
    }

    std::vector<std::uint64_t> l0_;   // one bit per price level
    std::vector<std::uint64_t> l1_;   // one bit per level-0 word
    std::uint64_t l2_{0};             // one bit per level-1 word
};

}  // namespace engine
