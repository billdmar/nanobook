// ===========================================================================
// pipeline.h — threaded parse -> book pipeline over a lock-free SPSC ring.
//
// The single-threaded replay drives the parser and the book on one thread. This
// splits that work across two: a PRODUCER thread parses the ITCH feed and hands
// each decoded event to a CONSUMER thread (which applies it to the per-symbol
// books) through the wait-free SpscRing (src/common/spsc_ring.h) — no mutex, no
// per-event allocation on the steady-state path.
//
// The ring carries a fixed-size POD record (PipelineEvent: a type tag + a union
// of the decoded event structs, all trivially copyable), so the ring's inline
// storage stays allocation-free and the hand-off is a plain copy.
//
// Correctness contract: applying the same feed through this pipeline must leave
// the book in a state IDENTICAL to the single-threaded replay — the consumer
// re-dispatches each event to the same ReplayHandler, so ordering is preserved
// (one producer, one consumer, FIFO ring). tests/test_pipeline.cpp asserts equal
// book_hash + counts and runs under ThreadSanitizer.
// ===========================================================================
#ifndef NANOBOOK_APPS_REPLAY_PIPELINE_H
#define NANOBOOK_APPS_REPLAY_PIPELINE_H

#include "replay_handler.h"

#include "common/spsc_ring.h"
#include "itch/itch_events.h"
#include "itch/mmap_reader.h"
#include "itch/parser.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace nanobook::replay {

// A single decoded event, sized to hold any in-scope ITCH event. Trivially
// copyable (every member struct is POD), so it lives in the ring's inline array
// and copies without allocation. The active union member is selected by `type`.
struct PipelineEvent {
  itch::EventType type{};
  union Body {
    itch::SystemEvent system;
    itch::StockDirectory directory;
    itch::AddOrder add;
    itch::OrderExecuted exec;
    itch::OrderExecutedWithPrice exec_price;
    itch::OrderCancel cancel;
    itch::OrderDelete del;
    itch::OrderReplace replace;
    itch::TradeEvent trade;
    itch::CrossTrade cross;
    Body() noexcept : system{} {}  // union needs a chosen initial member
  } u{};
};

// Parser handler run on the PRODUCER thread: wraps each decoded event in a
// PipelineEvent and pushes it into the ring, spinning (with a yield) while the
// ring is full so no event is dropped. One on_event overload per event type the
// consumer's ReplayHandler understands.
class RingProducer {
 public:
  using Ring = SpscRing<PipelineEvent, 1u << 12>;  // 4Ki slots; batch-absorbs bursts

  explicit RingProducer(Ring& ring) noexcept : ring_(ring) {}

  void on_event(const itch::SystemEvent& e) { push(itch::EventType::SystemEvent, &Body::system, e); }
  void on_event(const itch::StockDirectory& e) {
    push(itch::EventType::StockDirectory, &Body::directory, e);
  }
  void on_event(const itch::AddOrder& e) {
    push(e.has_mpid ? itch::EventType::AddOrderWithMpid : itch::EventType::AddOrder, &Body::add, e);
  }
  void on_event(const itch::OrderExecuted& e) { push(itch::EventType::OrderExecuted, &Body::exec, e); }
  void on_event(const itch::OrderExecutedWithPrice& e) {
    push(itch::EventType::OrderExecutedWithPrice, &Body::exec_price, e);
  }
  void on_event(const itch::OrderCancel& e) { push(itch::EventType::OrderCancel, &Body::cancel, e); }
  void on_event(const itch::OrderDelete& e) { push(itch::EventType::OrderDelete, &Body::del, e); }
  void on_event(const itch::OrderReplace& e) { push(itch::EventType::OrderReplace, &Body::replace, e); }
  void on_event(const itch::TradeEvent& e) { push(itch::EventType::Trade, &Body::trade, e); }
  void on_event(const itch::CrossTrade& e) { push(itch::EventType::CrossTrade, &Body::cross, e); }

 private:
  using Body = PipelineEvent::Body;

  template <class E>
  void push(itch::EventType type, E Body::*member, const E& value) {
    PipelineEvent ev;
    ev.type = type;
    ev.u.*member = value;
    while (!ring_.try_push(ev)) std::this_thread::yield();  // back off while full
  }

  Ring& ring_;
};

// Re-dispatch a popped ring record to the book-building handler by its type tag.
inline void dispatch(const PipelineEvent& ev, ReplayHandler& h) {
  using itch::EventType;
  switch (ev.type) {
    case EventType::SystemEvent: h.on_event(ev.u.system); break;
    case EventType::StockDirectory: h.on_event(ev.u.directory); break;
    case EventType::AddOrder:
    case EventType::AddOrderWithMpid: h.on_event(ev.u.add); break;
    case EventType::OrderExecuted: h.on_event(ev.u.exec); break;
    case EventType::OrderExecutedWithPrice: h.on_event(ev.u.exec_price); break;
    case EventType::OrderCancel: h.on_event(ev.u.cancel); break;
    case EventType::OrderDelete: h.on_event(ev.u.del); break;
    case EventType::OrderReplace: h.on_event(ev.u.replace); break;
    case EventType::Trade: h.on_event(ev.u.trade); break;
    case EventType::CrossTrade: h.on_event(ev.u.cross); break;
  }
}

// Consumer side: pop events and re-dispatch to `handler` until the producer is
// done AND the ring is drained. Preserves exact FIFO order (single producer,
// single consumer), so the resulting book state matches the serial replay.
inline void drain_into(RingProducer::Ring& ring, std::atomic<bool>& producer_done,
                       ReplayHandler& handler) {
  PipelineEvent ev;
  while (true) {
    if (ring.try_pop(ev)) {
      dispatch(ev, handler);
    } else if (producer_done.load(std::memory_order_acquire)) {
      if (!ring.try_pop(ev)) break;  // producer finished and ring empty -> done
      dispatch(ev, handler);
    } else {
      std::this_thread::yield();  // ring momentarily empty; let the producer run
    }
  }
}

// Run the whole feed through the producer/consumer pipeline and return the
// consumer's book-building handler (identical end-state to a serial replay).
// `span` is the mmap'd (or in-memory) ITCH byte span.
[[nodiscard]] inline ReplayHandler run_threaded(itch::byte_span span, std::vector<Symbol> symbols,
                                                bool analytics) {
  // Ring holds its slots inline (~200 KB); heap-allocate it rather than put that
  // on the stack. Shared by the two threads for the duration of the run.
  auto ring = std::make_unique<RingProducer::Ring>();
  std::atomic<bool> producer_done{false};
  ReplayHandler handler(std::move(symbols), analytics);

  std::thread consumer([&] { drain_into(*ring, producer_done, handler); });

  RingProducer producer(*ring);
  itch::parse_span(producer, span);
  producer_done.store(true, std::memory_order_release);

  consumer.join();
  return handler;
}

}  // namespace nanobook::replay

#endif  // NANOBOOK_APPS_REPLAY_PIPELINE_H
