# nanobook — performance

> **Status: skeleton.** Methodology is fixed below; every number is `TBD (measured
> pending)`. Numbers are filled in once the fast book is measured
> and real-data replay (Gate 3) exist, measured on a quiesced machine. **No number
> appears here until it has been measured on this machine, this run, by the
> documented command.** Never publish a fabricated or estimated value.

Machine and toolchain disclosure: [`docs/ENV.md`](ENV.md).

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

| Stage | msgs/sec | add p50 | add p99 | cancel p50 | cancel p99 |
|-------|----------|---------|---------|------------|------------|
| v1 RefBook (`std::map`) | TBD (pending) | TBD (pending) | TBD (pending) | TBD (pending) | TBD (pending) |
| v2 ladder + `unordered_map` | TBD (pending) | TBD (pending) | TBD (pending) | TBD (pending) | TBD (pending) |
| v3 full custom | TBD (pending) | TBD (pending) | TBD (pending) | TBD (pending) | TBD (pending) |

_Command: TBD (pending)._

### (b) Parser — parse-only throughput

Decode-only (no book applied), to isolate wire-decode cost.

| Metric | Value |
|--------|-------|
| parse-only msgs/sec | TBD (pending) |
| timer read overhead (ns) | TBD (pending) |

_Command: TBD (pending)._

### (c) Real-day replay — end-to-end throughput

Full parse → book mutation over a real NASDAQ trading day (see
[`docs/DECISIONS.md`](DECISIONS.md) for the data day).

| Metric | Value |
|--------|-------|
| replay throughput (msgs/sec) | TBD (pending) |
| replay wall time (whole day) | TBD (pending) |

_Command: TBD (pending)._
