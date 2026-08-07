// ===========================================================================
// main.cpp — nanobook-perf: hardware-counter view of the book hot loop.
//
// Backs the "cache-conscious" design claims with data. Runs a large book
// workload (add/cancel/top-of-book churn) under Linux hardware performance
// counters and reports cache-miss rate, IPC, and branch-miss rate — for the
// hybrid-ladder book (v3) and the std::map reference (v1), so the cache-behavior
// difference the design is built around is visible, not asserted.
//
// Counters need Linux + PMU access (bare metal). On any other platform, or when
// the kernel denies access, it still runs the workload and prints wall-clock,
// but clearly states the counters are unavailable rather than inventing numbers.
//
// Usage: nanobook-perf [--ops N]   (default 5,000,000)
// ===========================================================================
#include "book/order_book.h"
#include "common/clock.h"
#include "common/types.h"
#include "perf_counters.h"

#include "../../tests/ref_book.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <type_traits>

namespace {

using nanobook::now_ns;
using nanobook::OrderBook;
using nanobook::OrderId;
using nanobook::Price;
using nanobook::Quantity;
using nanobook::RefBook;
using nanobook::Side;

// A realistic price range spread over many levels. This matters: with only a
// handful of distinct prices a std::map stays tiny and cache-warm and the flat
// ladder shows no advantage; a real book spans thousands of levels, where the
// tree walk goes deep and cold. kLevels is chosen to reflect that.
constexpr Price kLevels = 8192;
Side side_for(OrderId id) noexcept { return (id & 1u) ? Side::Buy : Side::Sell; }
Price price_for(OrderId id) noexcept { return 100'000 + static_cast<Price>(id % kLevels); }

// Mixed steady-state churn representative of a real book: a rolling window of
// live orders (add-new / cancel-oldest) plus the lookup/top-of-book reads that
// dominate real usage — best_bid, best_ask, and a level_qty query each step.
// This is the regime the hybrid ladder + O(1) index/top-of-book are built for.
template <class Book>
void churn(Book& book, std::size_t ops, std::size_t window) {
  OrderId next = 1;
  for (std::size_t i = 0; i < window; ++i) {
    book.add(next, side_for(next), price_for(next), 100u);
    ++next;
  }
  OrderId oldest = 1;
  volatile Price sink = 0;
  for (std::size_t i = 0; i < ops; ++i) {
    book.add(next, side_for(next), price_for(next), 100u);
    ++next;
    book.cancel(oldest, 1000u);
    ++oldest;
    sink ^= book.best_bid();
    sink ^= book.best_ask();
    sink ^= book.level_qty(Side::Buy, 100'000 + static_cast<Price>(i % kLevels));
  }
  (void)sink;
}

// Pre-size the fast book so we measure steady state, not one-off cold growth
// (the honest comparison; std::map grows as designed and has no such ctor).
template <class Book>
Book make_book(std::size_t window) {
  if constexpr (std::is_same_v<Book, OrderBook>) {
    return Book(window * 2, static_cast<std::size_t>(kLevels) * 4);
  } else {
    (void)window;
    return Book{};
  }
}

template <class Book>
void run_labeled(const char* label, std::size_t ops, std::size_t window) {
  Book book = make_book<Book>(window);
  nanobook::perf::PerfCounters pc;
  pc.reset_and_start();
  const std::uint64_t t0 = now_ns();
  churn(book, ops, window);
  const std::uint64_t t1 = now_ns();
  const nanobook::perf::Counters c = pc.stop_and_read();

  const double secs = static_cast<double>(t1 - t0) / 1e9;
  std::printf("[%s]  %.3f s  %.2f M ops/s\n", label, secs,
              secs > 0 ? static_cast<double>(ops) / secs / 1e6 : 0.0);
  if (pc.available()) {
    const double miss_rate =
        c.cache_references ? 100.0 * static_cast<double>(c.cache_misses) /
                                 static_cast<double>(c.cache_references)
                           : 0.0;
    const double ipc = c.cycles ? static_cast<double>(c.instructions) /
                                      static_cast<double>(c.cycles)
                                : 0.0;
    std::printf("        cache: %llu refs, %llu misses (%.2f%% miss rate)\n",
                (unsigned long long)c.cache_references, (unsigned long long)c.cache_misses,
                miss_rate);
    std::printf("        IPC: %.2f  (%llu instr / %llu cycles)  branch-misses: %llu\n", ipc,
                (unsigned long long)c.instructions, (unsigned long long)c.cycles,
                (unsigned long long)c.branch_misses);
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t ops = 5'000'000;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--ops" && i + 1 < argc) {
      ops = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
    }
  }

  nanobook::perf::PerfCounters probe;
  if (!probe.available()) {
    std::printf("note: %s\n", probe.why_unavailable().c_str());
    std::printf("      (wall-clock throughput is still reported below)\n\n");
  } else {
    std::printf("hardware performance counters: available\n\n");
  }

  constexpr std::size_t kWindow = 100'000;
  run_labeled<OrderBook>("v3 hybrid-ladder book", ops, kWindow);
  run_labeled<RefBook>("v1 std::map reference", ops, kWindow);
  std::printf(
      "\nOver a wide price range with lookup/top-of-book pressure (the regime a\n"
      "real book runs in), the hybrid ladder's dense near-touch band avoids\n"
      "std::map's O(log P) pointer-chasing tree walk; on Linux the cache-miss rate\n"
      "and IPC above quantify why.\n");
  return 0;
}
