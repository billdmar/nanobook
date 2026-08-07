#!/usr/bin/env python3
# =============================================================================
# gen_itch.py — seeded, spec-conformant synthetic NASDAQ TotalView-ITCH 5.0
# generator for nanobook differential testing.
#
# Emits a BINARY .itch file whose framing is byte-identical to the real feed,
# plus a JSON snapshot of expected counts + the final resting book state that a
# C++ parser and both order books must agree on.
#
# ---------------------------------------------------------------------------
# ITCH 5.0 WIRE FORMAT (public spec — the C++ parser decodes these same layouts)
# ---------------------------------------------------------------------------
# Framing: every message is preceded by a 2-byte BIG-ENDIAN length prefix, then
# that many bytes: [u16 BE len][1-byte msg type][body]. `len` counts the type
# byte + body (i.e. everything after the 2-byte prefix).
#
# All multi-byte integers are BIG-ENDIAN on the wire.
#   - timestamp : 6 bytes BE, nanoseconds since midnight, monotonically
#                 non-decreasing across the whole stream.
#   - price     : u32 BE, in 1/10000-dollar units.
#   - symbol    : 8 bytes ASCII, left-justified, space-padded.
#   - buy_sell  : ASCII 'B' / 'S'.
#
# Every message body (after the 1-byte type) starts with:
#   stock_locate u16 BE, tracking_number u16 BE, timestamp 6B BE.
#
# Message layouts (byte counts are the wire body INCLUDING the 1-byte type,
# i.e. exactly the value of the length prefix):
#   'S' System Event               : locate(2) track(2) ts(6) event_code(1)                                        => 12
#   'R' Stock Directory            : ... stock(8) mkt_cat(1) fin_status(1) round_lot(4) round_lots_only(1)
#                                    issue_class(1) issue_subtype(2) authenticity(1) short_sale_thr(1)
#                                    ipo_flag(1) luld_ref(1) etp_flag(1) etp_leverage(4) inverse(1)                 => 39
#   'A' Add Order                  : ... order_ref(8) buy_sell(1) shares(4) stock(8) price(4)                       => 36
#   'F' Add Order w/ MPID          : 'A' body + attribution(4)                                                      => 40
#   'E' Order Executed             : ... order_ref(8) exec_shares(4) match(8)                                       => 31
#   'C' Order Executed With Price  : ... order_ref(8) exec_shares(4) match(8) printable(1) exec_price(4)            => 36
#   'X' Order Cancel               : ... order_ref(8) canceled_shares(4)                                            => 23
#   'D' Order Delete               : ... order_ref(8)                                                               => 19
#   'U' Order Replace              : ... orig_order_ref(8) new_order_ref(8) shares(4) price(4)                      => 35
#
# ---------------------------------------------------------------------------
# BOOK_HASH ALGORITHM (the matching C++ book_hash() MUST agree byte-for-byte).
# Defined over the multiset of non-empty price levels:
#
#   For each non-empty level (side, price, level_total_qty):
#     buf = side  (1 byte: 'B' or 'S')
#         || price (int64 little-endian, 8 bytes)
#         || qty   (uint64 little-endian, 8 bytes)          -> 17 bytes total
#     level_hash = FNV-1a-64 over those 17 bytes
#                  (offset basis 14695981039346656037, prime 1099511628211;
#                   canonical FNV-1a: h ^= byte; h *= prime; for each byte)
#   book_hash = XOR of all level_hash values (XOR => order-independent).
#
#   NOTE: symbol bytes are intentionally NOT hashed. The C++ RefBook is
#   single-symbol (book_api.h has no symbol in its mutation API), so it hashes
#   only (side, price, qty). XOR is associative, so the whole-file hash equals
#   the XOR of each symbol's single-symbol book_hash — how the multi-symbol
#   differential driver validates against one number.
#
#   `price` is the ITCH u32 price value promoted to int64 (the C++ book keeps
#   prices as int64). `qty` = sum of live shares of all orders resting at that
#   (symbol, side, price). Empty levels contribute nothing.
#
# The generator runs a faithful book simulation while emitting, so counts.json
# is COMPUTED from the actual stream — never hardcoded.
# =============================================================================

import argparse
import json
import struct
import random
import sys
import hashlib

# ---- FNV-1a 64-bit canonical constants (must match src/common/hash.h) -------
FNV_OFFSET_BASIS = 14695981039346656037  # canonical FNV-1a-64 (0xcbf29ce484222325)
FNV_PRIME = 1099511628211
U64_MASK = (1 << 64) - 1

BOOK_HASH_ALGO = (
    "For each non-empty level, level_hash = FNV-1a-64 (offset_basis="
    "14695981039346656037, prime=1099511628211) over the 17 bytes "
    "side(1, 'B'/'S') || price(int64 LE) || qty(uint64 LE) (NO symbol bytes). "
    "book_hash = XOR of all level_hash values."
)


def fnv1a_64(data: bytes) -> int:
    """Canonical 64-bit FNV-1a over a byte string."""
    h = FNV_OFFSET_BASIS
    for b in data:
        h ^= b
        h = (h * FNV_PRIME) & U64_MASK
    return h


def level_hash(symbol: str, side: str, price: int, qty: int) -> int:
    """FNV-1a over side(1) || price(int64 LE) || qty(u64 LE) — 17 bytes, NO symbol.

    Symbol is deliberately excluded: the C++ RefBook is single-symbol (its
    book_api.h mutation surface carries no symbol), so its book_hash() hashes
    only (side, price, qty) per level. XOR is associative, so XORing each
    symbol's symbol-free book hash reproduces this whole-file hash — that is how
    the multi-symbol differential driver checks against one number. `symbol` is
    accepted for call-site clarity but not hashed.
    """
    del symbol  # intentionally not part of the hash (see docstring)
    buf = side.encode("ascii")                     # 1 byte
    buf += struct.pack("<q", price)                # int64 LE
    buf += struct.pack("<Q", qty)                  # uint64 LE
    return fnv1a_64(buf)


# --------------------------------------------------------------------------- #
# Wire helpers
# --------------------------------------------------------------------------- #
def sym_bytes(sym: str) -> bytes:
    """8-byte ASCII, left-justified, space-padded (truncated if longer)."""
    return sym.encode("ascii")[:8].ljust(8, b" ")


def ts6(ns: int) -> bytes:
    """6-byte big-endian nanosecond timestamp."""
    return ns.to_bytes(6, "big")


class Writer:
    """Length-prefixed ITCH message writer with per-type counting."""

    def __init__(self, fh):
        self.fh = fh
        self.total = 0
        self.by_type = {}

    def emit(self, msg_type: bytes, body: bytes):
        """Write [u16 BE len][type][body]; len = 1 (type) + len(body)."""
        payload = msg_type + body
        self.fh.write(struct.pack(">H", len(payload)))
        self.fh.write(payload)
        self.total += 1
        t = msg_type.decode("ascii")
        self.by_type[t] = self.by_type.get(t, 0) + 1


# --------------------------------------------------------------------------- #
# Book simulation — the authoritative resting-state model.
# Live orders keyed by order_ref -> dict(symbol, side, price, shares).
# Level totals derived on demand from live orders.
# --------------------------------------------------------------------------- #
class Simulator:
    def __init__(self):
        self.live = {}            # order_ref -> {symbol, side, price, shares}
        self.added_ids = set()    # every order_ref ever added (distinct)

    def add(self, ref, symbol, side, price, shares):
        assert ref not in self.live, f"add of live ref {ref}"
        assert ref not in self.added_ids, f"reuse of order_ref {ref}"
        self.live[ref] = {"symbol": symbol, "side": side,
                          "price": price, "shares": shares}
        self.added_ids.add(ref)

    def execute(self, ref, exec_shares):
        o = self.live[ref]                       # KeyError if not live -> caught by caller guard
        assert exec_shares <= o["shares"]
        o["shares"] -= exec_shares
        if o["shares"] == 0:
            del self.live[ref]

    def cancel(self, ref, canceled_shares):
        o = self.live[ref]
        assert canceled_shares <= o["shares"]
        o["shares"] -= canceled_shares
        if o["shares"] == 0:
            del self.live[ref]

    def delete(self, ref):
        assert ref in self.live
        del self.live[ref]

    def replace(self, orig_ref, new_ref, shares, price):
        o = self.live[orig_ref]
        assert new_ref not in self.live and new_ref not in self.added_ids
        symbol, side = o["symbol"], o["side"]
        del self.live[orig_ref]
        self.live[new_ref] = {"symbol": symbol, "side": side,
                              "price": price, "shares": shares}
        self.added_ids.add(new_ref)

    def levels(self):
        """Aggregate live orders into (symbol, side, price) -> total_qty."""
        agg = {}
        for o in self.live.values():
            key = (o["symbol"], o["side"], o["price"])
            agg[key] = agg.get(key, 0) + o["shares"]
        return agg


# --------------------------------------------------------------------------- #
# Generation
# --------------------------------------------------------------------------- #
def gen_symbols(n):
    """Deterministic symbol names: AAA, AAB, ... (avoids RNG dependence)."""
    names = []
    for i in range(n):
        a = i // (26 * 26) % 26
        b = i // 26 % 26
        c = i % 26
        names.append(chr(65 + a) + chr(65 + b) + chr(65 + c))
    return names


def generate(symbols_n, messages_n, seed, out_path, counts_path):
    rng = random.Random(seed)
    symbols = gen_symbols(symbols_n)
    # stock_locate is 1-based per symbol, assigned at 'R' time.
    locate_of = {sym: i + 1 for i, sym in enumerate(symbols)}

    sim = Simulator()
    ts = 34_200_000_000_000        # 09:30:00 in ns since midnight; strictly non-decreasing
    order_ref_seq = 1              # monotonically increasing fresh order refs
    match_seq = 1                  # monotonically increasing match numbers

    with open(out_path, "wb") as fh:
        w = Writer(fh)

        def bump_ts():
            nonlocal ts
            ts += rng.randint(1, 1000)   # non-decreasing (strictly increasing here)
            return ts

        def head(locate):
            # locate(2) tracking(2) ts(6); tracking_number fixed 0.
            return struct.pack(">HH", locate, 0) + ts6(bump_ts())

        # --- 'S' System Event: start of messages ('O') ---
        w.emit(b"S", struct.pack(">HH", 0, 0) + ts6(bump_ts()) + b"O")
        # 'S' start of system hours ('S')
        w.emit(b"S", struct.pack(">HH", 0, 0) + ts6(bump_ts()) + b"S")
        # 'S' start of market hours ('Q')
        w.emit(b"S", struct.pack(">HH", 0, 0) + ts6(bump_ts()) + b"Q")

        # --- 'R' Stock Directory for every symbol ---
        for sym in symbols:
            loc = locate_of[sym]
            body = head(loc)
            body += sym_bytes(sym)
            body += b"Q"                    # market_category (Nasdaq Global Select)
            body += b"N"                    # financial_status (Normal)
            body += struct.pack(">I", 100)  # round_lot_size
            body += b"N"                    # round_lots_only
            body += b"C"                    # issue_classification (Common Stock)
            body += b"  "                   # issue_subtype (2)
            body += b"P"                    # authenticity (Production)
            body += b"N"                    # short_sale_threshold
            body += b"N"                    # ipo_flag
            body += b" "                    # luld_ref_price_tier
            body += b"N"                    # etp_flag
            body += struct.pack(">I", 0)    # etp_leverage
            body += b"N"                    # inverse
            w.emit(b"R", body)

        # --- action mix ---
        # Weighted choice among lifecycle actions. 'add' also covers 'F'.
        # We only issue non-add actions when a live order exists.
        add_w, exec_w, cancel_w, delete_w, replace_w = 50, 15, 12, 13, 10

        def pick_live_ref():
            # Deterministic: sort live keys then index by rng.
            keys = sorted(sim.live.keys())
            return keys[rng.randrange(len(keys))]

        while w.total < messages_n:
            has_live = bool(sim.live)
            if not has_live:
                action = "add"
            else:
                action = rng.choices(
                    ["add", "execute", "cancel", "delete", "replace"],
                    weights=[add_w, exec_w, cancel_w, delete_w, replace_w],
                )[0]

            if action == "add":
                sym = symbols[rng.randrange(symbols_n)]
                loc = locate_of[sym]
                side = "B" if rng.random() < 0.5 else "S"
                shares = rng.randint(1, 20) * 100        # 100..2000
                # price in 1/10000-dollar units: $10.00 .. $500.00
                price = rng.randint(100_000, 5_000_000)
                ref = order_ref_seq
                order_ref_seq += 1
                sim.add(ref, sym, side, price, shares)

                body = head(loc)
                body += struct.pack(">Q", ref)
                body += side.encode("ascii")
                body += struct.pack(">I", shares)
                body += sym_bytes(sym)
                body += struct.pack(">I", price)
                # ~15% of adds carry an MPID attribution -> 'F'.
                if rng.random() < 0.15:
                    body += b"MPID"                      # attribution(4)
                    w.emit(b"F", body)
                else:
                    w.emit(b"A", body)

            elif action == "execute":
                ref = pick_live_ref()
                loc = locate_of[sim.live[ref]["symbol"]]
                avail = sim.live[ref]["shares"]
                exec_shares = rng.randint(1, avail)
                match = match_seq
                match_seq += 1
                # ~30% of executes carry a price -> 'C'.
                priced = rng.random() < 0.30
                exec_price = sim.live[ref]["price"] if priced else None
                sim.execute(ref, exec_shares)

                body = head(loc)
                body += struct.pack(">Q", ref)
                body += struct.pack(">I", exec_shares)
                body += struct.pack(">Q", match)
                if priced:
                    body += b"Y"                         # printable
                    body += struct.pack(">I", exec_price)
                    w.emit(b"C", body)
                else:
                    w.emit(b"E", body)

            elif action == "cancel":
                ref = pick_live_ref()
                loc = locate_of[sim.live[ref]["symbol"]]
                avail = sim.live[ref]["shares"]
                canceled = rng.randint(1, avail)
                sim.cancel(ref, canceled)

                body = head(loc)
                body += struct.pack(">Q", ref)
                body += struct.pack(">I", canceled)
                w.emit(b"X", body)

            elif action == "delete":
                ref = pick_live_ref()
                loc = locate_of[sim.live[ref]["symbol"]]
                sim.delete(ref)

                body = head(loc)
                body += struct.pack(">Q", ref)
                w.emit(b"D", body)

            elif action == "replace":
                orig = pick_live_ref()
                loc = locate_of[sim.live[orig]["symbol"]]
                new_ref = order_ref_seq
                order_ref_seq += 1
                new_shares = rng.randint(1, 20) * 100
                new_price = rng.randint(100_000, 5_000_000)
                sim.replace(orig, new_ref, new_shares, new_price)

                body = head(loc)
                body += struct.pack(">Q", orig)
                body += struct.pack(">Q", new_ref)
                body += struct.pack(">I", new_shares)
                body += struct.pack(">I", new_price)
                w.emit(b"U", body)

        # --- 'S' end of market hours ('M') + end of messages ('C') ---
        w.emit(b"S", struct.pack(">HH", 0, 0) + ts6(bump_ts()) + b"M")
        w.emit(b"S", struct.pack(">HH", 0, 0) + ts6(bump_ts()) + b"C")

    # --- Compute the final resting book state + book_hash from the sim ---
    levels = sim.levels()
    book = {}
    bh = 0
    for (sym, side, price), qty in levels.items():
        if qty <= 0:
            continue
        bh ^= level_hash(sym, side, price, qty)
        book.setdefault(sym, []).append({"side": side, "price": price, "qty": qty})
    # Sort levels deterministically for readable, stable JSON.
    for sym in book:
        book[sym].sort(key=lambda e: (e["side"], e["price"]))

    distinct_symbols = sorted({s for s in symbols if s in book} |
                              {o["symbol"] for o in sim.live.values()})

    counts = {
        "seed": seed,
        "messages_requested": messages_n,
        "total_messages": w.total,
        "by_type": dict(sorted(w.by_type.items())),
        # Number of symbols that still hold at least one resting order at end of
        # generation (symbols in the resting book, plus any with live orders).
        # This is what the C++ golden test's per-symbol book_hash sums over. NOT
        # symbols_n (the requested count) and NOT every symbol that ever received
        # an add — symbols whose orders were all deleted/executed away drop out.
        "distinct_symbols": len(distinct_symbols),
        "symbols_requested": symbols_n,
        "distinct_symbols_with_resting_orders": len(book),
        "distinct_order_ids_added": len(sim.added_ids),
        "live_orders_at_end": len(sim.live),
        "book_hash": str(bh),
        "book_hash_algo": BOOK_HASH_ALGO,
        "final_book": book,
    }

    with open(counts_path, "w") as cf:
        json.dump(counts, cf, indent=2, sort_keys=False)
        cf.write("\n")

    return counts


# --------------------------------------------------------------------------- #
# Self-check: re-read the emitted binary by length-prefix framing.
# --------------------------------------------------------------------------- #
def verify_framing(path, expected_total):
    """Walk the file by [u16 BE len] frames; return message count. Assert match."""
    with open(path, "rb") as fh:
        data = fh.read()
    off = 0
    n = 0
    counts = {}
    while off < len(data):
        if off + 2 > len(data):
            raise ValueError(f"truncated length prefix at offset {off}")
        length = struct.unpack_from(">H", data, off)[0]
        off += 2
        if off + length > len(data):
            raise ValueError(f"truncated message body at offset {off} (len={length})")
        mtype = chr(data[off])
        counts[mtype] = counts.get(mtype, 0) + 1
        off += length
        n += 1
    assert off == len(data), f"trailing bytes: consumed {off} of {len(data)}"
    assert n == expected_total, f"framing count {n} != emitted {expected_total}"
    return n, counts


def main(argv=None):
    p = argparse.ArgumentParser(description="Synthetic NASDAQ ITCH 5.0 generator.")
    p.add_argument("--symbols", type=int, default=3)
    p.add_argument("--messages", type=int, default=10000)
    p.add_argument("--seed", type=int, default=42)
    p.add_argument("--out", default="data/golden/small_3sym_10k.itch")
    p.add_argument("--counts", default="data/golden/small_3sym_10k.counts.json")
    p.add_argument("--verify", action="store_true",
                   help="After generation, re-read the binary by framing and assert count.")
    args = p.parse_args(argv)

    counts = generate(args.symbols, args.messages, args.seed, args.out, args.counts)

    print(f"Wrote {args.out} and {args.counts}")
    print(f"  total_messages         : {counts['total_messages']}")
    print(f"  by_type                : {counts['by_type']}")
    print(f"  distinct_symbols       : {counts['distinct_symbols']}")
    print(f"  distinct_order_ids_added: {counts['distinct_order_ids_added']}")
    print(f"  live_orders_at_end     : {counts['live_orders_at_end']}")
    print(f"  resting symbols        : {counts['distinct_symbols_with_resting_orders']}")
    print(f"  book_hash              : {counts['book_hash']}")

    if args.verify:
        n, framing_counts = verify_framing(args.out, counts["total_messages"])
        assert framing_counts == counts["by_type"], \
            f"framing by-type {framing_counts} != {counts['by_type']}"
        with open(args.out, "rb") as fh:
            digest = hashlib.sha256(fh.read()).hexdigest()
        print(f"  VERIFY: framing OK, {n} messages, per-type matches.")
        print(f"  VERIFY: sha256({args.out}) = {digest}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
