cmake_minimum_required(VERSION 3.22)
project(nanobook LANGUAGES CXX)

# ---------------------------------------------------------------------------
# nanobook — C++20 NASDAQ ITCH 5.0 limit order book + matching engine.
# Single source of truth for the build. Source and test files are picked up
# automatically by the guarded blocks below on the next configure, so new
# files just need to land in their directory.
# ---------------------------------------------------------------------------

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CheckCXXCompilerFlag)
include(FetchContent)

# --- Options (driven by CMakePresets.json) ---------------------------------
option(NANOBOOK_ENABLE_LTO   "Enable link-time optimization (release)"        OFF)
option(NANOBOOK_NATIVE_ARCH  "Tune for the host CPU (-mcpu/-march native)"    OFF)
option(NANOBOOK_BUILD_FUZZER "Build the libFuzzer targets (needs LLVM clang)" OFF)
option(NANOBOOK_COVERAGE     "Instrument for llvm-cov coverage"               OFF)

# --- Strict warnings: applied ONLY to our targets, never to fetched deps ----
add_library(nanobook_warnings INTERFACE)
target_compile_options(nanobook_warnings INTERFACE
  -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wsign-conversion)

# --- Host-CPU tuning: probe the right flag for this arch/compiler -----------
add_library(nanobook_arch INTERFACE)
if(NANOBOOK_NATIVE_ARCH)
  check_cxx_compiler_flag("-mcpu=native" NB_HAS_MCPU_NATIVE)
  check_cxx_compiler_flag("-march=native" NB_HAS_MARCH_NATIVE)
  if(NB_HAS_MCPU_NATIVE)          # Apple Silicon / ARM
    target_compile_options(nanobook_arch INTERFACE -mcpu=native)
  elseif(NB_HAS_MARCH_NATIVE)     # x86 (CI runners)
    target_compile_options(nanobook_arch INTERFACE -march=native)
  endif()
endif()

# --- Coverage instrumentation (llvm-cov) ------------------------------------
if(NANOBOOK_COVERAGE)
  add_compile_options(-fprofile-instr-generate -fcoverage-mapping -O0 -g)
  add_link_options(-fprofile-instr-generate -fcoverage-mapping)
endif()

# --- Common convenience interface: include path + warnings + arch -----------
add_library(nanobook_common INTERFACE)
target_include_directories(nanobook_common INTERFACE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(nanobook_common INTERFACE nanobook_warnings nanobook_arch)
if(NANOBOOK_ENABLE_LTO)
  set_property(TARGET nanobook_common PROPERTY INTERFACE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()

# --- Third-party deps: FetchContent only (no Boost/Abseil/folly) ------------
enable_testing()
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
# google-benchmark builds ITSELF with -Werror by default; gcc-13's libstdc++
# <regex> trips a -Wmaybe-uninitialized false positive that fails CI. Our own
# -Werror lives on nanobook_warnings and is unaffected — only silence the dep.
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)

FetchContent_Declare(googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.15.2)
FetchContent_Declare(benchmark
  GIT_REPOSITORY https://github.com/google/benchmark.git
  GIT_TAG v1.9.0)
FetchContent_MakeAvailable(googletest benchmark)

include(GoogleTest)

# Absolute paths to the committed golden fixtures, injected via a generated
# header so tests locate them no matter what directory ctest runs from.
set(NANOBOOK_GOLDEN_ITCH   "${CMAKE_SOURCE_DIR}/data/golden/small_3sym_10k.itch")
set(NANOBOOK_GOLDEN_COUNTS "${CMAKE_SOURCE_DIR}/data/golden/small_3sym_10k.counts.json")
configure_file("${CMAKE_SOURCE_DIR}/tests/golden_paths.h.in"
               "${CMAKE_BINARY_DIR}/generated/golden_paths.h" @ONLY)

# Register a gtest executable if its source file exists yet, so a new test
# file is built simply by dropping it into tests/.
# The generated golden_paths.h is on the include path for every test target.
function(nanobook_add_test name)
  set(src "${CMAKE_SOURCE_DIR}/tests/${name}.cpp")
  if(EXISTS "${src}")
    add_executable(${name} "${src}")
    target_link_libraries(${name} PRIVATE nanobook_common GTest::gtest_main)
    target_include_directories(${name} PRIVATE "${CMAKE_BINARY_DIR}/generated")
    gtest_discover_tests(${name})
  endif()
endfunction()

# --- Smoke test: guarantees a green build/CI from commit one ----------------
add_executable(smoke_test tests/smoke_test.cpp)
target_link_libraries(smoke_test PRIVATE nanobook_common GTest::gtest_main)
gtest_discover_tests(smoke_test)

# --- Test targets (built once their source lands) ---------------------------
nanobook_add_test(test_common)
nanobook_add_test(test_parser)
nanobook_add_test(test_engine)
nanobook_add_test(test_differential)
nanobook_add_test(test_determinism)
nanobook_add_test(test_zero_alloc)
nanobook_add_test(test_level_bitmap)
nanobook_add_test(test_perf_guard)
# The fast OrderBook (src/book) now exists, so switch on the real zero-alloc
# assertion in test_zero_alloc (gated behind this macro).
if(TARGET test_zero_alloc)
  target_compile_definitions(test_zero_alloc PRIVATE NANOBOOK_HAVE_FAST_BOOK)
  # This TU replaces global operator new/delete (routing through malloc/free) to
  # count allocations. gcc's -Wmismatched-new-delete (at -O3) false-positives on
  # that legitimate whole-program allocator swap; disable it for this target on
  # gcc only. Our own new/delete are correctly paired.
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(test_zero_alloc PRIVATE -Wno-mismatched-new-delete)
  endif()
endif()

# Threads: the replay tool's optional --threaded pipeline and its test use
# std::thread over the lock-free SPSC ring.
find_package(Threads REQUIRED)

# test_pipeline needs the repo root on its include path (it includes
# apps/replay/pipeline.h) plus the golden-paths header and Threads.
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/test_pipeline.cpp")
  add_executable(test_pipeline tests/test_pipeline.cpp)
  target_link_libraries(test_pipeline PRIVATE nanobook_common GTest::gtest_main Threads::Threads)
  target_include_directories(test_pipeline PRIVATE "${CMAKE_SOURCE_DIR}"
                             "${CMAKE_BINARY_DIR}/generated")
  gtest_discover_tests(test_pipeline)
endif()

# --- Apps (built once their entry point lands) ------------------------------
if(EXISTS "${CMAKE_SOURCE_DIR}/apps/replay/main.cpp")
  add_executable(nanobook-replay apps/replay/main.cpp)
  target_link_libraries(nanobook-replay PRIVATE nanobook_common Threads::Threads)
  target_include_directories(nanobook-replay PRIVATE "${CMAKE_SOURCE_DIR}")
endif()

# nanobook-match: drive synthetic order flow through the matching engine.
if(EXISTS "${CMAKE_SOURCE_DIR}/apps/match/main.cpp")
  add_executable(nanobook-match apps/match/main.cpp)
  target_link_libraries(nanobook-match PRIVATE nanobook_common)
endif()

# nanobook-perf: hardware-counter view of the book hot loop (Linux PMU; degrades
# gracefully elsewhere). Backs the cache-friendliness claims with data.
if(EXISTS "${CMAKE_SOURCE_DIR}/apps/perf/main.cpp")
  add_executable(nanobook-perf apps/perf/main.cpp)
  target_link_libraries(nanobook-perf PRIVATE nanobook_common)
endif()

foreach(bench bench_parser bench_book)
  if(EXISTS "${CMAKE_SOURCE_DIR}/apps/bench/${bench}.cpp")
    add_executable(${bench} apps/bench/${bench}.cpp)
    target_link_libraries(${bench} PRIVATE nanobook_common benchmark::benchmark)
  endif()
endforeach()

# --- Fuzz targets (fuzz preset only; needs LLVM clang + libFuzzer) ----------
if(NANOBOOK_BUILD_FUZZER AND EXISTS "${CMAKE_SOURCE_DIR}/fuzz/fuzz_parser.cpp")
  add_executable(fuzz_parser fuzz/fuzz_parser.cpp)
  target_link_libraries(fuzz_parser PRIVATE nanobook_common)
  target_compile_options(fuzz_parser PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_options(fuzz_parser PRIVATE -fsanitize=fuzzer,address,undefined)
endif()
