// ===========================================================================
// test_determinism.cpp — replay determinism.
//
// A book must be a pure function of its input stream: the same ITCH feed
// replayed any number of times must produce byte-identical final state. This is
// the property that lets us trust a single recorded book_hash as an oracle, and
// that a fast book can be swapped in (G2) and checked against one number.
//
// Here we replay the committed golden feed repeatedly through independent
// per-symbol RefBook sets and assert every run's book_hash is identical. (The
// fast-vs-ref lockstep and the streamed-vs-whole-buffer equivalence land at G2
// alongside the src/book OrderBook.)
// ===========================================================================
#include "common/types.h"
#include "itch/itch_events.h"
#include "itch/parser.h"

#include "golden_paths.h"
#include "ref_book.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>

namespace nanobook {
namespace {

// Same per-symbol routing as the differential harness, kept local so the two
// tests stay independent (a change to one never silently alters the other).
class Books {
 public:
  void on_event(const itch::AddOrder& a) {
    sym_[a.order_id] = a.symbol;
    books_[a.symbol].add(a.order_id, a.side, a.price, a.quantity);
  }
  void on_event(const itch::OrderExecuted& e) {
    if (RefBook* b = book_for(e.order_id)) b->execute(e.order_id, e.executed_quantity);
  }
  void on_event(const itch::OrderExecutedWithPrice& c) {
    if (RefBook* b = book_for(c.order_id)) b->execute(c.order_id, c.executed_quantity);
  }
  void on_event(const itch::OrderCancel& x) {
    if (RefBook* b = book_for(x.order_id)) b->cancel(x.order_id, x.canceled_quantity);
  }
  void on_event(const itch::OrderDelete& d) {
    if (RefBook* b = book_for(d.order_id)) b->cancel(d.order_id, ~Quantity{0});
  }
  void on_event(const itch::OrderReplace& u) {
    if (RefBook* b = book_for(u.old_order_id)) {
      b->replace(u.old_order_id, u.new_order_id, u.price, u.quantity);
      sym_[u.new_order_id] = sym_[u.old_order_id];
    }
  }
  [[nodiscard]] std::uint64_t book_hash() const {
    std::uint64_t h = 0;
    for (const auto& [s, b] : books_) h ^= b.book_hash();
    return h;
  }

 private:
  RefBook* book_for(OrderId id) {
    const auto it = sym_.find(id);
    return it == sym_.end() ? nullptr : &books_[it->second];
  }
  struct SymbolLess {
    bool operator()(const Symbol& a, const Symbol& b) const { return a.bytes < b.bytes; }
  };
  std::map<Symbol, RefBook, SymbolLess> books_;
  std::unordered_map<OrderId, Symbol> sym_;
};

[[nodiscard]] std::string slurp(const char* path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

TEST(Determinism, GoldenReplayIsStableAcrossRuns) {
  const std::string bytes = slurp(kGoldenItchPath);
  ASSERT_FALSE(bytes.empty()) << "golden feed missing — run tools/gen_itch.py";
  const itch::byte_span span{reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};

  std::uint64_t first = 0;
  for (int run = 0; run < 5; ++run) {
    Books books;
    itch::parse_span(books, span);
    const std::uint64_t h = books.book_hash();
    if (run == 0) {
      first = h;
    } else {
      EXPECT_EQ(h, first) << "replay " << run << " diverged from run 0";
    }
  }
}

}  // namespace
}  // namespace nanobook
