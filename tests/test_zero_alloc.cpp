// ===========================================================================
// test_zero_alloc.cpp — the hot-path "zero heap allocation" guarantee.
//
// The hardest structural claim is that the FAST OrderBook (src/book) does NO
// heap allocation on the hot path (add/cancel/execute/replace + best_bid/ask).
// This test proves that with a counting global operator new/delete: it
// snapshots the process-wide allocation count, runs a tight hot-path loop AFTER
// a warmup, and asserts the count did not move.
//
// WHY IT SKIPS TODAY (honest state, not a fake pass): the fast OrderBook is not
// ready yet, so `HotBook` is aliased to RefBook, which uses std::map/std::deque
// and allocates BY DESIGN (it is the cold/oracle book). Running the zero-alloc
// assertion against RefBook would (correctly) fail. So the assertion is gated:
//   * The allocator-counter SELF-TEST always runs and must pass (proves the
//     counting operator new actually observes heap allocations).
//   * The zero-alloc assertion runs only when NANOBOOK_HAVE_FAST_BOOK is
//     defined; otherwise the test GTEST_SKIPs with a clear message.
//
// HOW THE REAL ASSERTION IS TURNED ON, once src/book exists:
//   1. Point `HotBook` at the fast book (the `#if defined(NANOBOOK_HAVE_FAST_BOOK)`
//      branch of the alias below — swap the include + `using HotBook`).
//   2. Define NANOBOOK_HAVE_FAST_BOOK (e.g. target_compile_definitions on this
//      test in CMakeLists.txt, or -DNANOBOOK_HAVE_FAST_BOOK).
//   Both live in ONE place each, flagged with `SWAP:` comments below.
//
// CAUTION: replacing global operator new/delete affects the WHOLE binary,
// including gtest. The overrides here only COUNT (via relaxed atomics) and never
// fail construction on their own; the counters are constant-initialized so they
// are valid before any dynamic initialization runs.
// ===========================================================================
#include "book/book_api.h"
#include "common/types.h"

#include "ref_book.h"
#if defined(NANOBOOK_HAVE_FAST_BOOK)
#include "book/order_book.h"  // SWAP: real fast-book header (adjust path if named otherwise).
#endif

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

// ---------------------------------------------------------------------------
// Counting global new/delete override. File-scope atomics are constant-
// initialized (constexpr atomic ctor), so they are live before any dynamic
// init — safe even though these operators run during the whole binary's life.
// Everything routes through the primitive throwing new / plain delete so the
// new/delete counts stay paired and we never recurse.
// ---------------------------------------------------------------------------
namespace {
std::atomic<std::uint64_t> g_alloc_count{0};  ///< total operator-new calls seen.
std::atomic<std::uint64_t> g_free_count{0};   ///< total operator-delete calls seen.
}  // namespace

void* operator new(std::size_t n) {
  g_alloc_count.fetch_add(1, std::memory_order_relaxed);
  if (n == 0) n = 1;  // never hand back nullptr for a zero-size request.
  void* p = std::malloc(n);
  if (p == nullptr) throw std::bad_alloc();
  return p;
}
void* operator new[](std::size_t n) { return ::operator new(n); }

void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
  g_alloc_count.fetch_add(1, std::memory_order_relaxed);
  if (n == 0) n = 1;
  return std::malloc(n);  // nothrow: null on failure is the contract.
}
void* operator new[](std::size_t n, const std::nothrow_t& tag) noexcept {
  return ::operator new(n, tag);
}

// These REPLACE the global allocator, so every delete must free what our
// operator new (std::malloc) returned. gcc's -Wmismatched-new-delete inlines the
// delegation at -O3 and misreads "operator delete frees a malloc pointer" as a
// mismatch — a false positive for a whole-program allocator replacement, which
// the standard mandates pair with our own operator new. Suppress it narrowly.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void operator delete(void* p) noexcept {
  if (p != nullptr) g_free_count.fetch_add(1, std::memory_order_relaxed);
  std::free(p);
}
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { ::operator delete(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { ::operator delete(p); }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace nanobook {
namespace {

/// Current process-wide operator-new count (relaxed — single test thread).
[[nodiscard]] std::uint64_t alloc_count() {
  return g_alloc_count.load(std::memory_order_relaxed);
}

// The book under the zero-alloc microscope. When RefBook (which allocates) is
// used, the assertion below is gated off; pointing this at the fast OrderBook
// and defining NANOBOOK_HAVE_FAST_BOOK switches the assertion on.
#if defined(NANOBOOK_HAVE_FAST_BOOK)
using HotBook = OrderBook;  // the zero-alloc fast book (production build)
#else
using HotBook = RefBook;    // fallback when the fast book is unavailable (allocates)
#endif

/// Escape sink: storing through a volatile pointer forces the self-test's
/// allocation to actually happen (defeats new/delete elision under -O3).
void* volatile g_escape = nullptr;
/// Result sink: a volatile store the optimizer must keep, so the hot loop (and
/// its best_bid/ask reads) can't be elided away and skew the alloc count.
Price volatile g_price_sink = 0;

/// Exercise the full hot path on a freshly warmed book: churn one order id
/// through add -> replace -> execute -> cancel while reading top-of-book. A
/// correct fast book (pool + intrusive FIFO) does this with zero heap traffic;
/// the resting book seeded during warmup keeps best_bid/ask meaningful.
template <Book B>
void run_hot_region(B& book, int iters) {
  constexpr OrderId kChurnId = 1'000'000;
  for (int i = 0; i < iters; ++i) {
    const Side side = (i & 1) ? Side::Buy : Side::Sell;
    const Price px = 1000 + static_cast<Price>(i % 16);
    const Price px2 = 1000 + static_cast<Price>((i + 3) % 16);
    book.add(kChurnId, side, px, 10);
    book.replace(kChurnId, kChurnId, px2, 8);  // same id: reprice, back of level.
    book.execute(kChurnId, 1);
    g_price_sink = book.best_bid() ^ book.best_ask();
    book.cancel(kChurnId, ~Quantity{0});  // fully remove -> id free for next iter.
  }
}

/// Seed a small resting book on both sides and leave it in place, so the hot
/// loop's best_bid/best_ask return real prices. Not measured (pre-snapshot).
template <Book B>
void seed_resting_book(B& book) {
  for (OrderId i = 1; i <= 8; ++i) {
    book.add(i, Side::Buy, 990 + static_cast<Price>(i), 5);
    book.add(i + 100, Side::Sell, 1020 + static_cast<Price>(i), 5);
  }
}

// --- Test 1: prove the counting allocator actually observes heap allocations --
TEST(CountingAllocator, ObservesHeapAllocation) {
  const std::uint64_t before = alloc_count();
  // vector::reserve calls the global allocator (::operator new); routing the
  // storage through a volatile escape keeps the allocation observable at -O3.
  std::vector<int> v;
  v.reserve(1024);
  g_escape = v.data();
  const std::uint64_t during = alloc_count();
  g_escape = nullptr;
  EXPECT_GT(during, before) << "counting operator new failed to observe an allocation";
}

// --- Test 2: determinism scaffold (RefBook, passes now) ----------------------
// Applies the identical mutation sequence to two fresh books; a book that is a
// pure function of its input must yield the same book_hash. This runs against
// RefBook today and stays valid when HotBook becomes the fast book.
template <Book B>
void apply_reference_sequence(B& book) {
  book.add(1, Side::Buy, 100, 10);
  book.add(2, Side::Buy, 99, 5);
  book.add(3, Side::Sell, 101, 8);
  book.add(4, Side::Sell, 102, 3);
  book.replace(2, 5, 98, 7);  // old_id 2 -> new_id 5, reprice.
  book.execute(1, 4);         // partial fill of the top bid.
  book.cancel(3, 2);          // partial cancel of an ask.
  book.add(6, Side::Buy, 100, 20);
}

TEST(Determinism, SameSequenceYieldsSameHash) {
  HotBook a;
  HotBook b;
  apply_reference_sequence(a);
  apply_reference_sequence(b);
  EXPECT_EQ(a.book_hash(), b.book_hash()) << "same op sequence must produce identical state";
}

// --- Test 3: the real zero-allocation guarantee (gated until the fast book) --
TEST(ZeroAlloc, HotPathDoesNotAllocate) {
  HotBook book;
  seed_resting_book(book);
  run_hot_region(book, /*iters=*/1'000);  // warmup: page-in, let any lazy state settle.

  const std::uint64_t before = alloc_count();
  run_hot_region(book, /*iters=*/200'000);  // timed/hot region — must be alloc-free.
  const std::uint64_t after = alloc_count();

#if defined(NANOBOOK_HAVE_FAST_BOOK)
  // Real assertion: the fast book must not touch the heap on the hot path.
  EXPECT_EQ(after, before) << "hot path allocated " << (after - before)
                           << " time(s); the fast OrderBook must be zero-alloc";
#else
  (void)before;
  (void)after;
  GTEST_SKIP() << "zero-alloc assertion pending fast OrderBook (src/book); "
                  "HotBook is currently RefBook (std::map/deque), which allocates by design";
#endif
}

}  // namespace
}  // namespace nanobook
