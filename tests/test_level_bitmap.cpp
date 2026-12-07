#include <gtest/gtest.h>

#include <random>
#include <stdexcept>
#include <vector>

#include "engine/level_bitmap.hpp"
#include "engine/order_book.hpp"

namespace {

using engine::LevelBitmap;

TEST(LevelBitmap, EmptyHasNoHighestOrLowest) {
    LevelBitmap b(2000);
    EXPECT_EQ(b.highest(), LevelBitmap::npos);
    EXPECT_EQ(b.lowest(), LevelBitmap::npos);
}

TEST(LevelBitmap, SingleBitIsBothHighestAndLowest) {
    LevelBitmap b(2000);
    b.set(137);
    EXPECT_EQ(b.highest(), 137u);
    EXPECT_EQ(b.lowest(), 137u);
}

TEST(LevelBitmap, BitZeroIsNotConfusedWithEmpty) {
    LevelBitmap b(2000);
    b.set(0);
    EXPECT_EQ(b.lowest(), 0u);
    EXPECT_EQ(b.highest(), 0u);
}

TEST(LevelBitmap, FindsExtremesAcrossWordBoundaries) {
    // 0 is in word 0, 1999 is in word 31. Both levels of the bitmap have to
    // be consulted to get these right.
    LevelBitmap b(2000);
    b.set(0);
    b.set(64);     // first bit of word 1
    b.set(63);     // last bit of word 0
    b.set(1999);
    EXPECT_EQ(b.lowest(), 0u);
    EXPECT_EQ(b.highest(), 1999u);
}

TEST(LevelBitmap, ClearingTheExtremeExposesTheNextOne) {
    LevelBitmap b(2000);
    b.set(10);
    b.set(500);
    b.set(1500);
    EXPECT_EQ(b.highest(), 1500u);
    b.clear(1500);
    EXPECT_EQ(b.highest(), 500u);
    b.clear(500);
    EXPECT_EQ(b.highest(), 10u);
    EXPECT_EQ(b.lowest(), 10u);
    b.clear(10);
    EXPECT_EQ(b.highest(), LevelBitmap::npos);
    EXPECT_EQ(b.lowest(), LevelBitmap::npos);
}

TEST(LevelBitmap, SummaryBitSurvivesWhileItsWordStillHasBits) {
    // Both bits live in word 1. Clearing one must NOT drop the summary bit,
    // or the other becomes invisible.
    LevelBitmap b(2000);
    b.set(64);
    b.set(100);
    b.clear(64);
    EXPECT_EQ(b.lowest(), 100u);
    EXPECT_EQ(b.highest(), 100u);
}

TEST(LevelBitmap, SettingTheSameBitTwiceIsIdempotent) {
    LevelBitmap b(2000);
    b.set(42);
    b.set(42);
    b.clear(42);
    EXPECT_EQ(b.highest(), LevelBitmap::npos);
}

TEST(LevelBitmap, CapacityLimitIsReported) {
    EXPECT_TRUE(LevelBitmap::fits(2000));
    EXPECT_TRUE(LevelBitmap::fits(10000));      // the benchmark window
    EXPECT_TRUE(LevelBitmap::fits(262144));
    EXPECT_FALSE(LevelBitmap::fits(262145));
}

TEST(LevelBitmap, WorksAcrossTheSecondSummaryLevel) {
    // 10000 levels needs 157 level-0 words and 3 level-1 words, so bit 0 and
    // bit 9999 sit under different level-1 words. Both summary levels have to
    // be walked correctly to find them.
    LevelBitmap b(10000);
    b.set(0);
    b.set(4096);     // first bit under level-1 word 1
    b.set(9999);
    EXPECT_EQ(b.lowest(), 0u);
    EXPECT_EQ(b.highest(), 9999u);
    b.clear(9999);
    EXPECT_EQ(b.highest(), 4096u);
    b.clear(0);
    EXPECT_EQ(b.lowest(), 4096u);
}

TEST(LevelBitmap, MatchesALinearScanUnderRandomChurn) {
    // Differential test against the brute-force scan this replaced. The two
    // levels of indirection are easy to get subtly wrong in a way that only
    // shows up for particular bit patterns.
    constexpr std::size_t kLevels = 10000;   // the real benchmark window
    LevelBitmap b(kLevels);
    std::vector<char> ref(kLevels, 0);

    std::mt19937_64 rng(777);
    std::uniform_int_distribution<std::size_t> pick(0, kLevels - 1);

    for (int step = 0; step < 200000; ++step) {
        const std::size_t i = pick(rng);
        if (ref[i] != 0) {
            b.clear(i);
            ref[i] = 0;
        } else {
            b.set(i);
            ref[i] = 1;
        }

        // Brute force: walk the array from each end.
        std::size_t want_low = LevelBitmap::npos;
        for (std::size_t k = 0; k < kLevels; ++k) {
            if (ref[k] != 0) { want_low = k; break; }
        }
        std::size_t want_high = LevelBitmap::npos;
        for (std::size_t k = kLevels; k > 0; --k) {
            if (ref[k - 1] != 0) { want_high = k - 1; break; }
        }

        ASSERT_EQ(b.lowest(), want_low) << "step " << step;
        ASSERT_EQ(b.highest(), want_high) << "step " << step;
    }
}

TEST(OrderBook, RejectsAPriceWindowWiderThanTheBitmap) {
    EXPECT_NO_THROW(engine::OrderBook(100, 10000, 16));
    EXPECT_THROW(engine::OrderBook(100, 262145, 16), std::invalid_argument);
}

// ------------------------------------------- walking outward from a level

TEST(LevelBitmap, DirectionalScansOnAnEmptyBitmap) {
    LevelBitmap b(10000);
    EXPECT_EQ(b.highest_below(500), LevelBitmap::npos);
    EXPECT_EQ(b.lowest_above(500), LevelBitmap::npos);
    EXPECT_EQ(b.highest_below(0), LevelBitmap::npos);
}

TEST(LevelBitmap, ScansAreStrictSoTheyDoNotReturnTheirOwnPosition) {
    LevelBitmap b(10000);
    b.set(100);
    EXPECT_EQ(b.highest_below(100), LevelBitmap::npos);   // nothing strictly below
    EXPECT_EQ(b.lowest_above(100), LevelBitmap::npos);    // nothing strictly above
    EXPECT_EQ(b.highest_below(101), 100u);
    EXPECT_EQ(b.lowest_above(99), 100u);
}

TEST(LevelBitmap, WalksOutwardAcrossGaps) {
    // The reason these exist: the distance to the next level must not matter.
    LevelBitmap b(10000);
    for (std::size_t i : {7u, 8u, 63u, 64u, 500u, 4096u, 9999u}) b.set(i);

    // downward from the top
    std::size_t at = b.highest();
    EXPECT_EQ(at, 9999u);
    at = b.highest_below(at); EXPECT_EQ(at, 4096u);
    at = b.highest_below(at); EXPECT_EQ(at, 500u);
    at = b.highest_below(at); EXPECT_EQ(at, 64u);
    at = b.highest_below(at); EXPECT_EQ(at, 63u);
    at = b.highest_below(at); EXPECT_EQ(at, 8u);
    at = b.highest_below(at); EXPECT_EQ(at, 7u);
    EXPECT_EQ(b.highest_below(at), LevelBitmap::npos);

    // and upward from the bottom
    at = b.lowest();
    EXPECT_EQ(at, 7u);
    at = b.lowest_above(at); EXPECT_EQ(at, 8u);
    at = b.lowest_above(at); EXPECT_EQ(at, 63u);
    at = b.lowest_above(at); EXPECT_EQ(at, 64u);
    at = b.lowest_above(at); EXPECT_EQ(at, 500u);
    at = b.lowest_above(at); EXPECT_EQ(at, 4096u);
    at = b.lowest_above(at); EXPECT_EQ(at, 9999u);
    EXPECT_EQ(b.lowest_above(at), LevelBitmap::npos);
}

TEST(LevelBitmap, DirectionalScansMatchBruteForceUnderRandomChurn) {
    // The masking at three levels is easy to get subtly wrong -- an off-by-one
    // in a mask only shows up at a word or summary boundary.
    constexpr std::size_t kLevels = 10000;
    LevelBitmap b(kLevels);
    std::vector<char> ref(kLevels, 0);

    std::mt19937_64 rng(31337);
    std::uniform_int_distribution<std::size_t> pick(0, kLevels - 1);

    for (int step = 0; step < 4000; ++step) {
        const std::size_t i = pick(rng);
        if (ref[i] != 0) { b.clear(i); ref[i] = 0; } else { b.set(i); ref[i] = 1; }

        // Probe boundaries as well as random positions: 0, 63/64, 4095/4096
        // are where the three levels of masking meet.
        for (std::size_t probe : {std::size_t{0}, std::size_t{1}, std::size_t{63},
                                  std::size_t{64}, std::size_t{65},
                                  std::size_t{4095}, std::size_t{4096},
                                  pick(rng), pick(rng), kLevels - 1}) {
            std::size_t want_below = LevelBitmap::npos;
            for (std::size_t k = probe; k > 0; --k) {
                if (ref[k - 1] != 0) { want_below = k - 1; break; }
            }
            std::size_t want_above = LevelBitmap::npos;
            for (std::size_t k = probe + 1; k < kLevels; ++k) {
                if (ref[k] != 0) { want_above = k; break; }
            }
            ASSERT_EQ(b.highest_below(probe), want_below)
                << "step " << step << " probe " << probe;
            ASSERT_EQ(b.lowest_above(probe), want_above)
                << "step " << step << " probe " << probe;
        }
    }
}

}  // namespace
