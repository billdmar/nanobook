// ===========================================================================
// sharded_pipeline.h — symbol-sharded multi-threaded book building.
//
// The single-consumer pipeline (pipeline.h) hands the whole feed to one book
// thread. This scales it the way a real feed handler does: partition symbols
// across N shards, each shard a worker thread that owns a DISJOINT set of
// symbols' books and consumes from its OWN lock-free SPSC ring. The parser
// thread is the sole producer; it routes each decoded event to the shard that
// owns that event's symbol (by `stock_locate`). Because every symbol lives on
// exactly one shard, shards never touch shared book state — no locks, no
// contention — and per-symbol event order is preserved (FIFO within a ring).
//
// Correctness: symbols are independent and each is processed in order on one
// shard, so the union of the shards' books equals the single-threaded result.
// The combined book_hash is the XOR of the per-shard book_hashes (the same
// order-independent XOR the serial multi-symbol replay uses), so it must match
// the serial path exactly — asserted in tests/test_pipeline.cpp.
//
// Routing key: `stock_locate` (a compact per-session symbol id from the ITCH
// Stock Directory), so routing is a single mask, and every message for a symbol
// — including E/C/X/D/U, which carry only an order id but do carry the symbol's
// stock_locate — lands on the same shard.
// ===========================================================================
#ifndef NANOBOOK_APPS_REPLAY_SHARDED_PIPELINE_H
#define NANOBOOK_APPS_REPLAY_SHARDED_PIPELINE_H

#include "pipeline.h"      // PipelineEvent, RingProducer::Ring, dispatch()
#include "replay_handler.h"

#include "common/spsc_ring.h"
#include "itch/itch_events.h"
#include "itch/parser.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace nanobook::replay {

// One shard: its own ring + book-building handler, consumed by one worker.
struct Shard {
  using Ring = SpscRing<PipelineEvent, 1u << 12>;
  std::unique_ptr<Ring> ring = std::make_unique<Ring>();
  ReplayHandler handler{{}, /*analytics=*/false};
};

// Producer handler: extract each event's stock_locate, route to its shard's ring
// (spinning while that ring is full), so the parser thread never blocks on the
// consumers for long. Every ITCH event struct carries stock_locate.
class ShardRouter {
 public:
  explicit ShardRouter(std::vector<Shard>& shards) noexcept
      : shards_(shards), mask_(static_cast<std::uint16_t>(shards.size() - 1)) {}

  void on_event(const itch::SystemEvent& e) {
    // Session events (no symbol) are broadcast to every shard so each shard's
    // handler sees the session frame; they carry no book state.
    broadcast(itch::EventType::SystemEvent, &Body::system, e);
  }
  void on_event(const itch::StockDirectory& e) { route(e.stock_locate, itch::EventType::StockDirectory, &Body::directory, e); }
  void on_event(const itch::AddOrder& e) {
    route(e.stock_locate,
          e.has_mpid ? itch::EventType::AddOrderWithMpid : itch::EventType::AddOrder, &Body::add, e);
  }
  void on_event(const itch::OrderExecuted& e) { route(e.stock_locate, itch::EventType::OrderExecuted, &Body::exec, e); }
  void on_event(const itch::OrderExecutedWithPrice& e) {
    route(e.stock_locate, itch::EventType::OrderExecutedWithPrice, &Body::exec_price, e);
  }
  void on_event(const itch::OrderCancel& e) { route(e.stock_locate, itch::EventType::OrderCancel, &Body::cancel, e); }
  void on_event(const itch::OrderDelete& e) { route(e.stock_locate, itch::EventType::OrderDelete, &Body::del, e); }
  void on_event(const itch::OrderReplace& e) { route(e.stock_locate, itch::EventType::OrderReplace, &Body::replace, e); }
  void on_event(const itch::TradeEvent& e) { route(e.stock_locate, itch::EventType::Trade, &Body::trade, e); }
  void on_event(const itch::CrossTrade& e) { route(e.stock_locate, itch::EventType::CrossTrade, &Body::cross, e); }

 private:
  using Body = PipelineEvent::Body;

  [[nodiscard]] std::size_t shard_of(std::uint16_t stock_locate) const noexcept {
    return static_cast<std::size_t>(stock_locate & mask_);
  }

  template <class E>
  void push_to(std::size_t s, itch::EventType type, E Body::*member, const E& value) {
    PipelineEvent ev;
    ev.type = type;
    ev.u.*member = value;
    while (!shards_[s].ring->try_push(ev)) std::this_thread::yield();
  }

  template <class E>
  void route(std::uint16_t locate, itch::EventType type, E Body::*member, const E& value) {
    push_to(shard_of(locate), type, member, value);
  }

  template <class E>
  void broadcast(itch::EventType type, E Body::*member, const E& value) {
    for (std::size_t s = 0; s < shards_.size(); ++s) push_to(s, type, member, value);
  }

  std::vector<Shard>& shards_;
  std::uint16_t mask_;  // shards_.size() - 1 (size is a power of two)
};

// Run the feed through `num_shards` worker threads (rounded down to a power of
// two so routing is a mask). Returns the combined book_hash — identical to the
// serial replay. `num_shards` == 1 still works (degenerates to one worker).
[[nodiscard]] inline std::uint64_t run_sharded(itch::byte_span span, std::size_t num_shards) {
  std::size_t n = 1;
  while (n * 2 <= num_shards) n *= 2;  // largest power of two <= num_shards
  std::vector<Shard> shards(n);

  std::vector<std::atomic<bool>> done(n);
  for (auto& d : done) d.store(false, std::memory_order_relaxed);

  std::vector<std::thread> workers;
  workers.reserve(n);
  for (std::size_t s = 0; s < n; ++s) {
    workers.emplace_back([&, s] { drain_into(*shards[s].ring, done[s], shards[s].handler); });
  }

  ShardRouter router(shards);
  itch::parse_span(router, span);
  for (auto& d : done) d.store(true, std::memory_order_release);
  for (auto& w : workers) w.join();

  std::uint64_t combined = 0;
  for (const Shard& sh : shards) combined ^= sh.handler.combined_book_hash();
  return combined;
}

}  // namespace nanobook::replay

#endif  // NANOBOOK_APPS_REPLAY_SHARDED_PIPELINE_H
