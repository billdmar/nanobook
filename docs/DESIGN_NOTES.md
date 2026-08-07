# Engineering decisions & rationale

A running record of the non-obvious engineering decisions behind nanobook — the
kind of "why is it built this way" a reviewer or future-me would ask. Companion
to [`DESIGN.md`](DESIGN.md) (the architecture) and [`PERF.md`](PERF.md) (the
numbers).

## Top-of-book is O(1) via an occupancy bitmap, not a cursor

An early version tracked the best bid/ask with a mutable "highest occupied
offset" cursor that walked the price ladder inward past emptied levels. That
walk is fine amortized *until a side fully empties or a far transient level is
added above a stable near level and then cancelled* — then every `best_bid()`
re-scans the whole empty gap. Measured at ~2751 ns/call on an emptied wide band:
an O(ladder-width) cliff on a routine access pattern (polling top-of-book on a
momentarily-cleared side), and a violation of the O(1) contract in
[`book_api.h`](../src/book/book_api.h).

Replaced with a two-level occupancy bitmap ([`level_bitmap.h`](../src/book/level_bitmap.h)):
a bit per level marks non-empty, a summary bit per 64-bit word, so best-bid is
`highest-set-bit` and best-ask is `lowest-set-bit` — a few `clz`/`ctz` ops,
genuinely O(1) regardless of how sparse the side is. Re-measured: 1.0 ns/call on
an empty side, ~9 ns/poll under the flicker pattern. Verified by
`tests/test_level_bitmap.cpp` (including a differential check against a
`std::set` oracle over 100k random ops) and by the differential lockstep.

## Hybrid dense-ladder + spillover book (real equity price ranges)

A pure dense price ladder — a contiguous array indexed by tick offset — is the
fast, cache-friendly way to hold near-touch liquidity, but it cannot span a real
equity price range. Running the book over a full real trading day OOMed at a
~74 GB footprint: one symbol carried an intra-symbol price span of ~2.0 billion
ticks ($199,999.99), almost certainly a stub/placeholder or special-price quote,
and a dense array over that range is ~64 GB for a single symbol (2.0e9 levels ×
16 B per level × 2 sides) — a few such wide-span symbols are enough to OOM.

The book is therefore a **hybrid**: the dense ladder is capped at a bounded tick
width (`kMaxLadderTicks`, ~$6.55 at 1/10,000-dollar resolution) covering the
liquid band near the touch, and prices outside that band spill into a per-side
`std::map<Price, Level>`. `best_bid`/`best_ask` take the dense band as the fast
path and consult the spill only when the dense side is empty; `level_qty` and
`book_hash` consult both. On a real day ~4% of adds land in the spill (rare,
far-from-touch levels); the liquid path stays O(1) and cache-resident. Dense
near-touch + sparse far-from-touch is what production matching engines do.

A related memory fix: per-symbol books start small (64 pool nodes / 256 ladder
ticks) and grow the pool and open-addressing index on demand, because a fixed
64K-node pool per symbol × ~8,900 symbols was ~20 GB. After both fixes a full
268 M-message day replays in ~2.7 GB.

## Book design comparison: why the shipping book uses a custom hash index

The book is templated on its order-id index type, which makes a clean three-way
comparison possible (`bench_book`):

- **v1** — `std::map` reference book (the correctness oracle).
- **v2** — flat ladder + intrusive FIFO + object pool, with a `std::unordered_map`
  order-id index.
- **v3 (shipping)** — same, with a custom flat open-addressing order-id index
  (splitmix64-mixed keys, linear probe, backward-shift deletion).

Measured, v2 actually has a *lower median* add/cancel latency than v3 (add ~13 ns
vs ~17 ns): once the open-addressing table has to grow (rehash) and delete
robustly (backward-shift relocates a probe cluster per erase), it no longer beats
`std::unordered_map` on the median. **The shipping book is v3 anyway, on
purpose:** `std::unordered_map` allocates a node on every id insert *on the hot
path*, which the counting-allocator test catches red-handed
(`ZeroAlloc.HotPathDoesNotAllocate` fails if the production book aliases v2). A
per-op heap allocation is exactly the unpredictable p99.9 tail / non-determinism
an HFT book must avoid — a lower median that can stall in the allocator is a bad
trade. The objective is a bounded, allocation-free hot path (0 allocations over
200k hot ops), not median throughput. A tombstone / periodic-rehash (or
Robin-Hood) delete is the documented next step to win the median too without
giving up zero-alloc.

## `book_hash` layout and the differential oracle

`book_hash()` is FNV-1a over `[side(1) | price(int64 LE) | qty(u64 LE)]` per
non-empty level, XORed across levels (order-independent). It is symbol-free for a
single-symbol book; the multi-symbol replay XORs each symbol's single-symbol
hash, which reproduces a whole-feed hash. An independent Python generator
([`tools/gen_itch.py`](../tools/gen_itch.py)), the C++ parser, the reference book,
and the replay tool all converge on the same number (`2085432840951497505` for
the committed golden) — four independent implementations agreeing is the
differential-testing signal.

One subtlety worth recording: the canonical FNV-1a-64 offset basis is
`14695981039346656037` (0xcbf29ce484222325). An early `hash<Symbol>` used a
truncated copy that still hashed fine but failed the published FNV test vectors;
everything now uses the canonical constant, and the golden was regenerated to
match.

A bug the differential lockstep caught: the ladder-rebase copy loop initially
copied *all* old offsets, including empty ones outside the populated range, which
mapped to out-of-band destination indices (an ASan-caught heap overflow). Fixed
by copying only populated levels. This is exactly what the fast-vs-reference
lockstep exists to find.

## Measurement methodology & honesty

Numbers are measured on the machine disclosed in [`ENV.md`](ENV.md) — a corporate
laptop that never fully idles (background security agents hold load ≈ 4), so the
figures in [`PERF.md`](PERF.md) are the stable low end across repeated runs and
are labeled ±20% rather than presented as exact. Latency is reported as
percentiles (not means), measured with batch-amortized timing because the
`now_ns()` read overhead (~10 ns) exceeds the fastest per-op costs. The real-day
replay throughput is labeled indicative, not a headline benchmark, because it is
dominated by cold mmap / page-fault I/O over a 7.7 GiB feed; the microbenchmarks
are the CPU-cost numbers.

## Build & portability notes

- **google-benchmark and `-Werror`.** google-benchmark compiles *itself* with
  `-Werror` by default, and gcc-13's libstdc++ `<regex>` trips a
  `-Wmaybe-uninitialized` false positive. The project's own strict warnings are
  isolated to an interface target, so the fix is `set(BENCHMARK_ENABLE_WERROR OFF)`
  for the dependency only.
- **gcc is stricter than clang.** The dev machine has only clang; CI also builds
  gcc-13, whose `-Wconversion` / `-Wsign-conversion` / `-Wmismatched-new-delete` /
  `-Wdangling-else` are stricter. Standing practice: before pushing C++, run a
  strict syntax check with the CI warning set under the local clang
  (`-Wall -Wextra -Werror -Wconversion -Wsign-conversion -Wshadow -Wpedantic
  -fsyntax-only`), and prefer explicitly-typed helpers over scattered
  `static_cast`s at narrowing sites. CI (gcc + clang) is the final gate.
- **Coverage** on `src/book` + `src/engine` is measured by
  [`scripts/coverage.sh`](../scripts/coverage.sh) (llvm-cov) against a ≥ 90% bar;
  it currently reports 98.9%.

## Data set

The real-data replay uses **12302019** (Dec 30, 2019), the smallest full trading
day on the NASDAQ EMI index (~3.28 GiB gzipped, 7.7 GiB decompressed) — a normal
session, adequate for throughput/latency and a mid-session price sanity check.
The raw feed is never committed (see `.gitignore`); only the synthetic golden
fixture lives in git.
