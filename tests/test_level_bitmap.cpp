// ===========================================================================
// test_level_bitmap.cpp — unit tests for the two-level occupancy bitmap that
// backs the fast book's O(1) top-of-book (src/book/level_bitmap.h).
//
// The bitmap is what makes best_bid()/best_ask() genuinely O(1) regardless of
// how sparse or momentarily-empty a side is, so its highest()/lowest() must be
// exactly correct at the word boundaries, across the summary level, and when a
// side empties and re-fills. These cases mirror the order-book patterns a code
// review flagged as the old cursor's failure modes.
// ===========================================================================
#include "book/level_bitmap.h"

#include <gtest/gtest.h>

#include <random>
#include <set>

namespace nanobook {
namespace {

TEST(LevelBitmap, EmptyHasNoBits) {
  LevelBitmap bm(256);
  EXPECT_EQ(bm.highest(), LevelBitmap::kNoBit);
  EXPECT_EQ(bm.lowest(), LevelBitmap::kNoBit);
  EXPECT_FALSE(bm.test(0));
  EXPECT_FALSE(bm.test(255));
}

TEST(LevelBitmap, SetTestClearSingleBit) {
  LevelBitmap bm(256);
  bm.set(100);
  EXPECT_TRUE(bm.test(100));
  EXPECT_EQ(bm.highest(), 100u);
  EXPECT_EQ(bm.lowest(), 100u);
  bm.clear(100);
  EXPECT_FALSE(bm.test(100));
  EXPECT_EQ(bm.highest(), LevelBitmap::kNoBit);
  EXPECT_EQ(bm.lowest(), LevelBitmap::kNoBit);
}

TEST(LevelBitmap, HighestAndLowestAcrossWords) {
  LevelBitmap bm(4096);
  // Bits chosen to straddle 64-bit word boundaries (63/64/65) and be far apart.
  for (std::size_t b : {63u, 64u, 65u, 200u, 4095u}) bm.set(b);
  EXPECT_EQ(bm.lowest(), 63u);
  EXPECT_EQ(bm.highest(), 4095u);
  bm.clear(4095);
  EXPECT_EQ(bm.highest(), 200u);
  bm.clear(63);
  EXPECT_EQ(bm.lowest(), 64u);
}

TEST(LevelBitmap, WordExactBoundaries) {
  LevelBitmap bm(128);
  bm.set(0);
  bm.set(63);   // top bit of word 0
  bm.set(64);   // bottom bit of word 1
  bm.set(127);  // top bit of word 1
  EXPECT_EQ(bm.lowest(), 0u);
  EXPECT_EQ(bm.highest(), 127u);
  bm.clear(0);
  EXPECT_EQ(bm.lowest(), 63u);
  bm.clear(127);
  EXPECT_EQ(bm.highest(), 64u);
}

// The pattern the order-book review flagged: a stable low bit + a repeatedly
// set-then-cleared high bit. highest() must track it exactly each cycle and
// return to the low bit when the high one clears — no stale state.
TEST(LevelBitmap, FlickerHighBitTracksExactly) {
  LevelBitmap bm(65536);
  bm.set(10);  // stable "near touch"
  for (int i = 0; i < 1000; ++i) {
    bm.set(60000);
    EXPECT_EQ(bm.highest(), 60000u);
    bm.clear(60000);
    EXPECT_EQ(bm.highest(), 10u);  // must fall back to the stable bit, O(1)
  }
}

// Differential check against a std::set oracle over random set/clear ops.
TEST(LevelBitmap, MatchesSetOracleUnderRandomOps) {
  constexpr std::size_t kBits = 8192;
  LevelBitmap bm(kBits);
  std::set<std::size_t> oracle;
  std::mt19937_64 rng(0xBADC0FFEE0DDF00DULL);
  std::uniform_int_distribution<std::size_t> pos(0, kBits - 1);
  for (int i = 0; i < 100000; ++i) {
    const std::size_t b = pos(rng);
    if (oracle.count(b)) {
      bm.clear(b);
      oracle.erase(b);
    } else {
      bm.set(b);
      oracle.insert(b);
    }
    ASSERT_EQ(bm.test(b), oracle.count(b) != 0);
    if (oracle.empty()) {
      ASSERT_EQ(bm.highest(), LevelBitmap::kNoBit);
      ASSERT_EQ(bm.lowest(), LevelBitmap::kNoBit);
    } else {
      ASSERT_EQ(bm.highest(), *oracle.rbegin());
      ASSERT_EQ(bm.lowest(), *oracle.begin());
    }
  }
}

TEST(LevelBitmap, ResizeClears) {
  LevelBitmap bm(256);
  bm.set(100);
  bm.resize(512);
  EXPECT_EQ(bm.highest(), LevelBitmap::kNoBit) << "resize must clear all bits";
  bm.set(400);
  EXPECT_EQ(bm.highest(), 400u);
}

}  // namespace
}  // namespace nanobook
