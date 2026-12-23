// kperf session gate (SPEC §3, W1): proves a per-thread counting session works
// on this machine by checking counts against kernels whose answers are known.
// Exit 0 = PASS, 1 = FAIL, 2 = BLOCKED (counters need root),
// 3 = PARTIAL (fixed cycle/instruction counters valid, configurable events not).
#if !defined(__aarch64__)
#error "kperf_gate_mac's calibrated kernels are arm64 assembly"
#endif

#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "collimate/pmu_mac.hpp"

using namespace collimate;
using pmu::Counts;

namespace {

// Each kernel is one asm block so its instruction count per iteration is
// exact and the compiler cannot rewrite it (no csel for the branch, no
// vectorized chase). Counts per iteration are noted at each call site.

[[gnu::noinline]] u64 add_chain(u64 n) {
  u64 x = 0;
  asm volatile(
      "1:\n"
      "add %[x], %[x], #1\n add %[x], %[x], #1\n add %[x], %[x], #1\n add %[x], %[x], #1\n"
      "add %[x], %[x], #1\n add %[x], %[x], #1\n add %[x], %[x], #1\n add %[x], %[x], #1\n"
      "subs %[n], %[n], #1\n"
      "b.ne 1b\n"
      : [x] "+r"(x), [n] "+r"(n)
      :
      : "cc");
  return x;
}

[[gnu::noinline]] u64 branchy(const u8* p, u64 n) {
  u64 taken = 0, b = 0;
  asm volatile(
      "1:\n"
      "ldrb %w[b], [%[p]], #1\n"
      "cbz %w[b], 2f\n"
      "add %[t], %[t], #1\n"
      "2:\n"
      "subs %[n], %[n], #1\n"
      "b.ne 1b\n"
      : [t] "+r"(taken), [p] "+r"(p), [n] "+r"(n), [b] "=&r"(b)
      :
      : "cc", "memory");
  return taken;
}

struct alignas(128) Node {
  const Node* next;
};

[[gnu::noinline]] const Node* chase(const Node* p, u64 n) {
  asm volatile(
      "1:\n"
      "ldr %[p], [%[p]]\n"
      "subs %[n], %[n], #1\n"
      "b.ne 1b\n"
      : [p] "+r"(p), [n] "+r"(n)
      :
      : "cc", "memory");
  return p;
}

u64 splitmix(u64& s) {
  u64 z = (s += 0x9e3779b97f4a7c15);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9;
  z = (z ^ (z >> 27)) * 0x94d049bb133111eb;
  return z ^ (z >> 31);
}

// One random cycle through every node (Sattolo), one node per 128 B line so
// every step touches a distinct line whatever the L1D line size.
std::vector<Node> ring(std::size_t nodes, u64 seed) {
  std::vector<std::size_t> order(nodes);
  for (std::size_t i = 0; i < nodes; ++i) order[i] = i;
  for (std::size_t i = nodes - 1; i > 0; --i) std::swap(order[i], order[splitmix(seed) % i]);
  std::vector<Node> v(nodes);
  for (std::size_t i = 0; i < nodes; ++i) v[order[i]].next = &v[order[(i + 1) % nodes]];
  return v;
}

struct Failure {
  pmu::Error e;
};

void print_error(const char* what, const pmu::Error& e) {
  std::printf("%s: %s rc=%ld errno=%d (%s)%s%s\n", what, e.step.c_str(), e.rc, e.err, e.err ? std::strerror(e.err) : "-",
              e.detail.empty() ? "" : " ", e.detail.c_str());
}

mach_timebase_info_data_t timebase() {
  mach_timebase_info_data_t tb{};
  mach_timebase_info(&tb);
  return tb;
}
const mach_timebase_info_data_t tb = timebase();

struct Sample {
  u64 ns;
  Counts d;
};

template <class F>
Sample sample(const pmu::Session* s, F&& work) {
  Counts a{}, b{};
  if (s) {
    auto r = s->read();
    if (!r) throw Failure{r.error()};
    a = *r;
  }
  const u64 t0 = mach_absolute_time();
  work();
  const u64 t1 = mach_absolute_time();
  if (s) {
    auto r = s->read();
    if (!r) throw Failure{r.error()};
    b = *r;
  }
  return {(t1 - t0) * tb.numer / tb.denom, pmu::delta(b, a)};
}

// Interrupts and preemption only ever add counts and time, so the per-event
// minimum over repeats is the estimate closest to the workload alone.
template <class F>
Sample best_of(const pmu::Session* s, F&& work, int repeats = 3) {
  Sample best = sample(s, work);
  for (int i = 1; i < repeats; ++i) {
    const Sample x = sample(s, work);
    best.ns = std::min(best.ns, x.ns);
    for (std::size_t e = 0; e < pmu::event_count; ++e) best.d[e] = std::min(best.d[e], x.d[e]);
  }
  return best;
}

// Fixed point with three decimals; the project allows no floating point.
std::string milli(u64 num, u64 den) {
  if (den == 0) return "n/a";
  const u64 m = num * 1000 / den;
  char buf[32];
  std::snprintf(buf, sizeof buf, "%llu.%03llu", static_cast<unsigned long long>(m / 1000),
                static_cast<unsigned long long>(m % 1000));
  return buf;
}

struct Row {
  std::string name;
  u64 units;
  Sample s;
};

struct Check {
  std::string what;
  std::string got;
  std::string want;
  bool ok;
  bool fixed = false;  // measured by the fixed cycle/instruction counters
};

bool within(u64 got, u64 want, u64 pct) {
  const u64 diff = got > want ? got - want : want - got;
  return diff * 100 <= want * pct;
}

int cpc_secure() {
  int v = -1;
  std::size_t n = sizeof v;
  return sysctlbyname("kern.cpc.secure", &v, &n, nullptr, 0) == 0 ? v : -1;
}

int run(const pmu::Session* s) {
  constexpr u64 add_iters = 100'000'000;
  constexpr u64 branch_n = 16u << 20;
  constexpr u64 chase_steps = 4u << 20;
  constexpr std::array<std::size_t, 5> footprints{16u << 10, 64u << 10, 1u << 20, 8u << 20, 64u << 20};

  std::vector<u8> random_bits(branch_n), zeros(branch_n, 0);
  u64 seed = 42, ones = 0;
  for (std::size_t i = 0; i < branch_n; i += 64) {
    const u64 w = splitmix(seed);
    for (std::size_t j = 0; j < 64; ++j) random_bits[i + j] = static_cast<u8>((w >> j) & 1);
    ones += static_cast<u64>(std::popcount(w));
  }

  const Sample empty = best_of(s, [] {});
  auto net = [&](Sample x) {
    x.d = pmu::delta(x.d, empty.d);
    return x;
  };

  std::vector<Row> rows;
  add_chain(add_iters / 10);
  rows.push_back({"add chain (10 insn/iter)", add_iters, net(best_of(s, [&] { add_chain(add_iters); }))});
  rows.push_back({"branch, random (4-5 insn/iter)", branch_n, net(best_of(s, [&] { branchy(random_bits.data(), branch_n); }))});
  rows.push_back({"branch, all zero (4 insn/iter)", branch_n, net(best_of(s, [&] { branchy(zeros.data(), branch_n); }))});
  for (std::size_t bytes : footprints) {
    auto nodes = ring(bytes / sizeof(Node), bytes);
    chase(nodes.data(), nodes.size());
    rows.push_back({"chase " + std::to_string(bytes >> 10) + " KiB (3 insn/step)", chase_steps,
                    net(best_of(s, [&] { chase(nodes.data(), chase_steps); }))});
  }

  if (!s) {
    std::printf("\ntime-only fallback (no counters)\n%-34s %12s %10s\n", "workload", "units", "ns/unit");
    for (const auto& r : rows) std::printf("%-34s %12llu %10s\n", r.name.c_str(), static_cast<unsigned long long>(r.units), milli(r.s.ns, r.units).c_str());
    std::printf("implied clock if add latency is 1 cycle: %s GHz (inferred, not measured)\n",
                milli(8 * add_iters, rows[0].s.ns).c_str());
    return 2;
  }

  if (auto r = s->armed(); !r) throw Failure{r.error()};

  std::printf("\nper unit (iteration or step), empty read pair subtracted\n%-34s %10s %9s %9s %9s %9s %9s\n", "workload",
              "ns", "cycles", "insn", "br_mis", "l1d_refl", "l1d_lmis");
  for (const auto& r : rows) {
    std::printf("%-34s %10s %9s %9s %9s %9s %9s\n", r.name.c_str(), milli(r.s.ns, r.units).c_str(),
                milli(r.s.d[pmu::cycles], r.units).c_str(), milli(r.s.d[pmu::instructions], r.units).c_str(),
                milli(r.s.d[pmu::br_mis_pred], r.units).c_str(), milli(r.s.d[pmu::l1d_refill], r.units).c_str(),
                milli(r.s.d[pmu::l1d_lmiss_rd], r.units).c_str());
  }
  std::printf("empty read pair:");
  for (std::size_t i = 0; i < pmu::event_count; ++i)
    std::printf(" %s=%llu", pmu::event_names[i], static_cast<unsigned long long>(empty.d[i]));
  std::printf("\n");

  const Sample& add = rows[0].s;
  const Sample& rnd = rows[1].s;
  const Sample& zer = rows[2].s;
  std::vector<Check> checks;
  auto insn = [&](const Row& r, u64 want) {
    checks.push_back({r.name + " instructions", std::to_string(r.s.d[pmu::instructions]), std::to_string(want) + " +-3%",
                      within(r.s.d[pmu::instructions], want, 3), true});
  };
  insn(rows[0], 10 * add_iters);
  insn(rows[1], 4 * branch_n + ones);
  insn(rows[2], 4 * branch_n);
  for (std::size_t i = 0; i < footprints.size(); ++i) insn(rows[3 + i], 3 * chase_steps);

  const u64 mhz = add.ns ? add.d[pmu::cycles] * 1000 / add.ns : 0;
  checks.push_back({"add chain cycles / elapsed", milli(mhz, 1000) + " GHz", "0.500..6.000 GHz", mhz >= 500 && mhz <= 6000, true});
  const u64 rnd_mis = rnd.d[pmu::br_mis_pred] * 1000 / branch_n;
  checks.push_back({"random branch misses / branch", milli(rnd_mis, 1000), "0.400..0.600", rnd_mis >= 400 && rnd_mis <= 600});
  const u64 zer_mis = zer.d[pmu::br_mis_pred] * 1000 / branch_n;
  checks.push_back({"all-zero branch misses / branch", milli(zer_mis, 1000), "< 0.010", zer_mis < 10});

  std::vector<u64> refill;
  for (std::size_t i = 0; i < footprints.size(); ++i) refill.push_back(rows[3 + i].s.d[pmu::l1d_refill] * 1000 / chase_steps);
  checks.push_back({"chase 16 KiB L1D refills / step", milli(refill.front(), 1000), "< 0.050", refill.front() < 50});
  checks.push_back({"chase 64 MiB L1D refills / step", milli(refill.back(), 1000), ">= 0.800", refill.back() >= 800});
  bool monotone = true;
  for (std::size_t i = 1; i < refill.size(); ++i) monotone = monotone && refill[i] + 50 >= refill[i - 1];
  checks.push_back({"L1D refills grow with footprint", monotone ? "yes" : "no", "non-decreasing (0.050 slack)", monotone});
  const u64 lmiss_small = rows[3].s.d[pmu::l1d_lmiss_rd] * 1000 / chase_steps;
  const u64 lmiss_large = rows[3 + footprints.size() - 1].s.d[pmu::l1d_lmiss_rd] * 1000 / chase_steps;
  checks.push_back({"chase 16 KiB L1D load misses / step", milli(lmiss_small, 1000), "< 0.050", lmiss_small < 50});
  checks.push_back({"chase 64 MiB L1D load misses / step", milli(lmiss_large, 1000), ">= 0.800", lmiss_large >= 800});

  if (auto r = s->armed(); !r) throw Failure{r.error()};

  bool fixed_ok = true, configurable_ok = true;
  std::printf("\n%-40s %-16s %-28s %s\n", "check", "measured", "expected", "result");
  for (const auto& c : checks) {
    std::printf("%-40s %-16s %-28s %s\n", c.what.c_str(), c.got.c_str(), c.want.c_str(), c.ok ? "PASS" : "FAIL");
    (c.fixed ? fixed_ok : configurable_ok) &= c.ok;
  }
  if (!fixed_ok) {
    std::printf("\nkperf gate: FAIL (fixed cycle/instruction counters)\n");
    return 1;
  }
  if (!configurable_ok) {
    // kern.cpc.secure=1 on production macOS restricts configurable events;
    // only cycles, instructions and IPC may be published from this machine.
    std::printf("\nkperf gate: PARTIAL (cycles + instructions valid; configurable events unreliable, kern.cpc.secure=%d)\n",
                cpc_secure());
    return 3;
  }
  std::printf("\nkperf gate: PASS\n");
  return 0;
}

}  // namespace

int main(int, char** argv) {
  // macOS cannot pin; user-interactive QoS is the strongest hint toward P cores.
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  std::printf("euid=%u timebase=%u/%u ns/tick\n", geteuid(), tb.numer, tb.denom);

  pmu::Session session;
  if (auto r = session.open(); !r) {
    print_error("kperf gate: FAIL in unprivileged setup", r.error());
    return 1;
  }
  std::printf("kpep db=%s classes=0x%x config regs=%zu counters=%u events:", session.db_name.c_str(), session.classes,
              session.reg_count, session.counter_count);
  for (const char* n : pmu::event_names) std::printf(" %s", n);
  std::printf("\n");

  try {
    if (auto r = session.start(); !r) {
      const bool denied = geteuid() != 0 && (r.error().err == EPERM || r.error().err == EACCES);
      print_error(denied ? "kperf gate: BLOCKED (needs root)" : "kperf gate: FAIL in privileged setup", r.error());
      if (!denied) return 1;
      run(nullptr);
      std::printf("\nkperf gate: BLOCKED. Run: sudo %s\n", argv[0]);
      return 2;
    }
    std::printf("counting session armed\n");
    return run(&session);
  } catch (const Failure& f) {
    print_error("kperf gate: FAIL", f.e);
    return 1;
  }
}
