# nanobook

![CI](https://github.com/billdmar/nanobook/actions/workflows/ci.yml/badge.svg)

**A C++20 NASDAQ TotalView-ITCH 5.0 limit order book and price-time matching
engine — engineered and measured like production HFT infrastructure.**

nanobook reconstructs a live limit order book from a real NASDAQ ITCH 5.0 feed and
matches against it with price-time priority, on a hot path with zero heap
allocation, zero exceptions, and zero virtual dispatch. It ships with a
verification stack — differential testing against a `std::map` oracle, fuzzing,
sanitizers, determinism replays, and a coverage gate — strong enough to trust the
performance numbers.

> **Work in progress.** Correctness infrastructure and the frozen contracts are in
> place; the fast book, real-data replay, and measured throughput/latency numbers
> land as the build waves complete. Every published number will be measured on a
> disclosed machine ([`docs/ENV.md`](docs/ENV.md)) and reproducible by one
> documented command ([`docs/PERF.md`](docs/PERF.md)). No fabricated numbers.

## Highlights

- **Zero-copy ITCH 5.0 parser** over an `mmap`'d feed — 2-byte big-endian length
  framing, alignment-safe big-endian decode, dispatched to a **templated handler**
  (no virtuals on the hot path).
- **Cache-friendly limit order book** — flat price ladder, intrusive FIFO queues,
  open-addressing `OrderId` index, object pool: no heap allocation on the hot path.
- **Price-time-priority matching engine** — resting-order lifecycle, partial fills,
  trade reports.
- **Two books, one contract** — a `std::map` reference book and the fast book both
  satisfy a compile-time `Book` concept, so they run in lockstep with no shared
  layout.

## Architecture

```
   NASDAQ ITCH 5.0 feed (mmap'd, big-endian, 2-byte length-framed)
                        │
                        ▼
   ┌──────────────────────────────────────────┐
   │  parser  (src/itch)                        │  zero-copy, noexcept,
   │  wire bytes ─▶ decoded event structs       │  alloc-free decode
   │  (itch_events.h) ─▶ handler.on_event(ev)   │  templated handler
   └──────────────────────────────────────────┘
                        │  Book concept (book_api.h) — compile-time, no vtable
          ┌─────────────┴──────────────┐
          ▼                            ▼
   ┌───────────────┐          ┌────────────────────────────┐
   │ RefBook       │          │ OrderBook (fast)            │
   │ std::map      │          │ flat ladder + intrusive     │
   │ (oracle)      │          │ FIFO + pool + OA hash       │
   └───────┬───────┘          └──────────────┬─────────────┘
           │        book_hash() oracle        │
           └───────────► differential ◄───────┘
                         testing (≥1M msgs)
                                 │
                                 ▼
                    matching engine ─▶ Trade reports
```

## Verification

- **Differential testing** — the fast book is run in lockstep against the `std::map`
  reference book over ≥ 1M synthetic messages across many seeds; an
  order-independent `book_hash()` of level totals is the cross-implementation oracle.
- **Property invariants** — never-crossed book, quantity conservation, hash
  stability / determinism.
- **libFuzzer** — the parser is fuzzed on malformed/truncated input (Homebrew LLVM
  clang, `fuzz` preset).
- **Sanitizers** — ASan + UBSan in CI on every push; TSan for concurrent code.
- **Determinism** — replaying the same stream always yields the same final book hash.
- **Coverage** — ≥ 90% line coverage gate on `src/book` + `src/engine` via the
  `coverage` preset (llvm-cov). Current coverage: _TBD_.

## Quickstart

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release
```

Sanitizer build:

```bash
cmake --preset asan && cmake --build --preset asan && ctest --preset asan
```

## Performance

Measured throughput and latency numbers (parser, book v1→v3, real-day replay) live
in [`docs/PERF.md`](docs/PERF.md) — **numbers TBD**, filled once the fast book and
real-data replay land, each reproducible by one documented command on the disclosed
machine.

## Documentation

- [`docs/DESIGN.md`](docs/DESIGN.md) — the "why": scope, type vocabulary, parser and
  book design, differential-testing philosophy, hot-path discipline.
- [`docs/PERF.md`](docs/PERF.md) — measurement methodology + results tables.
- [`docs/ENV.md`](docs/ENV.md) — machine + toolchain disclosure.
- [`docs/DESIGN.md`](docs/DESIGN.md) — design rationale and trade-offs.

## License

MIT — see [LICENSE](LICENSE).
