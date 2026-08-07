// ===========================================================================
// hash.h — minimal hashing primitives for the hot path.
//
// Two families, both allocation- and branch-light:
//   - FNV-1a: a simple, well-distributed byte hash. Used for short keys such
//     as symbols and arbitrary byte spans. We keep it here (rather than reuse
//     std::hash<Symbol> in types.h) so non-Symbol byte ranges can be hashed
//     without pulling in that specialization. These are the canonical FNV-1a
//     64-bit constants, so results match the published reference vectors.
//   - splitmix64: a fast integer finalizer (avalanche mixer). This is what the
//     open-addressing OrderId table wants — raw ITCH order ids are dense and
//     near-sequential, so hashing them straight into `idx = id & mask` clusters
//     badly; splitmix64 scrambles those low bits into a uniform slot spread.
//
// All functions are constexpr and noexcept: they compile to a few ALU ops and
// can be evaluated at compile time for known keys.
// ===========================================================================
#ifndef NANOBOOK_COMMON_HASH_H
#define NANOBOOK_COMMON_HASH_H

#include <cstddef>
#include <cstdint>

namespace nanobook {

/// FNV-1a 64-bit offset basis and prime (the canonical constants,
/// 0xcbf29ce484222325 / 0x100000001b3).
inline constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
inline constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

/// FNV-1a over a byte range. `seed` defaults to the offset basis but is exposed
/// so callers can chain (hash of A then feed into hash of B) without a copy.
[[nodiscard]] constexpr std::uint64_t fnv1a(const unsigned char* data, std::size_t len,
                                            std::uint64_t seed = kFnvOffsetBasis) noexcept {
  std::uint64_t h = seed;
  for (std::size_t i = 0; i < len; ++i) {
    h ^= static_cast<std::uint64_t>(data[i]);
    h *= kFnvPrime;
  }
  return h;
}

/// FNV-1a over the 8 bytes of a u64 (little-endian byte order, host-independent
/// result because we feed bytes explicitly). Handy for hashing a single id when
/// FNV distribution is preferred over the splitmix mixer.
[[nodiscard]] constexpr std::uint64_t fnv1a_u64(std::uint64_t value,
                                                std::uint64_t seed = kFnvOffsetBasis) noexcept {
  std::uint64_t h = seed;
  for (int i = 0; i < 8; ++i) {
    h ^= (value >> (i * 8)) & 0xFFULL;
    h *= kFnvPrime;
  }
  return h;
}

/// splitmix64 finalizer — Sebastiano Vigna's public-domain mixer. Full 64->64
/// avalanche via an additive golden-ratio step, two xor-shift/multiply rounds,
/// and a final xor-shift; ideal for turning dense/near-sequential OrderIds into
/// well-spread hash-table slots.
[[nodiscard]] constexpr std::uint64_t splitmix64(std::uint64_t x) noexcept {
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31);
}

}  // namespace nanobook

#endif  // NANOBOOK_COMMON_HASH_H
