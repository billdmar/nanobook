// ===========================================================================
// bench_parser.cpp — parse-only throughput (messages/sec) for the ITCH parser.
//
// Builds a large SELF-CONTAINED in-memory ITCH byte buffer once (no file
// dependency), then benchmarks itch::parse_span over it with a trivial counting
// handler. We build the buffer with the exact wire framing the parser expects
// (mmap_reader.h): each message = 2-byte BIG-ENDIAN length prefix (counting the
// 1-byte type + body) followed by [type | 10-byte header | payload]. A mix of
// A/E/X/D covers the common order-lifecycle decode paths; the referenced order
// ids need not be "live" because parse-only never touches a book.
//
// The buffer is built ONCE (function-local static) so it is outside every timed
// region — the hot loop does pure decode + dispatch with no allocation. We
// report msgs/sec via a google-benchmark rate counter; run this on a quiesced
// machine to get a real number (see the header comment in bench_book.cpp for
// the G2 command).
// ===========================================================================
#include "itch/mmap_reader.h"
#include "itch/messages.h"
#include "itch/parser.h"

#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using nanobook::Side;
using nanobook::itch::byte_span;

// --- Big-endian field writers (mirror messages.h read_beN, inverted) --------
void put_be16(std::vector<std::uint8_t>& b, std::uint16_t v) {
  b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
  b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}
void put_be32(std::vector<std::uint8_t>& b, std::uint32_t v) {
  b.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
  b.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
  b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
  b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}
void put_be48(std::vector<std::uint8_t>& b, std::uint64_t v) {
  for (int shift = 40; shift >= 0; shift -= 8)
    b.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFu));
}
void put_be64(std::vector<std::uint8_t>& b, std::uint64_t v) {
  for (int shift = 56; shift >= 0; shift -= 8)
    b.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFu));
}

// Emit the 10-byte shared header (stock_locate@0, tracking@2, timestamp@4..9).
void put_header(std::vector<std::uint8_t>& b, std::uint16_t stock_locate, std::uint64_t ts) {
  put_be16(b, stock_locate);  // stock_locate @0
  put_be16(b, 0);             // tracking     @2
  put_be48(b, ts);            // timestamp    @4..9
}

void put_symbol8(std::vector<std::uint8_t>& b) {
  for (int i = 0; i < 8; ++i) b.push_back(static_cast<std::uint8_t>(' '));
}

// 'A' Add Order — body 35 bytes; wire length prefix = body + 1 (type byte).
void append_add(std::vector<std::uint8_t>& b, std::uint64_t oid, Side side, std::uint32_t shares,
                std::uint32_t price) {
  put_be16(b, static_cast<std::uint16_t>(nanobook::itch::kBodyLen_AddOrder + 1));
  b.push_back(static_cast<std::uint8_t>('A'));
  put_header(b, 1, oid);
  put_be64(b, oid);                                      // order_ref @10
  b.push_back(static_cast<std::uint8_t>(side));          // buy_sell  @18
  put_be32(b, shares);                                   // shares    @19
  put_symbol8(b);                                        // stock     @23
  put_be32(b, price);                                    // price     @31
}

// 'E' Order Executed — body 30 bytes.
void append_exec(std::vector<std::uint8_t>& b, std::uint64_t oid, std::uint32_t shares) {
  put_be16(b, static_cast<std::uint16_t>(nanobook::itch::kBodyLen_OrderExecuted + 1));
  b.push_back(static_cast<std::uint8_t>('E'));
  put_header(b, 1, oid);
  put_be64(b, oid);      // order_ref       @10
  put_be32(b, shares);   // executed_shares @18
  put_be64(b, oid);      // match_number    @22
}

// 'X' Order Cancel — body 22 bytes.
void append_cancel(std::vector<std::uint8_t>& b, std::uint64_t oid, std::uint32_t shares) {
  put_be16(b, static_cast<std::uint16_t>(nanobook::itch::kBodyLen_OrderCancel + 1));
  b.push_back(static_cast<std::uint8_t>('X'));
  put_header(b, 1, oid);
  put_be64(b, oid);      // order_ref       @10
  put_be32(b, shares);   // canceled_shares @18
}

// 'D' Order Delete — body 18 bytes.
void append_delete(std::vector<std::uint8_t>& b, std::uint64_t oid) {
  put_be16(b, static_cast<std::uint16_t>(nanobook::itch::kBodyLen_OrderDelete + 1));
  b.push_back(static_cast<std::uint8_t>('D'));
  put_header(b, 1, oid);
  put_be64(b, oid);      // order_ref @10
}

// Build ~`n_messages` framed ITCH messages in a 6-message repeating mix
// (4 adds : 1 execute : 1 cancel-or-delete) so the decode hot loop exercises
// every common lifecycle path. Returns the raw framed byte buffer.
std::vector<std::uint8_t> build_itch_buffer(std::size_t n_messages) {
  std::vector<std::uint8_t> b;
  b.reserve(n_messages * 40);  // ~avg framed size; avoids reallocs while building
  std::uint64_t oid = 1;
  for (std::size_t i = 0; i < n_messages; ++i) {
    const Side side = (oid & 1u) ? Side::Buy : Side::Sell;
    const std::uint32_t price = 100000u + static_cast<std::uint32_t>(oid % 128u);
    switch (i % 6) {
      case 0:
      case 1:
      case 2:
      case 3:
        append_add(b, oid, side, 100u, price);
        break;
      case 4:
        append_exec(b, oid, 10u);
        break;
      default:
        if ((oid & 1u) != 0u)
          append_cancel(b, oid, 5u);
        else
          append_delete(b, oid);
        break;
    }
    ++oid;
  }
  return b;
}

// Built once, reused by every benchmark iteration — never inside a timed region.
const std::vector<std::uint8_t>& itch_buffer() {
  static const std::vector<std::uint8_t> buf = build_itch_buffer(1'000'000);
  return buf;
}

// Trivial handler: accepts every event type and just counts. Templated on_event
// so it satisfies HandlesEvent for all decoded structs (see book_api.h).
struct counting_handler {
  std::uint64_t count = 0;
  template <class E>
  void on_event(const E&) noexcept {
    ++count;
  }
};

void bm_parse_throughput(benchmark::State& state) {
  const std::vector<std::uint8_t>& buf = itch_buffer();
  const byte_span span{buf.data(), buf.size()};
  counting_handler handler;
  std::uint64_t total_msgs = 0;
  for (auto _ : state) {
    handler.count = 0;
    const std::size_t parsed = nanobook::itch::parse_span(handler, span);
    benchmark::DoNotOptimize(handler.count);
    total_msgs += parsed;
  }
  // kIsRate divides the total item count by the elapsed wall time -> msgs/sec.
  state.counters["msgs_per_sec"] =
      benchmark::Counter(static_cast<double>(total_msgs), benchmark::Counter::kIsRate);
}

}  // namespace

BENCHMARK(bm_parse_throughput)->Unit(benchmark::kMillisecond);

BENCHMARK_MAIN();
