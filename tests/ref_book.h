// ===========================================================================
// ref_book.h — RefBook: the reference / oracle order book (cold path).
//
// This is the DELIBERATELY SIMPLE, obviously-correct book. The fast hybrid-ladder
// OrderBook (src/book — bounded dense band + std::map spillover) is diff-tested
// against it over millions of synthetic
// ITCH messages: if the fast book and RefBook ever disagree on book_hash(), the
// fast book is wrong. So RefBook trades speed for readability on purpose and is
// EXEMPT from the hot-path "no std::map/list" rule (see docs/DESIGN.md §7) — it lives on
// the cold/oracle path.
//
// Representation: two ordered maps (bids, asks) keyed by price; each price level
// holds a FIFO std::deque of resting orders (arrival order == time priority). A
// side-agnostic OrderId -> {side, price} index makes cancel/execute/replace an
// O(log P) lookup. Nothing here is tuned; it is meant to be read and trusted.
//
// It satisfies `nanobook::Book` (src/book/book_api.h) at compile time.
// ===========================================================================
#ifndef NANOBOOK_TESTS_REF_BOOK_H
#define NANOBOOK_TESTS_REF_BOOK_H

#include "book/book_api.h"
#include "common/hash.h"
#include "common/types.h"

#include <bit>
#include <cstdint>
#include <deque>
#include <map>
#include <unordered_map>

namespace nanobook {

/// Reference limit order book. Single-symbol (the mutation API carries no
/// symbol — one RefBook instance per symbol), matching book_api.h exactly.
class RefBook {
 public:
  /// Insert a new resting order at the BACK of its price level (time priority
  /// = arrival). Assumes `id` is not already live (true for well-formed ITCH).
  void add(OrderId id, Side side, Price price, Quantity qty) {
    side_map(side)[price].push_back(Order{id, qty});
    index_[id] = Locator{side, price};
  }

  /// ITCH 'X' partial cancel (and 'D' cancel-all when qty covers the order):
  /// remove `qty` shares from the named order; if that empties it, drop it.
  void cancel(OrderId id, Quantity qty) { reduce(id, qty); }

  /// ITCH 'E'/'C' execution: `qty` shares trade out of the named resting order.
  /// Book effect is identical to a partial cancel (the shares simply leave).
  void execute(OrderId id, Quantity qty) { reduce(id, qty); }

  /// ITCH 'U' replace: delete old_id, then insert new_id at the new price/qty.
  /// The replacement LOSES time priority (added at the back of the new level).
  /// The new order keeps the old order's side (replace never changes side).
  void replace(OrderId old_id, OrderId new_id, Price price, Quantity qty) {
    auto it = index_.find(old_id);
    if (it == index_.end()) return;  // unknown id: nothing to replace.
    const Side side = it->second.side;
    erase_order(old_id);
    add(new_id, side, price, qty);
  }

  /// Highest bid price, or kInvalidPrice if the bid side is empty. Levels are
  /// removed as soon as they empty, so rbegin() is always a live top-of-book.
  [[nodiscard]] Price best_bid() const {
    return bids_.empty() ? kInvalidPrice : bids_.rbegin()->first;
  }

  /// Lowest ask price, or kInvalidPrice if the ask side is empty.
  [[nodiscard]] Price best_ask() const {
    return asks_.empty() ? kInvalidPrice : asks_.begin()->first;
  }

  /// Total resting shares at (side, price); 0 if there is no such level.
  [[nodiscard]] Quantity level_qty(Side side, Price price) const {
    const auto& m = (side == Side::Buy) ? bids_ : asks_;
    const auto it = m.find(price);
    if (it == m.end()) return 0;
    Quantity total = 0;
    for (const Order& o : it->second) total += o.qty;
    return total;
  }

  /// Order-independent hash of every non-empty (side, price) level total.
  /// Layout per level: FNV-1a over [side(1) | price(int64 LE, 8) | qty(u64 LE,
  /// 8)], with NO symbol bytes (this book is single-symbol); per-level hashes
  /// are XORed together so the result is independent of insertion order.
  /// MUST match the fast book byte-for-byte for differential testing.
  [[nodiscard]] std::uint64_t book_hash() const {
    std::uint64_t h = 0;
    for (const auto& [price, level] : bids_) {
      h ^= level_hash(Side::Buy, price, total_qty(level));
    }
    for (const auto& [price, level] : asks_) {
      h ^= level_hash(Side::Sell, price, total_qty(level));
    }
    return h;
  }

 private:
  /// A resting order at a price level: id plus remaining shares.
  struct Order {
    OrderId id = kInvalidOrderId;
    Quantity qty = 0;
  };
  /// Where a live order sits, so cancel/execute/replace can find it in O(log P).
  struct Locator {
    Side side = Side::Buy;
    Price price = kInvalidPrice;
  };

  std::map<Price, std::deque<Order>> bids_;  ///< price -> FIFO of resting bids.
  std::map<Price, std::deque<Order>> asks_;  ///< price -> FIFO of resting asks.
  std::unordered_map<OrderId, Locator> index_;  ///< order id -> its {side,price}.

  std::map<Price, std::deque<Order>>& side_map(Side side) {
    return (side == Side::Buy) ? bids_ : asks_;
  }

  /// Remove `qty` shares from `id`; delete the order (and its now-empty level)
  /// if the shares meet or exceed what remains. Shared by cancel and execute.
  void reduce(OrderId id, Quantity qty) {
    const auto it = index_.find(id);
    if (it == index_.end()) return;  // unknown id: no-op (robust oracle).
    std::deque<Order>& level = side_map(it->second.side)[it->second.price];
    for (auto oit = level.begin(); oit != level.end(); ++oit) {
      if (oit->id != id) continue;
      if (qty >= oit->qty) {  // fully consumed -> remove the order entirely.
        level.erase(oit);
        erase_empty_level(it->second.side, it->second.price);
        index_.erase(it);
      } else {
        oit->qty -= qty;
      }
      return;
    }
  }

  /// Remove `id` entirely (delete). Precondition: `id` is live.
  void erase_order(OrderId id) {
    const auto it = index_.find(id);
    if (it == index_.end()) return;
    std::deque<Order>& level = side_map(it->second.side)[it->second.price];
    for (auto oit = level.begin(); oit != level.end(); ++oit) {
      if (oit->id == id) {
        level.erase(oit);
        break;
      }
    }
    erase_empty_level(it->second.side, it->second.price);
    index_.erase(it);
  }

  /// Drop a price level from its side map once it holds no orders, so
  /// best_bid/best_ask and book_hash never see empty levels.
  void erase_empty_level(Side side, Price price) {
    std::map<Price, std::deque<Order>>& m = side_map(side);
    const auto it = m.find(price);
    if (it != m.end() && it->second.empty()) m.erase(it);
  }

  static std::uint64_t total_qty(const std::deque<Order>& level) {
    std::uint64_t total = 0;
    for (const Order& o : level) total += o.qty;
    return total;
  }

  /// FNV-1a over [side(1) | price(int64 LE) | qty(u64 LE)] — see book_hash().
  static std::uint64_t level_hash(Side side, Price price, std::uint64_t qty) {
    std::uint64_t h = kFnvOffsetBasis;
    const auto mix = [&h](std::uint8_t byte) {
      h ^= byte;
      h *= kFnvPrime;
    };
    mix(static_cast<std::uint8_t>(side));  // 'B' (0x42) or 'S' (0x53).
    const std::uint64_t price_bits = std::bit_cast<std::uint64_t>(price);
    for (int i = 0; i < 8; ++i) mix(static_cast<std::uint8_t>((price_bits >> (i * 8)) & 0xFFU));
    for (int i = 0; i < 8; ++i) mix(static_cast<std::uint8_t>((qty >> (i * 8)) & 0xFFU));
    return h;
  }
};

// Fail the build here (not at some distant call site) if RefBook ever drifts
// out of the frozen Book contract.
static_assert(Book<RefBook>, "RefBook must satisfy the nanobook::Book concept");

}  // namespace nanobook

#endif  // NANOBOOK_TESTS_REF_BOOK_H
