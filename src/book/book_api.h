// ===========================================================================
// book_api.h — the shared order-book interface contract. This is the vocabulary
// the parser, both books, and the engine all depend on; change it deliberately.
//
// The interface every order book must satisfy, expressed as a C++20 concept so
// it is enforced at compile time with ZERO runtime cost (no virtual dispatch).
// Both books implement it:
//   - tests/ref_book.h  RefBook   — std::map, obviously correct (reference impl)
//   - src/book/*        OrderBook — hybrid ladder (bounded dense band + std::map
//                                   spillover) + occupancy bitmap + intrusive FIFO
//                                   + growable pool (fast impl)
//
// The parser (src/itch/parser.h) is templated on a HANDLER. A book is
// driven by translating ITCH events into the mutation calls below; the handler
// forwards them to whichever book it holds. Templating (not inheritance) is
// what lets the whole parse->apply path inline.
//
// Semantics fixed here so both books agree (differential testing depends on it):
//   add     : insert a new resting order (id, side, price, qty) at the BACK of
//             its price level (time priority = arrival order).
//   cancel  : remove `qty` shares from an existing order; if that empties it,
//             the order is removed. (ITCH 'X' partial cancel; 'D' == cancel-all.)
//   execute : `qty` shares trade out of a resting order, back-to-front is not
//             relevant (a specific order id is named); empties -> removed.
//   replace : ITCH 'U' — delete old_id, insert new_id at new price/qty. The new
//             order LOSES time priority (added at the back of the new level).
//   best_bid / best_ask : top-of-book price, or kInvalidPrice if that side is
//             empty. Must be O(1).
//   level_qty(side, price) : total resting shares at a price (0 if none).
//   book_hash() : order-independent hash of all (side, price, qty) level totals
//             — the differential/determinism oracle. Two books in the same
//             logical state MUST produce the same hash.
// ===========================================================================
#ifndef NANOBOOK_BOOK_BOOK_API_H
#define NANOBOOK_BOOK_BOOK_API_H

#include "common/types.h"

#include <concepts>
#include <cstdint>

namespace nanobook {

/// Compile-time contract for an order book. Both RefBook and the fast OrderBook
/// must satisfy `Book<T>`; the parser handler and matching engine are written
/// against this concept so they bind to either book with no virtual calls.
template <typename B>
concept Book = requires(B book, const B cbook, OrderId id, Side side, Price price, Quantity qty) {
  // --- Mutations (hot path) ---
  { book.add(id, side, price, qty) } -> std::same_as<void>;
  { book.cancel(id, qty) } -> std::same_as<void>;
  { book.execute(id, qty) } -> std::same_as<void>;
  { book.replace(id, id, price, qty) } -> std::same_as<void>;  // (old_id, new_id, price, qty)

  // --- Queries ---
  { cbook.best_bid() } -> std::same_as<Price>;
  { cbook.best_ask() } -> std::same_as<Price>;
  { cbook.level_qty(side, price) } -> std::same_as<Quantity>;
  { cbook.book_hash() } -> std::same_as<std::uint64_t>;
};

/// Compile-time contract for a parser handler: the parser calls
/// `on_event(const E&)` for each decoded itch::* struct. A handler that drives a
/// book translates those events into Book mutation calls. Kept as a loose
/// concept (a single overloaded/ templated `on_event`) so handlers can ignore
/// event types they do not care about.
template <typename H, typename E>
concept HandlesEvent = requires(H h, const E& ev) {
  { h.on_event(ev) };
};

}  // namespace nanobook

#endif  // NANOBOOK_BOOK_BOOK_API_H
