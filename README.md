# nanobook

A C++20 NASDAQ TotalView-ITCH 5.0 limit order book and price-time matching
engine, engineered and measured like production HFT infrastructure — with a
verification stack (differential testing, fuzzing, sanitizers, determinism
replays, coverage gates) strong enough to trust the numbers.

> 🚧 **Work in progress.** Real throughput/latency numbers, the architecture
> diagram, and the full verification writeup land as the build waves complete.
> Numbers will be measured on a disclosed machine and reproducible by one
> documented command each.

## What it does

- **Zero-copy ITCH 5.0 parser** over an `mmap`'d feed — big-endian decode of the
  order-lifecycle message set, dispatched to a handler template (no virtuals on
  the hot path).
- **Cache-friendly limit order book** — flat price ladder, intrusive FIFO
  queues, open-addressing order index, object pool: zero heap allocation on the
  hot path.
- **Price-time-priority matching engine** — limit + market orders, partial
  fills, trade reports.
- **A verification arsenal** — a `std::map` reference book run in lockstep
  (differential testing), libFuzzer on the parser, ASan/UBSan/TSan CI gates,
  determinism replays, and ≥90% line coverage on the book + engine.

## Build

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release
```

## License

MIT — see [LICENSE](LICENSE).
