// Unit tests for the src/common/ infrastructure owned by SA-common:
// the SPSC ring buffer, the FNV/splitmix hash helpers, and light sanity checks
// on the frozen histogram/clock headers. The multithreaded ring test is the
// one the TSan preset validates.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string_view>
#include <thread>
#include <vector>

#include "common/clock.h"
#include "common/hash.h"
#include "common/histogram.h"
#include "common/spsc_ring.h"

namespace {

using nanobook::SpscRing;

// --------------------------------------------------------------------------
// SPSC ring buffer
// --------------------------------------------------------------------------

TEST(SpscRing, EmptyOnConstruction) {
  SpscRing<int, 8> ring;
  EXPECT_TRUE(ring.empty());
  EXPECT_FALSE(ring.full());
  EXPECT_EQ(ring.size(), 0u);
  int out = -1;
  EXPECT_FALSE(ring.try_pop(out));
}

TEST(SpscRing, PushPopFifoOrder) {
  SpscRing<int, 8> ring;
  for (int i = 0; i < 5; ++i) {
    EXPECT_TRUE(ring.try_push(i));
  }
  EXPECT_EQ(ring.size(), 5u);
  for (int i = 0; i < 5; ++i) {
    int out = -1;
    EXPECT_TRUE(ring.try_pop(out));
    EXPECT_EQ(out, i);  // FIFO: values come back in insertion order
  }
  EXPECT_TRUE(ring.empty());
}

TEST(SpscRing, FullEdgeReservesOneSlot) {
  // Capacity 4 => usable 3 (one sentinel slot distinguishes full from empty).
  SpscRing<int, 4> ring;
  EXPECT_EQ(ring.capacity(), 3u);
  EXPECT_TRUE(ring.try_push(1));
  EXPECT_TRUE(ring.try_push(2));
  EXPECT_TRUE(ring.try_push(3));
  EXPECT_TRUE(ring.full());
  EXPECT_FALSE(ring.try_push(4));  // rejected: ring is full
  EXPECT_EQ(ring.size(), 3u);
}

TEST(SpscRing, WrapAround) {
  // Repeatedly fill part-way and drain to force head/tail past the wrap point
  // many times; FIFO order must hold across every wrap.
  SpscRing<int, 4> ring;
  int expected_pop = 0;
  int next_push = 0;
  for (int round = 0; round < 100; ++round) {
    while (ring.try_push(next_push)) {
      ++next_push;
    }
    int out = -1;
    while (ring.try_pop(out)) {
      EXPECT_EQ(out, expected_pop);
      ++expected_pop;
    }
  }
  EXPECT_EQ(next_push, expected_pop);  // nothing lost across all wraps
}

TEST(SpscRing, MultithreadedProducerConsumer) {
  // 1 producer + 1 consumer moving 1M integers through a small ring. Asserts
  // every value arrives exactly once, in order, none lost or reordered. This
  // is the case the ThreadSanitizer preset exercises for data races.
  constexpr int kCount = 1'000'000;
  SpscRing<std::uint32_t, 1024> ring;

  std::atomic<bool> ok{true};
  std::thread consumer([&] {
    std::uint32_t expected = 0;
    std::uint32_t out = 0;
    while (expected < kCount) {
      if (ring.try_pop(out)) {
        if (out != expected) {
          ok.store(false, std::memory_order_relaxed);
          return;
        }
        ++expected;
      }
    }
  });

  std::thread producer([&] {
    for (std::uint32_t i = 0; i < kCount;) {
      if (ring.try_push(i)) {
        ++i;
      }
    }
  });

  producer.join();
  consumer.join();
  EXPECT_TRUE(ok.load(std::memory_order_relaxed));
  EXPECT_TRUE(ring.empty());
}

// --------------------------------------------------------------------------
// Hash helpers
// --------------------------------------------------------------------------

// Canonical FNV-1a 64-bit test vectors (isthe.com/chongo/tech/comp/fnv).
constexpr std::uint64_t kFnvEmpty = 0xcbf29ce484222325ULL;
constexpr std::uint64_t kFnvA = 0xaf63dc4c8601ec8cULL;
constexpr std::uint64_t kFnvFoobar = 0x85944171f73967e8ULL;

std::uint64_t fnv_of(std::string_view s) {
  return nanobook::fnv1a(reinterpret_cast<const unsigned char*>(s.data()), s.size());
}

TEST(Hash, Fnv1aKnownAnswers) {
  EXPECT_EQ(fnv_of(""), kFnvEmpty);
  EXPECT_EQ(fnv_of("a"), kFnvA);
  EXPECT_EQ(fnv_of("foobar"), kFnvFoobar);
}

TEST(Hash, Fnv1aIsConstexpr) {
  // If these compile as static_asserts, fnv1a evaluated at compile time.
  static constexpr unsigned char kA[] = {'a'};
  static_assert(nanobook::fnv1a(kA, 1) == kFnvA);
  static_assert(nanobook::fnv1a(nullptr, 0) == kFnvEmpty);
  SUCCEED();
}

TEST(Hash, Fnv1aU64MatchesByteHash) {
  // fnv1a_u64 must equal fnv1a over the same 8 little-endian bytes.
  const std::uint64_t value = 0x0123456789ABCDEFULL;
  unsigned char bytes[8];
  for (int i = 0; i < 8; ++i) {
    bytes[i] = static_cast<unsigned char>((value >> (i * 8)) & 0xFF);
  }
  EXPECT_EQ(nanobook::fnv1a_u64(value), nanobook::fnv1a(bytes, 8));
}

TEST(Hash, Splitmix64IsConstexprAndDeterministic) {
  static_assert(nanobook::splitmix64(0) == nanobook::splitmix64(0));
  static_assert(nanobook::splitmix64(0) != nanobook::splitmix64(1));
  // Known splitmix64(0) output (Vigna reference).
  static_assert(nanobook::splitmix64(0) == 0xE220A8397B1DCDAFULL);
  SUCCEED();
}

TEST(Hash, Splitmix64NoTrivialCollisionsOnSequentialKeys) {
  // Dense sequential ids are exactly the OrderId case; the mixer must spread
  // them with no collisions across a modest set.
  std::vector<std::uint64_t> hashes;
  hashes.reserve(4096);
  for (std::uint64_t i = 0; i < 4096; ++i) {
    hashes.push_back(nanobook::splitmix64(i));
  }
  std::sort(hashes.begin(), hashes.end());
  EXPECT_EQ(std::adjacent_find(hashes.begin(), hashes.end()), hashes.end());
}

TEST(Hash, Fnv1aDistributionOnSmallSet) {
  // A handful of similar short strings must all hash distinctly.
  const std::string_view keys[] = {"AAPL", "AAPM", "AAPN", "MSFT", "GOOG", "AMZN"};
  std::vector<std::uint64_t> hashes;
  for (auto k : keys) {
    hashes.push_back(fnv_of(k));
  }
  std::sort(hashes.begin(), hashes.end());
  EXPECT_EQ(std::adjacent_find(hashes.begin(), hashes.end()), hashes.end());
}

// --------------------------------------------------------------------------
// Frozen-header sanity checks (read-only — headers are not modified)
// --------------------------------------------------------------------------

TEST(Histogram, PercentilesLandInRightBucket) {
  nanobook::Histogram h;
  // 99 samples at 100ns, 1 sample at 100000ns. p50/p90 ~ 100; p99 tail high.
  for (int i = 0; i < 99; ++i) {
    h.record(100);
  }
  h.record(100000);
  EXPECT_EQ(h.count(), 100u);
  // Bucketing has bounded relative error; assert the percentile sits near 100.
  EXPECT_GE(h.p50(), 100u);
  EXPECT_LT(h.p50(), 120u);
  EXPECT_GE(h.p90(), 100u);
  EXPECT_LT(h.p90(), 120u);
  EXPECT_GE(h.max(), 100000u);
}

TEST(Clock, NowNsMonotonicAndNonzero) {
  const std::uint64_t a = nanobook::now_ns();
  const std::uint64_t b = nanobook::now_ns();
  EXPECT_NE(a, 0u);
  EXPECT_GE(b, a);  // monotonic, non-decreasing
}

}  // namespace
