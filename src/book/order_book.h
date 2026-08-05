// ===========================================================================
// order_book.h — the fast limit order book (hot-path critical).
//
// This is the centerpiece the whole project is built to show off. It satisfies
// the frozen `nanobook::Book` concept (book_api.h) and MUST agree with the
// std::map RefBook (tests/ref_book.h) on book_hash() over millions of messages —
// that lockstep differential test (G2) is the correctness proof.
//
// DATA STRUCTURES (each defended in docs/DESIGN.md):
//   * Flat price ladder — two contiguous arrays of levels (bids_, asks_) indexed
//     by tick offset (price - base_). Best-bid/ask is array indexing plus a
//     tracked active-bound cursor, i.e. O(1) amortized, versus std::map's
//     O(log P) pointer-chasing tree walk. The ladder GROWS on the cold path if a
//     price lands outside the current band (rare; never in the steady-state hot
//     loop), so it is correct for any price yet compact per symbol.
//   * Intrusive doubly-linked FIFO per level — order nodes carry their own
//     prev/next (order_pool.h), so cancel is an O(1) unlink with no list-node
//     allocation and no scan.
//   * Open-addressing hash id->node (order_index.h) — O(1) average lookup, flat,
//     zero per-entry allocation.
//   * Fixed-capacity object pool (order_pool.h) — nodes live in one reserved
//     slab; add/cancel/execute/replace never touch the heap.
//
// Bids and asks are kept in SEPARATE ladders (like RefBook's two maps) so the
// same price can rest on both sides and book_hash() hashes each (side,price)
// level independently — byte-identical to RefBook.
// ===========================================================================
#ifndef NANOBOOK_BOOK_ORDER_BOOK_H
#define NANOBOOK_BOOK_ORDER_BOOK_H

#include "book/book_api.h"
#include "book/order_index.h"
#include "book/order_pool.h"
#include "common/hash.h"
#include "common/types.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nanobook {

/// The fast book, templated on its order-id index type ONLY so the v2/v3
/// performance comparison can swap that one component (open-addressing vs
/// std::unordered_map) with everything else held fixed. Default = the flat
/// open-addressing OrderIndex (this is the production/v3 book); `OrderBook` is
/// the convenient alias below.
template <class IndexT = OrderIndex>
class BasicOrderBook {
 public:
  /// Default: a modest ladder band and pool that grow on the cold path as the
  /// session demands. Chosen small so thousands of per-symbol books stay light
  /// in the replay tool; steady-state operations never reallocate.
  BasicOrderBook() : BasicOrderBook(/*pool_capacity=*/1u << 16, /*initial_ticks=*/1u << 12) {}

  BasicOrderBook(std::size_t pool_capacity, std::size_t initial_ticks)
      : pool_(pool_capacity), index_(pool_capacity), ladder_ticks_(round_up_pow2(initial_ticks)) {
    bids_.assign(ladder_ticks_, Level{});
    asks_.assign(ladder_ticks_, Level{});
  }

  // --- Book concept: mutations (hot path) ---

  void add(OrderId id, Side side, Price price, Quantity qty) noexcept {
    const std::size_t off = offset_for(price);  // cold-path grows the band if needed
    NodeIndex n = pool_.allocate();
    if (n == kNullIndex) return;  // pool exhausted (cold config error): drop.
    OrderNode& node = pool_[n];
    node.id = id;
    node.qty = qty;
    node.price = price;
    node.side = side;
    node.prev = kNullIndex;
    node.next = kNullIndex;
    link_back(side_ladder(side), off, n);
    index_.put(id, n);
    bump_active(side, off);
  }

  void cancel(OrderId id, Quantity qty) noexcept { reduce(id, qty); }

  void execute(OrderId id, Quantity qty) noexcept { reduce(id, qty); }

  void replace(OrderId old_id, OrderId new_id, Price price, Quantity qty) noexcept {
    const NodeIndex n = index_.get(old_id);
    if (n == kNullIndex) return;
    const Side side = pool_[n].side;  // replace never changes side
    remove_node(old_id, n);
    add(new_id, side, price, qty);  // new order, back of new level (loses priority)
  }

  // --- Book concept: queries ---

  [[nodiscard]] Price best_bid() const noexcept {
    const std::size_t off = top_bid_offset();
    return off == kNoOffset ? kInvalidPrice : price_at(off);
  }

  [[nodiscard]] Price best_ask() const noexcept {
    const std::size_t off = top_ask_offset();
    return off == kNoOffset ? kInvalidPrice : price_at(off);
  }

  [[nodiscard]] Quantity level_qty(Side side, Price price) const noexcept {
    if (price < base_ || !in_band(price)) return 0;
    const std::size_t off = static_cast<std::size_t>(price - base_);
    const std::vector<Level>& l = (side == Side::Buy) ? bids_ : asks_;
    return static_cast<Quantity>(l[off].total_qty);
  }

  /// Order-independent hash of every non-empty (side, price) level total, byte
  /// layout identical to RefBook: FNV-1a over [side(1) | price(int64 LE) |
  /// qty(u64 LE)], XORed across levels. This is the differential oracle.
  [[nodiscard]] std::uint64_t book_hash() const noexcept {
    std::uint64_t h = 0;
    for (std::size_t off = 0; off < ladder_ticks_; ++off) {
      if (bids_[off].total_qty) h ^= level_hash(Side::Buy, price_at(off), bids_[off].total_qty);
      if (asks_[off].total_qty) h ^= level_hash(Side::Sell, price_at(off), asks_[off].total_qty);
    }
    return h;
  }

 private:
  static constexpr std::size_t kNoOffset = ~std::size_t{0};

  /// A price level: an intrusive FIFO of node indices plus the running total.
  struct Level {
    NodeIndex head = kNullIndex;
    NodeIndex tail = kNullIndex;
    std::uint64_t total_qty = 0;
  };

  std::vector<Level>& side_ladder(Side s) noexcept { return (s == Side::Buy) ? bids_ : asks_; }

  [[nodiscard]] Price price_at(std::size_t off) const noexcept {
    return base_ + static_cast<Price>(off);
  }
  [[nodiscard]] bool in_band(Price price) const noexcept {
    return price - base_ >= 0 && static_cast<std::size_t>(price - base_) < ladder_ticks_;
  }

  // Append node `n` to the back of level `off` on ladder `l` (FIFO/time order).
  void link_back(std::vector<Level>& l, std::size_t off, NodeIndex n) noexcept {
    Level& lvl = l[off];
    if (lvl.tail == kNullIndex) {
      lvl.head = lvl.tail = n;
    } else {
      pool_[lvl.tail].next = n;
      pool_[n].prev = lvl.tail;
      lvl.tail = n;
    }
    lvl.total_qty += pool_[n].qty;
  }

  // Remove `qty` shares from order `id`; if it empties, unlink and free it.
  void reduce(OrderId id, Quantity qty) noexcept {
    const NodeIndex n = index_.get(id);
    if (n == kNullIndex) return;
    OrderNode& node = pool_[n];
    if (qty >= node.qty) {
      remove_node(id, n);
    } else {
      node.qty -= qty;
      level_of(node).total_qty -= qty;
    }
  }

  // Fully unlink node `n` (order `id`) from its level and return it to the pool.
  void remove_node(OrderId id, NodeIndex n) noexcept {
    OrderNode& node = pool_[n];
    Level& lvl = level_of(node);
    lvl.total_qty -= node.qty;
    if (node.prev != kNullIndex) {
      pool_[node.prev].next = node.next;
    } else {
      lvl.head = node.next;
    }
    if (node.next != kNullIndex) {
      pool_[node.next].prev = node.prev;
    } else {
      lvl.tail = node.prev;
    }
    index_.erase(id);
    pool_.deallocate(n);
  }

  [[nodiscard]] Level& level_of(const OrderNode& node) noexcept {
    const std::size_t off = static_cast<std::size_t>(node.price - base_);
    return side_ladder(node.side)[off];
  }

  // --- Active-bound cursors: O(1) amortized top-of-book -------------------
  // We track the highest bid offset and lowest ask offset ever pushed, then on
  // query walk inward past levels that have since emptied. Each level is skipped
  // at most once as it empties, so the total skip work is amortized O(1)/op.

  void bump_active(Side side, std::size_t off) noexcept {
    if (side == Side::Buy) {
      if (max_bid_off_ == kNoOffset || off > max_bid_off_) max_bid_off_ = off;
    } else {
      if (min_ask_off_ == kNoOffset || off < min_ask_off_) min_ask_off_ = off;
    }
  }

  [[nodiscard]] std::size_t top_bid_offset() const noexcept {
    std::size_t off = max_bid_off_;
    while (off != kNoOffset && bids_[off].total_qty == 0) {
      if (off == 0) return kNoOffset;
      --off;
    }
    max_bid_off_ = off;  // cache the walk (mutable cursor)
    return (off != kNoOffset && bids_[off].total_qty) ? off : kNoOffset;
  }

  [[nodiscard]] std::size_t top_ask_offset() const noexcept {
    std::size_t off = min_ask_off_;
    while (off != kNoOffset && off < ladder_ticks_ && asks_[off].total_qty == 0) ++off;
    if (off >= ladder_ticks_) return kNoOffset;
    min_ask_off_ = off;
    return (off != kNoOffset && asks_[off].total_qty) ? off : kNoOffset;
  }

  // --- Cold-path band management ------------------------------------------
  // Map a price to a ladder offset, growing/rebasing the band if the price falls
  // outside it. First price seeds the base near the middle so the book can grow
  // either way without an immediate rebase. Never called in the steady state.

  [[nodiscard]] std::size_t offset_for(Price price) noexcept {
    if (!seeded_) {
      base_ = price - static_cast<Price>(ladder_ticks_ / 2);
      seeded_ = true;
    }
    if (in_band(price)) return static_cast<std::size_t>(price - base_);
    rebase_to_include(price);
    return static_cast<std::size_t>(price - base_);
  }

  // Grow the ladder (and shift base) so both the current active range and
  // `price` fit, preserving every resting level's logical price. Cold path.
  void rebase_to_include(Price price) noexcept {
    Price lo = price;
    Price hi = price;
    for (std::size_t off = 0; off < ladder_ticks_; ++off) {
      if (bids_[off].total_qty || asks_[off].total_qty ||
          bids_[off].head != kNullIndex || asks_[off].head != kNullIndex) {
        lo = min_price(lo, price_at(off));
        hi = max_price(hi, price_at(off));
      }
    }
    const std::size_t needed = static_cast<std::size_t>(hi - lo) + 1;
    std::size_t new_ticks = round_up_pow2(needed * 2);  // headroom to reduce rebases
    const Price new_base = lo - static_cast<Price>((new_ticks - needed) / 2);

    std::vector<Level> nb(new_ticks, Level{});
    std::vector<Level> na(new_ticks, Level{});
    // Copy ONLY populated levels. Empty levels lie outside [lo,hi] and would map
    // to an out-of-range destination offset under new_base; populated ones are
    // within [lo,hi] by construction, hence always inside the new band.
    for (std::size_t off = 0; off < ladder_ticks_; ++off) {
      const Price p = price_at(off);
      if (bids_[off].head != kNullIndex) nb[static_cast<std::size_t>(p - new_base)] = bids_[off];
      if (asks_[off].head != kNullIndex) na[static_cast<std::size_t>(p - new_base)] = asks_[off];
    }
    const bool had_bid = max_bid_off_ != kNoOffset;
    const bool had_ask = min_ask_off_ != kNoOffset;
    bids_.swap(nb);
    asks_.swap(na);
    base_ = new_base;
    ladder_ticks_ = new_ticks;
    // Old cursor offsets are meaningless under the new base. Reset each to the
    // extreme its query walks FROM (bids walk down from the top of band, asks
    // walk up from the bottom) so the next top_*_offset() re-finds the true top.
    // This one-time O(band) rescan is cold-path only (rebases are rare).
    max_bid_off_ = had_bid ? ladder_ticks_ - 1 : kNoOffset;
    min_ask_off_ = had_ask ? 0 : kNoOffset;
  }

  static Price min_price(Price a, Price b) noexcept { return a < b ? a : b; }
  static Price max_price(Price a, Price b) noexcept { return a > b ? a : b; }

  static std::size_t round_up_pow2(std::size_t n) noexcept {
    std::size_t p = 1;
    while (p < n) p <<= 1;
    return p;
  }

  // FNV-1a over [side(1) | price(int64 LE) | qty(u64 LE)] — matches RefBook.
  static std::uint64_t level_hash(Side side, Price price, std::uint64_t qty) noexcept {
    std::uint64_t h = kFnvOffsetBasis;
    const auto mix = [&h](std::uint8_t byte) {
      h ^= byte;
      h *= kFnvPrime;
    };
    mix(static_cast<std::uint8_t>(side));
    const std::uint64_t price_bits = std::bit_cast<std::uint64_t>(price);
    for (int i = 0; i < 8; ++i) mix(static_cast<std::uint8_t>((price_bits >> (i * 8)) & 0xFFU));
    for (int i = 0; i < 8; ++i) mix(static_cast<std::uint8_t>((qty >> (i * 8)) & 0xFFU));
    return h;
  }

  OrderPool pool_;
  IndexT index_;
  std::vector<Level> bids_;
  std::vector<Level> asks_;
  std::size_t ladder_ticks_ = 0;
  Price base_ = 0;
  bool seeded_ = false;
  mutable std::size_t max_bid_off_ = kNoOffset;  // cursor: highest active bid
  mutable std::size_t min_ask_off_ = kNoOffset;  // cursor: lowest active ask
};

/// Production book (v3): flat ladder + intrusive FIFO + pool + open-addressing
/// id index. This is THE OrderBook the parser/replay/bench use.
using OrderBook = BasicOrderBook<OrderIndex>;

static_assert(Book<OrderBook>, "OrderBook must satisfy the nanobook::Book concept");

}  // namespace nanobook

#endif  // NANOBOOK_BOOK_ORDER_BOOK_H
