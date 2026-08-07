// ===========================================================================
// bench_book.cpp — order-book microbenchmarks + end-to-end replay throughput.
//
// Written against the frozen `Book` CONCEPT (src/book/book_api.h), so it binds
// to any conforming book with a one-line type-alias swap: change the single
// `using BenchBook = ...` line below to point at a different book and re-run —
// no other edit needed.
//
// Two measurement tools, chosen deliberately (see docs/PERF.md):
//   - Latency percentiles (p50/p99, ToB query): the frozen Histogram + now_ns().
//     google-benchmark reports MEANS; HFT cares about tails, so we compute
//     percentiles ourselves and print them.
//   - Throughput (replay msgs/sec): google-benchmark's rate counter.
//
// Timer-overhead amortization (the methodology PERF.md cares about): a single
// add()/cancel()/best_bid() is far faster than now_ns() read overhead, so
// timing one op would measure the clock, not the op. Instead we time a BATCH of
// kBatch ops between two now_ns() reads and record (elapsed / kBatch) as the
// per-op sample. Each such per-op sample goes into the Histogram, so the
// percentiles are over batch-averaged op costs. A warmup pass (samples
// discarded) primes caches/branch-predictors first. The input op-lists are
// always precomputed, so they never cost anything at measure time. Allocation:
// the `cancel` and `tob` benchmarks pre-populate the book before the timed loop,
// so those loops are allocation-free; `add` and `replay` intentionally time a
// freshly built, growing book, so their timed regions may hit the cold path
// (pool doubles from 64, index rehashes, ladder band grows) — that growth is
// amortized and off the steady-state loop, and the separate zero-allocation
// guarantee is proven in tests/test_zero_alloc.cpp, not here.
//
// IMPORTANT: this file PRODUCES numbers at runtime; it hardcodes none. Real
// numbers are measured on a quiesced machine. Any number printed during a
// smoke run on a busy machine is throwaway.
// ===========================================================================
#include "book/book_api.h"
#include "common/clock.h"
#include "common/histogram.h"
#include "common/types.h"

// The three book designs the v1->v2->v3 story compares (PERF.md):
//   v1 = RefBook            (std::map + std::deque + std::unordered_map)
//   v2 = hybrid ladder+intrusive+pool with a std::unordered_map id index
//   v3 = hybrid ladder+intrusive+pool with the flat open-addressing id index
// Every benchmark below is templated on the book type and registered for all
// three, so a single run prints the whole comparison table.
#include "../../tests/ref_book.h"
#include "book/order_book.h"
#include "book/order_index_std.h"

#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using nanobook::BasicOrderBook;
using nanobook::Histogram;
using nanobook::now_ns;
using nanobook::OrderId;
using nanobook::OrderIndex;
using nanobook::OrderIndexStd;
using nanobook::Price;
using nanobook::Quantity;
using nanobook::RefBook;
using nanobook::Side;

using BookV1 = RefBook;                             // std::map reference oracle
using BookV2 = BasicOrderBook<OrderIndexStd>;       // ladder + std::unordered_map index (comparison only)
using BookV3 = BasicOrderBook<OrderIndex>;          // ladder + open-addressing index (SHIPPING = OrderBook)
static_assert(nanobook::Book<BookV1> && nanobook::Book<BookV2> && nanobook::Book<BookV3>);

// Batch size for timer-overhead amortization (see file header). Large enough
// that one now_ns()/now_ns() pair is negligible against kBatch ops.
constexpr std::size_t kBatch = 256;
// Number of batches sampled per latency benchmark -> kBatch*kSamples ops timed.
constexpr std::size_t kSamples = 4096;
// Distinct price levels the synthetic workload spreads orders across.
constexpr Price kNumLevels = 128;
constexpr Price kBasePrice = 100'000;

// Deterministic price for an order id, spread over kNumLevels ladder levels.
Price price_for(OrderId id) noexcept {
  return kBasePrice + static_cast<Price>(id % static_cast<OrderId>(kNumLevels));
}
Side side_for(OrderId id) noexcept { return (id & 1u) ? Side::Buy : Side::Sell; }

// --- add() latency: p50/p99 -------------------------------------------------
// Warms a book, then times batches of add() into a fresh book each batch (so we
// measure inserts into a growing book, not repeated churn). Records per-op ns.
template <class BenchBook>
void bm_add_latency(benchmark::State& state) {
  Histogram hist;
  // Warmup: run one full book build and discard timing, to prime caches/code.
  {
    BenchBook warm;
    for (std::size_t i = 0; i < kBatch; ++i) {
      const OrderId id = static_cast<OrderId>(i + 1);
      warm.add(id, side_for(id), price_for(id), 100u);
    }
    benchmark::DoNotOptimize(warm.best_bid());
  }
  for (auto _ : state) {
    hist.reset();
    OrderId next = 1;
    for (std::size_t s = 0; s < kSamples; ++s) {
      BenchBook book;  // constructed OUTSIDE the timed region below
      benchmark::DoNotOptimize(&book);
      const std::uint64_t t0 = now_ns();
      for (std::size_t i = 0; i < kBatch; ++i) {
        const OrderId id = next + static_cast<OrderId>(i);
        book.add(id, side_for(id), price_for(id), 100u);
      }
      const std::uint64_t t1 = now_ns();
      benchmark::DoNotOptimize(book.best_bid());
      next += static_cast<OrderId>(kBatch);
      hist.record((t1 - t0) / kBatch);  // per-op ns (batch-amortized)
    }
  }
  state.counters["p50_ns"] = static_cast<double>(hist.p50());
  state.counters["p99_ns"] = static_cast<double>(hist.p99());
  state.counters["p999_ns"] = static_cast<double>(hist.p999());
  std::printf(
      "%-28s [add]    p50=%llu ns  p99=%llu ns  p99.9=%llu ns  max=%llu ns  (n=%llu batch-avg)\n",
      state.name().c_str(), static_cast<unsigned long long>(hist.p50()),
      static_cast<unsigned long long>(hist.p99()),
      static_cast<unsigned long long>(hist.p999()),
      static_cast<unsigned long long>(hist.max()),
      static_cast<unsigned long long>(hist.count()));
}

// --- cancel() latency: p50/p99 ----------------------------------------------
// Pre-fills a book with enough live orders to cancel, then times cancels of
// existing orders in batches. Cancel qty exceeds resting qty so each cancel
// fully removes its order (the common single-shot-cancel path).
template <class BenchBook>
void bm_cancel_latency(benchmark::State& state) {
  const std::size_t total_orders = kBatch * kSamples;
  Histogram hist;
  for (auto _ : state) {
    state.PauseTiming();  // book (re)build is setup, not measured
    BenchBook book;
    for (std::size_t i = 0; i < total_orders; ++i) {
      const OrderId id = static_cast<OrderId>(i + 1);
      book.add(id, side_for(id), price_for(id), 100u);
    }
    hist.reset();
    state.ResumeTiming();
    OrderId next = 1;
    for (std::size_t s = 0; s < kSamples; ++s) {
      const std::uint64_t t0 = now_ns();
      for (std::size_t i = 0; i < kBatch; ++i) {
        book.cancel(next + static_cast<OrderId>(i), 1000u);  // qty > resting -> full remove
      }
      const std::uint64_t t1 = now_ns();
      next += static_cast<OrderId>(kBatch);
      hist.record((t1 - t0) / kBatch);
    }
    benchmark::DoNotOptimize(book.best_bid());
  }
  state.counters["p50_ns"] = static_cast<double>(hist.p50());
  state.counters["p99_ns"] = static_cast<double>(hist.p99());
  state.counters["p999_ns"] = static_cast<double>(hist.p999());
  std::printf(
      "%-28s [cancel] p50=%llu ns  p99=%llu ns  p99.9=%llu ns  max=%llu ns  (n=%llu batch-avg)\n",
      state.name().c_str(), static_cast<unsigned long long>(hist.p50()),
      static_cast<unsigned long long>(hist.p99()),
      static_cast<unsigned long long>(hist.p999()),
      static_cast<unsigned long long>(hist.max()),
      static_cast<unsigned long long>(hist.count()));
}

// --- best_bid/best_ask (top-of-book) query latency --------------------------
// Times batches of alternating best_bid()/best_ask() over a warmed, populated
// book. These must be O(1); the histogram captures the query tail.
template <class BenchBook>
void bm_tob_latency(benchmark::State& state) {
  BenchBook book;
  for (std::size_t i = 0; i < kBatch * 8; ++i) {
    const OrderId id = static_cast<OrderId>(i + 1);
    book.add(id, side_for(id), price_for(id), 100u);
  }
  benchmark::DoNotOptimize(book.best_bid());  // warm
  Histogram hist;
  for (auto _ : state) {
    hist.reset();
    for (std::size_t s = 0; s < kSamples; ++s) {
      const std::uint64_t t0 = now_ns();
      Price acc = 0;
      for (std::size_t i = 0; i < kBatch; ++i) {
        acc += (i & 1u) ? book.best_bid() : book.best_ask();
      }
      const std::uint64_t t1 = now_ns();
      benchmark::DoNotOptimize(acc);
      hist.record((t1 - t0) / kBatch);
    }
  }
  state.counters["p50_ns"] = static_cast<double>(hist.p50());
  state.counters["p99_ns"] = static_cast<double>(hist.p99());
  state.counters["p999_ns"] = static_cast<double>(hist.p999());
  std::printf(
      "%-28s [tob]    p50=%llu ns  p99=%llu ns  p99.9=%llu ns  max=%llu ns  (n=%llu batch-avg)\n",
      state.name().c_str(), static_cast<unsigned long long>(hist.p50()),
      static_cast<unsigned long long>(hist.p99()),
      static_cast<unsigned long long>(hist.p999()),
      static_cast<unsigned long long>(hist.max()),
      static_cast<unsigned long long>(hist.count()));
}

// --- End-to-end replay throughput (msgs/sec) --------------------------------
// A precomputed operation stream (add / cancel / execute) is replayed against a
// freshly constructed book each iteration. The op list is built ONCE before
// timing, so the input stream costs nothing at replay time; the book's
// pool/index/ladder still grow on the cold path during the replay (amortized).
// This measures book-mutation throughput including that amortized growth.
enum class Op : std::uint8_t { Add, Cancel, Execute };
struct BookOp {
  Op op;
  OrderId id;
  Side side;
  Price price;
  Quantity qty;
};

const std::vector<BookOp>& replay_ops() {
  static const std::vector<BookOp> ops = [] {
    constexpr std::size_t kOps = 1'000'000;
    std::vector<BookOp> v;
    v.reserve(kOps);
    // 4 adds : 1 execute : 1 cancel, referencing recently-added ids so cancels
    // and executes usually hit live orders (a realistic add-heavy churn mix).
    OrderId id = 1;
    for (std::size_t i = 0; i < kOps; ++i) {
      switch (i % 6) {
        case 0:
        case 1:
        case 2:
        case 3:
          v.push_back(BookOp{Op::Add, id, side_for(id), price_for(id), 100u});
          ++id;
          break;
        case 4: {
          const OrderId target = (id > 8) ? id - 8 : 1;
          v.push_back(BookOp{Op::Execute, target, side_for(target), 0, 10u});
          break;
        }
        default: {
          const OrderId target = (id > 4) ? id - 4 : 1;
          v.push_back(BookOp{Op::Cancel, target, side_for(target), 0, 5u});
          break;
        }
      }
    }
    return v;
  }();
  return ops;
}

template <class BenchBook>
void bm_replay_throughput(benchmark::State& state) {
  const std::vector<BookOp>& ops = replay_ops();
  std::uint64_t total = 0;
  for (auto _ : state) {
    BenchBook book;
    for (const BookOp& o : ops) {
      switch (o.op) {
        case Op::Add:
          book.add(o.id, o.side, o.price, o.qty);
          break;
        case Op::Cancel:
          book.cancel(o.id, o.qty);
          break;
        case Op::Execute:
          book.execute(o.id, o.qty);
          break;
      }
    }
    benchmark::DoNotOptimize(book.best_bid());
    total += ops.size();
  }
  state.counters["msgs_per_sec"] =
      benchmark::Counter(static_cast<double>(total), benchmark::Counter::kIsRate);
}

}  // namespace

// Register every benchmark for all three book designs (v1 RefBook, v2
// ladder+unordered_map, v3 ladder+open-addressing). The variant appears in each
// row's name so the output reads as the v1->v2->v3 comparison table.
BENCHMARK_TEMPLATE(bm_add_latency, BookV1)->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bm_add_latency, BookV2)->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bm_add_latency, BookV3)->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bm_cancel_latency, BookV1)->Unit(benchmark::kMillisecond)->UseRealTime();
BENCHMARK_TEMPLATE(bm_cancel_latency, BookV2)->Unit(benchmark::kMillisecond)->UseRealTime();
BENCHMARK_TEMPLATE(bm_cancel_latency, BookV3)->Unit(benchmark::kMillisecond)->UseRealTime();
BENCHMARK_TEMPLATE(bm_tob_latency, BookV1)->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bm_tob_latency, BookV2)->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bm_tob_latency, BookV3)->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bm_replay_throughput, BookV1)->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bm_replay_throughput, BookV2)->Unit(benchmark::kMillisecond);
BENCHMARK_TEMPLATE(bm_replay_throughput, BookV3)->Unit(benchmark::kMillisecond);

BENCHMARK_MAIN();
