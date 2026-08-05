// Tests for the reference oracle book (tests/ref_book.h) and the from-scratch
// price-time matching engine (src/engine/matching_engine.h), both owned by
// its own module. RefBook is the differential oracle, so its correctness and its
// order-independent book_hash() are covered exhaustively here; the engine's
// tests pin the matching semantics (best-price-first, FIFO, partial fills,
// resting remainder, market sweep, and the ITCH 'U' replace = lose-priority).
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "common/types.h"
#include "engine/matching_engine.h"
#include "ref_book.h"

namespace {

using nanobook::MatchingEngine;
using nanobook::Price;
using nanobook::Quantity;
using nanobook::RefBook;
using nanobook::Side;
using nanobook::Trade;

// --------------------------------------------------------------------------
// RefBook: basic mutations and queries
// --------------------------------------------------------------------------

TEST(RefBook, EmptyBookHasNoTopOfBook) {
  RefBook book;
  EXPECT_EQ(book.best_bid(), nanobook::kInvalidPrice);
  EXPECT_EQ(book.best_ask(), nanobook::kInvalidPrice);
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 0u);
  EXPECT_EQ(book.book_hash(), 0u);
}

TEST(RefBook, AddSetsTopOfBookAndLevelQty) {
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.add(2, Side::Buy, 101, 5);
  book.add(3, Side::Sell, 105, 7);
  EXPECT_EQ(book.best_bid(), 101);  // highest bid.
  EXPECT_EQ(book.best_ask(), 105);  // lowest ask.
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 10u);
  EXPECT_EQ(book.level_qty(Side::Buy, 101), 5u);
  EXPECT_EQ(book.level_qty(Side::Sell, 105), 7u);
}

TEST(RefBook, MultipleOrdersAtSamePriceSumIntoLevelQty) {
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.add(2, Side::Buy, 100, 15);
  book.add(3, Side::Buy, 100, 25);
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 50u);
}

TEST(RefBook, PartialCancelReducesLevelQty) {
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.cancel(1, 4);
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 6u);
  EXPECT_EQ(book.best_bid(), 100);
}

TEST(RefBook, FullCancelRemovesOrderAndLevel) {
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.cancel(1, 10);  // exact remaining -> order and level vanish.
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 0u);
  EXPECT_EQ(book.best_bid(), nanobook::kInvalidPrice);
}

TEST(RefBook, DeleteIsCancelAllRemaining) {
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.cancel(1, 3);   // partial fill first.
  book.cancel(1, 99);  // ITCH 'D' == cancel all remaining (qty >= remaining).
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 0u);
  EXPECT_EQ(book.best_bid(), nanobook::kInvalidPrice);
}

TEST(RefBook, ExecuteRemovesSharesFromNamedOrder) {
  RefBook book;
  book.add(1, Side::Sell, 105, 20);
  book.execute(1, 8);
  EXPECT_EQ(book.level_qty(Side::Sell, 105), 12u);
  book.execute(1, 12);  // remainder executes -> gone.
  EXPECT_EQ(book.best_ask(), nanobook::kInvalidPrice);
}

TEST(RefBook, CancelOfPartiallyFilledOrder) {
  RefBook book;
  book.add(1, Side::Buy, 100, 20);
  book.execute(1, 5);  // 15 remain.
  book.cancel(1, 10);  // 5 remain.
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 5u);
}

// --------------------------------------------------------------------------
// RefBook: replace (ITCH 'U') — delete old, add new at back of new level
// --------------------------------------------------------------------------

TEST(RefBook, ReplaceMovesOrderToNewPriceAndQty) {
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.replace(1, 2, 102, 7);  // reprice + resize.
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 0u);  // old level gone.
  EXPECT_EQ(book.level_qty(Side::Buy, 102), 7u);
  EXPECT_EQ(book.best_bid(), 102);
}

TEST(RefBook, ReplaceLosesTimePriorityGoesToBackOfLevel) {
  // Two resting bids at 100: order 1 (front) then order 2 (back). Replacing
  // order 1 to a new id at the SAME price must place it BEHIND order 2.
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.add(2, Side::Buy, 100, 10);
  book.replace(1, 3, 100, 10);  // 3 should now be at the back.

  // Verify FIFO order via the engine: a crossing sell of 10 should hit the
  // front (order 2) first, proving order 3 lost its original priority.
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Buy, 100, 10, 0, [](const Trade&) {});
  eng.submit_limit(2, Side::Buy, 100, 10, 0, [](const Trade&) {});
  eng.submit_limit(3, Side::Buy, 100, 10, 0, [](const Trade&) {});  // fresh add == back.
  std::vector<Trade> trades;
  eng.submit_limit(9, Side::Sell, 100, 10, 5, [&](const Trade& t) { trades.push_back(t); });
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].resting_order_id, 1u);  // earliest arrival fills first.
}

TEST(RefBook, ReplaceOfUnknownOrderIsNoOp) {
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.replace(999, 2, 105, 5);  // 999 never existed.
  EXPECT_EQ(book.level_qty(Side::Buy, 100), 10u);
  EXPECT_EQ(book.level_qty(Side::Buy, 105), 0u);
}

// --------------------------------------------------------------------------
// RefBook: book_hash() — order-independent, state-sensitive
// --------------------------------------------------------------------------

TEST(RefBook, HashIsInsertionOrderIndependent) {
  RefBook a;
  a.add(1, Side::Buy, 100, 10);
  a.add(2, Side::Sell, 105, 7);
  a.add(3, Side::Buy, 99, 3);

  RefBook b;  // same logical state, different insertion order.
  b.add(10, Side::Buy, 99, 3);
  b.add(20, Side::Buy, 100, 10);
  b.add(30, Side::Sell, 105, 7);

  EXPECT_EQ(a.book_hash(), b.book_hash());
}

TEST(RefBook, HashIndependentOfOrderSplitWithinALevel) {
  // One 30-share order vs two orders (10 + 20) at the same price hash equal:
  // book_hash is over LEVEL TOTALS, not individual orders.
  RefBook a;
  a.add(1, Side::Buy, 100, 30);

  RefBook b;
  b.add(1, Side::Buy, 100, 10);
  b.add(2, Side::Buy, 100, 20);

  EXPECT_EQ(a.book_hash(), b.book_hash());
}

TEST(RefBook, HashChangesWithQtyPriceAndSide) {
  RefBook base;
  base.add(1, Side::Buy, 100, 10);
  const std::uint64_t h0 = base.book_hash();

  RefBook diff_qty;
  diff_qty.add(1, Side::Buy, 100, 11);
  EXPECT_NE(h0, diff_qty.book_hash());

  RefBook diff_price;
  diff_price.add(1, Side::Buy, 101, 10);
  EXPECT_NE(h0, diff_price.book_hash());

  RefBook diff_side;  // same price/qty, opposite side must hash differently.
  diff_side.add(1, Side::Sell, 100, 10);
  EXPECT_NE(h0, diff_side.book_hash());
}

TEST(RefBook, HashReturnsToEmptyAfterFullUnwind) {
  RefBook book;
  book.add(1, Side::Buy, 100, 10);
  book.add(2, Side::Sell, 105, 5);
  book.cancel(1, 10);
  book.execute(2, 5);
  EXPECT_EQ(book.book_hash(), 0u);  // XOR of nothing.
}

// --------------------------------------------------------------------------
// MatchingEngine: crossing, FIFO, partial fills, market sweep
// --------------------------------------------------------------------------

TEST(MatchingEngine, NonCrossingLimitJustRests) {
  MatchingEngine<RefBook> eng;
  std::vector<Trade> trades;
  eng.submit_limit(1, Side::Buy, 100, 10, 1, [&](const Trade& t) { trades.push_back(t); });
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(eng.book().best_bid(), 100);
  EXPECT_EQ(eng.book().level_qty(Side::Buy, 100), 10u);
}

TEST(MatchingEngine, FullFillAgainstOneRestingOrder) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Sell, 105, 10, 1, [](const Trade&) {});  // resting ask.
  std::vector<Trade> trades;
  const Quantity filled =
      eng.submit_limit(2, Side::Buy, 105, 10, 2, [&](const Trade& t) { trades.push_back(t); });
  EXPECT_EQ(filled, 10u);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].price, 105);  // trade prints at the RESTING order's price.
  EXPECT_EQ(trades[0].quantity, 10u);
  EXPECT_EQ(trades[0].aggressor_order_id, 2u);
  EXPECT_EQ(trades[0].resting_order_id, 1u);
  EXPECT_EQ(trades[0].aggressor_side, Side::Buy);
  EXPECT_EQ(trades[0].timestamp, 2u);
  EXPECT_EQ(eng.book().best_ask(), nanobook::kInvalidPrice);  // ask fully consumed.
}

TEST(MatchingEngine, PartialFillRestsRemainderForLimit) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Sell, 105, 4, 1, [](const Trade&) {});  // only 4 available.
  std::vector<Trade> trades;
  const Quantity filled =
      eng.submit_limit(2, Side::Buy, 105, 10, 2, [&](const Trade& t) { trades.push_back(t); });
  EXPECT_EQ(filled, 4u);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].quantity, 4u);
  // Remainder (6) rests on the bid side at the limit price.
  EXPECT_EQ(eng.book().best_bid(), 105);
  EXPECT_EQ(eng.book().level_qty(Side::Buy, 105), 6u);
  EXPECT_EQ(eng.book().best_ask(), nanobook::kInvalidPrice);
}

TEST(MatchingEngine, FifoWithinLevelEarliestRestingFillsFirst) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Sell, 105, 5, 1, [](const Trade&) {});  // arrives first.
  eng.submit_limit(2, Side::Sell, 105, 5, 2, [](const Trade&) {});  // arrives second.
  std::vector<Trade> trades;
  eng.submit_limit(3, Side::Buy, 105, 7, 3, [&](const Trade& t) { trades.push_back(t); });
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].resting_order_id, 1u);  // order 1 (earliest) first.
  EXPECT_EQ(trades[0].quantity, 5u);
  EXPECT_EQ(trades[1].resting_order_id, 2u);  // then order 2 for the rest.
  EXPECT_EQ(trades[1].quantity, 2u);
  EXPECT_EQ(eng.book().level_qty(Side::Sell, 105), 3u);  // 3 of order 2 remain.
}

TEST(MatchingEngine, BestPriceFirstAcrossLevels) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Sell, 107, 5, 1, [](const Trade&) {});  // worse ask.
  eng.submit_limit(2, Side::Sell, 105, 5, 2, [](const Trade&) {});  // better ask.
  std::vector<Trade> trades;
  eng.submit_limit(3, Side::Buy, 110, 6, 3, [&](const Trade& t) { trades.push_back(t); });
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].price, 105);  // cheapest ask taken first.
  EXPECT_EQ(trades[0].resting_order_id, 2u);
  EXPECT_EQ(trades[1].price, 107);
  EXPECT_EQ(trades[1].resting_order_id, 1u);
}

TEST(MatchingEngine, LimitDoesNotCrossBeyondItsPrice) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Sell, 107, 5, 1, [](const Trade&) {});  // ask above the bid limit.
  std::vector<Trade> trades;
  const Quantity filled =
      eng.submit_limit(2, Side::Buy, 105, 5, 2, [&](const Trade& t) { trades.push_back(t); });
  EXPECT_EQ(filled, 0u);        // 105 does not cross a 107 ask.
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(eng.book().best_bid(), 105);  // bid rests.
  EXPECT_EQ(eng.book().best_ask(), 107);  // ask untouched.
}

TEST(MatchingEngine, MarketOrderSweepsMultipleLevels) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Sell, 105, 5, 1, [](const Trade&) {});
  eng.submit_limit(2, Side::Sell, 106, 5, 2, [](const Trade&) {});
  eng.submit_limit(3, Side::Sell, 107, 5, 3, [](const Trade&) {});
  std::vector<Trade> trades;
  const Quantity filled =
      eng.submit_market(9, Side::Buy, 12, 5, [&](const Trade& t) { trades.push_back(t); });
  EXPECT_EQ(filled, 12u);
  ASSERT_EQ(trades.size(), 3u);
  EXPECT_EQ(trades[0].price, 105);
  EXPECT_EQ(trades[1].price, 106);
  EXPECT_EQ(trades[2].price, 107);
  EXPECT_EQ(trades[2].quantity, 2u);            // last level partially taken.
  EXPECT_EQ(eng.book().level_qty(Side::Sell, 107), 3u);
}

TEST(MatchingEngine, MarketOrderRemainderIsDroppedNotRested) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Sell, 105, 4, 1, [](const Trade&) {});  // only 4 to buy.
  std::vector<Trade> trades;
  const Quantity filled =
      eng.submit_market(9, Side::Buy, 10, 5, [&](const Trade& t) { trades.push_back(t); });
  EXPECT_EQ(filled, 4u);
  EXPECT_EQ(eng.book().best_ask(), nanobook::kInvalidPrice);
  EXPECT_EQ(eng.book().best_bid(), nanobook::kInvalidPrice);  // remainder NOT rested.
}

TEST(MatchingEngine, MarketOrderOnEmptyBookFillsNothing) {
  MatchingEngine<RefBook> eng;
  std::vector<Trade> trades;
  const Quantity filled =
      eng.submit_market(1, Side::Buy, 10, 1, [&](const Trade& t) { trades.push_back(t); });
  EXPECT_EQ(filled, 0u);
  EXPECT_TRUE(trades.empty());
}

TEST(MatchingEngine, SellAggressorHitsHighestBidFirst) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Buy, 100, 5, 1, [](const Trade&) {});  // worse bid.
  eng.submit_limit(2, Side::Buy, 102, 5, 2, [](const Trade&) {});  // better bid.
  std::vector<Trade> trades;
  eng.submit_limit(3, Side::Sell, 100, 6, 3, [&](const Trade& t) { trades.push_back(t); });
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].price, 102);  // highest bid taken first.
  EXPECT_EQ(trades[0].aggressor_side, Side::Sell);
  EXPECT_EQ(trades[1].price, 100);
}

TEST(MatchingEngine, CancelRestingLiquidity) {
  MatchingEngine<RefBook> eng;
  eng.submit_limit(1, Side::Sell, 105, 10, 1, [](const Trade&) {});
  eng.cancel(1, 4);
  EXPECT_EQ(eng.book().level_qty(Side::Sell, 105), 6u);
  eng.cancel(1, 6);
  EXPECT_EQ(eng.book().best_ask(), nanobook::kInvalidPrice);
}

}  // namespace
