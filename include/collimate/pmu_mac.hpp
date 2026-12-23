#pragma once
// Per-thread PMU counting on Apple silicon through the private kperf and
// kperfdata frameworks. Mac-only, optional, never linked: both frameworks are
// dlopen'd so a missing or changed ABI is a reported error, not a load failure.
//
// The declarations below are not in any SDK. They follow the reverse-engineered
// signatures in ibireme's kpc_demo.c (the de facto reference for M1 and later),
// except that this build exports kpep_strerror where the demo has
// kpep_config_error_desc. apps/kperf_gate_mac.cpp is the evidence that they
// hold on the running build.
#ifndef __APPLE__
#error "pmu_mac.hpp is macOS-only"
#endif

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include "collimate/types.hpp"

namespace collimate::pmu {

// Names exactly as the kpep database spells them (/usr/share/kpep/as5.plist on
// the M5). Order is the index into Counts.
enum Event : std::size_t { cycles, instructions, br_mis_pred, l1d_refill, l1d_lmiss_rd, event_count };
inline constexpr std::array<const char*, event_count> event_names{
    "FIXED_CYCLES", "FIXED_INSTRUCTIONS", "ARM_BR_MIS_PRED", "ARM_L1D_CACHE_REFILL", "ARM_L1D_CACHE_LMISS_RD",
};

using Counts = std::array<u64, event_count>;

inline Counts delta(const Counts& after, const Counts& before) {
  Counts d{};
  // Saturates: subtracting the empty-pair overhead from a near-zero count
  // (e.g. L1D refills of an L1-resident loop) can dip below zero by noise.
  for (std::size_t i = 0; i < event_count; ++i) d[i] = after[i] > before[i] ? after[i] - before[i] : 0;
  return d;
}

// step is the private call that failed, rc its return value, err the errno
// right after it (kpc_* wrap sysctl, so EPERM means "not privileged").
struct Error {
  std::string step;
  long rc = 0;
  int err = 0;
  std::string detail;
};

class Session {
 public:
  Session() = default;
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  ~Session() { close(); }

  // Unprivileged: load frameworks, open the kpep DB for this CPU, resolve the
  // events and compute the kpc register values and event-to-counter map.
  std::expected<void, Error> open() {
    kperf_ = dlopen("/System/Library/PrivateFrameworks/kperf.framework/kperf", RTLD_NOW | RTLD_LOCAL);
    if (!kperf_) return fail("dlopen kperf", 0, dlerror());
    kperfdata_ = dlopen("/System/Library/PrivateFrameworks/kperfdata.framework/kperfdata", RTLD_NOW | RTLD_LOCAL);
    if (!kperfdata_) return fail("dlopen kperfdata", 0, dlerror());

#define COLLIMATE_BIND(lib, fn) \
  if (auto r = bind(lib, #fn, fn); !r) return r;
    COLLIMATE_BIND(kperf_, kpc_force_all_ctrs_get)
    COLLIMATE_BIND(kperf_, kpc_force_all_ctrs_set)
    COLLIMATE_BIND(kperf_, kpc_get_counting)
    COLLIMATE_BIND(kperf_, kpc_set_counting)
    COLLIMATE_BIND(kperf_, kpc_get_thread_counting)
    COLLIMATE_BIND(kperf_, kpc_set_thread_counting)
    COLLIMATE_BIND(kperf_, kpc_get_config_count)
    COLLIMATE_BIND(kperf_, kpc_get_config)
    COLLIMATE_BIND(kperf_, kpc_set_config)
    COLLIMATE_BIND(kperf_, kpc_get_counter_count)
    COLLIMATE_BIND(kperf_, kpc_get_thread_counters)
    COLLIMATE_BIND(kperfdata_, kpep_strerror)
    COLLIMATE_BIND(kperfdata_, kpep_db_create)
    COLLIMATE_BIND(kperfdata_, kpep_db_free)
    COLLIMATE_BIND(kperfdata_, kpep_db_name)
    COLLIMATE_BIND(kperfdata_, kpep_db_event)
    COLLIMATE_BIND(kperfdata_, kpep_config_create)
    COLLIMATE_BIND(kperfdata_, kpep_config_free)
    COLLIMATE_BIND(kperfdata_, kpep_config_force_counters)
    COLLIMATE_BIND(kperfdata_, kpep_config_add_event)
    COLLIMATE_BIND(kperfdata_, kpep_config_kpc_classes)
    COLLIMATE_BIND(kperfdata_, kpep_config_kpc_count)
    COLLIMATE_BIND(kperfdata_, kpep_config_kpc_map)
    COLLIMATE_BIND(kperfdata_, kpep_config_kpc)
#undef COLLIMATE_BIND

    // A null name selects the DB matching hw.cpufamily; never a fallback chip.
    if (int rc = kpep_db_create(nullptr, &db_)) return kpep_fail("kpep_db_create", rc);
    const char* name = nullptr;
    if (int rc = kpep_db_name(db_, &name)) return kpep_fail("kpep_db_name", rc);
    db_name = name ? name : "";
    if (int rc = kpep_config_create(db_, &cfg_)) return kpep_fail("kpep_config_create", rc);
    if (int rc = kpep_config_force_counters(cfg_)) return kpep_fail("kpep_config_force_counters", rc);
    for (const char* ev_name : event_names) {
      void* ev = nullptr;
      if (int rc = kpep_db_event(db_, ev_name, &ev)) return kpep_fail("kpep_db_event", rc, ev_name);
      // flag 0 counts every privilege level (EL0 and EL1).
      if (int rc = kpep_config_add_event(cfg_, &ev, 0, nullptr)) return kpep_fail("kpep_config_add_event", rc, ev_name);
    }
    if (int rc = kpep_config_kpc_classes(cfg_, &classes)) return kpep_fail("kpep_config_kpc_classes", rc);
    if (int rc = kpep_config_kpc_count(cfg_, &reg_count)) return kpep_fail("kpep_config_kpc_count", rc);
    if (int rc = kpep_config_kpc_map(cfg_, map_.data(), sizeof map_)) return kpep_fail("kpep_config_kpc_map", rc);
    if (int rc = kpep_config_kpc(cfg_, regs_.data(), sizeof regs_)) return kpep_fail("kpep_config_kpc", rc);

    counter_count = kpc_get_counter_count(classes);
    if (counter_count == 0 || counter_count > max_counters) return fail("kpc_get_counter_count", counter_count, "out of range");
    for (std::size_t i = 0; i < event_count; ++i)
      if (map_[i] >= counter_count) return fail("kpep_config_kpc_map", static_cast<long>(map_[i]), event_names[i]);
    return {};
  }

  // Privileged: take the counters from the OS, program the configurable
  // class and enable per-thread counting. Refuses if a foreground owner
  // already forced the counters. A background tracer (tailspind) yields to
  // root kpc, so prior masks and config are saved and restored instead.
  std::expected<void, Error> start() {
    int force = 0;
    if (auto r = kpc("kpc_force_all_ctrs_get", [&] { return kpc_force_all_ctrs_get(&force); }); !r) return r;
    if (force != 0)
      return fail("kpc_force_all_ctrs_get", force, "counters already forced by another owner (Instruments, or a killed session; reboot clears it)");
    saved_counting_ = kpc_get_counting();
    saved_thread_counting_ = kpc_get_thread_counting();
    if (auto r = kpc("kpc_force_all_ctrs_set(1)", [&] { return kpc_force_all_ctrs_set(1); }); !r) return r;
    forced_ = true;
    if ((classes & configurable_mask) && reg_count) {
      if (kpc_get_config_count(classes) != reg_count) return fail("kpc_get_config_count", kpc_get_config_count(classes), "!= kpep reg count");
      if (auto r = kpc("kpc_get_config", [&] { return kpc_get_config(classes, saved_regs_.data()); }); !r) return r;
      configured_ = true;
      if (auto r = kpc("kpc_set_config", [&] { return kpc_set_config(classes, regs_.data()); }); !r) return r;
    }
    counting_ = true;
    if (auto r = kpc("kpc_set_counting", [&] { return kpc_set_counting(classes); }); !r) return r;
    if (auto r = kpc("kpc_set_thread_counting", [&] { return kpc_set_thread_counting(classes); }); !r) return r;
    // Snapshot only after counting is enabled: the kernel then sets the
    // exception-level enable bits (0x10 -> 0x20010 on this M5).
    if (configured_)
      if (auto r = kpc("kpc_get_config", [&] { return kpc_get_config(classes, armed_regs_.data()); }); !r) return r;
    return armed();
  }

  // Ok while the masks and config this session set are still in place.
  std::expected<void, Error> armed() const {
    if (configured_) {
      std::array<u64, max_counters> now{};
      if (auto r = kpc("kpc_get_config", [&] { return kpc_get_config(classes, now.data()); }); !r) return r;
      for (std::size_t i = 0; i < reg_count; ++i)
        if (now[i] != armed_regs_[i])
          return fail("kpc_get_config", static_cast<long>(i),
                      std::format("config reg {} changed by another owner: {:#x} -> {:#x}", i, armed_regs_[i], now[i]));
    }
    if (kpc_get_counting() != classes) return fail("kpc_get_counting", kpc_get_counting(), "mask changed");
    if (kpc_get_thread_counting() != classes) return fail("kpc_get_thread_counting", kpc_get_thread_counting(), "mask changed");
    return {};
  }

  // Counters of the calling thread (tid 0), virtualized across context switches.
  std::expected<Counts, Error> read() const {
    std::array<u64, max_counters> raw{};
    if (auto r = kpc("kpc_get_thread_counters", [&] { return kpc_get_thread_counters(0, max_counters, raw.data()); }); !r)
      return std::unexpected(r.error());
    Counts c{};
    for (std::size_t i = 0; i < event_count; ++i) c[i] = raw[map_[i]];
    return c;
  }

  std::string db_name;
  u32 classes = 0;
  std::size_t reg_count = 0;
  u32 counter_count = 0;

 private:
  static constexpr u32 configurable_mask = 1u << 1;
  static constexpr u32 max_counters = 32;

  template <class F>
  std::expected<void, Error> bind(void* lib, const char* name, F*& fn) {
    fn = reinterpret_cast<F*>(dlsym(lib, name));
    if (!fn) {
      const char* why = dlerror();
      return fail("dlsym", 0, std::string(name) + ": " + (why ? why : "not found"));
    }
    return {};
  }

  static std::unexpected<Error> fail(std::string step, long rc, std::string detail, int err = 0) {
    return std::unexpected(Error{std::move(step), rc, err, std::move(detail)});
  }
  std::unexpected<Error> kpep_fail(const char* step, int rc, std::string what = {}) const {
    std::string d = kpep_strerror ? kpep_strerror(rc) : "";
    return fail(step, rc, what.empty() ? d : what + ": " + d);
  }
  template <class Call>
  static std::expected<void, Error> kpc(const char* step, Call call) {
    errno = 0;
    const int rc = call();
    const int err = errno;
    if (rc) return fail(step, rc, "", err);
    return {};
  }

  // Reverse of start(), then open(); each undo only what this session did.
  void close() {
    if (counting_) {
      kpc_set_thread_counting(saved_thread_counting_);
      kpc_set_counting(saved_counting_);
    }
    if (configured_) kpc_set_config(classes, saved_regs_.data());
    if (forced_) kpc_force_all_ctrs_set(0);
    counting_ = configured_ = forced_ = false;
    if (cfg_) kpep_config_free(cfg_);
    if (db_) kpep_db_free(db_);
    cfg_ = db_ = nullptr;
    if (kperfdata_) dlclose(kperfdata_);
    if (kperf_) dlclose(kperf_);
    kperfdata_ = kperf_ = nullptr;
  }

  void* kperf_ = nullptr;
  void* kperfdata_ = nullptr;
  void* db_ = nullptr;
  void* cfg_ = nullptr;
  std::array<std::size_t, max_counters> map_{};
  std::array<u64, max_counters> regs_{};
  std::array<u64, max_counters> saved_regs_{};
  std::array<u64, max_counters> armed_regs_{};
  u32 saved_counting_ = 0;
  u32 saved_thread_counting_ = 0;
  bool forced_ = false, configured_ = false, counting_ = false;

  int (*kpc_force_all_ctrs_get)(int*) = nullptr;
  int (*kpc_force_all_ctrs_set)(int) = nullptr;
  u32 (*kpc_get_counting)() = nullptr;
  int (*kpc_set_counting)(u32) = nullptr;
  u32 (*kpc_get_thread_counting)() = nullptr;
  int (*kpc_set_thread_counting)(u32) = nullptr;
  u32 (*kpc_get_config_count)(u32) = nullptr;
  int (*kpc_get_config)(u32, u64*) = nullptr;
  int (*kpc_set_config)(u32, u64*) = nullptr;
  u32 (*kpc_get_counter_count)(u32) = nullptr;
  int (*kpc_get_thread_counters)(u32, u32, u64*) = nullptr;
  const char* (*kpep_strerror)(int) = nullptr;
  int (*kpep_db_create)(const char*, void**) = nullptr;
  void (*kpep_db_free)(void*) = nullptr;
  int (*kpep_db_name)(void*, const char**) = nullptr;
  int (*kpep_db_event)(void*, const char*, void**) = nullptr;
  int (*kpep_config_create)(void*, void**) = nullptr;
  void (*kpep_config_free)(void*) = nullptr;
  int (*kpep_config_force_counters)(void*) = nullptr;
  int (*kpep_config_add_event)(void*, void**, u32, u32*) = nullptr;
  int (*kpep_config_kpc_classes)(void*, u32*) = nullptr;
  int (*kpep_config_kpc_count)(void*, std::size_t*) = nullptr;
  int (*kpep_config_kpc_map)(void*, std::size_t*, std::size_t) = nullptr;
  int (*kpep_config_kpc)(void*, u64*, std::size_t) = nullptr;
};

}  // namespace collimate::pmu
