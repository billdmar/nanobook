// ===========================================================================
// replay_handler.h — the per-symbol book-building parser handler for
// nanobook-replay (apps/replay, cold-path CLI tool).
//
// The parser (src/itch/parser.h) is templated on a handler and calls
// `on_event(const E&)` for each decoded ITCH event. This handler maintains one
// order book per symbol, routes every mutating event to the right book by its
// per-session `stock_locate`, and accumulates the statistics the CLI prints
// (per-type counts, peak level depth, top-of-book update rate, time-weighted
// spread, busiest symbols).
//
// It is written against the frozen `nanobook::Book` CONCEPT via the `BookImpl`
// alias below — swapping in a different book is a one-line change (see
// BookImpl). The final book_hash the CLI reports is the XOR of the
// per-reported-symbol book_hash() values, matching the differential harness.
//
// Hot loop discipline: no per-message heap allocation on the steady state — the
// only growth is the O(live-orders) index and O(live-levels) set, both of which
// the book itself already needs. Cold-path printing lives in main.cpp.
// ===========================================================================
#ifndef NANOBOOK_APPS_REPLAY_REPLAY_HANDLER_H
#define NANOBOOK_APPS_REPLAY_REPLAY_HANDLER_H

#include "common/types.h"
#include "itch/itch_events.h"

// The replay tool runs on the fast hybrid-ladder OrderBook (bounded dense band +
// std::map spillover, proven lockstep-equal to RefBook over 1M+ ops). The Book
// concept is the only surface used here, so this is the sole book-type dependency.
#include "book/order_book.h"

#include <array>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nanobook::replay {

// === Book type: the fast book ================================================
// The whole tool is written against the frozen Book concept, so this is the one
// line that binds it to a concrete book. Since the fast OrderBook is
// lockstep-verified against RefBook, replay uses it.
using BookImpl = OrderBook;
// ============================================================================

/// All state the replay keeps for one symbol: its book plus the auxiliary
/// indices/counters needed for analytics the Book concept does not expose.
struct SymbolState {
  Symbol symbol{};
  BookImpl book;

  // order_id -> where it rests, so cancel/execute/delete (which carry no price)
  // can find the level they touch. Bounded by LIVE orders (entries are erased
  // when an order is fully consumed), mirroring the book's own index size.
  struct Loc {
    Side side = Side::Buy;
    Price price = kInvalidPrice;
    Quantity qty = 0;
  };
  std::unordered_map<OrderId, Loc> order_loc;

  // Set of currently non-empty (side, price) levels; its size is live depth and
  // `peak_depth` is the running max. Key packs price and a 1-bit side flag.
  std::unordered_set<std::uint64_t> active_levels;
  std::size_t peak_depth = 0;

  // Analytics accumulators (all in ITCH market time; ns since midnight).
  std::uint64_t msg_count = 0;      ///< events routed to this symbol.
  std::uint64_t tob_updates = 0;    ///< times best_bid/best_ask price changed.
  std::uint64_t first_ts = 0;       ///< first event timestamp seen.
  std::uint64_t last_ts = 0;        ///< most recent event timestamp seen.
  bool ts_seen = false;

  Price prev_bid = kInvalidPrice;   ///< last observed top-of-book, for updates.
  Price prev_ask = kInvalidPrice;
  double spread_time_weighted = 0;  ///< sum of spread * dt over intervals.
  double spread_weight = 0;         ///< sum of dt where spread was valid.
};

/// Book-building, statistics-collecting handler. One instance drives an entire
/// parse; `report_*` accessors are read by main.cpp on the cold path after.
class ReplayHandler {
 public:
  /// @param wanted   symbols to process/report; empty => process all symbols.
  /// @param analytics whether to accumulate the (slightly costlier) analytics.
  ReplayHandler(std::vector<Symbol> wanted, bool analytics)
      : analytics_(analytics), locate_to_state_(kMaxLocate, kUntracked) {
    for (const Symbol& s : wanted) wanted_.insert(s);
    filtered_ = !wanted_.empty();
  }

  // --- Event handlers (the parser dispatches these by struct type) ----------

  void on_event(const itch::SystemEvent& ev) noexcept {
    ++type_counts_[static_cast<std::uint8_t>('S')];
    if (ev.code == 'O') {
      session_start_ts_ = ev.timestamp;
      session_started_ = true;
    } else if (ev.code == 'C') {
      session_end_ts_ = ev.timestamp;
      session_ended_ = true;
    }
  }

  void on_event(const itch::StockDirectory& ev) {
    ++type_counts_[static_cast<std::uint8_t>('R')];
    register_symbol(ev.stock_locate, ev.symbol);
  }

  void on_event(const itch::AddOrder& ev) {
    ++type_counts_[static_cast<std::uint8_t>(ev.has_mpid ? 'F' : 'A')];
    // Robustness: register lazily if we never saw the 'R' for this locate.
    SymbolState* st = state_for(ev.stock_locate);
    if (st == nullptr) {
      register_symbol(ev.stock_locate, ev.symbol);
      st = state_for(ev.stock_locate);
      if (st == nullptr) return;  // filtered out.
    }
    note_time(*st, ev.timestamp);
    ++st->msg_count;
    st->book.add(ev.order_id, ev.side, ev.price, ev.quantity);
    st->order_loc[ev.order_id] = SymbolState::Loc{ev.side, ev.price, ev.quantity};
    touch_level(*st, ev.side, ev.price);
    track_tob(*st);
  }

  void on_event(const itch::OrderExecuted& ev) { reduce(ev.stock_locate, ev.order_id,
                                                         ev.executed_quantity, ev.timestamp, 'E'); }

  void on_event(const itch::OrderExecutedWithPrice& ev) {
    // The stated price is the tape price; the book effect is that the shares
    // leave the resting order at its own level (identical to a partial cancel).
    reduce(ev.stock_locate, ev.order_id, ev.executed_quantity, ev.timestamp, 'C');
  }

  void on_event(const itch::OrderCancel& ev) {
    reduce(ev.stock_locate, ev.order_id, ev.canceled_quantity, ev.timestamp, 'X');
  }

  void on_event(const itch::OrderDelete& ev) {
    // 'D' == cancel-all: remove the order entirely. We know its resting qty from
    // the index, so we can cancel exactly that many shares.
    ++type_counts_[static_cast<std::uint8_t>('D')];
    SymbolState* st = state_for(ev.stock_locate);
    if (st == nullptr) return;
    note_time(*st, ev.timestamp);
    ++st->msg_count;
    const auto it = st->order_loc.find(ev.order_id);
    if (it == st->order_loc.end()) {
      st->book.cancel(ev.order_id, std::numeric_limits<Quantity>::max());
      return;
    }
    const Side side = it->second.side;
    const Price price = it->second.price;
    st->book.cancel(ev.order_id, it->second.qty);
    st->order_loc.erase(it);
    touch_level(*st, side, price);
    track_tob(*st);
  }

  void on_event(const itch::OrderReplace& ev) {
    ++type_counts_[static_cast<std::uint8_t>('U')];
    SymbolState* st = state_for(ev.stock_locate);
    if (st == nullptr) return;
    note_time(*st, ev.timestamp);
    ++st->msg_count;
    const auto it = st->order_loc.find(ev.old_order_id);
    if (it == st->order_loc.end()) return;  // unknown old id: nothing to replace.
    const Side side = it->second.side;      // replace never changes side.
    const Price old_price = it->second.price;
    st->book.replace(ev.old_order_id, ev.new_order_id, ev.price, ev.quantity);
    st->order_loc.erase(ev.old_order_id);
    st->order_loc[ev.new_order_id] = SymbolState::Loc{side, ev.price, ev.quantity};
    touch_level(*st, side, old_price);   // old level may have emptied.
    touch_level(*st, side, ev.price);    // new level may have appeared.
    track_tob(*st);
  }

  void on_event(const itch::TradeEvent& ev) {
    ++type_counts_[static_cast<std::uint8_t>('P')];
    SymbolState* st = state_for(ev.stock_locate);
    if (st != nullptr) {
      note_time(*st, ev.timestamp);
      ++st->msg_count;
    }
  }

  void on_event(const itch::CrossTrade& ev) {
    ++type_counts_[static_cast<std::uint8_t>('Q')];
    SymbolState* st = state_for(ev.stock_locate);
    if (st != nullptr) {
      note_time(*st, ev.timestamp);
      ++st->msg_count;
    }
  }

  // --- Read-only reporting accessors (cold path, after the parse) -----------

  [[nodiscard]] const std::vector<SymbolState>& states() const noexcept { return states_; }
  [[nodiscard]] std::uint64_t type_count(char type) const noexcept {
    return type_counts_[static_cast<std::uint8_t>(type)];
  }
  [[nodiscard]] std::uint64_t in_scope_total() const noexcept {
    std::uint64_t sum = 0;
    for (std::uint64_t c : type_counts_) sum += c;
    return sum;
  }
  [[nodiscard]] std::size_t peak_depth_any() const noexcept {
    std::size_t peak = 0;
    for (const SymbolState& s : states_) peak = s.peak_depth > peak ? s.peak_depth : peak;
    return peak;
  }
  [[nodiscard]] bool session_started() const noexcept { return session_started_; }
  [[nodiscard]] bool session_ended() const noexcept { return session_ended_; }
  [[nodiscard]] std::uint64_t session_start_ts() const noexcept { return session_start_ts_; }
  [[nodiscard]] std::uint64_t session_end_ts() const noexcept { return session_end_ts_; }
  [[nodiscard]] bool analytics_enabled() const noexcept { return analytics_; }

  /// Is `sym` a reported symbol? (all tracked symbols when no filter is set.)
  [[nodiscard]] bool is_reported(const Symbol& sym) const noexcept {
    return !filtered_ || wanted_.count(sym) != 0;
  }

  /// XOR of book_hash() across all reported symbols — the differential/CLI hash.
  [[nodiscard]] std::uint64_t combined_book_hash() const noexcept {
    std::uint64_t h = 0;
    for (const SymbolState& s : states_) {
      if (is_reported(s.symbol)) h ^= s.book.book_hash();
    }
    return h;
  }

  /// Time-weighted average spread for a symbol, in raw price units, or -1 if the
  /// book never had both sides quoted.
  [[nodiscard]] static double time_weighted_spread(const SymbolState& s) noexcept {
    return s.spread_weight > 0 ? s.spread_time_weighted / s.spread_weight : -1.0;
  }

  /// Top-of-book updates per (market-time) second for a symbol.
  [[nodiscard]] static double tob_update_rate(const SymbolState& s) noexcept {
    if (!s.ts_seen || s.last_ts <= s.first_ts) return 0.0;
    const double secs = static_cast<double>(s.last_ts - s.first_ts) / 1e9;
    return secs > 0 ? static_cast<double>(s.tob_updates) / secs : 0.0;
  }

 private:
  static constexpr std::size_t kMaxLocate = 65536;  // stock_locate is uint16.
  static constexpr std::size_t kUntracked = std::numeric_limits<std::size_t>::max();

  /// Create (or reuse) a book for `locate`/`symbol` if it passes the filter.
  void register_symbol(std::uint16_t locate, const Symbol& symbol) {
    if (locate_to_state_[locate] != kUntracked) return;  // already registered.
    if (filtered_ && wanted_.count(symbol) == 0) return;  // filtered out.
    const std::size_t idx = states_.size();
    states_.emplace_back();
    states_.back().symbol = symbol;
    locate_to_state_[locate] = idx;
  }

  [[nodiscard]] SymbolState* state_for(std::uint16_t locate) noexcept {
    const std::size_t idx = locate_to_state_[locate];
    return idx == kUntracked ? nullptr : &states_[idx];
  }

  /// Shared cancel/execute path: remove `qty` shares from `id`, updating the
  /// live index and level depth. `type` is the ITCH code for the count bucket.
  void reduce(std::uint16_t locate, OrderId id, Quantity qty, std::uint64_t ts, char type) {
    ++type_counts_[static_cast<std::uint8_t>(type)];
    SymbolState* st = state_for(locate);
    if (st == nullptr) return;
    note_time(*st, ts);
    ++st->msg_count;
    const auto it = st->order_loc.find(id);
    if (it == st->order_loc.end()) {
      st->book.execute(id, qty);  // no-op on an unknown id; keeps books robust.
      return;
    }
    const Side side = it->second.side;
    const Price price = it->second.price;
    st->book.execute(id, qty);
    if (qty >= it->second.qty) {
      st->order_loc.erase(it);  // order fully consumed.
    } else {
      it->second.qty -= qty;
    }
    touch_level(*st, side, price);
    track_tob(*st);
  }

  /// Reconcile the active-level set for one (side, price) against the book's
  /// current level_qty, maintaining the running peak depth. Book-driven, so it
  /// stays exactly consistent with the book regardless of index bookkeeping.
  void touch_level(SymbolState& st, Side side, Price price) {
    const std::uint64_t key = level_key(side, price);
    const bool present = st.active_levels.count(key) != 0;
    const bool nonempty = st.book.level_qty(side, price) > 0;
    if (nonempty && !present) {
      st.active_levels.insert(key);
      if (st.active_levels.size() > st.peak_depth) st.peak_depth = st.active_levels.size();
    } else if (!nonempty && present) {
      st.active_levels.erase(key);
    }
  }

  /// Detect a top-of-book price change and fold the elapsed interval into the
  /// time-weighted spread accumulators (only when analytics are enabled).
  void track_tob(SymbolState& st) {
    const Price bid = st.book.best_bid();
    const Price ask = st.book.best_ask();
    if (bid != st.prev_bid || ask != st.prev_ask) ++st.tob_updates;
    st.prev_bid = bid;
    st.prev_ask = ask;
  }

  /// Fold [prev_ts, ts) into the spread accumulators, then advance the clock.
  /// The interval is weighted by the spread that HELD across it (the spread
  /// before this event's mutation), so it is a true time-weighted average.
  void note_time(SymbolState& st, std::uint64_t ts) {
    if (analytics_ && st.ts_seen && ts > st.last_ts) {
      const Price bid = st.book.best_bid();
      const Price ask = st.book.best_ask();
      if (bid != kInvalidPrice && ask != kInvalidPrice && ask >= bid) {
        const double dt = static_cast<double>(ts - st.last_ts);
        st.spread_time_weighted += static_cast<double>(ask - bid) * dt;
        st.spread_weight += dt;
      }
    }
    if (!st.ts_seen) {
      st.first_ts = ts;
      st.ts_seen = true;
    }
    st.last_ts = ts;
  }

  static std::uint64_t level_key(Side side, Price price) noexcept {
    const std::uint64_t side_bit = side == Side::Buy ? 0u : 1u;
    return (static_cast<std::uint64_t>(price) << 1) | side_bit;
  }

  bool analytics_ = false;
  bool filtered_ = false;
  std::unordered_set<Symbol> wanted_;
  std::vector<std::size_t> locate_to_state_;  ///< stock_locate -> states_ index.
  std::vector<SymbolState> states_;
  std::array<std::uint64_t, 128> type_counts_{};

  bool session_started_ = false;
  bool session_ended_ = false;
  std::uint64_t session_start_ts_ = 0;
  std::uint64_t session_end_ts_ = 0;
};

}  // namespace nanobook::replay

#endif  // NANOBOOK_APPS_REPLAY_REPLAY_HANDLER_H
