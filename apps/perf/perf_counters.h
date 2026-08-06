// ===========================================================================
// perf_counters.h — thin CPU hardware-counter reader (Linux perf_event_open).
//
// Backs the cache-friendliness claims with data instead of assertion: on Linux
// this opens hardware performance counters (cache references + misses,
// instructions, cycles, branch misses) around a measured region so we can report
// cache-miss RATE and IPC for the order-book hot loop. There is no portable way
// to read these counters — `perf`/PMU access is Linux-specific and typically
// needs bare metal (a VM or a locked-down runner usually can't). So this is
// guarded: on non-Linux, or when the kernel denies counter access, `available()`
// is false and the caller reports "counters unavailable on this platform" rather
// than faking numbers. Honest by construction.
// ===========================================================================
#ifndef NANOBOOK_APPS_PERF_PERF_COUNTERS_H
#define NANOBOOK_APPS_PERF_PERF_COUNTERS_H

#include <cstdint>
#include <string>

#if defined(__linux__)
#include <asm/unistd.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <vector>
#endif

namespace nanobook::perf {

struct Counters {
  std::uint64_t cache_references = 0;
  std::uint64_t cache_misses = 0;
  std::uint64_t instructions = 0;
  std::uint64_t cycles = 0;
  std::uint64_t branch_misses = 0;
};

#if defined(__linux__)

// Opens a small group of hardware counters. If the kernel denies access
// (paranoid setting, no PMU, container), available() stays false.
class PerfCounters {
 public:
  PerfCounters() {
    ok_ = open_one(PERF_COUNT_HW_CACHE_REFERENCES, cache_ref_fd_) &&
          open_one(PERF_COUNT_HW_CACHE_MISSES, cache_miss_fd_) &&
          open_one(PERF_COUNT_HW_INSTRUCTIONS, instr_fd_) &&
          open_one(PERF_COUNT_HW_CPU_CYCLES, cycles_fd_) &&
          open_one(PERF_COUNT_HW_BRANCH_MISSES, branch_miss_fd_);
  }

  ~PerfCounters() {
    for (int fd : {cache_ref_fd_, cache_miss_fd_, instr_fd_, cycles_fd_, branch_miss_fd_}) {
      if (fd >= 0) ::close(fd);
    }
  }

  PerfCounters(const PerfCounters&) = delete;
  PerfCounters& operator=(const PerfCounters&) = delete;

  [[nodiscard]] bool available() const noexcept { return ok_; }
  [[nodiscard]] std::string why_unavailable() const { return err_; }

  void reset_and_start() noexcept {
    for (int fd : all_fds()) {
      ::ioctl(fd, PERF_EVENT_IOC_RESET, 0);
      ::ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
    }
  }

  [[nodiscard]] Counters stop_and_read() noexcept {
    for (int fd : all_fds()) ::ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
    Counters c;
    c.cache_references = read_one(cache_ref_fd_);
    c.cache_misses = read_one(cache_miss_fd_);
    c.instructions = read_one(instr_fd_);
    c.cycles = read_one(cycles_fd_);
    c.branch_misses = read_one(branch_miss_fd_);
    return c;
  }

 private:
  bool open_one(std::uint64_t config, int& fd) {
    perf_event_attr attr{};
    attr.type = PERF_TYPE_HARDWARE;
    attr.size = sizeof(attr);
    attr.config = config;
    attr.disabled = 1;
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    const long r = ::syscall(__NR_perf_event_open, &attr, 0, -1, -1, 0);
    if (r < 0) {
      if (err_.empty()) err_ = std::string("perf_event_open: ") + std::strerror(errno);
      fd = -1;
      return false;
    }
    fd = static_cast<int>(r);
    return true;
  }

  static std::uint64_t read_one(int fd) {
    if (fd < 0) return 0;
    std::uint64_t v = 0;
    return ::read(fd, &v, sizeof(v)) == static_cast<ssize_t>(sizeof(v)) ? v : 0;
  }

  std::vector<int> all_fds() const {
    return {cache_ref_fd_, cache_miss_fd_, instr_fd_, cycles_fd_, branch_miss_fd_};
  }

  int cache_ref_fd_ = -1, cache_miss_fd_ = -1, instr_fd_ = -1, cycles_fd_ = -1, branch_miss_fd_ = -1;
  bool ok_ = false;
  std::string err_;
};

#else  // non-Linux: counters unavailable, report cleanly.

class PerfCounters {
 public:
  [[nodiscard]] bool available() const noexcept { return false; }
  [[nodiscard]] std::string why_unavailable() const {
    return "hardware perf counters are only wired for Linux (perf_event_open); "
           "run on Linux bare metal for cache-miss / IPC data";
  }
  void reset_and_start() noexcept {}
  [[nodiscard]] Counters stop_and_read() noexcept { return {}; }
};

#endif

}  // namespace nanobook::perf

#endif  // NANOBOOK_APPS_PERF_PERF_COUNTERS_H
