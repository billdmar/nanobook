// ===========================================================================
// mmap_reader.h — zero-copy iteration over an ITCH byte stream.
//
// Two ways to feed the parser:
//   - byte_span: a non-owning (const uint8_t*, size) view. The primitive the
//     parser, tests, and the fuzzer all iterate over — no file needed.
//   - mmap_file: RAII wrapper that memory-maps a file (POSIX mmap, macOS/Linux)
//     and exposes it as a byte_span. munmap in the destructor.
//
// Framing (NASDAQ downloadable *.NASDAQ_ITCH50 / MoldUDP BinaryFILE convention):
// each message is preceded by a 2-byte BIG-ENDIAN length prefix that counts the
// message bytes INCLUDING the 1-byte type code. To iterate:
//   1. read u16 BE length L at the cursor
//   2. the next L bytes are one message: byte[0] = type, byte[1..] = body
//   3. advance the cursor by 2 + L, repeat
// A trailing fragment too short to hold the 2-byte prefix, or a declared length
// that runs past the buffer end (truncated final message), stops iteration
// cleanly — we never read past `end`. This bounds-safety is exactly what the
// fuzzer hammers, so it lives here at the framing layer.
// ===========================================================================
#ifndef NANOBOOK_ITCH_MMAP_READER_H
#define NANOBOOK_ITCH_MMAP_READER_H

#include "itch/messages.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nanobook::itch {

/// A non-owning view of raw ITCH bytes. Cheap to copy; owns nothing.
struct byte_span {
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;
};

/// One framed message the reader yields: its type code and a view of its body
/// (the bytes AFTER the type byte — i.e. what the decode_* functions expect).
/// `valid` is false for the sentinel returned at end-of-stream / on truncation.
struct framed_message {
  char type = 0;
  const std::uint8_t* body = nullptr;
  std::size_t body_len = 0;
  bool valid = false;
};

/// Forward iterator over 2-byte-BE-length-prefixed messages in a byte_span.
///
/// Single-pass by design (the whole hot path is one forward sweep). `next()`
/// returns the next framed message, or an invalid sentinel once the stream is
/// exhausted or a truncated frame is hit. All bounds are checked against the
/// span end before any read, so a corrupt/short buffer can never overread.
class message_iterator {
 public:
  explicit message_iterator(byte_span span) noexcept : cur_(span.data), end_(span.data + span.size) {
    // Guard the degenerate empty/null span so cur_ <= end_ always holds.
    if (span.data == nullptr) {
      cur_ = nullptr;
      end_ = nullptr;
    }
  }

  /// Advance and return the next message. Invalid `framed_message` (valid=false)
  /// means: no more complete messages (clean end, or a truncated tail we refuse
  /// to overread). A declared length of 0 is also treated as end-of-stream — a
  /// zero-length frame carries no type byte and would otherwise never advance.
  [[nodiscard]] framed_message next() noexcept {
    framed_message m;
    // Need 2 bytes for the length prefix.
    if (cur_ == nullptr || end_ - cur_ < 2) return m;
    const std::uint16_t msg_len = read_be16(cur_);
    if (msg_len == 0) return m;  // empty frame => stop (no type byte to read)
    const std::uint8_t* payload = cur_ + 2;
    // The full message (type + body) must fit before end_, else it's a
    // truncated final message: stop without reading it.
    if (end_ - payload < static_cast<std::ptrdiff_t>(msg_len)) return m;
    m.type = static_cast<char>(payload[0]);
    m.body = payload + 1;             // body starts after the 1-byte type code
    m.body_len = msg_len - 1u;        // body length excludes the type byte
    m.valid = true;
    cur_ = payload + msg_len;         // advance past this whole message
    return m;
  }

 private:
  const std::uint8_t* cur_;
  const std::uint8_t* end_;
};

/// RAII memory-mapped file. Opens read-only, maps the whole file, and exposes
/// it as a `byte_span`. On any failure the span is empty (data=nullptr,size=0)
/// and `is_open()` is false — no exceptions on the construction path so callers
/// can branch on the result. munmap + close happen in the destructor.
class mmap_file {
 public:
  mmap_file() noexcept = default;

  explicit mmap_file(std::string_view path) noexcept {
    // std::string for a guaranteed-NUL-terminated C string to open().
    const std::string p(path);
    fd_ = ::open(p.c_str(), O_RDONLY);
    if (fd_ < 0) return;
    struct ::stat st{};
    if (::fstat(fd_, &st) != 0 || st.st_size <= 0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    size_ = static_cast<std::size_t>(st.st_size);
    void* addr = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
    if (addr == MAP_FAILED) {
      ::close(fd_);
      fd_ = -1;
      size_ = 0;
      return;
    }
    data_ = static_cast<const std::uint8_t*>(addr);
  }

  // Non-copyable (owns a mapping); movable so it can be returned/stored.
  mmap_file(const mmap_file&) = delete;
  mmap_file& operator=(const mmap_file&) = delete;

  mmap_file(mmap_file&& other) noexcept { steal(std::move(other)); }
  mmap_file& operator=(mmap_file&& other) noexcept {
    if (this != &other) {
      release();
      steal(std::move(other));
    }
    return *this;
  }

  ~mmap_file() { release(); }

  [[nodiscard]] bool is_open() const noexcept { return data_ != nullptr; }
  [[nodiscard]] byte_span span() const noexcept { return byte_span{data_, size_}; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }

 private:
  void release() noexcept {
    if (data_ != nullptr) {
      ::munmap(const_cast<std::uint8_t*>(data_), size_);
      data_ = nullptr;
    }
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
    size_ = 0;
  }

  void steal(mmap_file&& other) noexcept {
    data_ = other.data_;
    size_ = other.size_;
    fd_ = other.fd_;
    other.data_ = nullptr;
    other.size_ = 0;
    other.fd_ = -1;
  }

  const std::uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
  int fd_ = -1;
};

}  // namespace nanobook::itch

#endif  // NANOBOOK_ITCH_MMAP_READER_H
