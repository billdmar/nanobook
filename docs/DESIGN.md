# nanobook — design rationale

The "why" document. It records what was decided and the trade-off behind each
decision. Contract headers were frozen up front and the design is complete through
real-data replay, so this file describes the shipping design as built — every
data-structure claim points at the file that implements it. Broader engineering
decisions (CI, choice of data day, the measured verdicts) and their rationale live
separately in [`docs/DESIGN_NOTES.md`](DESIGN_NOTES.md).

Measured numbers are never inlined here — they live in [`docs/PERF.md`](PERF.md),
reproducible by one documented command each.

---

## 1. Overview & scope

nanobook builds a limit order book from a NASDAQ TotalView-ITCH 5.0 feed and
matches against it with price-time priority. The design goal is production-HFT
discipline on the hot path (no heap, no exceptions, no virtual dispatch, no
`std::map`/`std::list`) with a verification stack strong enough to trust the
numbers.

### In scope — the order-lifecycle message set

The parser and books handle exactly the messages needed to reconstruct and mutate
a continuous book:

| Type | Message | Role in book-building |
|------|---------|-----------------------|
| `S` | System Event | Session lifecycle (start/end of messages, market hours). |
| `R` | Stock Directory | Symbol reference data; maps `stock_locate` → `Symbol`. |
| `A` | Add Order | New resting order joins the book. |
| `F` | Add Order w/ MPID | Same as `A`; the attribution/MPID field is ignored for book state. |
| `E` | Order Executed | Resting order trades shares at its display price. |
| `C` | Order Executed w/ Price | Like `E` but at a stated (e.g. price-improved) price; `printable` flag. |
| `X` | Order Cancel | Partial cancel — remove N shares from a resting order. |
| `D` | Order Delete | Remove a resting order entirely. |
| `U` | Order Replace | Atomic delete-old + add-new; the new order **loses time priority**. |
| `P` | Trade (non-cross) | Hidden/odd-lot print; tape/volume only, no book state change. |
| `Q` | Cross Trade | Opening/closing/halt cross; crossed volume only, no continuous-book change. |

### Out of scope — and why

The following ITCH 5.0 message families are decoded-and-skipped by length and
never reach the book:

- **NOII** (Net Order Imbalance Indicator, `I`)
- **MWCB** (Market-Wide Circuit Breaker breach/decline, `V`/`W`) and **Operational
  Halt** (`h`)
- **LULD Auction Collar** (`J`) and **IPO Quoting Period** (`K`)
- **Reg SHO** short-sale restriction (`Y`)
- **Stock Trading Action** (`H`)
- **Market Participant Position** (`L`)
- **Broken Trade / Order Execution** (`B`)
- **RPII** (Retail Price Improvement Indicator, `N`)

Rationale: none of these mutate the continuous limit-order book. They are
regulatory/auction/imbalance/market-data annotations layered *on top of* the book.
Reconstructing and matching a book needs only the add/modify/execute/delete
lifecycle plus the reference data (`R`) that names symbols and the session frame
(`S`). Skipping the rest keeps the hot path small and the correctness surface
tractable — every in-scope message has a defined book mutation and is covered by
differential testing; anything without a book effect is out of scope by design.
The parser still steps over out-of-scope messages correctly using the wire length
prefix (see §3), so the feed stays framed.

---

## 2. Type vocabulary

Frozen in [`src/common/types.h`](../src/common/types.h). One shared header is what
lets the parser, both books, and the engine be built independently and still
interlock. Key decisions and their rationale:

- **`Price = std::int64_t`, integer 1/10,000-dollar units (4 implied decimals,
  ITCH §1.2).** The wire carries an unsigned 32-bit price; we widen to a **signed
  64-bit** integer so spread/mid arithmetic (`bid - ask`, `(bid + ask) / 2`) can
  never overflow or wrap negative unexpectedly. Integer units mean price
  comparison and equality are exact — no floating-point rounding on the hot path.
- **`Quantity = std::uint32_t`.** ITCH order/execution share fields are 32-bit
  unsigned; matched to the wire width. (`Q` cross-trade share fields are 64-bit
  and kept as `std::uint64_t` in that one struct.)
- **`OrderId = std::uint64_t`.** The ITCH order reference number (§4.2).
- **`Timestamp = std::uint64_t`.** ITCH ships 6 bytes = nanoseconds since midnight
  (§4.1); we decode into a full 64-bit integer.
- **Sentinels.** `kInvalidPrice = -1` (negative so it can never collide with a
  real non-negative ITCH price — used for the empty side of a book);
  `kInvalidOrderId = 0`.
- **`enum class Side : char { Buy = 'B', Sell = 'S' }`.** The underlying values are
  the literal ITCH "Buy/Sell Indicator" ASCII codes (§4.2), so decode is a direct
  `static_cast<Side>(byte)` — no lookup table, no branch.
- **`Symbol` = raw `std::array<char, 8>`.** Stored verbatim, space-padded exactly
  as it arrives on the wire (§4.3.1). Equality and hashing are therefore trivial
  byte comparisons on the hot path; `trimmed()` produces a logical name only on
  the cold path (printing). A `std::hash<Symbol>` specialization (FNV-1a over the
  8 bytes) lets it key an `unordered_map` for cold-path symbol → book lookups.
- **`Trade`.** What the matching engine emits: execution price/qty, both order
  ids, the aggressor's side, and the timestamp.

---

## 3. Parser design

The parser translates the packed, big-endian ITCH wire into the clean host-endian
event structs in [`src/itch/itch_events.h`](../src/itch/itch_events.h), then hands
each to a **templated handler**. Three seams matter:

- **Wire framing.** Each message on the wire is preceded by a **2-byte big-endian
  length prefix** that counts the message *including* its 1-byte type code. The
  reader uses that prefix both to advance and to bound each decode — which is how
  out-of-scope messages (§1) are skipped safely without decoding their payload.
- **Big-endian, alignment-safe decode.** Multi-byte fields are assembled
  byte-by-byte (`read_be16/32/48/64` in
  [`src/itch/messages.h`](../src/itch/messages.h)) rather than by
  `reinterpret_cast` over a packed struct. This is endianness-correct on both x86
  CI and Apple Silicon and avoids UB from misaligned/aliased loads. Every
  `decode_*` is `noexcept` and allocation-free.
- **Zero-copy `mmap` iteration.** The feed is memory-mapped and iterated in place;
  the book never sees a raw byte and no message buffer is copied.
- **Templated handler, no virtuals.** The parser is a template over a `HANDLER`
  type (concept `HandlesEvent` in
  [`src/book/book_api.h`](../src/book/book_api.h)); it calls `handler.on_event(ev)`
  for each decoded struct. Because dispatch is compile-time, the entire
  parse → translate → book-mutation path can inline. This is the seam that
  decouples the wire format (`messages.h`) from book logic — either can
  change without recompiling the other's contract.

### Parser internals

The three seams above are realized across three headers:

- **Framing & zero-copy iteration ([`src/itch/mmap_reader.h`](../src/itch/mmap_reader.h)).**
  `mmap_file` maps the feed read-only (`mmap`, `MAP_PRIVATE`) and exposes it as a
  non-owning `byte_span`; `message_iterator::next()` is a single forward sweep that,
  for each frame, reads the 2-byte BE length `L`, checks `L` bytes remain before
  `end_`, then yields a `framed_message{type, body, body_len = L-1}` and advances by
  `2 + L`. *Why a hand-rolled iterator, not a struct overlay:* every bound is checked
  against the span end *before* any read, so a truncated tail (a partial length prefix,
  a declared length past `end_`, or a zero-length frame) stops iteration cleanly instead
  of overreading — this is exactly the property the fuzzer hammers, so it lives at the
  framing layer. The book never sees a raw byte and no message buffer is copied.
- **Byte-wise big-endian decode ([`src/itch/messages.h`](../src/itch/messages.h)).**
  `read_be16/32/48/64` assemble each multi-byte field most-significant-byte-first from
  individual `p[i]` reads; `decode_*` fills the frozen event struct with pure pointer
  arithmetic. *Why not `reinterpret_cast` a packed struct:* byte-wise assembly is
  endianness-correct on both x86 CI and Apple Silicon and carries no UB from
  misaligned/aliased loads or `__attribute__((packed))` — the cost is nil because the
  reads fold away under `-O3`. Every `decode_*` is `noexcept` and allocation-free. The
  `buy_sell` byte casts straight to `Side` (its enum values *are* the ITCH ASCII codes),
  and each `kBodyLen_*` constant is the wire length minus the 1-byte type.
- **Templated-handler dispatch ([`src/itch/parser.h`](../src/itch/parser.h)).**
  `parse_message` switches on the 1-byte type to the right `decode_*`, guarding each
  case with `if (len >= kBodyLen_<type>)` — a per-type length check so a short/corrupt
  body is skipped rather than decoded. The decoded struct goes to `dispatch(h, ev)`,
  which is `if constexpr (HandlesEvent<Handler, Event>) h.on_event(ev);` — so a handler
  need only implement the `on_event` overloads it cares about (a book handler silently
  ignores `SystemEvent`/`Trade`/`CrossTrade` at *zero* runtime cost and with no stub
  methods). *Why compile-time dispatch:* the whole parse → decode → book-mutation path
  inlines with no vtable. Any type not in the in-scope switch (`default:`) is skipped —
  the framing length prefix already stepped the cursor over it, so out-of-scope messages
  cost one branch and never reach a decoder.

---

## 4. Reference book vs fast book

Both books satisfy the compile-time `Book` concept in
[`src/book/book_api.h`](../src/book/book_api.h), so the parser handler and matching
engine bind to either with zero virtual calls. The fixed semantics (add at back of
level = time priority; `cancel` removes N shares and drops an emptied order;
`execute` names a specific order id; `replace` = delete-old + add-new losing time
priority; `best_bid`/`best_ask` O(1)) are frozen in that header precisely so the
two implementations must agree — differential testing depends on it (§5).

- **Reference book (`tests/ref_book.h`).** Built on `std::map` keyed by
  price. Obviously correct by inspection; it is the oracle, not the product. It is
  allowed to be slow and to allocate — it never runs on a measured hot path.
- **Fast book (`src/book/*`).** The performance implementation
  ([`src/book/order_book.h`](../src/book/order_book.h)). Its four structures, each
  with the trade-off it buys:

  - **Hybrid price ladder — a bounded dense array + a `std::map` spillover, per
    side.** Each side is a contiguous `std::vector<Level>` indexed by tick offset
    (`price - base_`) covering the liquid band near the touch, *plus* a
    `std::map<Price, Level>` that holds the rare levels falling outside that band.
    Top-of-book on the dense band is a **two-level occupancy bitmap**
    (`src/book/level_bitmap.h`): a bit per level marks non-empty, a summary bit
    per 64-bit word, so best-bid is `highest-set-bit` and best-ask is
    `lowest-set-bit` — a bounded handful of clz/ctz ops, **genuinely O(1)**
    regardless of sparsity, instead of a `std::map`'s O(log P) tree walk with a
    cache miss per node. (An earlier mutable walk-cursor was replaced after a
    review found it re-scanned an empty gap on every query when a side emptied or
    a far transient level was added-then-cancelled — an O(band) hot-path cliff;
    the bitmap removes that class entirely.) The spill is consulted only when the
    dense side is empty (`best_bid`/`best_ask`) or for a far price (`level_qty`,
    `book_hash`). *Why hybrid, not a
    pure dense ladder:* a dense array cannot span real equity price ranges — on the
    real day one symbol showed an intra-symbol span of ~2.0 billion ticks
    ($199,999.99, a stub/sentinel quote), and a dense array over that range is
    ~32 GB **per side** (~64 GB for **one** symbol at 16 B/level × 2 sides), which
    OOMed a pure ladder at a 74 GB physical footprint (a few such wide-span symbols
    are enough; see §8). Real order flow instead clusters within cents of each
    symbol's touch, so a
    band capped at `kMaxLadderTicks = 2^16` ticks (a ~$6.55 window at 1/10,000-dollar
    resolution) covers the hot region while a small map absorbs the ~4% of far
    levels — dense-near-touch + sparse-far, as real matching engines do. The band is
    seeded once, centered on the first price seen, and **grows/rebases only on the
    cold path** (doubling toward the cap when a near-band price arrives); steady-state
    in-band ops never reallocate. Two separate ladders (like RefBook's two maps) let
    the same price rest on both sides, and `book_hash` hashes each (side, price) level
    independently — byte-identical to RefBook.
  - **Intrusive doubly-linked FIFO per level ([`src/book/order_pool.h`](../src/book/order_pool.h)).**
    `OrderNode.prev/next` are pool indices threaded through the level, so cancel is
    an O(1) unlink with no scan and no list-node allocation. *Why 32-bit `NodeIndex`
    links, not 64-bit pointers:* they halve the footprint of every link so more of
    the book's link structure fits in cache, and stable indices survive the backing
    vector's growth (pointers would dangle).
  - **Object pool ([`src/book/order_pool.h`](../src/book/order_pool.h)).** All nodes
    live in one contiguous slab with an intrusive free list; add/cancel/execute/
    replace never touch the heap. *Why it grows (doubling) on the cold path rather
    than a fixed slab:* a real day has thousands of mostly-idle symbols, so each
    per-symbol pool starts tiny (64 nodes) and only active symbols grow — a fixed
    64K-node pool × 8,906 symbols OOMed at ~20 GB (see §8). Growth is append-only, so
    live `NodeIndex` links stay valid across it.
  - **Open-addressing id index ([`src/book/order_index.h`](../src/book/order_index.h)).**
    A flat, power-of-two, linear-probe table mapping `OrderId → NodeIndex` for
    cancel/execute/replace, living in one array. *Why open addressing over
    `std::unordered_map`:* zero per-entry allocation and contiguous (cache-friendly)
    probe walks instead of node-per-entry pointer chasing. The key is splitmix64-mixed
    first ([`src/common/hash.h`](../src/common/hash.h)) because raw ITCH order
    reference numbers are dense and near-sequential and would cluster catastrophically
    under a bare `id & mask`; deletion is **backward-shift** (no tombstones) so the
    table never fills with dead markers over a session of cancels. It doubles+rehashes
    on the cold path when the load factor would exceed ~0.5.

The measured fast-vs-reference comparison (v1 → v2 → v3 throughput and add/cancel
percentiles) lives in [`docs/PERF.md`](PERF.md); the design *verdict* it drove —
why v3 ships despite v2's lower median — is in §7 below.

---

## 5. `book_hash` & differential-testing philosophy

The oracle for cross-implementation and determinism checks is
`book_hash()` — an **order-independent hash of every `(side, price, qty)` level
total**. Two books in the same *logical* state must produce the same hash, even
though their internal representations (a `std::map` vs a flat ladder + pools) share
no memory layout. Because it hashes level *totals* (not internal node order), it is
insensitive to representation and to the order in which equal states were reached.

The differential harness drives both books with the **same ≥ 1M synthetic messages
across many seeds** and asserts identical observable behavior. Property invariants
checked continuously:

- **Never-crossed book** — `best_bid < best_ask` whenever both sides are non-empty.
- **Quantity conservation** — shares added equal shares later canceled/executed/
  removed; no shares appear or vanish.
- **Hash stability / determinism** — the same input stream always yields the same
  final `book_hash()`, and both implementations agree at every step.

### The synthetic generator ([`tools/gen_itch.py`](../tools/gen_itch.py))

A seeded, lifecycle-valid ITCH 5.0 generator produces the committed golden fixture
plus a computed `counts.json`, written **independently** of the C++ parser so the two
implement the public wire spec from scratch (the point of differential testing). It
runs a faithful in-memory book simulation while it emits, and only issues a
non-add action (`E`/`C`/`X`/`D`/`U`) against a currently-live order — so the stream
is always replay-valid. Every field in `counts.json` (per-type counts, distinct
symbols, live orders, final book state) is *computed from the actual stream*, never
hardcoded; a `--verify` pass re-reads the emitted binary by its length framing and
asserts the frame count and per-type tally match. `book_hash` byte layout matches the
C++ books exactly: FNV-1a-64 over the 17 bytes `[side(1, 'B'/'S') | price(int64 LE) |
qty(u64 LE)]` per non-empty level, XORed across levels (order-independent). Symbol
bytes are deliberately **not** hashed — the C++ book API is single-symbol, and because
XOR is associative the whole-feed hash equals the XOR of each symbol's symbol-free
hash, which is how the multi-symbol driver validates one number.

### The differential harness ([`tests/test_differential.cpp`](../tests/test_differential.cpp))

Three converging checks:

- **Golden:** the C++ parser + per-symbol RefBooks reparse the committed feed and
  must reproduce the generator's per-type counts and final `book_hash` — three
  independent implementations (Python generator, C++ parser, C++ RefBook) agreeing on
  one 64-bit number. The golden fixture was regenerated on the canonical FNV constant to
  `book_hash = 2085432840951497505` (see [`docs/DESIGN_NOTES.md`](DESIGN_NOTES.md) for the
  constant-reconciliation story).
- **Property (≥ 1M msgs):** 50 seeds × 20,000 lifecycle-valid ops through RefBook,
  each op checked for never-crossed, quantity conservation, and hash determinism.
- **Lockstep (≥ 1M msgs):** 20 seeds × 50,000 ops driven identically into RefBook
  (oracle) and the fast `OrderBook`, comparing `best_bid`/`best_ask` and the touched
  level after *every* op and the full `book_hash` at the end. The add price range
  (9000–13000) is deliberately wide enough to force ladder growth. This lockstep is
  what caught the rebase copy-loop bug (§8).

All three are green.

---

## 6. Histogram & timing methodology

Timing primitives are frozen in [`src/common/histogram.h`](../src/common/histogram.h)
and [`src/common/clock.h`](../src/common/clock.h); full measurement methodology is
in [`docs/PERF.md`](PERF.md). The design choices:

- **Log-linear histogram.** Buckets are grouped by power-of-two magnitude ("bins"),
  each split into `kSubBuckets = 16` linear sub-buckets — the HdrHistogram idea,
  kept minimal and dependency-free. This gives roughly constant *relative* error
  across many orders of magnitude (tens of ns to seconds) at fixed memory, with an
  O(1) allocation-free `record()` safe to call on the hot path.
- **Percentiles, never means.** We report p50/p90/p99/p99.9/max because latency
  *tails* are what matter for HFT; a mean hides the tail. `mean()` exists only for
  cross-checking.
- **Clock choice.** On Apple Silicon there is no usable `rdtsc`, so `now_ns()` uses
  `clock_gettime_nsec_np(CLOCK_UPTIME_RAW)` — a raw, monotonic, non-suspending
  counter with very low read overhead. Linux falls back to `CLOCK_MONOTONIC_RAW`,
  everything else to `steady_clock`. Only *differences* are meaningful (it is not
  wall-clock). Benchmarks amortize per-call read overhead by timing batches.

---

## 7. Hot-path discipline

The hot path is the parser decode, the book mutations (`add`/`cancel`/`execute`/
`replace`), and top-of-book queries. On it, by design, there is **no
heap allocation, no exceptions, no virtual dispatch, and no `std::map`/`std::list`**.
The tools that make this possible:

- **Object pools + intrusive structures** for order nodes and price-level FIFOs, so
  no per-operation allocation occurs.
- **Compile-time dispatch** (the `Book` and `HandlesEvent` concepts) instead of
  inheritance, so the parse → apply path inlines with no vtable.
- **`noexcept`, allocation-free decoders** assembled from byte reads.

### Zero-allocation is *proven*, not asserted

[`tests/test_zero_alloc.cpp`](../tests/test_zero_alloc.cpp) replaces the global
`operator new`/`delete` with counting versions, warms up a seeded book, snapshots the
process-wide allocation count, then churns one order id through
add → replace → execute → cancel (reading top-of-book each iteration) for **200,000**
hot-path ops and asserts the count did not move. A companion self-test proves the
counter actually observes a `std::vector::reserve`, so a zero delta means zero heap
traffic, not a broken probe. Result: **0 allocations over 200k ops** for the shipping
`OrderBook`.

### The v1 → v2 → v3 study and its honest verdict

`BasicOrderBook` is templated on its id-index type *only*, so three stages differ by
exactly one component:

- **v1** = RefBook (`std::map` + `std::deque` + `std::unordered_map`) — the oracle.
- **v2** = hybrid ladder + intrusive FIFO + object pool, id index =
  `std::unordered_map` ([`order_index_std.h`](../src/book/order_index_std.h)).
- **v3 (ships)** = the same, id index = the custom open-addressing
  [`OrderIndex`](../src/book/order_index.h).

v1 → v2 is the big structural win (removing the allocator and the red-black-tree walk
from every op). v2 vs v3 is the interesting one, and **the honest verdict is that v2
wins the median** (add ~13 ns vs v3's ~17 ns; higher replay throughput) — once the
open-addressing index had to grow (rehash) and delete robustly (backward-shift
relocates a probe cluster per erase), it no longer beat `std::unordered_map` on median.
**We ship v3 anyway, and the zero-alloc test is the arbiter of that decision:** v2's
`std::unordered_map` allocates a node on every id insert on the hot path, so pointing
`OrderBook` at v2 makes `ZeroAlloc.HotPathDoesNotAllocate` *fail*. A per-op heap
allocation is precisely the unpredictable p99.9 tail / non-determinism an HFT book must
avoid — a lower median that can stall in the allocator is a bad trade. The objective is
not median throughput; it is a **bounded, allocation-free hot path**, and only v3
delivers it. The documented next optimization is a tombstone-with-periodic-rehash or
Robin-Hood probe to also win the median without giving up zero-alloc. Exact numbers and
the reproducing command are in [`docs/PERF.md`](PERF.md); the full reasoning trail is in
[`docs/DESIGN_NOTES.md`](DESIGN_NOTES.md).

---

## 8. Real-data lessons — two OOMs that shaped the book

The synthetic benchmark never exercised the shapes a real 7.7 GiB NASDAQ day did.
Running the first fast book over it OOMed *twice*, and both fixes are now core to the
design:

- **Dense ladder over the full price range → 74 GB.** A dense array indexed by raw
  tick offset assumes prices cluster; a real feed carries stub/sentinel quotes spanning
  the entire range. One symbol showed an intra-symbol span of ~2.0 billion ticks
  ($199,999.99) — a ~64 GB dense array for that one symbol (2.0e9 levels × 16 B ×
  2 sides), and only a few such wide-span symbols exhaust memory.
  **Fix → the hybrid ladder+spillover of §4:** cap the dense band at `kMaxLadderTicks`
  and route far-from-touch levels to a per-side `std::map`. The near-touch fast path
  stays O(1) dense; ~4% of real adds land in the spill. The synthetic PERF numbers are
  unaffected — they never touched the spill.
- **Fixed 64K-node pool × 8,906 symbols → ~20 GB.** Pre-sizing every per-symbol book
  for a busy symbol wastes memory on the thousands that are nearly idle. **Fix →
  grow-small-per-symbol:** each book starts at 64 pool nodes / 256 ladder ticks, and the
  pool and open-addressing index double/rehash on the cold path only as an active symbol
  demands. Peak RSS over the full day dropped to ~2.7 GB (see [`docs/PERF.md`](PERF.md)).

The lockstep differential (§5) also earned its keep here: the band-rebase copy loop
initially copied *all* old offsets (including empty ones outside the new `[lo,hi]`
band), producing an out-of-band destination index → ASan heap overflow. The fix — copy
only populated levels, which are within the new band by construction — is exactly the
class of bug a fast-vs-reference lockstep exists to catch.

## 9. Concurrency — from serial to lock-free sharded

The book itself is single-threaded (that is the right default: no synchronization on
the hot path). Concurrency is layered *around* it, in three steps that build on one
another, all producing a book state identical to the serial replay (asserted by
[`tests/test_pipeline.cpp`](../tests/test_pipeline.cpp) and covered by ThreadSanitizer):

- **The wait-free SPSC ring** ([`src/common/spsc_ring.h`](../src/common/spsc_ring.h)).
  A single-producer/single-consumer queue with the two indices on separate cache lines
  (no false sharing) and acquire/release ordering (the element write is visible before
  the index bump). One sentinel slot distinguishes empty from full without a second
  atomic. This is the hand-off primitive; nothing on its fast path locks or allocates.
- **The two-thread pipeline** ([`apps/replay/pipeline.h`](../apps/replay/pipeline.h),
  `--threaded`). The parser runs on a producer thread and pushes fixed-size POD event
  records through the ring to a consumer thread that applies them to the book. FIFO
  order is preserved, so the result matches the serial path exactly.
- **The symbol-sharded pipeline**
  ([`apps/replay/sharded_pipeline.h`](../apps/replay/sharded_pipeline.h), `--shards N`).
  The lock-free partitioning a real feed handler uses: the producer routes each event
  by `stock_locate` to one of N worker threads, each owning a **disjoint** set of
  symbols' books over its own ring. Because a symbol lives on exactly one shard,
  workers never share book state — no locks, no contention — and per-symbol order is
  preserved. The combined `book_hash` is the XOR of per-shard hashes, which equals the
  serial hash (verified across 1/2/4/8 shards). The shard count rounds down to a power
  of two so routing is a mask.

  **On throughput, honestly:** on *file* replay this does not beat the serial path —
  the single-threaded parser+router is the bottleneck and the per-symbol book work it
  feeds out is comparatively cheap, so adding consumer threads (plus the ring hand-off
  and spin cost) doesn't reduce wall-time. What it demonstrates is the *correct,
  race-free, shared-nothing architecture*; the regime where it pays is a live multicast
  front end, where packet receive — not book maintenance — dominates and each shard
  runs an independent receive+book path (see
  [`docs/PRODUCTION_NOTES.md`](PRODUCTION_NOTES.md)). Claiming a replay speedup here
  would be easy to disprove; the design value is the mechanism, stated plainly.

## 10. Matching engine — a separate, live component

[`src/engine/matching_engine.h`](../src/engine/matching_engine.h) is a continuous
price-time-priority matching engine, deliberately **distinct** from the ITCH replay
path: an ITCH feed carries explicit `E`/`C` executions, so replay never re-derives
matches. The engine implements matching from scratch — best-price-first, FIFO within a
level, partial fills, market vs limit (market remainders drop, limit remainders rest),
each fill emitted as a `Trade`. It keeps its own price→FIFO ladder as the matching
source of truth (the `Book` concept exposes only aggregate queries, not per-order
enumeration) and mirrors every fill/rest into an observable `Book` through the public
API. It is exercised two ways: unit tests
([`tests/test_engine.cpp`](../tests/test_engine.cpp)) and the `nanobook-match` app
([`apps/match`](../apps/match)), which streams seeded aggressive order flow through it
end to end and prints the resulting trades — so the engine is a runnable, demonstrable
component, not a decorative one.

## Component map

| Path | Role |
|------|------|
| `src/itch/**` | ITCH 5.0 wire decode: mmap framing, big-endian decoders, templated parser. |
| `src/book/**` | Fast hybrid order book: ladder + spill, intrusive FIFO, pool, open-addressing index, occupancy bitmap. |
| `src/engine/**` | Price-time matching engine (standalone; §10). |
| `src/common/**` | Shared vocabulary + primitives: types, clock, histogram, hash, SPSC ring. |
| `tests/ref_book.h` | The `std::map` reference book (correctness oracle). |
| `apps/replay` | `nanobook-replay`: session stats / analytics; `--threaded` / `--shards N` pipelines (§9). |
| `apps/match` | `nanobook-match`: drive synthetic flow through the matching engine (§10). |
| `apps/bench` | `bench_parser` / `bench_book`: throughput + latency-percentile microbenchmarks. |
| `apps/perf` | `nanobook-perf`: Linux hardware-counter (cache-miss / IPC) view of the hot loop. |
| `tools/gen_itch.py` | Seeded synthetic ITCH generator + golden fixture. |
