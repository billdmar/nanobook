// ===========================================================================
// main.cpp — nanobook-match: drive synthetic order flow through the price-time
// matching engine end to end, and print the trades + resulting book + stats.
//
// The ITCH replay path never invokes matching (the feed carries explicit
// executions). This tool exercises the matching engine (src/engine) as a live
// component: it generates a seeded stream of aggressive limit + market orders
// against a resting book, matches them best-price-first / FIFO-within-level,
// and reports every fill. It is the visible, runnable counterpart to the
// engine's unit tests (tests/test_engine.cpp).
//
// Usage:
//   nanobook-match [--orders N] [--seed S] [--print-trades K]
//     --orders N        number of aggressive orders to submit (default 100000).
//     --seed S          RNG seed for reproducibility (default 1).
//     --print-trades K  print the first K trades (default 10; 0 = none).
// ===========================================================================
#include "book/order_book.h"
#include "common/clock.h"
#include "common/types.h"
#include "engine/matching_engine.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

using nanobook::MatchingEngine;
using nanobook::OrderBook;
using nanobook::OrderId;
using nanobook::Price;
using nanobook::Quantity;
using nanobook::Side;
using nanobook::Timestamp;
using nanobook::Trade;
using nanobook::kPriceScale;

struct Options {
  std::size_t orders = 100'000;
  std::uint64_t seed = 1;
  std::size_t print_trades = 10;
  bool valid = true;
};

Options parse_args(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    auto next = [&](std::size_t& dst) {
      if (i + 1 < argc) dst = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
      else o.valid = false;
    };
    if (a == "--orders") {
      next(o.orders);
    } else if (a == "--seed") {
      if (i + 1 < argc) o.seed = std::strtoull(argv[++i], nullptr, 10);
      else o.valid = false;
    } else if (a == "--print-trades") {
      next(o.print_trades);
    } else {
      std::fprintf(stderr, "unknown option: %.*s\n", static_cast<int>(a.size()), a.data());
      o.valid = false;
    }
  }
  return o;
}

std::string price_str(Price p) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%lld.%04lld", static_cast<long long>(p / kPriceScale),
                static_cast<long long>(p % kPriceScale));
  return std::string(buf);
}

}  // namespace

int main(int argc, char** argv) {
  const Options opt = parse_args(argc, argv);
  if (!opt.valid) {
    std::fprintf(stderr,
                 "usage: nanobook-match [--orders N] [--seed S] [--print-trades K]\n");
    return 2;
  }

  MatchingEngine<OrderBook> engine;
  std::mt19937_64 rng(opt.seed);
  // Prices cluster around a mid so aggressive orders actually cross resting ones.
  constexpr Price kMid = 100'000;  // $10.0000
  std::uniform_int_distribution<int> off(-20, 20);   // +/- 20 ticks around mid
  std::uniform_int_distribution<int> qty(1, 500);
  std::uniform_int_distribution<int> which(0, 99);   // shared 0-99 roll: side coin-flip + order-type

  std::uint64_t trades = 0, shares_filled = 0, printed = 0, market_orders = 0, limit_orders = 0;
  OrderId next_id = 1;

  auto on_trade = [&](const Trade& t) {
    ++trades;
    shares_filled += t.quantity;
    if (printed < opt.print_trades) {
      std::printf("  trade #%llu: %llu @ %s  aggressor=%llu resting=%llu %s\n",
                  static_cast<unsigned long long>(trades),
                  static_cast<unsigned long long>(t.quantity), price_str(t.price).c_str(),
                  static_cast<unsigned long long>(t.aggressor_order_id),
                  static_cast<unsigned long long>(t.resting_order_id),
                  t.aggressor_side == Side::Buy ? "BUY" : "SELL");
      ++printed;
    }
  };

  if (opt.print_trades > 0) std::printf("first %zu trades:\n", opt.print_trades);

  const std::uint64_t t0 = nanobook::now_ns();
  for (std::size_t i = 0; i < opt.orders; ++i) {
    const OrderId id = next_id++;
    const Side side = (which(rng) & 1) ? Side::Buy : Side::Sell;
    const Quantity q = static_cast<Quantity>(qty(rng));
    const Timestamp ts = static_cast<Timestamp>(i);
    const int roll = which(rng);
    if (roll < 15) {
      // ~15% marketable market orders — sweep whatever liquidity exists.
      engine.submit_market(id, side, q, ts, on_trade);
      ++market_orders;
    } else {
      const Price px = kMid + static_cast<Price>(off(rng));
      engine.submit_limit(id, side, px, q, ts, on_trade);
      ++limit_orders;
    }
  }
  const std::uint64_t t1 = nanobook::now_ns();

  const double secs = static_cast<double>(t1 - t0) / 1e9;
  const OrderBook& book = engine.book();
  std::printf("\n=== nanobook-match summary ===\n");
  std::printf("orders submitted   : %zu  (%llu limit, %llu market)\n", opt.orders,
              static_cast<unsigned long long>(limit_orders),
              static_cast<unsigned long long>(market_orders));
  std::printf("trades executed    : %llu  (%llu shares filled)\n",
              static_cast<unsigned long long>(trades),
              static_cast<unsigned long long>(shares_filled));
  std::printf("throughput         : %.2f M orders/sec\n",
              secs > 0 ? static_cast<double>(opt.orders) / secs / 1e6 : 0.0);
  const Price bb = book.best_bid();
  const Price ba = book.best_ask();
  std::printf("resting book (v3)  : best bid %s / best ask %s\n",
              bb == nanobook::kInvalidPrice ? "-" : price_str(bb).c_str(),
              ba == nanobook::kInvalidPrice ? "-" : price_str(ba).c_str());
  std::printf("book_hash          : %llu\n", static_cast<unsigned long long>(book.book_hash()));
  return 0;
}
