// ===========================================================================
// main.cpp — nanobook-replay CLI (apps/replay, cold path).
//
// Streams a NASDAQ TotalView-ITCH 5.0 file through the templated parser
// (src/itch/parser.h) into a per-symbol book-building handler (replay_handler.h)
// and prints session statistics / EOD book snapshots / market-microstructure
// analytics. The file is memory-mapped (mmap_reader.h) and parsed as a single
// forward sweep, so memory is O(symbols) even on the full ~7.7 GiB feed.
//
// Usage:
//   nanobook-replay <path> [--symbol SYM]... [--top N] [--stats] [--analytics]
//     --symbol SYM   restrict processing/reporting to SYM (repeatable).
//     --top N        print each reported symbol's EOD top-N levels per side.
//     --stats        totals: message counts, msgs/sec, peak depth, book_hash.
//     --analytics    + time-weighted spread, ToB update rate, busiest symbols.
//   With neither --stats nor --analytics, --stats is assumed.
//
// The parse loop is effectively hot (hundreds of millions of messages); all
// std::cout / std::format work is confined to this file's post-parse section.
// ===========================================================================
#include "pipeline.h"
#include "replay_handler.h"
#include "sharded_pipeline.h"

#include "common/clock.h"
#include "common/types.h"
#include "itch/mmap_reader.h"
#include "itch/parser.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using nanobook::Price;
using nanobook::Quantity;
using nanobook::Side;
using nanobook::Symbol;
using nanobook::kInvalidPrice;
using nanobook::kPriceScale;
using nanobook::replay::ReplayHandler;
using nanobook::replay::SymbolState;

/// Parsed command line. `top_n == 0` means "--top not requested".
struct Options {
  std::string path;
  std::vector<Symbol> symbols;
  std::size_t top_n = 0;
  std::size_t shards = 0;  // 0 = not requested; >=2 = sharded multi-thread build
  bool stats = false;
  bool analytics = false;
  bool threaded = false;
  bool valid = false;
};

void print_usage(std::string_view argv0) {
  std::cerr << "usage: " << argv0
            << " <path> [--symbol SYM]... [--top N] [--stats] [--analytics]"
            << " [--threaded] [--shards N]\n"
            << "    --threaded   parse and build the book on two threads,\n"
            << "                 handed off via a lock-free SPSC ring (same result).\n"
            << "    --shards N   symbol-shard the book across N worker threads\n"
            << "                 (routed by stock_locate; same combined book_hash).\n";
}

Options parse_args(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--symbol") {
      if (i + 1 >= argc) return o;  // missing value -> invalid.
      o.symbols.push_back(Symbol::from(argv[++i]));
    } else if (arg == "--top") {
      if (i + 1 >= argc) return o;
      o.top_n = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--stats") {
      o.stats = true;
    } else if (arg == "--analytics") {
      o.analytics = true;
    } else if (arg == "--threaded") {
      o.threaded = true;
    } else if (arg == "--shards") {
      if (i + 1 >= argc) return o;
      o.shards = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (!arg.empty() && arg.front() == '-') {
      std::cerr << "unknown option: " << arg << "\n";
      return o;
    } else if (o.path.empty()) {
      o.path = std::string(arg);
    } else {
      std::cerr << "unexpected argument: " << arg << "\n";
      return o;
    }
  }
  if (o.path.empty()) return o;
  if (!o.stats && !o.analytics) o.stats = true;  // default view.
  o.valid = true;
  return o;
}

/// Render a raw ITCH price (1/10,000-dollar units) as a dollar string.
std::string price_str(Price p) {
  if (p == kInvalidPrice) return "-";
  const long long whole = static_cast<long long>(p / kPriceScale);
  const long long frac = static_cast<long long>(p % kPriceScale);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%lld.%04lld", whole, frac);
  return std::string(buf);
}

/// One (price, total-qty) row for a top-N snapshot.
struct LevelRow {
  Price price = kInvalidPrice;
  Quantity qty = 0;
};

/// Collect the top-N levels on `side` for a symbol by walking outward from the
/// touched levels the handler recorded. RefBook exposes only best/level_qty via
/// the concept, so we reconstruct the ladder from the handler's active levels.
/// Cold path — clarity over speed. Returns rows sorted best-first.
std::vector<LevelRow> top_levels(const SymbolState& st, Side side, std::size_t n) {
  std::vector<LevelRow> rows;
  // We do not have direct level enumeration through the frozen Book concept, so
  // rebuild the price ladder from the live order index (authoritative: it holds
  // exactly the resting orders). Aggregate qty per price on this side.
  std::vector<LevelRow> all;
  for (const auto& [id, loc] : st.order_loc) {
    if (loc.side != side) continue;
    auto it = std::find_if(all.begin(), all.end(),
                           [&](const LevelRow& r) { return r.price == loc.price; });
    if (it == all.end()) {
      all.push_back(LevelRow{loc.price, loc.qty});
    } else {
      it->qty += loc.qty;
    }
  }
  // Best-first: bids high->low, asks low->high.
  if (side == Side::Buy) {
    std::sort(all.begin(), all.end(),
              [](const LevelRow& a, const LevelRow& b) { return a.price > b.price; });
  } else {
    std::sort(all.begin(), all.end(),
              [](const LevelRow& a, const LevelRow& b) { return a.price < b.price; });
  }
  if (all.size() > n) all.resize(n);
  return all;
}

void print_top(const ReplayHandler& h, std::size_t n) {
  for (const SymbolState& st : h.states()) {
    if (!h.is_reported(st.symbol)) continue;
    std::cout << "\n" << st.symbol.trimmed() << " — top " << n << " levels\n";
    const std::vector<LevelRow> bids = top_levels(st, Side::Buy, n);
    const std::vector<LevelRow> asks = top_levels(st, Side::Sell, n);
    std::cout << "  bids:";
    if (bids.empty()) std::cout << " (empty)";
    for (const LevelRow& r : bids) std::cout << "  " << price_str(r.price) << "x" << r.qty;
    std::cout << "\n  asks:";
    if (asks.empty()) std::cout << " (empty)";
    for (const LevelRow& r : asks) std::cout << "  " << price_str(r.price) << "x" << r.qty;
    std::cout << "\n";
  }
}

void print_stats(const ReplayHandler& h, std::uint64_t wall_ns, std::size_t frames) {
  const std::uint64_t total = h.in_scope_total();
  const double secs = static_cast<double>(wall_ns) / 1e9;
  const double mps = secs > 0 ? static_cast<double>(frames) / secs : 0.0;

  std::cout << "=== nanobook-replay: stats ===\n";
  std::cout << "framed messages : " << frames << "\n";
  std::cout << "in-scope events : " << total << "\n";
  std::cout << "per-type counts :\n";
  // Order-lifecycle set, in spec order.
  const char types[] = {'S', 'R', 'A', 'F', 'E', 'C', 'X', 'D', 'U', 'P', 'Q'};
  for (char t : types) {
    const std::uint64_t c = h.type_count(t);
    if (c > 0) std::cout << "    " << t << " : " << c << "\n";
  }
  std::cout << "peak book depth : " << h.peak_depth_any() << " levels (max over symbols)\n";
  std::cout << "wall time       : " << secs << " s\n";
  std::cout << "throughput      : " << static_cast<std::uint64_t>(mps) << " msgs/sec\n";
  std::cout << "session         : "
            << (h.session_started() ? "start('O')" : "no-start") << " -> "
            << (h.session_ended() ? "end('C')" : "no-end") << "\n";
  std::cout << "book_hash       : " << h.combined_book_hash()
            << "  (XOR of per-symbol book_hash over reported symbols)\n";
  std::cout << "symbols tracked : " << h.states().size() << "\n";
}

void print_analytics(const ReplayHandler& h) {
  std::cout << "\n=== analytics ===\n";
  // Per reported symbol: time-weighted spread + ToB update rate.
  for (const SymbolState& st : h.states()) {
    if (!h.is_reported(st.symbol)) continue;
    const double spread = ReplayHandler::time_weighted_spread(st);
    const double rate = ReplayHandler::tob_update_rate(st);
    std::cout << st.symbol.trimmed() << " : tw-spread="
              << (spread < 0 ? std::string("n/a") : price_str(static_cast<Price>(spread + 0.5)))
              << "  tob-updates/sec=" << static_cast<std::uint64_t>(rate)
              << "  (msgs=" << st.msg_count << ")\n";
  }
  // Busiest 10 symbols by message count.
  std::vector<const SymbolState*> by_msgs;
  by_msgs.reserve(h.states().size());
  for (const SymbolState& st : h.states()) by_msgs.push_back(&st);
  std::sort(by_msgs.begin(), by_msgs.end(),
            [](const SymbolState* a, const SymbolState* b) { return a->msg_count > b->msg_count; });
  std::cout << "busiest symbols (by message count):\n";
  const std::size_t k = by_msgs.size() < 10 ? by_msgs.size() : 10;
  for (std::size_t i = 0; i < k; ++i) {
    std::cout << "    " << (i + 1) << ". " << by_msgs[i]->symbol.trimmed() << " : "
              << by_msgs[i]->msg_count << "\n";
  }
}

}  // namespace

int main(int argc, char** argv) {
  const Options opt = parse_args(argc, argv);
  if (!opt.valid) {
    print_usage(argc > 0 ? argv[0] : "nanobook-replay");
    return 2;
  }

  nanobook::itch::mmap_file file(opt.path);
  if (!file.is_open()) {
    std::cerr << "error: cannot open/map file: " << opt.path << "\n";
    return 1;
  }

  if (opt.shards >= 2) {
    // Symbol-sharded build: the parser routes each event by stock_locate to one
    // of N worker threads, each owning a disjoint set of symbols' books over its
    // own lock-free SPSC ring. Combined book_hash matches the serial path.
    const std::uint64_t t0 = nanobook::now_ns();
    const std::uint64_t hash = nanobook::replay::run_sharded(file.span(), opt.shards);
    const std::uint64_t t1 = nanobook::now_ns();
    const double secs = static_cast<double>(t1 - t0) / 1e9;
    std::cout << "=== nanobook-replay: sharded build ===\n"
              << "requested shards : " << opt.shards << " (rounded down to a power of two)\n"
              << "wall time        : " << secs << " s\n"
              << "combined book_hash: " << hash << "\n";
    return 0;
  }

  if (opt.threaded) {
    // Two-thread pipeline: producer parses, consumer builds the book, handed off
    // over a lock-free SPSC ring. Same end-state as the serial path by design.
    const std::uint64_t t0 = nanobook::now_ns();
    ReplayHandler handler =
        nanobook::replay::run_threaded(file.span(), opt.symbols, opt.analytics);
    const std::uint64_t t1 = nanobook::now_ns();
    const std::size_t frames = static_cast<std::size_t>(handler.in_scope_total());
    if (opt.stats) print_stats(handler, t1 - t0, frames);
    if (opt.top_n > 0) print_top(handler, opt.top_n);
    if (opt.analytics) print_analytics(handler);
    return 0;
  }

  ReplayHandler handler(opt.symbols, opt.analytics);

  const std::uint64_t t0 = nanobook::now_ns();
  const std::size_t frames = nanobook::itch::parse_file(handler, file);
  const std::uint64_t t1 = nanobook::now_ns();

  if (opt.stats) print_stats(handler, t1 - t0, frames);
  if (opt.top_n > 0) print_top(handler, opt.top_n);
  if (opt.analytics) print_analytics(handler);

  return 0;
}
