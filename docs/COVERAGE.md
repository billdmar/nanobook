# Coverage

Line coverage for the hot-path code is measured with LLVM source-based coverage
(`-fprofile-instr-generate -fcoverage-mapping`) via the `coverage` CMake preset.

## Run it

```sh
bash scripts/coverage.sh
```

The script:

1. configures + builds the `coverage` preset (Debug, `-O0 -g`, instrumented);
2. runs every gtest binary, each writing its own `.profraw`
   (`build/coverage/profraw/`);
3. merges them with `llvm-profdata`;
4. prints the full `llvm-cov` table, then a single parsed line:

   ```
   src/book+src/engine line coverage: NN.N%
   ```

No percentage is hardcoded — the number is whatever `llvm-cov` measures on the
current tree.

## What is gated

Line coverage of **`src/book` + `src/engine`** is held at >= 90%, measured
by this script, which only *reports* the number;
the >= 90% bar itself is enforced elsewhere in the build. The exact
check is:

```sh
bash scripts/coverage.sh   # read the "src/book+src/engine line coverage: NN.N%" line
```

`src/book` may read low or `N/A` until the fast `OrderBook` and its tests land;
that is expected pre-G2, not a script error.

## Toolchain matching (macOS caveat)

The `.profraw` instrumentation format is tied to the compiler that built the
coverage preset. On this Mac the preset compiles with **Apple clang**
(`/usr/bin/c++`), while the Homebrew LLVM tools live at
`/opt/homebrew/opt/llvm/bin`. A cross-version `llvm-cov`/`llvm-profdata` can fail
to read a newer `.profraw`, so `coverage.sh` reads the compiler from
`build/coverage/CMakeCache.txt` and picks the **matching** tools:

- Apple clang build -> Xcode's `llvm-cov` / `llvm-profdata` (`xcrun --find`);
- Homebrew clang build -> `/opt/homebrew/opt/llvm/bin/*`;
- unknown -> defaults to Homebrew LLVM (the project reference toolchain).

The chosen toolchain and its version are printed at the top of every run.
