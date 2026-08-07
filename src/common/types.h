// ===========================================================================
// types.h — the shared type vocabulary for the whole project, and part of the
// interface contract every layer depends on; change it deliberately.
//
// The price/quantity/side/order-id types every layer speaks, plus the Trade
// struct the matching engine emits. Keeping these in one stable header is what
// lets the parser, both book implementations, and the engine be built
// independently and still interlock.
//
// Units follow the NASDAQ TotalView-ITCH 5.0 spec (§1.2, §4):
//   - Prices are integers in 1/10,000-dollar units (4 implied decimals):
//     the wire carries a uint32; we widen to a signed 64-bit integer so that
//     spread/mid arithmetic can never overflow or go negative unexpectedly.
//   - Quantities ("shares") are 32-bit unsigned.
//   - Order reference numbers are 64-bit unsigned.
//   - Timestamps are nanoseconds since midnight (ITCH ships 6 bytes; §4.1).
// ===========================================================================
#ifndef NANOBOOK_COMMON_TYPES_H
#define NANOBOOK_COMMON_TYPES_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace nanobook {

/// Integer price in 1/10,000-dollar units (4 implied decimals). Signed 64-bit
/// so spread/mid math is safe; the ITCH wire value is an unsigned 32-bit field.
using Price = std::int64_t;

/// Share quantity. ITCH order/execution share fields are 32-bit unsigned.
using Quantity = std::uint32_t;

/// Order reference number (ITCH "order reference number", §4.2).
using OrderId = std::uint64_t;

/// Nanoseconds since midnight (Eastern). ITCH packs this in 6 bytes (§4.1);
/// we decode into a full 64-bit integer.
using Timestamp = std::uint64_t;

/// Number of implied decimal places on an ITCH price field (§1.2).
inline constexpr int kPriceDecimals = 4;
/// Scale factor: wire-integer price -> dollars is `price / kPriceScale`.
inline constexpr Price kPriceScale = 10000;

/// Sentinel for "no price" (e.g. an empty side of the book). Chosen negative so
/// it can never collide with a real ITCH price (which is non-negative).
inline constexpr Price kInvalidPrice = -1;
/// Sentinel for "no such order".
inline constexpr OrderId kInvalidOrderId = 0;

/// Book side. Underlying values match the ITCH "Buy/Sell Indicator" ASCII codes
/// ('B'/'S', §4.2) so decode is a direct assignment with no lookup table.
enum class Side : char { Buy = 'B', Sell = 'S' };

/// The opposite side — used throughout matching and top-of-book queries.
constexpr Side opposite(Side s) noexcept { return s == Side::Buy ? Side::Sell : Side::Buy; }

/// A NASDAQ stock symbol: 8 bytes, left-justified and space-padded on the wire
/// (§4.3.1). Stored verbatim (padding included) so equality is a trivial byte
/// comparison on the hot path; hashing (cold path) is FNV-1a over the 8 bytes.
/// Use `trimmed()` for a space-stripped logical name (printing).
struct Symbol {
  std::array<char, 8> bytes{};

  /// Build from a (possibly short) name, right-padding with spaces to 8 bytes.
  static Symbol from(std::string_view name) noexcept {
    Symbol s;
    s.bytes.fill(' ');
    const std::size_t n = name.size() < 8 ? name.size() : 8;
    for (std::size_t i = 0; i < n; ++i) s.bytes[i] = name[i];
    return s;
  }

  /// Logical name with trailing spaces removed (cold path — for printing).
  [[nodiscard]] std::string trimmed() const {
    std::size_t end = bytes.size();
    while (end > 0 && bytes[end - 1] == ' ') --end;
    return std::string(bytes.data(), end);
  }

  friend bool operator==(const Symbol& a, const Symbol& b) noexcept { return a.bytes == b.bytes; }
  friend bool operator!=(const Symbol& a, const Symbol& b) noexcept { return !(a == b); }
};

/// A completed trade as reported by the matching engine. Carries both sides'
/// order ids plus the side of the aggressor (the incoming order that crossed).
struct Trade {
  Price price = kInvalidPrice;      ///< Execution price (1/10,000-dollar units).
  Quantity quantity = 0;            ///< Shares traded.
  OrderId aggressor_order_id = kInvalidOrderId;  ///< Incoming (crossing) order.
  OrderId resting_order_id = kInvalidOrderId;    ///< Passive (resting) order hit.
  Side aggressor_side = Side::Buy;  ///< Side of the aggressor.
  Timestamp timestamp = 0;          ///< When the match occurred (ns since midnight).
};

}  // namespace nanobook

/// Hash specialization so `Symbol` can key an unordered_map (cold-path lookups
/// such as symbol -> book). FNV-1a over the 8 raw bytes.
template <>
struct std::hash<nanobook::Symbol> {
  std::size_t operator()(const nanobook::Symbol& s) const noexcept {
    std::uint64_t h = 14695981039346656037ULL;  // FNV-1a 64-bit offset basis (0xcbf29ce484222325)
    for (char c : s.bytes) {
      h ^= static_cast<std::uint8_t>(c);
      h *= 1099511628211ULL;  // FNV-1a 64-bit prime (0x100000001b3)
    }
    return static_cast<std::size_t>(h);
  }
};

#endif  // NANOBOOK_COMMON_TYPES_H
