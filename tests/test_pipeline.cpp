// ===========================================================================
// test_pipeline.cpp — the threaded parse->book pipeline equals the serial path.
//
// The replay tool can build the book on two threads (producer parses, consumer
// applies) handed off over the lock-free SpscRing. Concurrency must not change
// the result: over the same feed, the two-thread pipeline must reach the exact
// same book state as a single-threaded replay. This test asserts equal
// book_hash, symbol count, and per-type message counts, and is run under
// ThreadSanitizer (the tsan preset) to prove the hand-off is race-free.
// ===========================================================================
#include "apps/replay/pipeline.h"
#include "apps/replay/replay_handler.h"
#include "apps/replay/sharded_pipeline.h"

#include "itch/mmap_reader.h"
#include "itch/parser.h"

#include "golden_paths.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

namespace nanobook::replay {
namespace {

[[nodiscard]] std::string slurp(const char* path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Build the book serially: one thread, parser drives the handler directly.
[[nodiscard]] ReplayHandler run_serial(itch::byte_span span) {
  ReplayHandler h({}, /*analytics=*/false);
  itch::parse_span(h, span);
  return h;
}

TEST(Pipeline, ThreadedMatchesSerialOnGoldenFeed) {
  const std::string bytes = slurp(kGoldenItchPath);
  ASSERT_FALSE(bytes.empty()) << "golden feed missing at " << kGoldenItchPath;
  const itch::byte_span span{reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};

  const ReplayHandler serial = run_serial(span);
  const ReplayHandler threaded = run_threaded(span, {}, /*analytics=*/false);

  // Same end-state: the SPSC hand-off preserves FIFO order, so both books agree.
  EXPECT_EQ(serial.combined_book_hash(), threaded.combined_book_hash())
      << "threaded pipeline diverged from the serial replay";
  EXPECT_EQ(serial.states().size(), threaded.states().size());
  for (char t : {'S', 'R', 'A', 'F', 'E', 'C', 'X', 'D', 'U', 'P', 'Q'}) {
    EXPECT_EQ(serial.type_count(t), threaded.type_count(t))
        << "per-type count diverged for message '" << t << "'";
  }
  EXPECT_GT(threaded.in_scope_total(), 0u);
}

// Symbol-sharded multi-threaded build must also match the serial book exactly:
// each symbol lives on one shard, processed in order, and the combined hash is
// the XOR of per-shard hashes. Try several shard counts (incl. non-powers-of-two,
// which round down) to exercise the routing mask. TSan covers the N-worker case.
TEST(Pipeline, ShardedMatchesSerialOnGoldenFeed) {
  const std::string bytes = slurp(kGoldenItchPath);
  ASSERT_FALSE(bytes.empty());
  const itch::byte_span span{reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
  const std::uint64_t expected = run_serial(span).combined_book_hash();
  ASSERT_GT(expected, 0u);
  for (std::size_t shards : {1u, 2u, 3u, 4u, 8u}) {
    EXPECT_EQ(run_sharded(span, shards), expected)
        << "sharded pipeline with " << shards << " requested shards diverged from serial";
  }
}

// Run several times: a race in the ring hand-off would surface as a
// nondeterministic mismatch across repetitions (and TSan would flag the race).
TEST(Pipeline, ThreadedIsStableAcrossRuns) {
  const std::string bytes = slurp(kGoldenItchPath);
  ASSERT_FALSE(bytes.empty());
  const itch::byte_span span{reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};

  const std::uint64_t expected = run_serial(span).combined_book_hash();
  for (int i = 0; i < 5; ++i) {
    const ReplayHandler h = run_threaded(span, {}, /*analytics=*/false);
    EXPECT_EQ(h.combined_book_hash(), expected) << "threaded run " << i << " diverged";
  }
}

}  // namespace
}  // namespace nanobook::replay
