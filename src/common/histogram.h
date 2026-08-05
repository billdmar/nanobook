// ===========================================================================
// histogram.h — a log-linear latency histogram for nanosecond samples.
//
// A log-linear latency histogram for nanosecond samples: cheap O(1) record on
// the hot path, percentile queries (p50/p90/p99/p99.9/max) on the cold path.
//
// Design: buckets are grouped by power-of-two magnitude ("bins"), and each bin
// is split linearly into `kSubBuckets` sub-buckets. This gives roughly constant
// RELATIVE error across many orders of magnitude (tens of ns to seconds) at
// fixed memory — the standard HdrHistogram idea, kept minimal and dependency
// free. We report percentiles (never means) because latency tails are what
// matter for HFT; see docs/PERF.md for the coordinated-omission caveat.
// ===========================================================================
#ifndef NANOBOOK_COMMON_HISTOGRAM_H
#define NANOBOOK_COMMON_HISTOGRAM_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace nanobook {

class Histogram {
public:
  static constexpr int kSubBucketBits = 4;                 // 16 linear sub-buckets/bin
  static constexpr int kSubBuckets = 1 << kSubBucketBits;  // relative error ~1/16
  static constexpr int kNumBins = 64;                      // covers up to 2^63 ns
  static constexpr std::size_t kNumBuckets =
      static_cast<std::size_t>(kNumBins) * kSubBuckets;

  /// Record one sample (nanoseconds). O(1), no allocation — hot-path safe.
  void record(std::uint64_t value) noexcept {
    ++count_;
    sum_ += value;
    if (value > max_) max_ = value;
    if (value < min_) min_ = value;
    ++buckets_[bucket_index(value)];
  }

  /// Merge another histogram into this one (for per-thread aggregation).
  void merge(const Histogram& other) noexcept {
    for (std::size_t i = 0; i < kNumBuckets; ++i) buckets_[i] += other.buckets_[i];
    count_ += other.count_;
    sum_ += other.sum_;
    if (other.max_ > max_) max_ = other.max_;
    if (other.count_ && other.min_ < min_) min_ = other.min_;
  }

  /// Value at the given percentile in [0,100]. Returns 0 if empty.
  [[nodiscard]] std::uint64_t percentile(double p) const noexcept {
    if (count_ == 0) return 0;
    const std::uint64_t rank =
        static_cast<std::uint64_t>((p / 100.0) * static_cast<double>(count_) + 0.5);
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < kNumBuckets; ++i) {
      cumulative += buckets_[i];
      if (cumulative >= rank) return bucket_upper_bound(i);
    }
    return max_;
  }

  [[nodiscard]] std::uint64_t p50() const noexcept { return percentile(50.0); }
  [[nodiscard]] std::uint64_t p90() const noexcept { return percentile(90.0); }
  [[nodiscard]] std::uint64_t p99() const noexcept { return percentile(99.0); }
  [[nodiscard]] std::uint64_t p999() const noexcept { return percentile(99.9); }
  [[nodiscard]] std::uint64_t max() const noexcept { return count_ ? max_ : 0; }
  [[nodiscard]] std::uint64_t min() const noexcept { return count_ ? min_ : 0; }
  [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
  [[nodiscard]] double mean() const noexcept {
    return count_ ? static_cast<double>(sum_) / static_cast<double>(count_) : 0.0;
  }

  void reset() noexcept { *this = Histogram{}; }

private:
  // bit_width(v) — index of the highest set bit + 1 (0 for v == 0).
  static int bit_width(std::uint64_t v) noexcept {
    int w = 0;
    while (v) { ++w; v >>= 1; }
    return w;
  }

  // Map a value to its bucket. Small values (< 2*kSubBuckets) land in the linear
  // region 1:1; larger values pick a power-of-two bin plus a linear sub-bucket.
  static std::size_t bucket_index(std::uint64_t value) noexcept {
    if (value < static_cast<std::uint64_t>(kSubBuckets) * 2) {
      return static_cast<std::size_t>(value);
    }
    const int msb = bit_width(value) - 1;              // magnitude
    const int bin = msb - kSubBucketBits;              // bins start above linear region
    const std::uint64_t sub =
        (value >> bin) & (static_cast<std::uint64_t>(kSubBuckets) - 1);
    std::size_t idx =
        static_cast<std::size_t>(bin + 1) * kSubBuckets + static_cast<std::size_t>(sub);
    if (idx >= kNumBuckets) idx = kNumBuckets - 1;
    return idx;
  }

  // Upper bound (inclusive) of the value range that maps to bucket `idx`.
  // Inverts bucket_index: a log-region bucket (bin, sub) covers
  //   [2^(bin+SBB) + sub*2^bin, +2^bin), so its inclusive upper bound is
  //   2^(bin+SBB) + (sub+1)*2^bin - 1.
  static std::uint64_t bucket_upper_bound(std::size_t idx) noexcept {
    if (idx < static_cast<std::size_t>(kSubBuckets) * 2) {
      return static_cast<std::uint64_t>(idx);
    }
    const std::size_t bin = idx / kSubBuckets - 1;
    const std::size_t sub = idx % kSubBuckets;
    const std::uint64_t lower =
        (std::uint64_t{1} << (bin + kSubBucketBits)) + (static_cast<std::uint64_t>(sub) << bin);
    return lower + (std::uint64_t{1} << bin) - 1;
  }

  std::array<std::uint64_t, kNumBuckets> buckets_{};
  std::uint64_t count_ = 0;
  std::uint64_t sum_ = 0;
  std::uint64_t max_ = 0;
  std::uint64_t min_ = std::numeric_limits<std::uint64_t>::max();
};

}  // namespace nanobook

#endif  // NANOBOOK_COMMON_HISTOGRAM_H
