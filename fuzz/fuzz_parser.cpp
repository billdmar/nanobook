// ===========================================================================
// fuzz_parser.cpp — libFuzzer harness for the ITCH stream parser (SA-fuzz).
//
// WHAT IT FUZZES
//   nanobook::itch::parse_span(handler, byte_span) — the whole framing +
//   decode + dispatch path (mmap_reader.h -> messages.h -> itch_events.h). Raw
//   fuzzer bytes are fed straight in as a byte_span, exercising the 2-byte
//   big-endian length framing, every in-scope decode_*, and the skip paths for
//   truncated bodies and out-of-scope message types.
//
// SAFETY PROPERTY UNDER TEST
//   The parser must NEVER crash, overread, or trip a sanitizer on ARBITRARY
//   input: every message is length-checked before decode, and truncated /
//   unknown types are skipped by their length prefix. Built with
//   -fsanitize=fuzzer,address,undefined, so any out-of-bounds load, UB, or
//   leak fails the run. A crash here is a REAL parser bug (fix belongs in
//   src/itch, not this harness).
//
// HANDLER
//   A self-contained counting handler that reads a couple of fields off every
//   event into a checksum. This forces the decoded loads to actually happen so
//   ASan/UBSan observe them; it has no dependency on tests/ (e.g. ref_book.h).
//
// RUN
//   cmake --preset fuzz && cmake --build --preset fuzz --target fuzz_parser
//   ./build/fuzz/fuzz_parser -max_total_time=120 fuzz/corpus
// ===========================================================================
#include "itch/itch_events.h"
#include "itch/mmap_reader.h"
#include "itch/parser.h"

#include <cstddef>
#include <cstdint>

namespace {

// Touches a field or two of every in-scope event so the decoded loads are
// observable to the sanitizers. `checksum_` is reset each input (no unbounded
// growth across iterations); it exists only to keep the reads from being
// optimized away.
struct counting_handler {
  std::uint64_t checksum_ = 0;

  void on_event(const nanobook::itch::SystemEvent& e) noexcept {
    checksum_ += e.timestamp + static_cast<std::uint64_t>(e.code);
  }
  void on_event(const nanobook::itch::StockDirectory& e) noexcept {
    checksum_ += e.timestamp + e.stock_locate + static_cast<std::uint8_t>(e.symbol.bytes[0]);
  }
  void on_event(const nanobook::itch::AddOrder& e) noexcept {
    checksum_ += e.order_id + e.quantity + static_cast<std::uint64_t>(e.price);
  }
  void on_event(const nanobook::itch::OrderExecuted& e) noexcept {
    checksum_ += e.order_id + e.executed_quantity + e.match_number;
  }
  void on_event(const nanobook::itch::OrderExecutedWithPrice& e) noexcept {
    checksum_ += e.order_id + e.executed_quantity + static_cast<std::uint64_t>(e.price) +
                 static_cast<std::uint64_t>(e.printable);
  }
  void on_event(const nanobook::itch::OrderCancel& e) noexcept {
    checksum_ += e.order_id + e.canceled_quantity;
  }
  void on_event(const nanobook::itch::OrderDelete& e) noexcept { checksum_ += e.order_id; }
  void on_event(const nanobook::itch::OrderReplace& e) noexcept {
    checksum_ += e.old_order_id + e.new_order_id + e.quantity + static_cast<std::uint64_t>(e.price);
  }
  void on_event(const nanobook::itch::TradeEvent& e) noexcept {
    checksum_ += e.order_id + e.quantity + e.match_number;
  }
  void on_event(const nanobook::itch::CrossTrade& e) noexcept {
    checksum_ += e.quantity + e.match_number + static_cast<std::uint64_t>(e.cross_type);
  }
};

// Sink to defeat dead-store elimination of the checksum without global state
// that grows across iterations.
volatile std::uint64_t g_sink = 0;

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  counting_handler handler;
  const nanobook::itch::byte_span span{data, size};
  nanobook::itch::parse_span(handler, span);
  g_sink = handler.checksum_;
  return 0;
}
