# fuzz — libFuzzer harness for the ITCH parser

`fuzz_parser.cpp` fuzzes `nanobook::itch::parse_span`, the full framing + decode
+ dispatch path (`src/itch/mmap_reader.h` -> `src/itch/messages.h` ->
`src/itch/itch_events.h`). Raw fuzzer bytes are fed straight in as a `byte_span`.

## Safety property under test

The parser must **never crash, overread, or trip a sanitizer on arbitrary
input**: every message is length-checked before decode, and truncated / unknown
message types are skipped by their 2-byte big-endian length prefix. The target
is built with `-fsanitize=fuzzer,address,undefined`, so any out-of-bounds load,
undefined behavior, or leak fails the run. A crash is therefore a **real parser
bug** and must be fixed in `src/itch`, never papered over in the harness.

## Build (Homebrew LLVM clang, `fuzz` preset)

```
export PATH=/opt/homebrew/bin:$PATH
cmake --preset fuzz
cmake --build --preset fuzz --target fuzz_parser
```

The `fuzz` preset pins `/opt/homebrew/opt/llvm/bin/clang++` (Apple Clang does
not ship libFuzzer). The `fuzz_parser` target is only defined when
`NANOBOOK_BUILD_FUZZER=ON` (set by the preset).

## Run

```
./build/fuzz/fuzz_parser -max_total_time=120 -print_final_stats=1 fuzz/corpus
```

`fuzz/corpus/` is both the seed corpus and where libFuzzer writes newly
discovered coverage-expanding inputs. A clean run exits 0 and writes no
`crash-*` / `leak-*` / `timeout-*` file.

## Seed corpus (`fuzz/corpus/`)

- `golden_head_4k.bin` — first 4 KB of the committed golden stream
  (`data/golden/small_3sym_10k.itch`); real framed, in-scope messages.
- `golden_head_512.bin` — first 512 B of the same stream; a smaller, faster seed.
- `handcrafted_sys_delete.bin` — two hand-written framed messages (a `'S'`
  System Event and a `'D'` Order Delete), the minimal valid-ish snippet.

## Reproducing a crash

If a run finds a bug, libFuzzer writes the offending bytes to a file named
`crash-<sha1>` (or `leak-*` / `timeout-*`) in the working directory. Replay it
deterministically against the same binary:

```
./build/fuzz/fuzz_parser crash-<sha1>
```

The sanitizer stack trace names the failing decode / read. Report the crashing
input and stack to the parser code — do not modify the harness to
hide it.
