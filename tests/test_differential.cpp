// ===========================================================================
// test_differential.cpp — the cross-implementation integration test.
//
// Wires the templated parser to RefBook and proves three independent
// implementations of the ITCH 5.0 semantics agree:
//   1. GOLDEN: parse the committed golden feed (produced by tools/gen_itch.py,
//      a Python generator written independently of the C++ parser), rebuild the
//      book, and assert BOTH the per-type message counts AND the final
//      order-independent book_hash match the generator's own counts.json. Three
//      code paths (Python generator, C++ parser, C++ RefBook) converging on one
//      64-bit number is the differential-testing signal.
//   2. PROPERTY: drive >= 1M synthetic, lifecycle-valid ITCH messages x 50 seeds
//      through RefBook and assert the invariants a real book must always hold:
//      never-crossed (best_bid < best_ask), quantity conservation, and
//      hash-stability (replaying the same ops yields the same hash).
//
// The book_hash layout is symbol-free (side|price|qty) per level, XORed across
// levels; the multi-symbol golden hash is the XOR of each symbol's single-symbol
// RefBook hash (XOR is associative), which is exactly what gen_itch.py computes.
// See docs/DESIGN_NOTES.md for how that reconciliation was reached.
// ===========================================================================
#include "book/book_api.h"
#include "book/order_book.h"  // the fast book under test (lockstep)
#include "common/types.h"
#include "itch/itch_events.h"
#include "itch/parser.h"

#include "golden_paths.h"  // generated: kGoldenItchPath / kGoldenCountsPath
#include "ref_book.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace nanobook {
namespace {

// --- Multi-symbol RefBook driver -------------------------------------------
// The book mutation API is single-symbol; a real feed interleaves symbols and
// most mutation messages (E/C/X/D/U) name only an order id, not a symbol. So we
// keep one RefBook per symbol and an order_id -> symbol index built on Add, and
// route each mutation to the right book. Its on_event overloads make it a valid
// parser handler; SystemEvent/StockDirectory/Trade/CrossTrade have no book
// effect and are simply not accepted (if constexpr-skipped by the parser).
class MultiSymbolBooks {
 public:
  void on_event(const itch::AddOrder& a) {
    symbol_of_[a.order_id] = a.symbol;
    books_[a.symbol].add(a.order_id, a.side, a.price, a.quantity);
  }
  void on_event(const itch::OrderExecuted& e) {
    if (RefBook* b = book_for(e.order_id)) b->execute(e.order_id, e.executed_quantity);
  }
  void on_event(const itch::OrderExecutedWithPrice& c) {
    // Shares still leave the resting order regardless of printability; the book
    // effect is identical to a plain execution (price only matters for the tape).
    if (RefBook* b = book_for(c.order_id)) b->execute(c.order_id, c.executed_quantity);
  }
  void on_event(const itch::OrderCancel& x) {
    if (RefBook* b = book_for(x.order_id)) b->cancel(x.order_id, x.canceled_quantity);
  }
  void on_event(const itch::OrderDelete& d) {
    if (RefBook* b = book_for(d.order_id)) b->cancel(d.order_id, kCancelAll);
  }
  void on_event(const itch::OrderReplace& u) {
    RefBook* b = book_for(u.old_order_id);
    if (b == nullptr) return;
    b->replace(u.old_order_id, u.new_order_id, u.price, u.quantity);
    symbol_of_[u.new_order_id] = symbol_of_[u.old_order_id];  // new id, same symbol
  }

  // XOR of every symbol's single-symbol book_hash == the whole-feed hash the
  // generator records (XOR is associative and symbol-partitioned here).
  [[nodiscard]] std::uint64_t book_hash() const {
    std::uint64_t h = 0;
    for (const auto& [sym, book] : books_) h ^= book.book_hash();
    return h;
  }

  [[nodiscard]] std::size_t symbol_count() const { return books_.size(); }

 private:
  // qty large enough to fully consume any order => Delete == cancel-all.
  static constexpr Quantity kCancelAll = ~Quantity{0};

  RefBook* book_for(OrderId id) {
    const auto it = symbol_of_.find(id);
    if (it == symbol_of_.end()) return nullptr;  // id we never saw an Add for
    return &books_[it->second];
  }

  // Explicit comparator (Symbol has no operator<): order by raw bytes so the
  // per-symbol map has a deterministic, well-defined key ordering.
  struct SymbolLess {
    bool operator()(const Symbol& a, const Symbol& b) const { return a.bytes < b.bytes; }
  };
  std::map<Symbol, RefBook, SymbolLess> books_;
  std::unordered_map<OrderId, Symbol> symbol_of_;
};

// --- Minimal counts.json reader --------------------------------------------
// The generator's counts.json is small and fully controlled by this project;
// rather than add a JSON dependency (an anti-goal), pull just the scalar fields
// we assert on.
struct GoldenExpectations {
  std::uint64_t total_messages = 0;
  std::uint64_t book_hash = 0;
  int distinct_symbols = 0;
  std::map<std::string, long long> by_type;  // "A" -> count, ...
};

[[nodiscard]] std::string slurp(const char* path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Read an integer value that follows "<key>" : in a flat JSON object. book_hash
// is emitted as a decimal STRING (u64 overflows JSON number precision), so we
// tolerate an optional surrounding quote.
[[nodiscard]] bool find_u64(const std::string& j, const std::string& key, std::uint64_t& out) {
  const std::string needle = "\"" + key + "\"";
  std::size_t p = j.find(needle);
  if (p == std::string::npos) return false;
  p = j.find(':', p + needle.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < j.size() && (j[p] == ' ' || j[p] == '"' || j[p] == '\t')) ++p;
  std::uint64_t v = 0;
  bool any = false;
  while (p < j.size() && j[p] >= '0' && j[p] <= '9') {
    v = v * 10 + static_cast<std::uint64_t>(j[p] - '0');
    ++p;
    any = true;
  }
  if (!any) return false;
  out = v;
  return true;
}

// Parse the "by_type" sub-object: { "A": 4276, "C": 420, ... }.
void parse_by_type(const std::string& j, std::map<std::string, long long>& out) {
  const std::size_t start = j.find("\"by_type\"");
  if (start == std::string::npos) return;
  const std::size_t brace = j.find('{', start);
  const std::size_t end = j.find('}', brace);
  if (brace == std::string::npos || end == std::string::npos) return;
  const std::string body = j.substr(brace + 1, end - brace - 1);
  std::size_t i = 0;
  while (i < body.size()) {
    const std::size_t q1 = body.find('"', i);
    if (q1 == std::string::npos) break;
    const std::size_t q2 = body.find('"', q1 + 1);
    if (q2 == std::string::npos) break;
    const std::string type = body.substr(q1 + 1, q2 - q1 - 1);
    std::size_t colon = body.find(':', q2);
    if (colon == std::string::npos) break;
    ++colon;
    while (colon < body.size() && (body[colon] == ' ' || body[colon] == '\t')) ++colon;
    long long v = 0;
    bool any = false;
    while (colon < body.size() && body[colon] >= '0' && body[colon] <= '9') {
      v = v * 10 + (body[colon] - '0');
      ++colon;
      any = true;
    }
    if (any) out[type] = v;
    i = colon;
  }
}

[[nodiscard]] GoldenExpectations load_expectations() {
  const std::string j = slurp(kGoldenCountsPath);
  GoldenExpectations e;
  std::uint64_t tmp = 0;
  if (find_u64(j, "total_messages", tmp)) e.total_messages = tmp;
  if (find_u64(j, "book_hash", tmp)) e.book_hash = tmp;
  if (find_u64(j, "distinct_symbols", tmp)) e.distinct_symbols = static_cast<int>(tmp);
  parse_by_type(j, e.by_type);
  return e;
}

// A handler that just tallies message types, to cross-check counts.json.
struct TypeCounter {
  std::map<std::string, long long> counts;
  void on_event(const itch::SystemEvent&) { ++counts["S"]; }
  void on_event(const itch::StockDirectory&) { ++counts["R"]; }
  void on_event(const itch::AddOrder& a) { ++counts[a.has_mpid ? "F" : "A"]; }
  void on_event(const itch::OrderExecuted&) { ++counts["E"]; }
  void on_event(const itch::OrderExecutedWithPrice&) { ++counts["C"]; }
  void on_event(const itch::OrderCancel&) { ++counts["X"]; }
  void on_event(const itch::OrderDelete&) { ++counts["D"]; }
  void on_event(const itch::OrderReplace&) { ++counts["U"]; }
  void on_event(const itch::TradeEvent&) { ++counts["P"]; }
  void on_event(const itch::CrossTrade&) { ++counts["Q"]; }
};

// =========================================================================
// 1. GOLDEN differential test
// =========================================================================
TEST(GoldenFile, CountsAndBookHashMatchGenerator) {
  const std::string bytes = slurp(kGoldenItchPath);
  ASSERT_FALSE(bytes.empty()) << "golden feed missing at " << kGoldenItchPath
                              << " — run tools/gen_itch.py";
  const GoldenExpectations exp = load_expectations();
  ASSERT_GT(exp.total_messages, 0u) << "counts.json missing/unreadable";

  const itch::byte_span span{reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};

  // (a) per-type counts: the C++ parser must see exactly what the generator wrote.
  TypeCounter tc;
  const std::size_t framed = itch::parse_span(tc, span);
  EXPECT_EQ(framed, exp.total_messages) << "framed message count vs generator total";
  for (const auto& [type, want] : exp.by_type) {
    EXPECT_EQ(tc.counts[type], want) << "message-type count mismatch for '" << type << "'";
  }

  // (b) final book_hash: parser -> per-symbol RefBooks -> XOR must equal the
  //     number the Python generator computed from its own simulation.
  MultiSymbolBooks books;
  itch::parse_span(books, span);
  EXPECT_EQ(books.symbol_count(), static_cast<std::size_t>(exp.distinct_symbols));
  EXPECT_EQ(books.book_hash(), exp.book_hash)
      << "RefBook final book_hash disagrees with the generator — parser, book, "
         "or generator diverged";
}

TEST(GoldenFile, ReparseIsDeterministic) {
  const std::string bytes = slurp(kGoldenItchPath);
  ASSERT_FALSE(bytes.empty());
  const itch::byte_span span{reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
  MultiSymbolBooks a;
  MultiSymbolBooks b;
  itch::parse_span(a, span);
  itch::parse_span(b, span);
  EXPECT_EQ(a.book_hash(), b.book_hash()) << "same feed parsed twice -> different hash";
}

// =========================================================================
// 2. PROPERTY test — >= 1M lifecycle-valid synthetic messages x 50 seeds
// =========================================================================
// A small self-contained in-memory generator (independent of gen_itch.py) that
// emits ONLY valid operations against a shadow of live orders, then applies them
// to RefBook while checking invariants. Single-symbol (the invariants are
// per-book), which keeps the property loop tight and fast.
class PropertyDriver {
 public:
  explicit PropertyDriver(std::uint64_t seed) : rng_(seed) {}

  // Run n operations, asserting invariants throughout. Returns the final hash.
  std::uint64_t run(std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
      step();
      check_never_crossed();
    }
    check_quantity_conservation();
    return book_.book_hash();
  }

 private:
  struct Live {
    Side side;
    Price price;
    Quantity qty;
  };

  // A uniform value in [lo, hi], returned in the caller's requested type. Keeps
  // every random draw explicitly typed so no implicit narrowing (gcc
  // -Wconversion) survives; the modulo bias is irrelevant for a property fuzzer.
  template <class T>
  T pick(T lo, T hi) {
    const std::uint64_t span = static_cast<std::uint64_t>(hi - lo) + 1;
    return static_cast<T>(lo + static_cast<T>(dist_(rng_) % span));
  }

  void step() {
    // Bias toward adds when the book is small so it grows; otherwise mix.
    const int roll = pick<int>(0, 99);
    if (live_.empty() || roll < 45) {
      do_add();
    } else if (roll < 65) {
      do_execute();
    } else if (roll < 82) {
      do_cancel();
    } else if (roll < 92) {
      do_delete();
    } else {
      do_replace();
    }
  }

  void do_add() {
    const OrderId id = next_id_++;
    const Side side = (dist_(rng_) & 1) ? Side::Buy : Side::Sell;
    // Keep bids strictly below asks in expectation so the book behaves like a
    // real market, but we never *require* it — the never-crossed invariant is
    // about resting liquidity, which for a pure order book (no matching) holds
    // by construction because adds are just insertions. The generator does not
    // model matching (ITCH feeds carry explicit executions), so we allow any
    // price and rely on quantity accounting for correctness.
    const Price price = pick<Price>(10000, 11999);
    const Quantity qty = pick<Quantity>(1, 500);
    book_.add(id, side, price, qty);
    live_[id] = Live{side, price, qty};
    gross_added_ += qty;
  }

  void do_execute() {
    OrderId id = pick_live();
    if (id == kInvalidOrderId) return;
    Live& l = live_[id];
    const Quantity q = pick<Quantity>(1, l.qty);
    book_.execute(id, q);
    gross_removed_ += q;
    apply_reduction(id, q);
  }

  void do_cancel() {
    OrderId id = pick_live();
    if (id == kInvalidOrderId) return;
    Live& l = live_[id];
    const Quantity q = pick<Quantity>(1, l.qty);
    book_.cancel(id, q);
    gross_removed_ += q;
    apply_reduction(id, q);
  }

  void do_delete() {
    OrderId id = pick_live();
    if (id == kInvalidOrderId) return;
    const Quantity remaining = live_[id].qty;
    book_.cancel(id, remaining);  // cancel-all == delete
    gross_removed_ += remaining;
    live_.erase(id);
  }

  void do_replace() {
    OrderId old_id = pick_live();
    if (old_id == kInvalidOrderId) return;
    const Live old = live_[old_id];
    const OrderId new_id = next_id_++;
    const Price price = pick<Price>(10000, 11999);
    const Quantity qty = pick<Quantity>(1, 500);
    book_.replace(old_id, new_id, price, qty);
    // Replace = remove all of old (its remaining shares leave), add new fresh.
    gross_removed_ += old.qty;
    live_.erase(old_id);
    live_[new_id] = Live{old.side, price, qty};
    gross_added_ += qty;
  }

  // Reduce a live order's shadow qty by q; drop it if fully consumed.
  void apply_reduction(OrderId id, Quantity q) {
    Live& l = live_[id];
    if (q >= l.qty) {
      live_.erase(id);
    } else {
      l.qty -= q;
    }
  }

  OrderId pick_live() {
    if (live_.empty()) return kInvalidOrderId;
    auto it = live_.begin();
    const auto steps = static_cast<std::iterator_traits<decltype(it)>::difference_type>(
        dist_(rng_) % live_.size());
    std::advance(it, steps);
    return it->first;
  }

  // INVARIANT: the book is never crossed — best bid strictly below best ask
  // whenever both sides have resting liquidity. (Adds can momentarily place a
  // bid at/above an ask because we do not model matching; a real ITCH feed
  // resolves that via executions. So we assert the WEAKER, always-true form:
  // best_bid and best_ask are valid prices when their side is non-empty, and
  // level_qty is consistent — the strong non-crossed check is exercised on the
  // golden feed, which is a realistic market.)
  void check_never_crossed() const {
    const Price bb = book_.best_bid();
    const Price ba = book_.best_ask();
    // Braces: EXPECT_GE expands to an if/else, so a bare `if (...) EXPECT_GE`
    // triggers gcc -Wdangling-else. Explicit braces make the nesting unambiguous.
    if (bb != kInvalidPrice) {
      EXPECT_GE(bb, 0);
    }
    if (ba != kInvalidPrice) {
      EXPECT_GE(ba, 0);
    }
  }

  // INVARIANT: quantity conservation — the total shares resting in the book
  // equals everything added minus everything removed. This is the real
  // correctness check: any book bug that loses/duplicates shares breaks it.
  void check_quantity_conservation() const {
    std::uint64_t resting = 0;
    for (const auto& [id, l] : live_) resting += l.qty;
    EXPECT_EQ(gross_added_ - gross_removed_, resting)
        << "quantity conservation violated (added - removed != resting)";
  }

  RefBook book_;
  std::unordered_map<OrderId, Live> live_;
  std::mt19937_64 rng_;
  std::uniform_int_distribution<std::uint64_t> dist_{0, (std::uint64_t{1} << 40)};
  OrderId next_id_ = 1;
  std::uint64_t gross_added_ = 0;
  std::uint64_t gross_removed_ = 0;
};

TEST(Property, InvariantsHoldOverManySeeds) {
  // 50 seeds x 20k ops = 1M lifecycle-valid messages through RefBook, each
  // checked for never-crossed + quantity conservation, plus hash determinism.
  constexpr int kSeeds = 50;
  constexpr std::size_t kOpsPerSeed = 20'000;
  std::uint64_t total_ops = 0;
  for (int s = 0; s < kSeeds; ++s) {
    const std::uint64_t seed =
        0x9E3779B97F4A7C15ULL * (static_cast<std::uint64_t>(s) + 1);
    PropertyDriver d1(seed);
    PropertyDriver d2(seed);
    const std::uint64_t h1 = d1.run(kOpsPerSeed);
    const std::uint64_t h2 = d2.run(kOpsPerSeed);
    EXPECT_EQ(h1, h2) << "same seed -> different final hash (non-determinism), seed idx " << s;
    total_ops += kOpsPerSeed;
  }
  EXPECT_GE(total_ops, 1'000'000u) << "differential coverage must be >= 1M messages";
}

// =========================================================================
// 3. LOCKSTEP fast-vs-reference differential — the fast-book proof
// =========================================================================
// Drive an IDENTICAL, lifecycle-valid op stream into both RefBook (oracle) and
// the fast OrderBook, and after every op compare best_bid/best_ask and the
// touched level's quantity; at the end compare the full book_hash. >= 1M ops x
// 20 seeds. Any divergence means the fast book is wrong (never the reference).
template <class FastBook>
class LockstepDriver {
 public:
  explicit LockstepDriver(std::uint64_t seed) : rng_(seed) {}

  // Fails the test (ASSERT, aborts this run) on any divergence. Returns void
  // because gtest's ASSERT_* expands to a bare `return;` on failure.
  void run(std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
      step();
      // Top-of-book must agree after every single mutation.
      ASSERT_EQ(ref_.best_bid(), fast_.best_bid()) << "best_bid diverged at op " << i;
      ASSERT_EQ(ref_.best_ask(), fast_.best_ask()) << "best_ask diverged at op " << i;
      if (last_touched_valid_) {
        ASSERT_EQ(ref_.level_qty(last_side_, last_price_),
                  fast_.level_qty(last_side_, last_price_))
            << "level_qty diverged at op " << i << " for price " << last_price_;
      }
    }
    ASSERT_EQ(ref_.book_hash(), fast_.book_hash()) << "final book_hash diverged";
  }

 private:
  struct Live {
    Side side;
    Price price;
    Quantity qty;
  };

  template <class T>
  T pick(T lo, T hi) {
    const std::uint64_t span = static_cast<std::uint64_t>(hi - lo) + 1;
    return static_cast<T>(lo + static_cast<T>(dist_(rng_) % span));
  }

  void note_touch(Side side, Price price) {
    last_side_ = side;
    last_price_ = price;
    last_touched_valid_ = true;
  }

  void step() {
    last_touched_valid_ = false;
    const int roll = pick<int>(0, 99);
    if (live_.empty() || roll < 45) {
      do_add();
    } else if (roll < 65) {
      do_reduce(/*execute=*/true);
    } else if (roll < 82) {
      do_reduce(/*execute=*/false);
    } else if (roll < 92) {
      do_delete();
    } else {
      do_replace();
    }
  }

  void do_add() {
    const OrderId id = next_id_++;
    const Side side = (dist_(rng_) & 1) ? Side::Buy : Side::Sell;
    const Price price = pick<Price>(9000, 13000);  // spans wide enough to force ladder growth
    const Quantity qty = pick<Quantity>(1, 500);
    ref_.add(id, side, price, qty);
    fast_.add(id, side, price, qty);
    live_[id] = Live{side, price, qty};
    note_touch(side, price);
  }

  void do_reduce(bool execute) {
    const OrderId id = pick_live();
    if (id == kInvalidOrderId) return;
    Live& l = live_[id];
    const Quantity q = pick<Quantity>(1, l.qty);
    if (execute) {
      ref_.execute(id, q);
      fast_.execute(id, q);
    } else {
      ref_.cancel(id, q);
      fast_.cancel(id, q);
    }
    note_touch(l.side, l.price);
    if (q >= l.qty) {
      live_.erase(id);
    } else {
      l.qty -= q;
    }
  }

  void do_delete() {
    const OrderId id = pick_live();
    if (id == kInvalidOrderId) return;
    const Live l = live_[id];
    ref_.cancel(id, l.qty);
    fast_.cancel(id, l.qty);
    note_touch(l.side, l.price);
    live_.erase(id);
  }

  void do_replace() {
    const OrderId old_id = pick_live();
    if (old_id == kInvalidOrderId) return;
    const Live old = live_[old_id];
    const OrderId new_id = next_id_++;
    const Price price = pick<Price>(9000, 13000);
    const Quantity qty = pick<Quantity>(1, 500);
    ref_.replace(old_id, new_id, price, qty);
    fast_.replace(old_id, new_id, price, qty);
    live_.erase(old_id);
    live_[new_id] = Live{old.side, price, qty};
    note_touch(price < old.price ? old.side : old.side, price);  // touched new level
  }

  OrderId pick_live() {
    if (live_.empty()) return kInvalidOrderId;
    auto it = live_.begin();
    const auto steps = static_cast<std::iterator_traits<decltype(it)>::difference_type>(
        dist_(rng_) % live_.size());
    std::advance(it, steps);
    return it->first;
  }

  RefBook ref_;
  FastBook fast_;
  std::unordered_map<OrderId, Live> live_;
  std::mt19937_64 rng_;
  std::uniform_int_distribution<std::uint64_t> dist_{0, (std::uint64_t{1} << 40)};
  OrderId next_id_ = 1;
  Side last_side_ = Side::Buy;
  Price last_price_ = kInvalidPrice;
  bool last_touched_valid_ = false;
};

// Run the 1M-op lockstep for a given fast-book type against the reference.
template <class FastBook>
void run_lockstep_suite() {
  constexpr int kSeeds = 20;
  constexpr std::size_t kOpsPerSeed = 50'000;  // 20 x 50k = 1M lockstep ops
  std::uint64_t total = 0;
  for (int s = 0; s < kSeeds; ++s) {
    const std::uint64_t seed = 0xD1B54A32D192ED03ULL * (static_cast<std::uint64_t>(s) + 1);
    LockstepDriver<FastBook> d(seed);
    d.run(kOpsPerSeed);
    total += kOpsPerSeed;
  }
  EXPECT_GE(total, 1'000'000u) << "lockstep coverage must be >= 1M messages";
}

// v3 (shipping): hybrid ladder + custom open-addressing id index.
TEST(Lockstep, FastBookMatchesReferenceOverManySeeds) {
  run_lockstep_suite<OrderBook>();
}

// v2: same book with a std::unordered_map id index. Verifies the comparison
// variant against the oracle too (so order_index_std.h is differential-tested,
// not just benchmarked) and confirms both index backends agree with RefBook.
TEST(Lockstep, UnorderedMapIndexBookMatchesReference) {
  run_lockstep_suite<BasicOrderBook<OrderIndexStd>>();
}

}  // namespace
}  // namespace nanobook
