// ===========================================================================
// itch_events.h — the decoded event structs the parser emits, and part of the
// interface contract book/engine code depends on; change it deliberately.
//
// This is the seam that decouples the ITCH wire format (packed, big-endian, in
// src/itch/messages.h) from book/engine logic (which consumes only these clean
// host-endian structs). The book never sees a raw byte.
//
// Each struct corresponds to a NASDAQ TotalView-ITCH 5.0 message type. Field
// semantics cite the spec; messages.h maps wire bytes -> these.
// Message types covered (the order-lifecycle set this project scopes to):
//   S System Event · R Stock Directory · A/F Add Order (F = with MPID)
//   E Order Executed · C Order Executed With Price · X Order Cancel
//   D Order Delete · U Order Replace · P Trade (non-cross) · Q Cross Trade
// Out-of-scope types (NOII, MWCB, LULD, RPII, etc.) are documented in DESIGN.md
// and skipped by length by the parser.
// ===========================================================================
#ifndef NANOBOOK_ITCH_ITCH_EVENTS_H
#define NANOBOOK_ITCH_ITCH_EVENTS_H

#include "common/types.h"

#include <cstdint>

namespace nanobook::itch {

/// ITCH message type tag (the 1-byte message-type code, spec §4).
enum class EventType : char {
  SystemEvent = 'S',
  StockDirectory = 'R',
  AddOrder = 'A',
  AddOrderWithMpid = 'F',
  OrderExecuted = 'E',
  OrderExecutedWithPrice = 'C',
  OrderCancel = 'X',
  OrderDelete = 'D',
  OrderReplace = 'U',
  Trade = 'P',
  CrossTrade = 'Q',
};

/// System Event ('S', §4.1) — session lifecycle. `code` values: 'O' start of
/// messages, 'S' start of system hours, 'Q' start of market hours, 'M' end of
/// market hours, 'E' end of system hours, 'C' end of messages.
struct SystemEvent {
  Timestamp timestamp = 0;
  char code = 0;
};

/// Stock Directory ('R', §4.2.1) — symbol reference data. We keep the fields a
/// book/replay needs; the rest of the message is decoded-and-ignored.
struct StockDirectory {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;  ///< Compact per-symbol index for this session.
  Symbol symbol{};
};

/// Add Order ('A' §4.3.1, and 'F' §4.3.2 which adds an attribution/MPID we
/// ignore for book-building). A new resting order joins the book.
struct AddOrder {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;
  OrderId order_id = kInvalidOrderId;  ///< Order reference number.
  Symbol symbol{};
  Side side = Side::Buy;
  Price price = kInvalidPrice;
  Quantity quantity = 0;
  bool has_mpid = false;  ///< True if this came from an 'F' message.
};

/// Order Executed ('E', §4.4.1) — a resting order trades some shares at its own
/// display price. `executed_quantity` shares leave the order.
struct OrderExecuted {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;
  OrderId order_id = kInvalidOrderId;
  Quantity executed_quantity = 0;
  std::uint64_t match_number = 0;  ///< Exchange match id (for trade dedup).
};

/// Order Executed With Price ('C', §4.4.2) — like 'E' but at a stated price
/// (e.g. price-improved). `printable` == false means it must not print to the
/// tape (do not count toward volume), though the shares still leave the order.
struct OrderExecutedWithPrice {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;
  OrderId order_id = kInvalidOrderId;
  Quantity executed_quantity = 0;
  std::uint64_t match_number = 0;
  Price price = kInvalidPrice;
  bool printable = true;
};

/// Order Cancel ('X', §4.4.3) — partial cancel: remove `canceled_quantity`
/// shares from a resting order (the order stays if shares remain).
struct OrderCancel {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;
  OrderId order_id = kInvalidOrderId;
  Quantity canceled_quantity = 0;
};

/// Order Delete ('D', §4.4.4) — remove the resting order entirely.
struct OrderDelete {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;
  OrderId order_id = kInvalidOrderId;
};

/// Order Replace ('U', §4.4.5) — atomically delete `old_order_id` and add a new
/// order with `new_order_id` at a new price/size. Per spec the replacement is a
/// NEW order that LOSES time priority (goes to the back of its price level).
struct OrderReplace {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;
  OrderId old_order_id = kInvalidOrderId;
  OrderId new_order_id = kInvalidOrderId;
  Price price = kInvalidPrice;
  Quantity quantity = 0;
};

/// Trade ('P', §4.5.1) — a non-displayable (hidden/odd-lot) trade. Carries no
/// book state change; used only for tape/volume statistics.
struct TradeEvent {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;
  OrderId order_id = kInvalidOrderId;
  Symbol symbol{};
  Side side = Side::Buy;
  Price price = kInvalidPrice;
  Quantity quantity = 0;
  std::uint64_t match_number = 0;
};

/// Cross Trade ('Q', §4.5.2) — opening/closing/halt cross. Reports the crossed
/// volume and price; no continuous-book change. `cross_type`: 'O' open, 'C'
/// close, 'H' halt/IPO, 'I' intraday.
struct CrossTrade {
  Timestamp timestamp = 0;
  std::uint16_t stock_locate = 0;
  Symbol symbol{};
  Price price = kInvalidPrice;
  std::uint64_t quantity = 0;  ///< Cross share fields are 64-bit (§4.5.2).
  std::uint64_t match_number = 0;
  char cross_type = 0;
};

}  // namespace nanobook::itch

#endif  // NANOBOOK_ITCH_ITCH_EVENTS_H
