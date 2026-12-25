#pragma once
// Clock and memory counters of this process.
#include <sys/resource.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <mach/mach_time.h>
#else
#include <chrono>
#endif

#include <cstddef>
#include <format>
#include <optional>
#include <string>

#include "collimate/types.hpp"

namespace collimate {

#if defined(__APPLE__)
inline u64 ticks() noexcept { return mach_absolute_time(); }
inline u64 ticks_to_ns(u64 t) noexcept {
  static const mach_timebase_info_data_t tb = [] {
    mach_timebase_info_data_t x{};
    mach_timebase_info(&x);
    return x;
  }();
  return t * tb.numer / tb.denom;
}
#else
inline u64 ticks() noexcept {
  return u64(std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline u64 ticks_to_ns(u64 t) noexcept { return t; }
#endif

// Totals since the process started. macOS only: pageins and disk_read_bytes.
struct Usage {
  u64 major_faults = 0, pageins = 0, disk_read_bytes = 0, minor_faults = 0;
  friend Usage operator-(const Usage& a, const Usage& b) noexcept {
    return {a.major_faults - b.major_faults, a.pageins - b.pageins, a.disk_read_bytes - b.disk_read_bytes,
            a.minor_faults - b.minor_faults};
  }
  bool read_from_disk() const noexcept { return (major_faults | pageins | disk_read_bytes) != 0; }
};

// One timed repetition (SPEC §7).
struct Trial {
  bool measured, complete, correct;
  Usage used;
  std::size_t forbidden_allocations;
  // Why the trial does not count, or nullptr.
  const char* rejected() const noexcept {
    return !measured               ? "no measurement"
           : !complete             ? "incomplete"
           : used.read_from_disk() ? "read from disk"
           : forbidden_allocations ? "allocated"
           : !correct              ? "wrong result"
                                   : nullptr;
  }
};

struct ProcessState {
  Usage usage;
  u64 peak_rss_bytes = 0, resident_bytes = 0;
};

inline std::optional<ProcessState> process_state() noexcept {
  rusage ru{};
  if (::getrusage(RUSAGE_SELF, &ru) != 0) return std::nullopt;
  ProcessState s;
  s.usage.major_faults = u64(ru.ru_majflt);
  s.usage.minor_faults = u64(ru.ru_minflt);
#if defined(__APPLE__)
  rusage_info_v4 ri{};
  if (::proc_pid_rusage(::getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri)) != 0) return std::nullopt;
  s.usage.pageins = ri.ri_pageins;
  s.usage.disk_read_bytes = ri.ri_diskio_bytesread;
  s.peak_rss_bytes = u64(ru.ru_maxrss);
  s.resident_bytes = ri.ri_resident_size;
#else
  s.peak_rss_bytes = u64(ru.ru_maxrss) * 1024;
#endif
  return s;
}

// num / den to three decimals, without floating point. num must be below 2^54.
inline std::string milli(u64 num, u64 den) {
  if (den == 0) return "n/a";
  const u64 m = num * 1000 / den;
  return std::format("{}.{:03}", m / 1000, m % 1000);
}

}  // namespace collimate
