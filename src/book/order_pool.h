// ===========================================================================
// order_pool.h — pooled, index-addressed object store for order nodes.
//
// The steady-state hot path must never touch the heap. Every resting order is a
// node living inside one contiguous vector; allocation is "pop a free slot" and
// deallocation is "push it back on an intrusive free list" — no per-order
// new/delete. The store starts at a small capacity and DOUBLES on the cold path
// when the free list is exhausted (see grow_to); the doubling is amortized O(1)
// and only happens off the steady-state loop, so an active symbol grows to fit
// without a fixed ceiling while an idle one stays tiny.
//
// Why 32-bit indices, not pointers: the price ladder and the id->node hash refer
// to nodes by a plain 32-bit NodeIndex. A growth resize may relocate the backing
// vector, but the pool is APPEND-ONLY, so an index never changes meaning — links
// stay valid across growth (a raw pointer would dangle). An index is also half a
// pointer's size, so more of the book's link structure fits in cache.
// ===========================================================================
#ifndef NANOBOOK_BOOK_ORDER_POOL_H
#define NANOBOOK_BOOK_ORDER_POOL_H

#include "common/types.h"

#include <cstdint>
#include <vector>

namespace nanobook {

/// Index into the order pool. kNullIndex marks "no node" (list ends, empty
/// slots). 32 bits is plenty: a single symbol's live order count never
/// approaches 2^32, and it keeps links compact.
using NodeIndex = std::uint32_t;
inline constexpr NodeIndex kNullIndex = 0xFFFFFFFFu;

/// One resting order. Doubly linked within its price level (prev/next are pool
/// indices, not pointers) so an O(1) cancel can unlink it without scanning.
struct OrderNode {
  OrderId id = kInvalidOrderId;
  Quantity qty = 0;
  Price price = kInvalidPrice;
  Side side = Side::Buy;
  NodeIndex prev = kNullIndex;  ///< previous order at this level (FIFO order)
  NodeIndex next = kNullIndex;  ///< next order at this level
};

/// Slab allocator with an intrusive free list threaded through `next`. The
/// backing store starts at `initial_capacity` and DOUBLES on the cold path when
/// exhausted — so a per-symbol book stays tiny for an inactive symbol (a real
/// feed has thousands of them) yet an active symbol grows to fit without a fixed
/// ceiling. Growth is amortized O(1) and only ever happens off the steady-state
/// hot loop; the resize appends new slots and preserves existing indices (it may
/// relocate the objects in memory, but a NodeIndex is a logical offset), so live
/// NodeIndex links stay valid across growth.
class OrderPool {
 public:
  explicit OrderPool(std::size_t initial_capacity) { grow_to(initial_capacity); }

  /// Grab a free slot, growing the pool (cold path) if the free list is empty.
  [[nodiscard]] NodeIndex allocate() {
    if (free_head_ == kNullIndex) grow_to(nodes_.empty() ? 16 : nodes_.size() * 2);
    const NodeIndex idx = free_head_;
    free_head_ = nodes_[idx].next;
    ++live_;
    return idx;
  }

  /// Return a slot to the free list. Precondition: `idx` was allocate()d.
  void deallocate(NodeIndex idx) noexcept {
    nodes_[idx].next = free_head_;
    free_head_ = idx;
    --live_;
  }

  [[nodiscard]] OrderNode& operator[](NodeIndex idx) noexcept { return nodes_[idx]; }
  [[nodiscard]] const OrderNode& operator[](NodeIndex idx) const noexcept { return nodes_[idx]; }

  [[nodiscard]] std::size_t live() const noexcept { return live_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return nodes_.size(); }

 private:
  // Extend the backing store to `new_capacity` (>= current) and push the newly
  // added slots onto the free list. Append-only, so existing NodeIndex links
  // remain valid. Cold path only (construction + free-list-empty allocate()).
  void grow_to(std::size_t new_capacity) {
    const std::size_t old = nodes_.size();
    if (new_capacity <= old) return;
    nodes_.resize(new_capacity);
    for (std::size_t i = old; i < new_capacity; ++i) {
      nodes_[i].next = (i + 1 < new_capacity) ? static_cast<NodeIndex>(i + 1) : kNullIndex;
    }
    // Splice the new run onto the free list: last new slot points at the old
    // free head, and the head becomes the first new slot.
    if (new_capacity > old) {
      nodes_[new_capacity - 1].next = free_head_;
      free_head_ = static_cast<NodeIndex>(old);
    }
  }

  std::vector<OrderNode> nodes_;      ///< contiguous backing store (reallocated on each doubling)
  NodeIndex free_head_ = kNullIndex;  ///< head of the intrusive free list
  std::size_t live_ = 0;              ///< count of currently-allocated nodes
};

}  // namespace nanobook

#endif  // NANOBOOK_BOOK_ORDER_POOL_H
