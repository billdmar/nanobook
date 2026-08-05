// ===========================================================================
// test_parser.cpp — unit tests for the ITCH wire decode + framing + parser.
//
// Coverage:
//   1. Endian round-trips: hand-encode each in-scope message type with correct
//      big-endian fields + 2-byte length prefix, parse it, assert the decoded
//      struct matches.
//   2. Truncation safety: cut a message off at every length 0..full and parse
//      under ASan/UBSan — the parser must never overread or crash.
//   3. Unknown/out-of-scope type in the stream is skipped by its length; known
//      messages before and after still parse.
//   4. Mixed multi-message stream parses to the expected sequence.
//
// The tests build their own wire bytes with a tiny big-endian encoder so they
// are independent of the generator (the golden-file count test is added
// at the integration gate; guarded by an existence check below).
// ===========================================================================
#include "itch/itch_events.h"
#include "itch/messages.h"
#include "itch/mmap_reader.h"
#include "itch/parser.h"

#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using namespace nanobook;
using namespace nanobook::itch;

// ---------------------------------------------------------------------------
// Tiny big-endian wire encoder for building test streams.
// ---------------------------------------------------------------------------
class wire_builder {
 public:
  void u8(std::uint8_t v) { bytes_.push_back(v); }
  void ch(char c) { bytes_.push_back(static_cast<std::uint8_t>(c)); }
  void be16(std::uint16_t v) {
    bytes_.push_back(static_cast<std::uint8_t>(v >> 8));
    bytes_.push_back(static_cast<std::uint8_t>(v));
  }
  void be32(std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) bytes_.push_back(static_cast<std::uint8_t>(v >> s));
  }
  void be48(std::uint64_t v) {
    for (int s = 40; s >= 0; s -= 8) bytes_.push_back(static_cast<std::uint8_t>(v >> s));
  }
  void be64(std::uint64_t v) {
    for (int s = 56; s >= 0; s -= 8) bytes_.push_back(static_cast<std::uint8_t>(v >> s));
  }
  void sym(const std::string& name) {  // 8 bytes, space-padded
    for (std::size_t i = 0; i < 8; ++i) bytes_.push_back(i < name.size() ? static_cast<std::uint8_t>(name[i]) : ' ');
  }

  const std::vector<std::uint8_t>& bytes() const { return bytes_; }

 private:
  std::vector<std::uint8_t> bytes_;
};

// Build a single framed message: 2-byte BE length prefix + type + body.
// `body` is everything after the type byte. Returns the full frame bytes.
std::vector<std::uint8_t> frame(char type, const std::vector<std::uint8_t>& body) {
  std::vector<std::uint8_t> out;
  const std::uint16_t msg_len = static_cast<std::uint16_t>(1 + body.size());  // type + body
  out.push_back(static_cast<std::uint8_t>(msg_len >> 8));
  out.push_back(static_cast<std::uint8_t>(msg_len));
  out.push_back(static_cast<std::uint8_t>(type));
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

byte_span span_of(const std::vector<std::uint8_t>& v) {
  return byte_span{v.data(), v.size()};
}

// ---------------------------------------------------------------------------
// Collecting handler: stores every event it is offered. Implements ALL
// on_event overloads so we can assert on decoded fields.
// ---------------------------------------------------------------------------
struct collector {
  std::vector<SystemEvent> system;
  std::vector<StockDirectory> directory;
  std::vector<AddOrder> add;
  std::vector<OrderExecuted> exec;
  std::vector<OrderExecutedWithPrice> exec_price;
  std::vector<OrderCancel> cancel;
  std::vector<OrderDelete> del;
  std::vector<OrderReplace> replace;
  std::vector<TradeEvent> trade;
  std::vector<CrossTrade> cross;

  void on_event(const SystemEvent& e) { system.push_back(e); }
  void on_event(const StockDirectory& e) { directory.push_back(e); }
  void on_event(const AddOrder& e) { add.push_back(e); }
  void on_event(const OrderExecuted& e) { exec.push_back(e); }
  void on_event(const OrderExecutedWithPrice& e) { exec_price.push_back(e); }
  void on_event(const OrderCancel& e) { cancel.push_back(e); }
  void on_event(const OrderDelete& e) { del.push_back(e); }
  void on_event(const OrderReplace& e) { replace.push_back(e); }
  void on_event(const TradeEvent& e) { trade.push_back(e); }
  void on_event(const CrossTrade& e) { cross.push_back(e); }

  std::size_t total() const {
    return system.size() + directory.size() + add.size() + exec.size() + exec_price.size() +
           cancel.size() + del.size() + replace.size() + trade.size() + cross.size();
  }
};

// Body header helper: stock_locate(2) + tracking(2) + timestamp(6).
void put_header(wire_builder& w, std::uint16_t locate, std::uint16_t tracking, std::uint64_t ts) {
  w.be16(locate);
  w.be16(tracking);
  w.be48(ts);
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. Endian round-trips (one per in-scope type).
// ---------------------------------------------------------------------------

TEST(Decode, SystemEvent) {
  wire_builder w;
  put_header(w, 7, 0, 0x0102030405ULL);
  w.ch('O');
  auto stream = frame('S', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.system.size(), 1u);
  EXPECT_EQ(c.system[0].timestamp, 0x0102030405ULL);
  EXPECT_EQ(c.system[0].code, 'O');
}

TEST(Decode, StockDirectory) {
  wire_builder w;
  put_header(w, 42, 0, 123456789ULL);
  w.sym("AAPL");
  // Pad remaining reference-data bytes so body reaches its declared length.
  while (w.bytes().size() < kBodyLen_StockDirectory) w.u8(0);
  auto stream = frame('R', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.directory.size(), 1u);
  EXPECT_EQ(c.directory[0].stock_locate, 42);
  EXPECT_EQ(c.directory[0].timestamp, 123456789ULL);
  EXPECT_EQ(c.directory[0].symbol, Symbol::from("AAPL"));
}

TEST(Decode, AddOrder) {
  wire_builder w;
  put_header(w, 1, 0, 999ULL);
  w.be64(0xDEADBEEFULL);  // order_ref
  w.ch('B');              // buy
  w.be32(500);            // shares
  w.sym("MSFT");
  w.be32(1502500);  // price = $150.25 in 1/10000 units
  auto stream = frame('A', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.add.size(), 1u);
  const auto& a = c.add[0];
  EXPECT_EQ(a.order_id, 0xDEADBEEFULL);
  EXPECT_EQ(a.side, Side::Buy);
  EXPECT_EQ(a.quantity, 500u);
  EXPECT_EQ(a.symbol, Symbol::from("MSFT"));
  EXPECT_EQ(a.price, 1502500);
  EXPECT_FALSE(a.has_mpid);
}

TEST(Decode, AddOrderWithMpid) {
  wire_builder w;
  put_header(w, 1, 0, 1ULL);
  w.be64(77ULL);
  w.ch('S');  // sell
  w.be32(100);
  w.sym("TSLA");
  w.be32(7000000);
  w.be32(0x41424344);  // attribution/MPID (ignored)
  auto stream = frame('F', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.add.size(), 1u);
  EXPECT_EQ(c.add[0].order_id, 77ULL);
  EXPECT_EQ(c.add[0].side, Side::Sell);
  EXPECT_TRUE(c.add[0].has_mpid);
}

TEST(Decode, OrderExecuted) {
  wire_builder w;
  put_header(w, 3, 0, 5ULL);
  w.be64(1234ULL);   // order_ref
  w.be32(250);       // executed_shares
  w.be64(0xABCDEF);  // match_number
  auto stream = frame('E', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.exec.size(), 1u);
  EXPECT_EQ(c.exec[0].order_id, 1234ULL);
  EXPECT_EQ(c.exec[0].executed_quantity, 250u);
  EXPECT_EQ(c.exec[0].match_number, 0xABCDEFULL);
}

TEST(Decode, OrderExecutedWithPrice) {
  wire_builder w;
  put_header(w, 3, 0, 5ULL);
  w.be64(1234ULL);
  w.be32(250);
  w.be64(0xABCDEF);
  w.ch('N');        // not printable
  w.be32(1499900);  // exec price
  auto stream = frame('C', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.exec_price.size(), 1u);
  EXPECT_EQ(c.exec_price[0].order_id, 1234ULL);
  EXPECT_EQ(c.exec_price[0].executed_quantity, 250u);
  EXPECT_EQ(c.exec_price[0].price, 1499900);
  EXPECT_FALSE(c.exec_price[0].printable);
}

TEST(Decode, OrderCancel) {
  wire_builder w;
  put_header(w, 2, 0, 8ULL);
  w.be64(555ULL);
  w.be32(75);  // canceled_shares
  auto stream = frame('X', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.cancel.size(), 1u);
  EXPECT_EQ(c.cancel[0].order_id, 555ULL);
  EXPECT_EQ(c.cancel[0].canceled_quantity, 75u);
}

TEST(Decode, OrderDelete) {
  wire_builder w;
  put_header(w, 2, 0, 8ULL);
  w.be64(555ULL);
  auto stream = frame('D', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.del.size(), 1u);
  EXPECT_EQ(c.del[0].order_id, 555ULL);
}

TEST(Decode, OrderReplace) {
  wire_builder w;
  put_header(w, 2, 0, 8ULL);
  w.be64(100ULL);   // orig
  w.be64(200ULL);   // new
  w.be32(300);      // shares
  w.be32(1600000);  // price
  auto stream = frame('U', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.replace.size(), 1u);
  EXPECT_EQ(c.replace[0].old_order_id, 100ULL);
  EXPECT_EQ(c.replace[0].new_order_id, 200ULL);
  EXPECT_EQ(c.replace[0].quantity, 300u);
  EXPECT_EQ(c.replace[0].price, 1600000);
}

TEST(Decode, Trade) {
  wire_builder w;
  put_header(w, 4, 0, 11ULL);
  w.be64(888ULL);
  w.ch('B');
  w.be32(400);
  w.sym("NVDA");
  w.be32(9000000);
  w.be64(0x1122334455ULL);  // match_number
  auto stream = frame('P', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.trade.size(), 1u);
  EXPECT_EQ(c.trade[0].order_id, 888ULL);
  EXPECT_EQ(c.trade[0].side, Side::Buy);
  EXPECT_EQ(c.trade[0].quantity, 400u);
  EXPECT_EQ(c.trade[0].symbol, Symbol::from("NVDA"));
  EXPECT_EQ(c.trade[0].price, 9000000);
  EXPECT_EQ(c.trade[0].match_number, 0x1122334455ULL);
}

TEST(Decode, CrossTrade) {
  wire_builder w;
  put_header(w, 5, 0, 12ULL);
  w.be64(1000000ULL);  // cross shares (64-bit)
  w.sym("SPY");
  w.be32(4500000);           // cross price
  w.be64(0xFEEDFACEULL);     // match_number
  w.ch('O');                 // cross_type = opening
  auto stream = frame('Q', w.bytes());
  collector c;
  ASSERT_EQ(parse_span(c, span_of(stream)), 1u);
  ASSERT_EQ(c.cross.size(), 1u);
  EXPECT_EQ(c.cross[0].quantity, 1000000ULL);
  EXPECT_EQ(c.cross[0].symbol, Symbol::from("SPY"));
  EXPECT_EQ(c.cross[0].price, 4500000);
  EXPECT_EQ(c.cross[0].match_number, 0xFEEDFACEULL);
  EXPECT_EQ(c.cross[0].cross_type, 'O');
}

// ---------------------------------------------------------------------------
// 2. Truncation safety — cut each frame at every prefix length and parse.
//    Must never overread (ASan) or crash. A collector counts what survives.
// ---------------------------------------------------------------------------

TEST(Truncation, EveryPrefixLengthIsSafe) {
  // Build a couple of full frames of different types.
  std::vector<std::vector<std::uint8_t>> frames;
  {
    wire_builder w;
    put_header(w, 1, 0, 1ULL);
    w.be64(1);
    w.ch('B');
    w.be32(10);
    w.sym("AAPL");
    w.be32(1000000);
    frames.push_back(frame('A', w.bytes()));
  }
  {
    wire_builder w;
    put_header(w, 1, 0, 1ULL);
    w.be64(1);
    w.be32(10);
    w.be64(99);
    frames.push_back(frame('E', w.bytes()));
  }
  {
    wire_builder w;
    put_header(w, 5, 0, 12ULL);
    w.be64(1000000ULL);
    w.sym("SPY");
    w.be32(4500000);
    w.be64(1);
    w.ch('O');
    frames.push_back(frame('Q', w.bytes()));
  }

  for (const auto& full : frames) {
    for (std::size_t cut = 0; cut <= full.size(); ++cut) {
      std::vector<std::uint8_t> truncated(full.begin(), full.begin() + static_cast<long>(cut));
      collector c;
      // Must return without reading past the buffer. A complete frame yields 1
      // message; anything shorter than the declared length yields 0.
      std::size_t n = parse_span(c, span_of(truncated));
      if (cut == full.size()) {
        EXPECT_EQ(n, 1u) << "full frame should parse";
      } else {
        EXPECT_EQ(n, 0u) << "truncated frame (cut=" << cut << ") must not yield a message";
      }
    }
  }
}

TEST(Truncation, BodyShorterThanDeclaredIsSkipped) {
  // Frame claims a length that fits in the buffer, but the body is one byte too
  // short for an AddOrder (35 bytes needed). Decoder must skip it, not overread.
  wire_builder w;
  put_header(w, 1, 0, 1ULL);
  w.be64(1);
  w.ch('B');
  w.be32(10);
  w.sym("AAPL");
  // Omit the 4-byte price -> body is 31 bytes, < kBodyLen_AddOrder (35).
  auto stream = frame('A', w.bytes());
  collector c;
  // The frame is well-formed (length prefix matches), so it is consumed...
  EXPECT_EQ(parse_span(c, span_of(stream)), 1u);
  // ...but the body is too short to decode, so no AddOrder is emitted.
  EXPECT_EQ(c.add.size(), 0u);
}

// ---------------------------------------------------------------------------
// 3. Unknown / out-of-scope type is skipped by length; neighbors still parse.
// ---------------------------------------------------------------------------

TEST(Stream, UnknownTypeSkippedByLength) {
  std::vector<std::uint8_t> stream;
  // Known: SystemEvent.
  {
    wire_builder w;
    put_header(w, 1, 0, 1ULL);
    w.ch('O');
    auto f = frame('S', w.bytes());
    stream.insert(stream.end(), f.begin(), f.end());
  }
  // Unknown 'I' (NOII) with an arbitrary payload the parser must skip by length.
  {
    std::vector<std::uint8_t> body(40, 0xAB);
    auto f = frame('I', body);
    stream.insert(stream.end(), f.begin(), f.end());
  }
  // Known: OrderDelete after the unknown.
  {
    wire_builder w;
    put_header(w, 1, 0, 2ULL);
    w.be64(42ULL);
    auto f = frame('D', w.bytes());
    stream.insert(stream.end(), f.begin(), f.end());
  }
  collector c;
  EXPECT_EQ(parse_span(c, span_of(stream)), 3u);  // 3 frames consumed
  ASSERT_EQ(c.system.size(), 1u);
  ASSERT_EQ(c.del.size(), 1u);
  EXPECT_EQ(c.del[0].order_id, 42ULL);
  EXPECT_EQ(c.total(), 2u);  // only the 2 in-scope events were emitted
}

// ---------------------------------------------------------------------------
// 4. Mixed multi-message stream parses to the expected sequence/counts.
// ---------------------------------------------------------------------------

TEST(Stream, MixedSequence) {
  std::vector<std::uint8_t> stream;
  auto append = [&](const std::vector<std::uint8_t>& f) {
    stream.insert(stream.end(), f.begin(), f.end());
  };

  {
    wire_builder w;
    put_header(w, 1, 0, 1ULL);
    w.ch('O');
    append(frame('S', w.bytes()));
  }
  {
    wire_builder w;
    put_header(w, 1, 0, 2ULL);
    w.be64(10);
    w.ch('B');
    w.be32(100);
    w.sym("AAPL");
    w.be32(1000000);
    append(frame('A', w.bytes()));
  }
  {
    wire_builder w;
    put_header(w, 1, 0, 3ULL);
    w.be64(11);
    w.ch('S');
    w.be32(200);
    w.sym("AAPL");
    w.be32(1010000);
    append(frame('A', w.bytes()));
  }
  {
    wire_builder w;
    put_header(w, 1, 0, 4ULL);
    w.be64(10);
    w.be32(50);
    w.be64(1);
    append(frame('E', w.bytes()));
  }
  {
    wire_builder w;
    put_header(w, 1, 0, 5ULL);
    w.be64(11);
    append(frame('D', w.bytes()));
  }

  collector c;
  EXPECT_EQ(parse_span(c, span_of(stream)), 5u);
  EXPECT_EQ(c.system.size(), 1u);
  EXPECT_EQ(c.add.size(), 2u);
  EXPECT_EQ(c.exec.size(), 1u);
  EXPECT_EQ(c.del.size(), 1u);
  EXPECT_EQ(c.add[0].order_id, 10ULL);
  EXPECT_EQ(c.add[1].order_id, 11ULL);
  EXPECT_EQ(c.exec[0].order_id, 10ULL);
  EXPECT_EQ(c.del[0].order_id, 11ULL);
}

// ---------------------------------------------------------------------------
// Handler that ignores most events: verifies the compile-time skip
// (HandlesEvent / if constexpr) — only AddOrder is modeled here.
// ---------------------------------------------------------------------------

namespace {
struct add_only_handler {
  std::size_t adds = 0;
  void on_event(const AddOrder&) { ++adds; }
};
}  // namespace

TEST(Handler, IgnoresUnhandledEventTypes) {
  std::vector<std::uint8_t> stream;
  auto append = [&](const std::vector<std::uint8_t>& f) {
    stream.insert(stream.end(), f.begin(), f.end());
  };
  {
    wire_builder w;
    put_header(w, 1, 0, 1ULL);
    w.ch('O');
    append(frame('S', w.bytes()));  // SystemEvent — handler ignores it
  }
  {
    wire_builder w;
    put_header(w, 1, 0, 2ULL);
    w.be64(10);
    w.ch('B');
    w.be32(100);
    w.sym("AAPL");
    w.be32(1000000);
    append(frame('A', w.bytes()));  // AddOrder — handled
  }
  add_only_handler h;
  EXPECT_EQ(parse_span(h, span_of(stream)), 2u);  // both frames consumed
  EXPECT_EQ(h.adds, 1u);                           // only the AddOrder counted
}

// ---------------------------------------------------------------------------
// Empty / degenerate spans never crash.
// ---------------------------------------------------------------------------

TEST(Framing, EmptyAndNullSpans) {
  collector c;
  EXPECT_EQ(parse_span(c, byte_span{nullptr, 0}), 0u);
  std::vector<std::uint8_t> one_byte{0x00};  // < 2-byte length prefix
  EXPECT_EQ(parse_span(c, span_of(one_byte)), 0u);
  std::vector<std::uint8_t> zero_len_prefix{0x00, 0x00};  // declared length 0
  EXPECT_EQ(parse_span(c, span_of(zero_len_prefix)), 0u);
}

// ---------------------------------------------------------------------------
// Object-wrapper Parser API smoke test.
// ---------------------------------------------------------------------------

TEST(Framing, ParserObjectWrapper) {
  wire_builder w;
  put_header(w, 1, 0, 1ULL);
  w.ch('O');
  auto stream = frame('S', w.bytes());
  collector c;
  Parser<collector> p(c);
  EXPECT_EQ(p.parse(span_of(stream)), 1u);
  EXPECT_EQ(c.system.size(), 1u);
}
