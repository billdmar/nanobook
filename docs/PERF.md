# nanobook — performance

> **Status: G2 numbers filled** (book v1→v2→v3 + parser), measured on a quiesced
> machine (load1 ≈ 2.3, Spotlight excluded from the repo). The real-day replay
> row (c) is filled at G3. **No number appears here until it has been measured on
> this machine, this run, by the documented command.** Never a fabricated value.

Machine: Apple M4 (4 performance + 6 efficiency cores), macOS 26.5, 16 GiB.
Release build: **Apple clang 21** via the `release` CMake preset (`-O3`, LTO,
`-mcpu=native`). Full disclosure: [`docs/ENV.md`](ENV.md).

---

## Measurement methodology

- **Timer.** `now_ns()` = `clock_gettime_nsec_np(CLOCK_UPTIME_RAW)` on Apple
  Silicon (raw, monotonic, non-suspending, low read overhead; no usable `rdtsc`).
  Only differences are meaningful. See [`src/common/clock.h`](../src/common/clock.h).
- **Timer read overhead.** The clock's own read cost is measured separately and
  reported below so it can be subtracted from / compared against per-op timings.
- **Batching to amortize call overhead.** Per-operation latencies are measured by
  timing a batch of N operations and dividing, so the `now_ns()` call cost does not
  dominate a single-op measurement. Batch sizes are documented per benchmark.
- **Warmup.** Each benchmark runs untimed warmup iterations first to populate
  caches, branch predictors, and the object pool before any sample is recorded.
- **Percentiles, not means.** We report p50 / p90 / p99 / p99.9 (and max) from the
  log-linear histogram ([`src/common/histogram.h`](../src/common/histogram.h)).
  Latency tails are what matter for HFT; means hide them.
- **Coordinated-omission caveat.** In *throughput* mode we push operations as fast
  as the book accepts them, with no fixed arrival schedule. Such latencies are
  service times, not response times under load — they do **not** account for
  coordinated omission (a stalled operation does not delay a scheduled next
  arrival). They are reported as service-time distributions and labeled as such;
  they are not a claim about behavior under a fixed offered load.
- **Machine disclosure & quiescence.** All numbers are taken on the machine in
  [`docs/ENV.md`](ENV.md) with **no other job running** (no other benchmark,
  compile, download, or background task). Numbers taken on a busy machine are
  invalid and are re-run.
- **macOS QoS / no pinning caveat.** macOS exposes no hard core affinity and the
  M4 has asymmetric P/E cores; a benchmark thread may migrate or land on an
  efficiency core. This adds run-to-run variance to absolute latencies (mitigated
  by warmup, batching, and percentile reporting) and is disclosed, not hidden. See
  [`docs/ENV.md`](ENV.md).
- **Reproducibility.** Every number below is reproducible by one documented
  command; the command is recorded alongside its table when the number is filled.

---

## Results

### (a) Book operations — v1 → v2 → v3

Three implementation stages, same differential-tested semantics:

- **v1 RefBook** — `std::map` reference book (the correctness oracle).
- **v2** — flat price ladder + intrusive FIFO + `std::unordered_map` order index.
- **v3** — full custom: flat ladder + intrusive FIFO + object pool +
  open-addressing `OrderId` hash.

| Stage | replay msgs/sec | add p50 | add p99 | cancel p50 | cancel p99 |
|-------|----------|---------|---------|------------|------------|
| v1 RefBook (`std::map`)      |   2.5 M/s |  31 ns | 39 ns | 27 ns | 39 ns |
| v2 ladder + `unordered_map`  | 380 M/s   |   9 ns | 11 ns | <1 ns | 14 ns |
| v3 full custom (open-addr)   | 274 M/s   |   4 ns | 10 ns | <1 ns | 14 ns |

**add latency: v1 → v3 is a ~8× p50 improvement** (31 ns → 4 ns), and replay
throughput v1 → v2 is **~150×** (2.5 M/s → 380 M/s). Reading the table honestly:

- **v1 → v2 is the big win.** Replacing `std::map`'s per-node heap allocation +
  red-black-tree pointer chasing with a flat ladder + intrusive FIFO + object
  pool removes the allocator and the cache-missing tree walk from every op. That
  is where two orders of magnitude of throughput come from.
- **v2 → v3 (add):** swapping `std::unordered_map` for the flat open-addressing
  `OrderId` index roughly halves add p50 (9 ns → 4 ns) — an id insert becomes a
  contiguous linear probe with no node allocation.
- **v2 → v3 (replay throughput) REGRESSES: 380 → 274 M/s.** This is real and
  reproducible (±2 M/s over repeated runs), not noise, and worth stating plainly:
  the replay mix is delete-heavy, and v3's **backward-shift deletion** (chosen to
  avoid tombstone buildup over a long session) relocates a probe cluster on every
  erase. Under add-newest / delete-oldest churn the clusters churn constantly, and
  that memory traffic costs more than `std::unordered_map`'s node unlink. So v3
  wins decisively on *insert/lookup* latency but pays on delete-dominated
  throughput. A tombstone-with-periodic-rehash deletion (or a two-way/Robin-Hood
  probe) is the documented next optimization; it was left out under the
  smallest-thing-that-works rule now that correctness + the latency win are
  proven. (See [`docs/DECISIONS.md`](DECISIONS.md).)

`cancel p50 = <1 ns` for v2/v3 means the batch-averaged per-op cost fell below
the timer's ~10 ns single-read resolution even after 256× amortization (many
cancels hit the fast fully-consume path); it is reported as "<1 ns", not "0".
top-of-book (`best_bid`/`best_ask`) is O(1) for all three: p50 ≤ 1 ns.

_Command (quiesced machine):_
`cmake --build --preset release --target bench_book && ./build/release/bench_book --benchmark_min_time=2s`

### (b) Parser — parse-only throughput

Decode-only (no book applied), to isolate wire-decode cost.

| Metric | Value |
|--------|-------|
| parse-only msgs/sec | **620 M/s** |
| timer read overhead (`now_ns()`, batch-amortized) | p50 10 ns, p99 12 ns |

The timer read overhead (~10 ns) exceeds the fastest per-op book latencies
(e.g. v3 add p50 4 ns), which is exactly why per-op latencies are measured by
timing a 256-op batch and dividing — a single-op `now_ns()`/`now_ns()` pair would
measure the clock, not the operation.

_Command (quiesced machine):_
`cmake --build --preset release --target bench_parser && ./build/release/bench_parser --benchmark_min_time=2s`

### (c) Real-day replay — end-to-end throughput

Full parse → book mutation over a real NASDAQ trading day (see
[`docs/DECISIONS.md`](DECISIONS.md) for the data day).

| Metric | Value |
|--------|-------|
| replay throughput (msgs/sec) | TBD (pending) |
| replay wall time (whole day) | TBD (pending) |

_Command: TBD (pending)._
