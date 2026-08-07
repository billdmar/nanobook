// ===========================================================================
// messages.h — NASDAQ TotalView-ITCH 5.0 wire decode.
//
// Maps raw big-endian wire bytes -> the clean host-endian structs defined in
// itch_events.h. This is the ONLY place the byte layout of the wire lives; the
// book/engine never see a raw byte.
//
// Design rules (hot path; see docs/DESIGN_NOTES.md):
//   - Decode is pure pointer arithmetic + struct fills: NO heap, NO exceptions,
//     NO virtual dispatch. Every decode_* is `noexcept` and allocation-free.
//   - Portable big-endian reads: we assemble multi-byte fields byte-by-byte via
//     read_beN() rather than reinterpret_cast'ing a packed struct. That is
//     endianness-correct on x86 CI *and* Apple Silicon and avoids UB from
//     misaligned/aliased loads — the reason we do NOT overlay packed structs.
//   - Each field is commented with its offset *after the 1-byte message type*
//     (i.e. the offset within the `body` pointer the reader hands us). Section
//     numbers cite NASDAQ TotalView-ITCH 5.0.
//
// Wire framing note (see mmap_reader.h): on the wire each message is preceded
// by a 2-byte big-endian length prefix that counts the message INCLUDING its
// 1-byte type code. The reader strips the type byte and hands each decode_* a
// `body` pointer (first payload byte = stock_locate) and the body length
// (= declared length - 1). The kBodyLen_* constants below are those body
// lengths; the full on-wire message length is kBodyLen_* + 1.
// ===========================================================================
#ifndef NANOBOOK_ITCH_MESSAGES_H
#define NANOBOOK_ITCH_MESSAGES_H

#include "common/types.h"
#include "itch/itch_events.h"

#include <cstdint>

namespace nanobook::itch {

// ---------------------------------------------------------------------------
// Portable big-endian field readers.
//
// Each assembles the value from individual bytes (most-significant first), so
// the result is independent of host byte order. Kept tiny and `inline` so they
// fold away completely under -O2/-O3. Callers must have already bounds-checked
// that `p` has enough bytes (the parser does this; the decode_* functions assume
// it — see the kBodyLen_* note below).
// ---------------------------------------------------------------------------

/// Read a 16-bit big-endian unsigned integer.
[[nodiscard]] inline std::uint16_t read_be16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                    static_cast<std::uint16_t>(p[1]));
}

/// Read a 32-bit big-endian unsigned integer.
[[nodiscard]] inline std::uint32_t read_be32(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

/// Read a 48-bit big-endian unsigned integer (the ITCH 6-byte timestamp, §4.1)
/// widened into a u64. Result fits comfortably in 48 bits of the u64.
[[nodiscard]] inline std::uint64_t read_be48(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint64_t>(p[0]) << 40) | (static_cast<std::uint64_t>(p[1]) << 32) |
         (static_cast<std::uint64_t>(p[2]) << 24) | (static_cast<std::uint64_t>(p[3]) << 16) |
         (static_cast<std::uint64_t>(p[4]) << 8) | static_cast<std::uint64_t>(p[5]);
}

/// Read a 64-bit big-endian unsigned integer.
[[nodiscard]] inline std::uint64_t read_be64(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint64_t>(p[0]) << 56) | (static_cast<std::uint64_t>(p[1]) << 48) |
         (static_cast<std::uint64_t>(p[2]) << 40) | (static_cast<std::uint64_t>(p[3]) << 32) |
         (static_cast<std::uint64_t>(p[4]) << 24) | (static_cast<std::uint64_t>(p[5]) << 16) |
         (static_cast<std::uint64_t>(p[6]) << 8) | static_cast<std::uint64_t>(p[7]);
}

/// Copy an 8-byte fixed-width symbol field verbatim (space-padded on the wire,
/// §4.3.1). Stored as-is so equality/hash stay trivial byte compares.
[[nodiscard]] inline Symbol read_symbol(const std::uint8_t* p) noexcept {
  Symbol s;
  for (std::size_t i = 0; i < 8; ++i) s.bytes[i] = static_cast<char>(p[i]);
  return s;
}

// ---------------------------------------------------------------------------
// Body lengths (bytes AFTER the 1-byte type code). The full on-wire message
// length prefix = kBodyLen_* + 1. The parser uses these as the minimum bytes a
// decode_* needs; a shorter body is a truncated/corrupt message and is skipped.
//
// Every layout shares a 10-byte header: stock_locate(2) @0, tracking(2) @2,
// timestamp(6) @4. Type-specific payload therefore starts at offset 10.
// ---------------------------------------------------------------------------
inline constexpr std::size_t kBodyLen_SystemEvent = 11;             // 'S' §4.1  (wire 12)
inline constexpr std::size_t kBodyLen_StockDirectory = 38;          // 'R' §4.2.1 (wire 39)
inline constexpr std::size_t kBodyLen_AddOrder = 35;                // 'A' §4.3.1 (wire 36)
inline constexpr std::size_t kBodyLen_AddOrderWithMpid = 39;        // 'F' §4.3.2 (wire 40)
inline constexpr std::size_t kBodyLen_OrderExecuted = 30;           // 'E' §4.4.1 (wire 31)
inline constexpr std::size_t kBodyLen_OrderExecutedWithPrice = 35;  // 'C' §4.4.2 (wire 36)
inline constexpr std::size_t kBodyLen_OrderCancel = 22;             // 'X' §4.4.3 (wire 23)
inline constexpr std::size_t kBodyLen_OrderDelete = 18;             // 'D' §4.4.4 (wire 19)
inline constexpr std::size_t kBodyLen_OrderReplace = 34;            // 'U' §4.4.5 (wire 35)
inline constexpr std::size_t kBodyLen_Trade = 43;                   // 'P' §4.5.1 (wire 44)
inline constexpr std::size_t kBodyLen_CrossTrade = 39;              // 'Q' §4.5.2 (wire 40)

// ---------------------------------------------------------------------------
// Decoders: raw body bytes -> decoded event struct. Caller guarantees
// `body` has at least the matching kBodyLen_* bytes (parser bounds-checks).
// ---------------------------------------------------------------------------

/// 'S' System Event (§4.1): event_code(1) @10.
[[nodiscard]] inline SystemEvent decode_system_event(const std::uint8_t* body) noexcept {
  SystemEvent e;
  e.timestamp = read_be48(body + 4);
  e.code = static_cast<char>(body[10]);
  return e;
}

/// 'R' Stock Directory (§4.2.1): symbol(8) @10. Remaining reference-data fields
/// (market category, financial status, round-lot size, ...) are decode-and-skip
/// — we only need what a book/replay uses, and the message length carries us
/// over the rest.
[[nodiscard]] inline StockDirectory decode_stock_directory(const std::uint8_t* body) noexcept {
  StockDirectory e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.symbol = read_symbol(body + 10);
  return e;
}

/// 'A'/'F' Add Order (§4.3.1/§4.3.2): order_ref(8) @10, buy_sell(1) @18,
/// shares(4) @19, stock(8) @23, price(4) @31. 'F' appends attribution(4) @35
/// which we ignore for book-building. `with_mpid` selects which message it is.
[[nodiscard]] inline AddOrder decode_add_order(const std::uint8_t* body, bool with_mpid) noexcept {
  AddOrder e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.order_id = read_be64(body + 10);
  // buy_sell byte is ASCII 'B'/'S'; Side's underlying values match, so this is a
  // direct cast with no lookup table (see types.h Side).
  e.side = static_cast<Side>(static_cast<char>(body[18]));
  e.quantity = read_be32(body + 19);
  e.symbol = read_symbol(body + 23);
  e.price = static_cast<Price>(read_be32(body + 31));  // widen u32 wire -> i64
  e.has_mpid = with_mpid;
  return e;
}

/// 'E' Order Executed (§4.4.1): order_ref(8) @10, executed_shares(4) @18,
/// match_number(8) @22.
[[nodiscard]] inline OrderExecuted decode_order_executed(const std::uint8_t* body) noexcept {
  OrderExecuted e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.order_id = read_be64(body + 10);
  e.executed_quantity = read_be32(body + 18);
  e.match_number = read_be64(body + 22);
  return e;
}

/// 'C' Order Executed With Price (§4.4.2): order_ref(8) @10, executed_shares(4)
/// @18, match_number(8) @22, printable(1) @30, exec_price(4) @31. `printable`
/// byte is ASCII 'Y'/'N'.
[[nodiscard]] inline OrderExecutedWithPrice
decode_order_executed_with_price(const std::uint8_t* body) noexcept {
  OrderExecutedWithPrice e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.order_id = read_be64(body + 10);
  e.executed_quantity = read_be32(body + 18);
  e.match_number = read_be64(body + 22);
  e.printable = (static_cast<char>(body[30]) == 'Y');
  e.price = static_cast<Price>(read_be32(body + 31));
  return e;
}

/// 'X' Order Cancel (§4.4.3): order_ref(8) @10, canceled_shares(4) @18.
[[nodiscard]] inline OrderCancel decode_order_cancel(const std::uint8_t* body) noexcept {
  OrderCancel e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.order_id = read_be64(body + 10);
  e.canceled_quantity = read_be32(body + 18);
  return e;
}

/// 'D' Order Delete (§4.4.4): order_ref(8) @10.
[[nodiscard]] inline OrderDelete decode_order_delete(const std::uint8_t* body) noexcept {
  OrderDelete e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.order_id = read_be64(body + 10);
  return e;
}

/// 'U' Order Replace (§4.4.5): orig_order_ref(8) @10, new_order_ref(8) @18,
/// shares(4) @26, price(4) @30.
[[nodiscard]] inline OrderReplace decode_order_replace(const std::uint8_t* body) noexcept {
  OrderReplace e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.old_order_id = read_be64(body + 10);
  e.new_order_id = read_be64(body + 18);
  e.quantity = read_be32(body + 26);
  e.price = static_cast<Price>(read_be32(body + 30));
  return e;
}

/// 'P' Trade non-cross (§4.5.1): order_ref(8) @10, buy_sell(1) @18, shares(4)
/// @19, stock(8) @23, price(4) @31, match_number(8) @35.
[[nodiscard]] inline TradeEvent decode_trade(const std::uint8_t* body) noexcept {
  TradeEvent e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.order_id = read_be64(body + 10);
  e.side = static_cast<Side>(static_cast<char>(body[18]));
  e.quantity = read_be32(body + 19);
  e.symbol = read_symbol(body + 23);
  e.price = static_cast<Price>(read_be32(body + 31));
  e.match_number = read_be64(body + 35);
  return e;
}

/// 'Q' Cross Trade (§4.5.2): shares(8) @10, stock(8) @18, cross_price(4) @26,
/// match_number(8) @30, cross_type(1) @38. Cross share field is 64-bit.
[[nodiscard]] inline CrossTrade decode_cross_trade(const std::uint8_t* body) noexcept {
  CrossTrade e;
  e.stock_locate = read_be16(body + 0);
  e.timestamp = read_be48(body + 4);
  e.quantity = read_be64(body + 10);
  e.symbol = read_symbol(body + 18);
  e.price = static_cast<Price>(read_be32(body + 26));
  e.match_number = read_be64(body + 30);
  e.cross_type = static_cast<char>(body[38]);
  return e;
}

}  // namespace nanobook::itch

#endif  // NANOBOOK_ITCH_MESSAGES_H
