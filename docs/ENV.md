# nanobook — build & measurement environment

Full disclosure of the machine and toolchain, so every performance number in
[`docs/PERF.md`](PERF.md) is interpretable and reproducible. Numbers are measured
on the development machine below; CI only proves portability and correctness, it
does not produce published performance numbers.

## Development machine (where numbers are measured)

| Property | Value |
|----------|-------|
| CPU | Apple M4 |
| Cores | 10 total — 4 performance + 6 efficiency |
| RAM | 16 GiB (`hw.memsize` = 17,179,869,184) |
| OS | macOS 26.5 (build 25F71) |
| Architecture | ARM64 (Apple Silicon) |

Re-confirm (read-only) with:

```bash
sysctl -n machdep.cpu.brand_string
sysctl -n hw.perflevel0.physicalcpu hw.perflevel1.physicalcpu hw.memsize
sw_vers
```

## Toolchain (Homebrew, on `PATH` at `/opt/homebrew/bin`)

| Tool | Version | Notes |
|------|---------|-------|
| CMake | 4.4.2 | presets require ≥ 3.22 |
| Ninja | 1.13.2 | generator |
| ccache | 4.13.6 | compile cache |
| Homebrew LLVM/clang | 22.1.8 | `/opt/homebrew/opt/llvm/bin` — the libFuzzer-capable clang used for the `fuzz` preset and for `clang-format` |
| Apple clang | 21.0.0 | default system compiler |
| python3 | 3.14.6 | synthetic-data generator, scripts |
| git | 2.50.1 | |
| gh | 2.93.0 | |

Note: `clang-format` and the libFuzzer clang are the **Homebrew LLVM** binaries at
`/opt/homebrew/opt/llvm/bin`, not the Apple-clang ones. Prepend that directory to
`PATH` when formatting or building the `fuzz` preset.

## CI (portability & correctness only — not performance)

- Runners: `ubuntu-latest` (x86-64).
- Matrix: compilers `gcc-13` and `clang`; configs `release` and `asan`
  (ASan + UBSan, `-fno-sanitize-recover=all`).
- CI configures CMake directly rather than via the macOS-tuned presets, so it
  stays portable across the gcc/clang × release/asan matrix.

## Measurement caveats

These are properties of the environment, not of the code, and they shape how
benchmarks are run and reported (see [`docs/PERF.md`](PERF.md) for how each is
handled):

- **`perf(1)` does not exist on macOS.** Hardware perf-counter tooling (IPC,
  cache-miss counts) is guarded behind Linux and is not part of the primary
  measurement path on the dev machine. Timing uses `clock_gettime_nsec_np(
  CLOCK_UPTIME_RAW)` (see [`src/common/clock.h`](../src/common/clock.h)); there is
  no usable `rdtsc` on Apple Silicon.
- **macOS thread QoS / no hard core pinning.** macOS does not expose Linux-style
  hard CPU affinity, and the M4's asymmetric P/E cores plus the QoS scheduler mean
  a benchmark thread may migrate or be scheduled on an efficiency core. There is no
  guaranteed pinning to a performance core. Benchmarks mitigate this with warmup,
  batching, percentile reporting (tail-robust), and machine quiescence (no other
  jobs running during measurement) — but absolute latencies carry more run-to-run
  variance than they would on a pinned, isolated Linux core. This is disclosed
  rather than hidden.
