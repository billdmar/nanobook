# nanobook — design rationale

The "why" document: the reasoning a candidate defends on a whiteboard. It records
what was decided and the trade-off behind each decision. Contract headers were
frozen up front; where a design element does not exist yet, this file marks a
`TODO` rather than guessing. Broader engineering
decisions (CI, data day, fan-out mechanism) live separately in
[`docs/DECISIONS.md`](DECISIONS.md).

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
- **MWCB / LULD** (Market-Wide Circuit Breaker, Limit-Up/Limit-Down, `V`/`W`/`h`)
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

> TODO: parser internals — the `mmap` reader, the per-type dispatch
> switch, and truncated/corrupt-message handling — live in `src/itch/parser.h`
> and `src/itch/mmap_reader.h`. Cross-reference their doc comments once merged.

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
- **Fast book (`src/book/*`).** The performance implementation:
  **flat price ladder** (contiguous array indexed by price offset for O(1)
  top-of-book and level lookup), **intrusive FIFO** queues per level (order nodes
  carry their own links — no per-order heap node), an **object pool** for order
  nodes (zero heap allocation on the hot path), and an **open-addressing hash**
  from `OrderId` → node (splitmix64-mixed, see
  [`src/common/hash.h`](../src/common/hash.h), because raw ITCH ids are dense and
  near-sequential and would cluster badly in `id & mask`).

> TODO: the fast book's data-structure layout gets its own 2–4 line
> rationale, and the measured fast-vs-reference comparison
> (throughput, add/cancel percentiles) lands in [`docs/PERF.md`](PERF.md). Do not
> quote fast-book numbers until then.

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

> TODO: the synthetic generator (`tools/gen_itch.py`) and the
> lockstep harness are wired at Gate 1; record the seed count and message volume
> actually run, plus any invariant violations found, once green.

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

> TODO: zero-allocation is *proven*, not asserted — a counting allocator
> wraps the hot path in a test that fails if any allocation occurs. Record the
> proof method and result here and in [`docs/PERF.md`](PERF.md) once the fast book
> and its benchmarks exist.
