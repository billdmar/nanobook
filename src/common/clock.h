// ===========================================================================
// clock.h — nanosecond timing for benchmarks; a small shared utility the rest
// of the project builds on.
//
// On Apple Silicon there is no usable rdtsc,
// so we use clock_gettime_nsec_np(CLOCK_UPTIME_RAW) — a raw, monotonic,
// non-suspending counter with very low read overhead. On other platforms we
// fall back to CLOCK_MONOTONIC_RAW / steady_clock. The single API is
// `now_ns()`; benchmarks amortize call overhead by timing batches (see PERF.md).
// ===========================================================================
#ifndef NANOBOOK_COMMON_CLOCK_H
#define NANOBOOK_COMMON_CLOCK_H

#include <cstdint>

#if defined(__APPLE__)
#include <time.h>
#elif defined(__linux__)
#include <time.h>
#else
#include <chrono>
#endif

namespace nanobook {

/// Monotonic timestamp in nanoseconds. Not wall-clock; only differences are
/// meaningful. Chosen for low read overhead on the measurement hot path.
[[nodiscard]] inline std::uint64_t now_ns() noexcept {
#if defined(__APPLE__)
  // Raw uptime clock: monotonic, does not tick during system sleep, and reads
  // in a handful of ns on Apple Silicon (no syscall in the common case).
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#elif defined(__linux__)
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<std::uint64_t>(ts.tv_nsec);
#else
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
#endif
}

}  // namespace nanobook

#endif  // NANOBOOK_COMMON_CLOCK_H
