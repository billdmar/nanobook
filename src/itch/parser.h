// ===========================================================================
// parser.h — templated ITCH stream parser.
//
// Drives a byte stream through the framing reader (mmap_reader.h), decodes each
// in-scope message (messages.h) into a decoded event struct (itch_events.h), and
// dispatches it to a HANDLER via `handler.on_event(const Event&)`.
//
// Design (see docs/DESIGN_NOTES.md + book_api.h):
//   - Templated on the handler, NOT virtual dispatch — the whole parse->apply
//     path inlines. See `HandlesEvent<H,E>` in book_api.h.
//   - A handler need NOT implement every on_event overload. We detect at
//     compile time (`HandlesEvent`) and `if constexpr`-skip events the handler
//     doesn't accept, so an order-book handler can ignore SystemEvent/Trade/etc.
//     with zero runtime cost and no stub methods.
//   - Hot path: no heap, no exceptions, no virtual calls — decode is pointer
//     arithmetic; dispatch is a switch on the 1-byte type.
//   - Bounds safety: every message is length-checked against its required body
//     length BEFORE decoding. A short/truncated body is skipped (framing already
//     stopped us at the buffer edge); unknown/out-of-scope types are skipped by
//     their length prefix. The parser never overreads and never crashes — this
//     is the fuzzer's safety net.
//
// Out-of-scope message types (decoded-and-skipped by length, never modeled):
//   'H' Stock Trading Action    'Y' Reg SHO Restriction
//   'L' Market Participant Pos   'V'/'W' MWCB (breach/decline level)
//   'K' IPO Quoting Period       'J' LULD Auction Collar
//   'h' Operational Halt         'I' NOII (net order imbalance)
//   'N' RPII (retail price improvement)   'B' Broken Trade
// Any type not in the in-scope set below is skipped cleanly and parsing
// continues with the next framed message.
// ===========================================================================
#ifndef NANOBOOK_ITCH_PARSER_H
#define NANOBOOK_ITCH_PARSER_H

#include "book/book_api.h"
#include "itch/itch_events.h"
#include "itch/messages.h"
#include "itch/mmap_reader.h"

#include <cstddef>
#include <cstdint>

namespace nanobook::itch {

/// Dispatch one decoded event to the handler iff the handler accepts that event
/// type; otherwise this is a compile-time no-op. Keeps handlers free to model
/// only the events they care about (HandlesEvent, book_api.h).
template <class Handler, class Event>
inline void dispatch(Handler& h, const Event& ev) noexcept {
  if constexpr (HandlesEvent<Handler, Event>) {
    h.on_event(ev);
  }
}

/// Decode + dispatch a single framed message. Returns nothing; a message whose
/// body is shorter than its type requires, or whose type is out of scope, is
/// silently skipped (the framing layer already guaranteed `body_len` bytes are
/// readable, so a length check here is the only guard decoders need).
template <class Handler>
inline void parse_message(Handler& h, const framed_message& m) noexcept {
  // Each case checks `len >= kBodyLen_<Type>` before decoding: the body must
  // carry at least the bytes that message type needs, else it is truncated and
  // skipped (never decoded past the buffer).
  const std::size_t len = m.body_len;
  const std::uint8_t* b = m.body;
  switch (static_cast<EventType>(m.type)) {
    case EventType::SystemEvent:
      if (len >= kBodyLen_SystemEvent) dispatch(h, decode_system_event(b));
      break;
    case EventType::StockDirectory:
      if (len >= kBodyLen_StockDirectory) dispatch(h, decode_stock_directory(b));
      break;
    case EventType::AddOrder:
      if (len >= kBodyLen_AddOrder) dispatch(h, decode_add_order(b, /*with_mpid=*/false));
      break;
    case EventType::AddOrderWithMpid:
      if (len >= kBodyLen_AddOrderWithMpid) dispatch(h, decode_add_order(b, /*with_mpid=*/true));
      break;
    case EventType::OrderExecuted:
      if (len >= kBodyLen_OrderExecuted) dispatch(h, decode_order_executed(b));
      break;
    case EventType::OrderExecutedWithPrice:
      if (len >= kBodyLen_OrderExecutedWithPrice) dispatch(h, decode_order_executed_with_price(b));
      break;
    case EventType::OrderCancel:
      if (len >= kBodyLen_OrderCancel) dispatch(h, decode_order_cancel(b));
      break;
    case EventType::OrderDelete:
      if (len >= kBodyLen_OrderDelete) dispatch(h, decode_order_delete(b));
      break;
    case EventType::OrderReplace:
      if (len >= kBodyLen_OrderReplace) dispatch(h, decode_order_replace(b));
      break;
    case EventType::Trade:
      if (len >= kBodyLen_Trade) dispatch(h, decode_trade(b));
      break;
    case EventType::CrossTrade:
      if (len >= kBodyLen_CrossTrade) dispatch(h, decode_cross_trade(b));
      break;
    default:
      // Out-of-scope type: already skipped by the framing length prefix.
      break;
  }
}

/// Parse an entire byte span, dispatching every in-scope message to `h`.
/// Returns the number of framed messages consumed (in-scope + skipped) — a
/// cheap sanity/telemetry counter. Never throws, never overreads.
template <class Handler>
inline std::size_t parse_span(Handler& h, byte_span span) noexcept {
  message_iterator it(span);
  std::size_t count = 0;
  for (framed_message m = it.next(); m.valid; m = it.next()) {
    parse_message(h, m);
    ++count;
  }
  return count;
}

/// Convenience wrapper for a memory-mapped file. If the file failed to map the
/// span is empty and this parses zero messages.
template <class Handler>
inline std::size_t parse_file(Handler& h, const mmap_file& file) noexcept {
  return parse_span(h, file.span());
}

/// Thin object wrapper for callers that prefer to hold a parser. Stateless
/// beyond the handler reference; all real work is in the free functions above.
template <class Handler>
class Parser {
 public:
  explicit Parser(Handler& handler) noexcept : handler_(handler) {}

  [[nodiscard]] std::size_t parse(byte_span span) noexcept { return parse_span(handler_, span); }
  [[nodiscard]] std::size_t parse(const mmap_file& file) noexcept {
    return parse_file(handler_, file);
  }

 private:
  Handler& handler_;
};

}  // namespace nanobook::itch

#endif  // NANOBOOK_ITCH_PARSER_H
