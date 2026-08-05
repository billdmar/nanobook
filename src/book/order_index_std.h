// ===========================================================================
// order_index_std.h — std::unordered_map-backed id->node index.
//
// This exists ONLY to isolate one variable in the v2-vs-v3 performance story
// (docs/PERF.md): v3 (the full custom book) uses the flat open-addressing
// OrderIndex (order_index.h); v2 is the SAME ladder + intrusive FIFO + pool but
// with the order-id map swapped to std::unordered_map. Benchmarking v2 vs v3
// therefore measures exactly the cost of node-per-entry allocation + pointer
// chasing in std::unordered_map versus a cache-resident flat probe table — the
// point the writeup makes. Same put/get/erase surface as OrderIndex so OrderBook
// templates over either with no other change.
// ===========================================================================
#ifndef NANOBOOK_BOOK_ORDER_INDEX_STD_H
#define NANOBOOK_BOOK_ORDER_INDEX_STD_H

#include "book/order_pool.h"
#include "common/types.h"

#include <cstddef>
#include <unordered_map>

namespace nanobook {

class OrderIndexStd {
 public:
  explicit OrderIndexStd(std::size_t capacity_hint) { map_.reserve(capacity_hint); }

  void put(OrderId id, NodeIndex node) { map_[id] = node; }

  [[nodiscard]] NodeIndex get(OrderId id) const noexcept {
    const auto it = map_.find(id);
    return it == map_.end() ? kNullIndex : it->second;
  }

  void erase(OrderId id) noexcept { map_.erase(id); }

  [[nodiscard]] std::size_t size() const noexcept { return map_.size(); }

 private:
  std::unordered_map<OrderId, NodeIndex> map_;
};

}  // namespace nanobook

#endif  // NANOBOOK_BOOK_ORDER_INDEX_STD_H
