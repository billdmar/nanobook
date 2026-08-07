// ===========================================================================
// order_book.h — the fast limit order book.
//
// Satisfies the `nanobook::Book` concept (book_api.h) and MUST agree with
// the std::map RefBook (tests/ref_book.h) on book_hash() over millions of
// messages — the lockstep differential test is the correctness proof.
//
// DATA STRUCTURES (each defended in docs/DESIGN_NOTES.md):
//   * HYBRID price ladder — a bounded contiguous array of levels per side
//     (bids_/asks_) indexed by tick offset (price - base_) for the liquid band
//     near the touch, PLUS a std::map<Price,Level> SPILLOVER per side for the
//     rare levels that fall outside the band. Best-bid/ask on the dense band is
//     array indexing + a two-level occupancy bitmap (genuinely O(1)) vs a
//     std::map tree walk; the spill is consulted only for far-from-touch prices.
//     WHY hybrid: real NASDAQ equity feeds carry prices spanning the full range
//     (penny stocks to $300k+, plus stub/sentinel quotes up to ~$200k), and a
//     dense array over that whole range is many GB per symbol. Real order flow
//     clusters tightly around each symbol's touch, so a bounded dense ladder
//     (capped at kMaxLadderTicks) covers the hot region and a small map absorbs
//     the ~4% of far levels — dense-near-touch + sparse-far, as real matching
//     engines do. The band GROWS/rebases on the cold path up to the cap.
//   * Intrusive doubly-linked FIFO per level (order_pool.h) — O(1) cancel unlink,
//     no list-node allocation.
//   * Open-addressing hash id->node (order_index.h) — O(1) average lookup, flat,
//     grows+rehashes on the cold path.
//   * Object pool (order_pool.h) — nodes in one growable slab; the in-band hot
//     path (add/cancel/execute/replace) never touches the heap.
//
// Bids and asks are separate structures (like RefBook's two maps) so the same
// price can rest on both sides; book_hash() hashes each (side,price) level total
// independently and XORs them — byte-identical to RefBook.
// ===========================================================================
#ifndef NANOBOOK_BOOK_ORDER_BOOK_H
#define NANOBOOK_BOOK_ORDER_BOOK_H

#include "book/book_api.h"
#include "book/level_bitmap.h"
#include "book/order_index.h"
#include "book/order_index_std.h"
#include "book/order_pool.h"
#include "common/hash.h"
#include "common/types.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <map>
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
  /// Default: SMALL initial pool + ladder band that both grow on the cold path
  /// as a symbol demands, and far levels spill to a map. A real ITCH day has
  /// thousands of symbols, most nearly idle; starting each book tiny keeps
  /// aggregate memory bounded while active symbols grow to fit (up to the ladder
  /// cap). Pool + index double/rehash on demand; steady-state ops never realloc.
  BasicOrderBook() : BasicOrderBook(/*pool_capacity=*/64, /*initial_ticks=*/256) {}

  BasicOrderBook(std::size_t pool_capacity, std::size_t initial_ticks)
      : pool_(pool_capacity), index_(pool_capacity), ladder_ticks_(round_up_pow2(initial_ticks)) {
    bids_.assign(ladder_ticks_, Level{});
    asks_.assign(ladder_ticks_, Level{});
    bid_bits_.resize(ladder_ticks_);
    ask_bits_.resize(ladder_ticks_);
  }

  // --- Book concept: mutations ---
  // In-band ops are hot-path and allocation-free; the cold path (ladder rebase,
  // pool/index growth, or a spillover map insert for a far price) may allocate.

  void add(OrderId id, Side side, Price price, Quantity qty) {
    const NodeIndex n = pool_.allocate();
    OrderNode& node = pool_[n];
    node.id = id;
    node.qty = qty;
    node.price = price;
    node.side = side;
    node.prev = kNullIndex;
    node.next = kNullIndex;
    link_back(level_ref_for_insert(side, price), n);
    index_.put(id, n);
    if (in_band(price)) set_level_occupancy(side, offset_of(price));
  }

  void cancel(OrderId id, Quantity qty) { reduce(id, qty); }

  void execute(OrderId id, Quantity qty) { reduce(id, qty); }

  void replace(OrderId old_id, OrderId new_id, Price price, Quantity qty) {
    const NodeIndex n = index_.get(old_id);
    if (n == kNullIndex) return;
    const Side side = pool_[n].side;  // replace never changes side
    remove_node(old_id, n);
    add(new_id, side, price, qty);  // new order, back of new level (loses priority)
  }

  // --- Book concept: queries ---

  [[nodiscard]] Price best_bid() const noexcept {
    const std::size_t off = top_bid_offset();
    const Price ladder_top = (off == kNoOffset) ? kInvalidPrice : price_at(off);
    const Price spill_top = bid_spill_.empty() ? kInvalidPrice : bid_spill_.rbegin()->first;
    // Highest bid wins; kInvalidPrice (-1) loses any real price under max().
    return ladder_top > spill_top ? ladder_top : spill_top;
  }

  [[nodiscard]] Price best_ask() const noexcept {
    const std::size_t off = top_ask_offset();
    const Price ladder_top = (off == kNoOffset) ? kInvalidPrice : price_at(off);
    const Price spill_top = ask_spill_.empty() ? kInvalidPrice : ask_spill_.begin()->first;
    // Lowest ask wins; handle kInvalidPrice explicitly (can't min() against -1).
    if (ladder_top == kInvalidPrice) return spill_top;
    if (spill_top == kInvalidPrice) return ladder_top;
    return ladder_top < spill_top ? ladder_top : spill_top;
  }

  [[nodiscard]] Quantity level_qty(Side side, Price price) const {
    if (in_band(price)) {
      const std::vector<Level>& l = (side == Side::Buy) ? bids_ : asks_;
      return static_cast<Quantity>(l[offset_of(price)].total_qty);
    }
    const std::map<Price, Level>& sp = (side == Side::Buy) ? bid_spill_ : ask_spill_;
    const auto it = sp.find(price);
    return it == sp.end() ? 0 : static_cast<Quantity>(it->second.total_qty);
  }

  /// Order-independent hash of every non-empty (side, price) level total, byte
  /// layout identical to RefBook: FNV-1a over [side(1) | price(int64 LE) |
  /// qty(u64 LE)], XORed across levels (dense band + spillover). The oracle.
  [[nodiscard]] std::uint64_t book_hash() const {
    std::uint64_t h = 0;
    for (std::size_t off = 0; off < ladder_ticks_; ++off) {
      if (bids_[off].total_qty) h ^= level_hash(Side::Buy, price_at(off), bids_[off].total_qty);
      if (asks_[off].total_qty) h ^= level_hash(Side::Sell, price_at(off), asks_[off].total_qty);
    }
    for (const auto& [price, lvl] : bid_spill_) {
      if (lvl.total_qty) h ^= level_hash(Side::Buy, price, lvl.total_qty);
    }
    for (const auto& [price, lvl] : ask_spill_) {
      if (lvl.total_qty) h ^= level_hash(Side::Sell, price, lvl.total_qty);
    }
    return h;
  }

 private:
  static constexpr std::size_t kNoOffset = ~std::size_t{0};
  // Ladder width cap: 2^16 ticks = a ~$6.55 dense window at 1/10,000-dollar
  // resolution. This comfortably covers a symbol's near-touch liquidity (real
  // resting depth sits within cents of the touch); anything further out is rare
  // and spills to the map. A small cap keeps each band grow cheap (a 64K-slot
  // realloc, not a multi-MB one) — critical because real prices drift over the
  // day and would otherwise force repeated huge-band regrows. Worst-case dense
  // memory per symbol is 2^16 * 16B (sizeof Level) * 2 sides ~= 2 MB, and only
  // active symbols ever grow near it.
  static constexpr std::size_t kMaxLadderTicks = std::size_t{1} << 16;

  /// A price level: an intrusive FIFO of node indices plus the running total.
  struct Level {
    NodeIndex head = kNullIndex;
    NodeIndex tail = kNullIndex;
    std::uint64_t total_qty = 0;
  };

  std::vector<Level>& side_ladder(Side s) noexcept { return (s == Side::Buy) ? bids_ : asks_; }
  std::map<Price, Level>& side_spill(Side s) noexcept {
    return (s == Side::Buy) ? bid_spill_ : ask_spill_;
  }

  [[nodiscard]] Price price_at(std::size_t off) const noexcept {
    return base_ + static_cast<Price>(off);
  }
  [[nodiscard]] std::size_t offset_of(Price price) const noexcept {
    return static_cast<std::size_t>(price - base_);
  }
  [[nodiscard]] bool in_band(Price price) const noexcept {
    return price - base_ >= 0 && static_cast<std::size_t>(price - base_) < ladder_ticks_;
  }

  // Append node `n` to the back of level `lvl` (FIFO / time priority).
  void link_back(Level& lvl, NodeIndex n) noexcept {
    if (lvl.tail == kNullIndex) {
      lvl.head = lvl.tail = n;
    } else {
      pool_[lvl.tail].next = n;
      pool_[n].prev = lvl.tail;
      lvl.tail = n;
    }
    lvl.total_qty += pool_[n].qty;
  }

  // Resolve (creating if needed) the Level a new order at (side, price) joins:
  // the dense ladder slot if the price is in the band, otherwise the spillover
  // map entry. The band is seeded once (centered on the first price seen). A
  // price just outside a not-yet-maxed band grows the band toward it (doubling,
  // capped at kMaxLadderTicks); a price beyond a maxed band spills to the map.
  // Rationale: real per-symbol prices cluster near the touch within the ~$6.55
  // band, so the dense fast path handles the vast majority of order flow; the
  // rare far levels spill cheaply. Bounding growth by doubling-to-a-cap keeps
  // each grow amortized (a symbol grows at most log2(cap/initial) times total)
  // and avoids the full-band-rescan thrash an unbounded rebase-per-price caused.
  Level& level_ref_for_insert(Side side, Price price) {
    if (!seeded_) {
      base_ = price - static_cast<Price>(ladder_ticks_ / 2);
      seeded_ = true;
    }
    // If the price sits just outside a not-yet-maxed band, try growing the band
    // (doubling toward the cap) to admit it — a symbol grows at most log2(cap/
    // initial) times total, so this is amortized cheap and never per-message
    // thrash. Prices beyond a maxed band spill to the map.
    if (!in_band(price) && ladder_ticks_ < kMaxLadderTicks) grow_band_toward(price);
    if (in_band(price)) return side_ladder(side)[offset_of(price)];
    return side_spill(side)[price];  // outside the band: map insert (cold)
  }

  // Remove `qty` shares from order `id`; if it empties, unlink and free it.
  void reduce(OrderId id, Quantity qty) {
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
  void remove_node(OrderId id, NodeIndex n) {
    OrderNode& node = pool_[n];
    const Price price = node.price;
    const Side side = node.side;
    const bool banded = in_band(price);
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
    const bool emptied = (lvl.head == kNullIndex);
    index_.erase(id);
    pool_.deallocate(n);
    if (banded) {
      // Keep the occupancy bitmap in sync (clears the bit iff the level emptied).
      set_level_occupancy(side, offset_of(price));
    } else if (emptied) {
      // Drop an emptied spillover level so the map holds only live levels (keeps
      // best_bid/ask's rbegin/begin and book_hash correct without empties).
      side_spill(side).erase(price);
    }
  }

  [[nodiscard]] Level& level_of(const OrderNode& node) noexcept {
    if (in_band(node.price)) return side_ladder(node.side)[offset_of(node.price)];
    return side_spill(node.side).find(node.price)->second;  // present by construction
  }

  // --- Top-of-book via a two-level occupancy bitmap: genuinely O(1) -------
  // A bit per ladder offset marks "this level is non-empty"; a hierarchical
  // summary (level_bitmap.h) makes highest-set (best bid) and lowest-set (best
  // ask) a bounded handful of clz/ctz ops — independent of how sparse the band
  // is. This replaces the earlier mutable walk-cursor, which re-scanned an empty
  // gap on every query when a side emptied or a far transient level was added
  // above a stable near level and cancelled (an O(band) hot-path cliff found in
  // review). Bits are maintained by set_level_occupancy() on every mutation.

  // Sync the occupancy bit for a dense-band level to whether it now holds qty.
  void set_level_occupancy(Side side, std::size_t off) noexcept {
    const bool nonempty = side_ladder(side)[off].total_qty != 0;
    LevelBitmap& bm = (side == Side::Buy) ? bid_bits_ : ask_bits_;
    if (nonempty) {
      bm.set(off);
    } else {
      bm.clear(off);
    }
  }

  [[nodiscard]] std::size_t top_bid_offset() const noexcept {
    const std::size_t b = bid_bits_.highest();
    return b == LevelBitmap::kNoBit ? kNoOffset : b;
  }

  [[nodiscard]] std::size_t top_ask_offset() const noexcept {
    const std::size_t b = ask_bits_.lowest();
    return b == LevelBitmap::kNoBit ? kNoOffset : b;
  }

  // --- Cold-path band management ------------------------------------------

  // Grow the dense band (doubling its tick width, capped at kMaxLadderTicks, and
  // recentering so both the existing populated range AND `price` fit) so that
  // `price` becomes in-band. Only ever GROWS the width, so a symbol triggers this
  // at most log2(cap/initial) times total — amortized cheap, never per-message
  // thrash. If even the capped width can't span [populated range .. price], the
  // band grows to the cap centered as best it can and `price` may still land out
  // of band (the caller then spills it). Migrates now-in-band spill levels back.
  void grow_band_toward(Price price) {
    // Cheap reject BEFORE the O(band) scan (review finding): the band's current
    // extent is [base_, base_+ladder_ticks_). If `price` is so far from that
    // extent that even the max width can't cover from an existing populated level
    // to `price`, growing is hopeless — return and let the caller spill, without
    // scanning. The tightest existing anchor is base_ (below) / band-top (above).
    const Price band_top = base_ + static_cast<Price>(ladder_ticks_) - 1;
    if (price < base_) {
      if (static_cast<std::size_t>(band_top - price) + 1 > kMaxLadderTicks) return;
    } else if (price > band_top) {
      if (static_cast<std::size_t>(price - base_) + 1 > kMaxLadderTicks) return;
    }

    // Current populated extent, extended to include `price`.
    Price lo = price;
    Price hi = price;
    for (std::size_t off = 0; off < ladder_ticks_; ++off) {
      if (bids_[off].head != kNullIndex || asks_[off].head != kNullIndex) {
        lo = min_price(lo, price_at(off));
        hi = max_price(hi, price_at(off));
      }
    }
    const std::size_t span = static_cast<std::size_t>(hi - lo) + 1;
    std::size_t new_ticks = ladder_ticks_;
    while (new_ticks < span && new_ticks < kMaxLadderTicks) new_ticks <<= 1;
    if (new_ticks > kMaxLadderTicks) new_ticks = kMaxLadderTicks;
    if (new_ticks == ladder_ticks_) return;  // already as wide as it can get
    if (new_ticks < span) return;            // even the cap can't span [lo,hi]+price -> caller spills

    // Base the new band at `lo` minus symmetric headroom, so EVERY populated
    // level (all in [lo,hi]) and `price` map to a valid offset in [0,new_ticks).
    // headroom = whatever slack remains after seating the span, split below `lo`.
    const std::size_t headroom = (new_ticks - span) / 2;
    const Price new_base = lo - static_cast<Price>(headroom);

    std::vector<Level> nb(new_ticks, Level{});
    std::vector<Level> na(new_ticks, Level{});
    for (std::size_t off = 0; off < ladder_ticks_; ++off) {  // move populated levels
      const Price p = price_at(off);
      const std::size_t no = static_cast<std::size_t>(p - new_base);
      if (bids_[off].head != kNullIndex) nb[no] = bids_[off];
      if (asks_[off].head != kNullIndex) na[no] = asks_[off];
    }
    bids_.swap(nb);
    asks_.swap(na);
    base_ = new_base;
    ladder_ticks_ = new_ticks;

    // Rebuild the occupancy bitmaps for the new band from the moved levels.
    bid_bits_.resize(ladder_ticks_);
    ask_bits_.resize(ladder_ticks_);
    for (std::size_t off = 0; off < ladder_ticks_; ++off) {
      if (bids_[off].total_qty) bid_bits_.set(off);
      if (asks_[off].total_qty) ask_bits_.set(off);
    }

    // A widened band may now cover previously-spilled prices; migrate them back
    // so no (side,price) exists in BOTH the band and the spill (double-count).
    migrate_spill(bid_spill_, bids_, Side::Buy);
    migrate_spill(ask_spill_, asks_, Side::Sell);
  }

  void migrate_spill(std::map<Price, Level>& spill, std::vector<Level>& ladder, Side side) {
    for (auto it = spill.begin(); it != spill.end();) {
      if (in_band(it->first)) {
        ladder[offset_of(it->first)] = it->second;
        set_level_occupancy(side, offset_of(it->first));
        it = spill.erase(it);
      } else {
        ++it;
      }
    }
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
  LevelBitmap bid_bits_;              // occupancy of dense bid levels (O(1) best bid)
  LevelBitmap ask_bits_;              // occupancy of dense ask levels (O(1) best ask)
  std::map<Price, Level> bid_spill_;  // far-from-touch bid levels (price -> level)
  std::map<Price, Level> ask_spill_;  // far-from-touch ask levels
  std::size_t ladder_ticks_ = 0;
  Price base_ = 0;
  bool seeded_ = false;
};

/// Production book (v3): hybrid ladder+spill + intrusive FIFO + object pool +
/// custom open-addressing id index — a fully ZERO-ALLOCATION hot path (proven by
/// the counting-allocator test). We ship v3 even though the v2 variant
/// (std::unordered_map id index) shows a lower MEDIAN add latency in benchmarks,
/// because v2 allocates a node per insert on the hot path: that is exactly the
/// unpredictable-tail / non-determinism an HFT book must avoid, and it fails the
/// zero-alloc guarantee. The v1->v2->v3 study makes this trade explicit — median
/// throughput is not the objective; a bounded, allocation-free hot path is. v2
/// remains available as BasicOrderBook<OrderIndexStd> for the comparison table.
using OrderBook = BasicOrderBook<OrderIndex>;

static_assert(Book<OrderBook>, "OrderBook must satisfy the nanobook::Book concept");

}  // namespace nanobook

#endif  // NANOBOOK_BOOK_ORDER_BOOK_H
