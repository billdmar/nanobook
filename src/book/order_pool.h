// ===========================================================================
// order_pool.h — fixed-capacity object pool for order nodes.
//
// The hot path must never touch the heap. Every resting order is a
// node living inside one contiguous, pre-reserved vector; allocation is "pop a
// free slot", deallocation is "push it back on an intrusive free list". No
// per-order new/delete, and nodes never move (stable indices), so the price
// ladder and the id->node hash can store plain 32-bit indices instead of
// pointers — smaller, cache-friendlier, and immune to reallocation invalidation.
//
// Why indices, not pointers: a 32-bit index halves the footprint of every link
// vs a 64-bit pointer, so more of the book's link structure fits in cache; and
// it lets the backing store be a single std::vector reserved ONCE at
// construction (the only allocation, on the cold setup path).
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

/// Slab allocator with an intrusive free list threaded through `next`.
class OrderPool {
 public:
  explicit OrderPool(std::size_t capacity) {
    nodes_.resize(capacity);
    // Thread every slot onto the free list, front to back. `next` doubles as the
    // free-list link while a node is free (it holds no live order then).
    free_head_ = capacity == 0 ? kNullIndex : 0;
    for (std::size_t i = 0; i < capacity; ++i) {
      nodes_[i].next = (i + 1 < capacity) ? static_cast<NodeIndex>(i + 1) : kNullIndex;
    }
  }

  /// Grab a free slot; returns kNullIndex if the pool is exhausted (caller's
  /// capacity was too small — a cold configuration error, never silently grows).
  [[nodiscard]] NodeIndex allocate() noexcept {
    if (free_head_ == kNullIndex) return kNullIndex;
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
  std::vector<OrderNode> nodes_;      ///< contiguous backing store (one alloc)
  NodeIndex free_head_ = kNullIndex;  ///< head of the intrusive free list
  std::size_t live_ = 0;              ///< count of currently-allocated nodes
};

}  // namespace nanobook

#endif  // NANOBOOK_BOOK_ORDER_POOL_H
