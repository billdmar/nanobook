#!/usr/bin/env bash
# ===========================================================================
# coverage.sh — line-coverage report for src/book + src/engine (SA-verify).
#
# Line coverage of src/book + src/engine is held at >= 90%. This script
# builds the `coverage` preset
# (source-based llvm-cov: -fprofile-instr-generate -fcoverage-mapping -O0 -g),
# runs every gtest binary to emit .profraw, merges them with llvm-profdata, and
# prints BOTH the full llvm-cov table AND a single parsed line:
#     src/book+src/engine line coverage: NN.N%
# computed by summing covered/total LINES over just those two directories
# (via `llvm-cov export -summary-only` JSON — robust, no directory-filter arg).
#
# NO percentage is hardcoded: the number is whatever llvm-cov measures right
# now. The >= 90% bar itself is enforced elsewhere, not here — this script
# is the reusable measurement tool. src/book may read low/0% until the fast
# OrderBook and its tests land; that is expected and not an error here.
#
# TOOLCHAIN MATCHING: the profraw instrumentation format is tied to the COMPILER
# that built the coverage preset. We read that compiler from CMakeCache and pick
# the matching llvm-cov/llvm-profdata (Apple clang -> Xcode's; Homebrew clang ->
# Homebrew LLVM at /opt/homebrew/opt/llvm/bin), defaulting to Homebrew and noting
# the choice. A cross-version tool can fail to read newer profraw, so we match.
# ===========================================================================
set -euo pipefail

export PATH="/opt/homebrew/bin:${PATH}"

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${REPO_ROOT}"

BUILD_DIR="build/coverage"
PROFDIR="${BUILD_DIR}/profraw"
BREW_LLVM="/opt/homebrew/opt/llvm/bin"

# --- 1. Configure + build the coverage preset ------------------------------
echo "==> configuring + building the coverage preset"
cmake --preset coverage >/dev/null
cmake --build --preset coverage >/dev/null

# --- 2. Pick a coverage toolchain that MATCHES the build compiler ----------
# Read the compiler CMake actually used, then resolve sibling llvm-cov/profdata.
COV_CXX="$(sed -n 's/^CMAKE_CXX_COMPILER:[^=]*=//p' "${BUILD_DIR}/CMakeCache.txt" || true)"
if [[ "${COV_CXX}" == *"homebrew/opt/llvm"* ]]; then
  LLVM_COV="${BREW_LLVM}/llvm-cov"
  LLVM_PROFDATA="${BREW_LLVM}/llvm-profdata"
  TOOLCHAIN_NOTE="Homebrew LLVM (matches coverage compiler ${COV_CXX})"
elif [[ "${COV_CXX}" == /usr/bin/* || "${COV_CXX}" == *"XcodeDefault"* ]]; then
  # Apple clang built the profraw -> Xcode's llvm-cov reads that format natively.
  LLVM_COV="$(xcrun --find llvm-cov)"
  LLVM_PROFDATA="$(xcrun --find llvm-profdata)"
  TOOLCHAIN_NOTE="Xcode/Apple LLVM (matches Apple-clang coverage compiler ${COV_CXX}; Homebrew LLVM also available at ${BREW_LLVM})"
else
  # Unknown compiler: default to Homebrew LLVM as the project reference toolchain.
  LLVM_COV="${BREW_LLVM}/llvm-cov"
  LLVM_PROFDATA="${BREW_LLVM}/llvm-profdata"
  TOOLCHAIN_NOTE="Homebrew LLVM (default; could not classify coverage compiler '${COV_CXX}')"
fi
echo "==> coverage toolchain: ${TOOLCHAIN_NOTE}"
echo "    llvm-cov      = ${LLVM_COV} ($("${LLVM_COV}" --version | sed -n '1p'))"
echo "    llvm-profdata = ${LLVM_PROFDATA}"

# --- 3. Run each gtest binary with its own LLVM_PROFILE_FILE ----------------
# Gather the discovered test executables. A crashing test still writes a partial
# (possibly empty) profraw; llvm-profdata tolerates it, so one flaky binary does
# not sink the whole report. We record non-zero exits but keep going.
rm -rf "${PROFDIR}" && mkdir -p "${PROFDIR}"
TEST_BINS=()
for cand in "${BUILD_DIR}"/test_* "${BUILD_DIR}/smoke_test"; do
  [[ -x "${cand}" && -f "${cand}" ]] && TEST_BINS+=("${cand}")
done
if [[ ${#TEST_BINS[@]} -eq 0 ]]; then
  echo "ERROR: no test binaries found under ${BUILD_DIR}" >&2
  exit 1
fi

echo "==> running ${#TEST_BINS[@]} test binaries to emit .profraw"
for bin in "${TEST_BINS[@]}"; do
  name="$(basename "${bin}")"
  if LLVM_PROFILE_FILE="${PROFDIR}/${name}.profraw" "${bin}" >/dev/null 2>&1; then
    :
  else
    echo "    note: ${name} exited non-zero (rc=$?); its partial profile is still used"
  fi
done

# --- 4. Merge all profraw into one profdata --------------------------------
shopt -s nullglob
RAWS=("${PROFDIR}"/*.profraw)
shopt -u nullglob
if [[ ${#RAWS[@]} -eq 0 ]]; then
  echo "ERROR: no .profraw files were produced" >&2
  exit 1
fi
PROFDATA="${PROFDIR}/merged.profdata"
"${LLVM_PROFDATA}" merge -sparse "${RAWS[@]}" -o "${PROFDATA}"

# --- 5. Assemble -object flags for every test binary -----------------------
# llvm-cov needs one -object per binary so all of src/* is covered no matter
# which test exercised it (report per-binary otherwise misses cross-file hits).
OBJS=()
for bin in "${TEST_BINS[@]}"; do OBJS+=(-object "${bin}"); done

# --- 6. Full table (all sources) then the scoped src/book+src/engine number -
echo
echo "==================== llvm-cov report (full, all sources) ===================="
"${LLVM_COV}" report "${OBJS[@]}" -instr-profile="${PROFDATA}" 2>/dev/null | tail -n 40 || true

echo
echo "============= line coverage for src/book + src/engine (the >=90% bar) ======="
# `llvm-cov report <dir>` rejects a directory arg in this LLVM, so we export the
# per-file summary JSON and sum LINES over files under src/book / src/engine.
"${LLVM_COV}" export "${OBJS[@]}" -instr-profile="${PROFDATA}" -summary-only \
  >"${PROFDIR}/summary.json" 2>/dev/null

python3 - "${PROFDIR}/summary.json" "${REPO_ROOT}" <<'PY'
import json, os, sys
summary_path, repo_root = sys.argv[1], sys.argv[2]
with open(summary_path) as fh:
    data = json.load(fh)
files = data["data"][0]["files"]
covered = total = 0
rows = []
for f in files:
    rel = os.path.relpath(f["filename"], repo_root)
    if rel.startswith("src/book") or rel.startswith("src/engine"):
        L = f["summary"]["lines"]
        rows.append((rel, L["covered"], L["count"], L["percent"]))
        covered += L["covered"]
        total += L["count"]
rows.sort()
for rel, c, n, pct in rows:
    print(f"  {rel:40s} {c:5d}/{n:<5d} lines = {pct:5.1f}%")
if total == 0:
    print("  (no instrumented lines yet in src/book or src/engine — expected "
          "before the fast OrderBook + its tests land)")
    print("src/book+src/engine line coverage: N/A")
else:
    print("  " + "-" * 66)
    print(f"src/book+src/engine line coverage: {100.0 * covered / total:.1f}%")
PY

echo
echo "==> done. The >=90% bar is checked against the number above."
