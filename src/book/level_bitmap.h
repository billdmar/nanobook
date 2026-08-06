// ===========================================================================
// level_bitmap.h — two-level occupancy bitmap for O(1) top-of-book.
//
// The fast book's dense price ladder needs "highest occupied offset" (best bid)
// and "lowest occupied offset" (best ask) in O(1). A single mutable cursor that
// walks the array is fragile: when a side empties, or when a far transient level
// is added above a stable near level and then cancelled, the walk re-scans the
// whole empty gap on every query — an O(ladder_width) cliff that violates the
// book_api.h "best_bid/best_ask must be O(1)" contract (found in review).
//
// A hierarchical bitmap fixes it structurally: bit `off` is set iff that price
// level is non-empty. A two-level summary (a bit per 64-bit word of the base
// level) turns find-highest / find-lowest into a bounded handful of
// count-leading/trailing-zero ops — O(1) regardless of how sparse the band is.
// The band caps at 2^16 offsets, so the base level is <= 1024 words and the
// summary <= 16 words; both are tiny and cache-resident.
// ===========================================================================
#ifndef NANOBOOK_BOOK_LEVEL_BITMAP_H
#define NANOBOOK_BOOK_LEVEL_BITMAP_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace nanobook {

class LevelBitmap {
 public:
  static constexpr std::size_t kNoBit = ~std::size_t{0};

  LevelBitmap() = default;
  explicit LevelBitmap(std::size_t num_bits) { resize(num_bits); }

  /// (Re)size to hold `num_bits` and clear all bits. Cold path (book construct /
  /// band grow). `num_bits` need not be a multiple of 64.
  void resize(std::size_t num_bits) {
    const std::size_t words = (num_bits + 63) / 64;
    const std::size_t summary_words = (words + 63) / 64;
    l0_.assign(words, 0);
    l1_.assign(summary_words, 0);
  }

  void set(std::size_t bit) noexcept {
    const std::size_t w = bit >> 6;
    l0_[w] |= (std::uint64_t{1} << (bit & 63));
    l1_[w >> 6] |= (std::uint64_t{1} << (w & 63));  // mark the word as non-empty
  }

  void clear(std::size_t bit) noexcept {
    const std::size_t w = bit >> 6;
    l0_[w] &= ~(std::uint64_t{1} << (bit & 63));
    if (l0_[w] == 0) l1_[w >> 6] &= ~(std::uint64_t{1} << (w & 63));  // word now empty
  }

  [[nodiscard]] bool test(std::size_t bit) const noexcept {
    return (l0_[bit >> 6] >> (bit & 63)) & 1u;
  }

  /// Highest set bit, or kNoBit if none. O(1): scan the summary from the top for
  /// a non-empty word, then pick the highest set bit within it.
  [[nodiscard]] std::size_t highest() const noexcept {
    for (std::size_t s = l1_.size(); s-- > 0;) {
      if (l1_[s] == 0) continue;
      const std::size_t w = (s << 6) + top_bit(l1_[s]);
      return (w << 6) + top_bit(l0_[w]);
    }
    return kNoBit;
  }

  /// Lowest set bit, or kNoBit if none. O(1) by the mirror of highest().
  [[nodiscard]] std::size_t lowest() const noexcept {
    for (std::size_t s = 0; s < l1_.size(); ++s) {
      if (l1_[s] == 0) continue;
      const std::size_t w = (s << 6) + bottom_bit(l1_[s]);
      return (w << 6) + bottom_bit(l0_[w]);
    }
    return kNoBit;
  }

 private:
  // Index of the highest / lowest set bit of a non-zero word (0..63).
  static std::size_t top_bit(std::uint64_t x) noexcept {
    return 63 - static_cast<std::size_t>(__builtin_clzll(x));
  }
  static std::size_t bottom_bit(std::uint64_t x) noexcept {
    return static_cast<std::size_t>(__builtin_ctzll(x));
  }

  std::vector<std::uint64_t> l0_;  // one bit per ladder offset
  std::vector<std::uint64_t> l1_;  // one bit per l0_ word (non-empty summary)
};

}  // namespace nanobook

#endif  // NANOBOOK_BOOK_LEVEL_BITMAP_H
