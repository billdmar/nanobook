# Production considerations & roadmap

nanobook is a faithful, hard-tested order-book *core* — the parser, the book, the
matching engine, and the measurement/verification stack. It is deliberately **not**
a production trading system, and it is worth being explicit about the gap: knowing
what separates a clean book implementation from a real low-latency feed handler is
half the job. This is the honest list of what a production deployment adds and
where nanobook would grow.

## What nanobook already gets right

- **Allocation-free, exception-free, virtual-free hot path**, proven (not asserted)
  by a counting-allocator test.
- **Cache-conscious layout**: flat price ladder, intrusive FIFO, object pool,
  cache-line-isolated SPSC ring, occupancy bitmap for O(1) top-of-book.
- **Correctness first**: differential testing vs a `std::map` oracle over 1M+ ops,
  property invariants, libFuzzer, ASan/UBSan/TSan, determinism replays, ~98%
  coverage.
- **Honest measurement**: percentiles with tails, coordinated-omission caveat,
  machine disclosure, reproducible commands.

## What production adds (and why)

### Ingestion & transport
- **Kernel-bypass networking** (Solarflare/Onload, DPDK, or `AF_XDP`) to take the
  kernel and a socket copy off the packet path. nanobook reads a recorded file via
  `mmap`; a live handler reads UDP multicast (ITCH is distributed over multicast)
  with **busy-poll** receive, no interrupts.
- **Arbitration across A/B feed lines.** Exchanges publish two redundant multicast
  feeds; a real handler dedupes by sequence number and fills gaps from the slower
  line or a TCP recovery/retransmission channel. nanobook assumes a clean,
  in-order, gap-free stream.
- **Sequence-gap detection & recovery.** Track the per-channel sequence number,
  detect drops, and drive the glimpse/refresh snapshot + retransmit flow. Not
  modeled here.

### Latency engineering
- **Hardware timestamping** (NIC PHC / PTP) instead of `clock_gettime`, so latency
  is measured at the wire, and **tick-to-trade** is measured end to end rather than
  book-op-in-isolation.
- **Core pinning + NUMA awareness**: pin the receive and book threads to isolated
  cores (`isolcpus`, `taskset`, `sched_setaffinity`), keep memory node-local, disable
  frequency scaling, and pre-fault/huge-page the pools. macOS (this dev machine)
  exposes none of this cleanly, which is a stated reason the numbers here carry a
  variance caveat.
- **Perf-counter profiling** (cache-miss / branch-miss / IPC) to close the loop on
  the cache-friendliness claims. The `nanobook-perf` app (`apps/perf`) wires
  Linux `perf_event_open` around the book hot loop and reports cache-miss rate and
  IPC for the flat-ladder book vs the `std::map` reference; on this macOS dev box
  it prints wall-clock and states plainly that counters need Linux bare metal
  (never faked). Running it on a Linux host is the remaining step to publish the
  hardware-counter numbers behind the layout.

### Correctness & risk at scale
- **Sharding by symbol** across worker threads is the natural scaling step (see
  Roadmap); a real handler routes each `stock_locate` to a shard so unrelated
  symbols never contend.
- **Pre-trade risk checks** (position, notional, fat-finger, self-trade prevention)
  sit between a strategy and the matching engine — out of scope for a book core.
- **Full ITCH message coverage**: nanobook models the order-lifecycle set and skips
  NOII / MWCB / LULD / auction / RegSHO messages by length. A production handler
  that drives auctions or imbalance signals would decode them.

### Operability
- Structured logging, metrics, replayable capture, config, graceful degradation,
  and a deterministic simulation harness for regression across recorded days.

## Roadmap (in rough priority order)

1. **Parallel receive + sharded books** — the symbol-sharded pipeline (`--shards N`)
   already partitions book work across worker threads with a lock-free per-shard
   ring. On *file* replay it does not win, because the single-threaded parser is the
   bottleneck (see `docs/DESIGN.md` §9). The step that makes sharding pay is a live
   front end where each shard runs its *own* receive+parse+book path from a
   multicast group, so parsing parallelizes too — turning the existing shared-nothing
   architecture into real throughput scaling.
2. **Open-addressing index tuning** — a tombstone/periodic-rehash or Robin-Hood
   delete so the shipping (zero-alloc) index also wins the median, not just the
   tail-bound story (see `docs/PERF.md`).
3. **Linux perf-counter run** on bare metal — `nanobook-perf` already wires the
   counters; run it on Linux to publish cache-miss / IPC, plus a flamegraph of the
   replay hot path.
4. **UDP multicast front end + A/B arbitration + gap recovery** — turn the file
   replayer into a live feed handler.
5. **Tick-to-trade harness** — wire the matching engine behind a synthetic strategy
   and hardware-timestamp the full path.

The point of this document is not the length of the list — it is that every item on
it is a deliberate, understood boundary, not an accident.
