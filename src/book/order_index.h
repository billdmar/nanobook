// ===========================================================================
// order_index.h — open-addressing hash map OrderId -> NodeIndex.
//
// cancel/execute/replace name an order by id, so the book needs a fast id->node
// lookup. std::unordered_map would heap-allocate a node per entry and chase
// pointers across cache lines; instead we use a flat, power-of-2, linear-probe
// table in a single contiguous array that doubles + rehashes on the cold path
// when the load factor is exceeded (never on the steady-state hot loop).
//
// Why open addressing + linear probe: on a hit the probe walks contiguous slots
// (cache-line friendly), and there is zero per-entry allocation. Why splitmix64
// on the key first: raw ITCH order reference numbers are dense and nearly
// sequential, which would collide catastrophically under a bare `id & mask`;
// splitmix64 (hash.h) avalanches them into a uniform slot spread.
//
// Deletion uses backward-shift (Robin-Hood-style) rather than tombstones, so the
// table never fills with dead markers over a long trading day of cancels.
// ===========================================================================
#ifndef NANOBOOK_BOOK_ORDER_INDEX_H
#define NANOBOOK_BOOK_ORDER_INDEX_H

#include "book/order_pool.h"
#include "common/hash.h"
#include "common/types.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace nanobook {

class OrderIndex {
 public:
  /// `capacity_hint` = expected max live orders; the table is sized to the next
  /// power of two above 2x that, keeping the load factor under ~0.5 for short
  /// probe chains. Grows (doubles + rehashes) on the cold path if the load
  /// factor is exceeded, so a per-symbol index starts small yet an active symbol
  /// never overfills; growth is amortized O(1) and off the steady-state path.
  explicit OrderIndex(std::size_t capacity_hint) {
    std::size_t cap = 16;
    while (cap < capacity_hint * 2) cap <<= 1;
    slots_.assign(cap, Slot{});
    mask_ = cap - 1;
  }

  /// Insert or overwrite the node index for `id`.
  void put(OrderId id, NodeIndex node) {
    if ((size_ + 1) * 2 > slots_.size()) rehash(slots_.size() * 2);  // keep load < 0.5
    std::size_t i = slot_of(id);
    while (slots_[i].used && slots_[i].id != id) i = (i + 1) & mask_;
    if (!slots_[i].used) {
      slots_[i].used = true;
      slots_[i].id = id;
      ++size_;
    }
    slots_[i].node = node;
  }

  /// Look up `id`; returns kNullIndex if absent.
  [[nodiscard]] NodeIndex get(OrderId id) const noexcept {
    std::size_t i = slot_of(id);
    while (slots_[i].used) {
      if (slots_[i].id == id) return slots_[i].node;
      i = (i + 1) & mask_;
    }
    return kNullIndex;
  }

  /// Remove `id` if present, backward-shifting the cluster so no tombstone is
  /// left behind (keeps probe chains short across a long session of deletes).
  void erase(OrderId id) noexcept {
    std::size_t i = slot_of(id);
    while (slots_[i].used && slots_[i].id != id) i = (i + 1) & mask_;
    if (!slots_[i].used) return;  // not present

    // Backward-shift deletion: pull following entries back into the hole while
    // they are not already in their ideal slot (standard linear-probe removal).
    std::size_t hole = i;
    std::size_t j = (i + 1) & mask_;
    while (slots_[j].used) {
      const std::size_t ideal = slot_of(slots_[j].id);
      // Can j move into `hole`? Yes unless `hole` is "before" its ideal slot in
      // the cyclic probe order (which would break its lookup).
      const bool movable = cyclic_between(ideal, hole, j);
      if (movable) {
        slots_[hole] = slots_[j];
        hole = j;
      }
      j = (j + 1) & mask_;
    }
    slots_[hole] = Slot{};
    --size_;
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }

 private:
  struct Slot {
    OrderId id = kInvalidOrderId;
    NodeIndex node = kNullIndex;
    bool used = false;
  };

  [[nodiscard]] std::size_t slot_of(OrderId id) const noexcept {
    return static_cast<std::size_t>(splitmix64(id)) & mask_;
  }

  // Grow to `new_cap` (power of two) and reinsert every live entry. Cold path,
  // triggered when the load factor would exceed 0.5. Reinsertion uses a plain
  // probe (no rehash recursion, no load check) since the new table is half-empty.
  void rehash(std::size_t new_cap) {
    std::vector<Slot> old = std::move(slots_);
    slots_.assign(new_cap, Slot{});
    mask_ = new_cap - 1;
    for (const Slot& s : old) {
      if (!s.used) continue;
      std::size_t i = slot_of(s.id);
      while (slots_[i].used) i = (i + 1) & mask_;
      slots_[i] = s;
    }
  }

  // True if `hole` lies in the cyclic interval [ideal, j] — i.e. moving the
  // entry at j back to hole keeps it reachable from its ideal probe start.
  [[nodiscard]] static bool cyclic_between(std::size_t ideal, std::size_t hole,
                                           std::size_t j) noexcept {
    if (ideal <= j) return ideal <= hole && hole <= j;
    return ideal <= hole || hole <= j;  // interval wraps past the end
  }

  std::vector<Slot> slots_;
  std::size_t mask_ = 0;
  std::size_t size_ = 0;
};

}  // namespace nanobook

#endif  // NANOBOOK_BOOK_ORDER_INDEX_H
