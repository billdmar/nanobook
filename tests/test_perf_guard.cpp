// ===========================================================================
// test_perf_guard.cpp — machine-independent performance-regression guard.
//
// Absolute nanosecond numbers depend on the machine and belong in the
// benchmarks (apps/bench) + docs/PERF.md. What this test locks down instead are
// the performance RELATIONSHIPS that must hold for the design to be doing its
// job, expressed as ratios so they hold on any machine and in CI:
//
//   1. The fast hybrid-ladder book (v3) stays in the same ballpark as the
//      std::map reference (v1) at building a book. v3 wins decisively on mixed
//      lookup/cancel/top-of-book flow and on tail behavior (see docs/PERF.md),
//      not necessarily on pure add-only; this guard is a blow-up tripwire — if a
//      regression reintroduces per-op allocation or a tree walk, v3 would become
//      many times slower than the reference and the loose 10x bound would trip.
//   2. Top-of-book (best_bid/best_ask) is ~O(1): its per-op cost does not grow
//      with book depth. We measure it at two very different depths and require
//      the deeper book to be no worse than a small constant factor — catching a
//      regression to a linear scan (the exact bug the occupancy bitmap fixed).
//
// Margins are deliberately loose (the assertions are ~5-10x away from the
// observed ratios) so the test is a regression tripwire, not a flaky
// micro-measurement. It is not a benchmark; see apps/bench for real numbers.
// ===========================================================================
#include "book/order_book.h"
#include "common/clock.h"
#include "common/types.h"

#include "ref_book.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <type_traits>

namespace nanobook {
namespace {

Side side_for(OrderId id) noexcept { return (id & 1u) ? Side::Buy : Side::Sell; }
Price price_for(OrderId id, Price levels) noexcept {
  return 100'000 + static_cast<Price>(id % static_cast<OrderId>(levels));
}

// Make a book pre-sized for `n` orders when the type supports it, so we time
// STEADY-STATE inserts (the design claim in docs/PERF.md), not one-off cold
// growth. RefBook has no capacity ctor (std::map grows as designed).
template <class B>
B make_sized(std::size_t n, Price levels) {
  if constexpr (std::is_same_v<B, OrderBook>) {
    return B(/*pool_capacity=*/n + n / 2, /*initial_ticks=*/static_cast<std::size_t>(levels) * 4);
  } else {
    (void)n;
    (void)levels;
    return B{};
  }
}

// Best-of-a-few wall-time (ns) to add `n` orders into a fresh, pre-sized book.
template <class B>
std::uint64_t time_build_ns(std::size_t n, Price levels) {
  std::uint64_t best = ~std::uint64_t{0};
  for (int rep = 0; rep < 3; ++rep) {
    B book = make_sized<B>(n, levels);
    const std::uint64_t t0 = now_ns();
    for (std::size_t i = 0; i < n; ++i) {
      const OrderId id = static_cast<OrderId>(i + 1);
      book.add(id, side_for(id), price_for(id, levels), 100u);
    }
    const std::uint64_t t1 = now_ns();
    volatile Price sink = book.best_bid();
    (void)sink;
    best = (t1 - t0) < best ? (t1 - t0) : best;
  }
  return best;
}

// Best-of-N ns to perform `queries` top-of-book reads on a book already holding
// `depth` distinct price levels. Tests O(1)-ness of best_bid/best_ask.
std::uint64_t time_tob_ns(std::size_t queries, Price depth) {
  OrderBook book;
  for (OrderId i = 1; i <= static_cast<OrderId>(depth) * 2; ++i) {
    book.add(i, side_for(i), price_for(i, depth), 100u);
  }
  volatile Price warm = book.best_bid();
  (void)warm;
  std::uint64_t best = ~std::uint64_t{0};
  for (int rep = 0; rep < 3; ++rep) {
    const std::uint64_t t0 = now_ns();
    Price acc = 0;
    for (std::size_t q = 0; q < queries; ++q) {
      acc += (q & 1u) ? book.best_bid() : book.best_ask();
    }
    const std::uint64_t t1 = now_ns();
    volatile Price sink = acc;
    (void)sink;
    best = (t1 - t0) < best ? (t1 - t0) : best;
  }
  return best;
}

// The fast book's steady-state add stays in the same ballpark as the std::map
// reference (it wins decisively on mixed lookup/cancel/ToB workloads and on
// tail behavior, not necessarily on pure add-only — see docs/PERF.md). This
// guard is a blow-up tripwire: if a regression makes a pre-sized v3 add many
// times slower than the reference, the hybrid ladder / pool / index has broken.
// The margin is deliberately loose (10x) so it never flakes on a busy machine.
TEST(PerfGuard, FastBookBuildStaysInBallpark) {
  constexpr std::size_t kN = 200'000;
  constexpr Price kLevels = 512;
  const std::uint64_t v1 = time_build_ns<RefBook>(kN, kLevels);
  const std::uint64_t v3 = time_build_ns<OrderBook>(kN, kLevels);
  ASSERT_GT(v1, 0u);
  ASSERT_GT(v3, 0u);
  EXPECT_LT(v3, v1 * 10) << "pre-sized fast-book add blew up vs the std::map reference; "
                         << "v3=" << v3 << "ns v1=" << v1 << "ns — the ladder/pool/index "
                         << "may have regressed (e.g. per-op reallocation or a linear scan)";
}

// Top-of-book cost must not grow with depth (O(1) via the occupancy bitmap). A
// deep book's per-query cost must stay within a small factor of a shallow one;
// the old walk-cursor regression would have blown this up linearly.
TEST(PerfGuard, TopOfBookIsDepthIndependent) {
  constexpr std::size_t kQ = 1'000'000;
  const std::uint64_t shallow = time_tob_ns(kQ, /*depth=*/8);
  const std::uint64_t deep = time_tob_ns(kQ, /*depth=*/20'000);
  ASSERT_GT(shallow, 0u);
  ASSERT_GT(deep, 0u);
  // Allow a generous 4x for cache effects/noise; a linear scan would be ~1000x.
  EXPECT_LT(deep, shallow * 4) << "top-of-book cost grew with depth (expected O(1)); "
                               << "deep=" << deep << "ns shallow=" << shallow
                               << "ns — a linear-scan regression?";
}

}  // namespace
}  // namespace nanobook
