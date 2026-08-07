// ===========================================================================
// matching_engine.h — price-time-priority continuous matching engine.
//
// A SEPARATE component from the ITCH replay path. Direct ITCH replay never
// re-derives matches (the feed already carries E/C executions); this engine
// instead implements continuous matching FROM SCRATCH. It is driven by synthetic
// aggressive order flow — unit-tested in tests/test_engine.cpp and exercised
// end-to-end by the `nanobook-match` app (apps/match), which streams seeded
// limit + market orders through it and prints the resulting trades. The two
// concerns stay clean: the engine does not consume ITCH.
//
// Design (why two structures):
//   The `Book` concept (book_api.h) exposes only aggregate queries
//   (best_bid/ask, level_qty, book_hash) — it deliberately does NOT let you
//   enumerate the individual resting orders at a level. But price-TIME matching
//   must know exactly which resting order is next in FIFO and its order id (to
//   fill the Trade.resting_order_id field). So the engine keeps its OWN light
//   price->FIFO ladder as the matching source of truth, and MIRRORS every
//   resting/fill into a templated `BookT book_` purely through the public
//   mutation API (add/execute). Downstream code queries `book()`; the mirror
//   and the internal ladder are mutated in lockstep so they never drift.
//
// No virtual dispatch (templated over BookT). Continuous, best-price-first,
// FIFO-within-a-level, with partial fills and (for limit orders) resting of the
// unfilled remainder. Market orders never rest.
// ===========================================================================
#ifndef NANOBOOK_ENGINE_MATCHING_ENGINE_H
#define NANOBOOK_ENGINE_MATCHING_ENGINE_H

#include "book/book_api.h"
#include "common/types.h"

#include <cstdint>
#include <deque>
#include <map>

namespace nanobook {

/// Continuous price-time matching engine over any book satisfying `Book`.
/// `submit_limit` / `submit_market` take a per-trade callback so callers stay
/// free to collect, stream, or count fills without the engine owning a buffer.
template <class BookT>
  requires Book<BookT>
class MatchingEngine {
 public:
  /// Submit an aggressive LIMIT order. Matches against the opposite side while
  /// it crosses `limit_price` (best price first, FIFO within a level), emits a
  /// Trade per fill via `on_trade`, then rests any unfilled remainder.
  /// Returns the shares that filled immediately (0 .. qty).
  template <class OnTrade>
  Quantity submit_limit(OrderId id, Side side, Price limit_price, Quantity qty, Timestamp ts,
                        OnTrade&& on_trade) {
    const Quantity filled = match(id, side, limit_price, /*is_market=*/false, qty, ts, on_trade);
    const Quantity remainder = qty - filled;
    if (remainder > 0) rest(id, side, limit_price, remainder);  // limits rest.
    return filled;
  }

  /// Submit an aggressive MARKET order: sweep the opposite side best-first until
  /// filled or the book is exhausted. Any unfilled remainder is DROPPED (market
  /// orders never rest). Returns the shares that filled.
  template <class OnTrade>
  Quantity submit_market(OrderId id, Side side, Quantity qty, Timestamp ts, OnTrade&& on_trade) {
    // limit_price is unused when is_market — pass the empty-book sentinel.
    return match(id, side, kInvalidPrice, /*is_market=*/true, qty, ts, on_trade);
  }

  /// Cancel `qty` shares of a resting order (partial; empties -> removed). Kept
  /// so synthetic flows can age out liquidity between aggressive orders.
  void cancel(OrderId id, Quantity qty) { reduce(id, qty); }

  /// Read-only view of the resting book as the templated BookT (mirror kept in
  /// lockstep with the internal matching ladder).
  [[nodiscard]] const BookT& book() const { return book_; }

 private:
  /// A resting order in the internal FIFO ladder.
  struct Resting {
    OrderId id = kInvalidOrderId;
    Quantity qty = 0;
  };
  /// Where a live resting order sits {side, price}. Cancel finds the entry via an
  /// O(log N) map lookup by id, then scans that price level's FIFO to reach it.
  struct Locator {
    Side side = Side::Buy;
    Price price = kInvalidPrice;
  };

  std::map<Price, std::deque<Resting>> bids_;  ///< price -> FIFO resting bids.
  std::map<Price, std::deque<Resting>> asks_;  ///< price -> FIFO resting asks.
  std::map<OrderId, Locator> index_;           ///< resting id -> {side, price}.
  BookT book_;                                 ///< observable mirror (public API).

  std::map<Price, std::deque<Resting>>& side_ladder(Side side) {
    return (side == Side::Buy) ? bids_ : asks_;
  }

  /// True while an aggressor on `side` at `price` still crosses the resting
  /// `book_top` on the opposite side. Market orders always cross a live level.
  static bool crosses(Side aggressor, Price price, Price book_top, bool is_market) {
    if (is_market) return true;
    return aggressor == Side::Buy ? price >= book_top : price <= book_top;
  }

  /// Core matcher shared by limit and market submission. Walks the opposite side
  /// best-first, FIFO within each level, emitting one Trade per (partial) fill.
  /// Does NOT rest a remainder — the caller decides (limit rests, market drops).
  template <class OnTrade>
  Quantity match(OrderId aggressor_id, Side side, Price limit_price, bool is_market,
                 Quantity qty, Timestamp ts, OnTrade& on_trade) {
    std::map<Price, std::deque<Resting>>& opp = side_ladder(opposite(side));
    Quantity remaining = qty;
    while (remaining > 0 && !opp.empty()) {
      // Best opposite level: lowest ask for a buy, highest bid for a sell.
      auto level_it = (side == Side::Buy) ? opp.begin() : std::prev(opp.end());
      const Price resting_price = level_it->first;
      if (!crosses(side, limit_price, resting_price, is_market)) break;

      std::deque<Resting>& level = level_it->second;
      while (remaining > 0 && !level.empty()) {
        Resting& front = level.front();
        const Quantity fill = remaining < front.qty ? remaining : front.qty;

        on_trade(Trade{resting_price, fill, aggressor_id, front.id, side, ts});
        book_.execute(front.id, fill);  // mirror the fill through the public API.

        remaining -= fill;
        front.qty -= fill;
        if (front.qty == 0) {  // resting order fully consumed -> retire it.
          index_.erase(front.id);
          level.pop_front();
        }
      }
      if (level.empty()) opp.erase(level_it);  // level drained.
    }
    return qty - remaining;
  }

  /// Rest an unfilled limit remainder at the back of its level (time priority).
  void rest(OrderId id, Side side, Price price, Quantity qty) {
    side_ladder(side)[price].push_back(Resting{id, qty});
    index_[id] = Locator{side, price};
    book_.add(id, side, price, qty);  // mirror.
  }

  /// Remove `qty` shares from a resting order in both the ladder and the mirror.
  void reduce(OrderId id, Quantity qty) {
    const auto it = index_.find(id);
    if (it == index_.end()) return;
    std::deque<Resting>& level = side_ladder(it->second.side)[it->second.price];
    for (auto oit = level.begin(); oit != level.end(); ++oit) {
      if (oit->id != id) continue;
      const Quantity removed = qty < oit->qty ? qty : oit->qty;
      book_.cancel(id, removed);  // mirror the exact share removal.
      if (qty >= oit->qty) {
        level.erase(oit);
        if (level.empty()) side_ladder(it->second.side).erase(it->second.price);
        index_.erase(it);
      } else {
        oit->qty -= qty;
      }
      return;
    }
  }
};

}  // namespace nanobook

#endif  // NANOBOOK_ENGINE_MATCHING_ENGINE_H
