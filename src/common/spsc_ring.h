// ===========================================================================
// spsc_ring.h — lock-free single-producer / single-consumer ring buffer.
//
// The one concurrent primitive in the project: hands events from a producer
// thread (e.g. a network/replay feed) to a consumer thread (the book) with no
// mutex and no allocation on the hot path. Correctness rests on two ideas:
//
//   1. False-sharing avoidance. `head_` (written only by the consumer) and
//      `tail_` (written only by the producer) live on separate 64-byte cache
//      lines via alignas(64). Without this, the two atomics would share one
//      line and every producer store would invalidate the consumer's cached
//      copy (and vice-versa) — turning a wait-free handoff into a cache-line
//      ping-pong that dominates latency. One writer per line = no contention.
//
//   2. Acquire/release ordering. The producer publishes a slot by writing the
//      element THEN storing tail_ with release; the consumer reads tail_ with
//      acquire before touching the slot. That release/acquire pair is what
//      makes the element write visible to the consumer — a relaxed store would
//      let the reader observe the new index but stale (garbage) data.
// ===========================================================================
#ifndef NANOBOOK_COMMON_SPSC_RING_H
#define NANOBOOK_COMMON_SPSC_RING_H

#include <array>
#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>

namespace nanobook {

/// Bounded lock-free SPSC queue. Exactly one thread may call try_push and
/// exactly one (other) thread may call try_pop; size()/empty()/full() are
/// best-effort snapshots safe to call from either. `Capacity` must be a power
/// of two so index wrap is a single mask (`& kMask`) instead of a modulo.
///
/// One slot is intentionally left unused: the ring is empty iff head==tail and
/// full iff advancing tail would reach head. That sentinel slot lets us tell
/// full from empty without a separate count atomic (which would need its own
/// synchronization). Usable capacity is therefore `Capacity - 1`.
template <typename T, std::size_t Capacity>
class SpscRing {
  static_assert(Capacity >= 2, "capacity must leave one sentinel slot");
  static_assert((Capacity & (Capacity - 1)) == 0, "capacity must be a power of two");
  static_assert(std::is_nothrow_copy_assignable_v<T> && std::is_nothrow_move_assignable_v<T>,
                "T must be nothrow copy- AND move-assignable: try_push copy-assigns a slot and "
                "try_pop move-assigns it out, and the hot path is exception-free");

public:
  SpscRing() = default;
  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;

  /// Producer side. Copies `value` into the ring; returns false if full.
  [[nodiscard]] bool try_push(const T& value) noexcept {
    // We own tail_, so relaxed is enough to read our own last value; head_
    // may be advancing under us, so acquire to see the consumer's progress.
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    const std::size_t next = (tail + 1) & kMask;
    if (next == head_.load(std::memory_order_acquire)) {
      return false;  // full: the next slot is the one the consumer still holds
    }
    slots_[tail] = value;
    // Release so the element write above is visible before the index bump.
    tail_.store(next, std::memory_order_release);
    return true;
  }

  /// Consumer side. Moves the front element into `out`; returns false if empty.
  [[nodiscard]] bool try_pop(T& out) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    // Acquire pairs with the producer's release store to tail_: guarantees the
    // slot data is fully written before we read it.
    if (head == tail_.load(std::memory_order_acquire)) {
      return false;  // empty
    }
    out = std::move(slots_[head]);
    // Release so the consumer's read of the slot completes before the producer
    // can observe the freed index and overwrite that slot.
    head_.store((head + 1) & kMask, std::memory_order_release);
    return true;
  }

  /// Best-effort element count (0 .. Capacity-1). May be stale the instant it
  /// returns; use only for metrics/sizing, never for correctness decisions.
  [[nodiscard]] std::size_t size() const noexcept {
    const std::size_t tail = tail_.load(std::memory_order_acquire);
    const std::size_t head = head_.load(std::memory_order_acquire);
    return (tail - head) & kMask;
  }

  [[nodiscard]] bool empty() const noexcept {
    return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
  }

  [[nodiscard]] bool full() const noexcept { return size() == kCapacityMask; }

  /// Usable capacity (one slot is reserved as the empty/full sentinel).
  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return kCapacityMask; }

private:
  static constexpr std::size_t kMask = Capacity - 1;
  static constexpr std::size_t kCapacityMask = Capacity - 1;

  // Hardware cache-line size; hardcoded to 64 because std::hardware_-
  // destructive_interference_size is not portably usable under -Werror on all
  // toolchains. 64 B is correct for x86-64 and Apple Silicon alike.
  static constexpr std::size_t kCacheLine = 64;

  // Storage sits on its own line so neither index shares a line with the data.
  alignas(kCacheLine) std::array<T, Capacity> slots_{};
  // Written only by the consumer; read by the producer. Own cache line.
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};
  // Written only by the producer; read by the consumer. Own cache line.
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
};

}  // namespace nanobook

#endif  // NANOBOOK_COMMON_SPSC_RING_H
