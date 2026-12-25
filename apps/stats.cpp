// stats: W1 evidence for SPEC §6 assumptions A1..A9 on one ITCH day, as TSV on stdout.
//   stats [--no-residency] FILE
//   stats --window BYTES FILE    A9 only, on the first BYTES of FILE
//   stats --manifest FILE        one data/MANIFEST.tsv row body, for scripts/fetch.sh
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include <chrono>
#include <cstdio>
#include <format>
#include <optional>
#include <string>

#include "collimate/mapping.hpp"
#include "collimate/measure.hpp"
#include "collimate/stats.hpp"

using namespace collimate;
namespace st = collimate::stats;

namespace {

#if defined(__APPLE__)
std::optional<st::Residency> measure_residency(wire::Bytes b, u64 file_bytes) {
  using Clock = std::chrono::steady_clock;
  auto ms_since = [](Clock::time_point t0) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count());
  };
  st::Residency r;
  auto sample = [&r] {
    const std::optional<ProcessState> p = process_state();
    r.counters_ok &= p.has_value();
    r.peak_rss_bytes = p ? p->peak_rss_bytes : 0;
    r.resident_bytes_after = p ? p->resident_bytes : 0;
    return p ? p->usage : Usage{};
  };
  r.file_bytes = file_bytes;
  r.mapped_bytes = b.size();
  std::size_t mlen = sizeof r.memsize_bytes;
  ::sysctlbyname("hw.memsize", &r.memsize_bytes, &mlen, nullptr, 0);

  ::madvise(const_cast<std::byte*>(b.data()), b.size(), MADV_WILLNEED);
  const auto page = static_cast<std::size_t>(::getpagesize());
  const Usage u0 = sample();
  auto t0 = Clock::now();
  for (std::size_t off = 0; off < b.size(); off += page) (void)*static_cast<const volatile std::byte*>(&b[off]);
  r.pretouch_ms = ms_since(t0);
  const Usage u1 = sample();
  r.pretouch = u1 - u0;

  V0Book<> book(st::kLocates);
  t0 = Clock::now();
  const wire::Result res = wire::scan(b, [&]<class M>(const M& m) {
    if constexpr (wire::BookMessage<M>) r.rejected += !wire::project(book, m);
    return true;
  });
  r.replay_ms = ms_since(t0);
  r.replay = sample() - u1;
  r.complete = res.has_value();
  r.frames = res ? *res : res.error().frame;
  return r;
}
#else
std::optional<st::Residency> measure_residency(wire::Bytes, u64) {
  std::fputs("stats: A9 needs proc_pid_rusage (macOS); not measured\n", stderr);
  return std::nullopt;
}
#endif

int decode_failed(const wire::Error& e) {
  std::fprintf(stderr, "stats: decode error at frame %llu offset %llu\n", static_cast<unsigned long long>(e.frame),
               static_cast<unsigned long long>(e.offset));
  return 1;
}

int manifest(wire::Bytes b) {
  std::array<u64, 128> types{};
  const wire::Result r = wire::scan(b, [&]<class M>(const M&) {
    ++types[static_cast<u8>(M::tag)];
    return true;
  });
  if (!r) return decode_failed(r.error());
  std::string hist;
  for (const wire::Spec& s : wire::specs)
    hist += std::format("{}{}={}", hist.empty() ? "" : ",", s.tag, types[static_cast<u8>(s.tag)]);
  std::printf("%zu\t%llu\t%s\n", b.size(), static_cast<unsigned long long>(*r), hist.c_str());
  return 0;
}

void print(const st::Report& r) {
  for (const auto& [key, value] : r.rows) std::printf("%s\t%s\n", key.c_str(), value.c_str());
}

}  // namespace

int main(int argc, char** argv) {
  bool residency = true, manifest_mode = false;
  std::optional<u64> window;
  const char* path = nullptr;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--no-residency") residency = false;
    else if (a == "--manifest") manifest_mode = true;
    else if (a == "--window" && i + 1 < argc) window = std::strtoull(argv[++i], nullptr, 10);
    else if (!path && !a.starts_with("--")) path = argv[i];
    else path = nullptr, i = argc;
  }
  if (!path) {
    std::fputs("usage: stats [--no-residency] FILE\n"
               "       stats --window BYTES FILE\n"
               "       stats --manifest FILE\n",
               stderr);
    return 2;
  }
  const Mapping map(path);
  const wire::Bytes bytes = map.bytes();
  if (manifest_mode) return manifest(bytes);

  std::printf("file\t%s\n", path);
  if (window) {
    const auto r = measure_residency(prefix(bytes, *window), bytes.size());
    if (!r) return 1;
    print(st::report(*r));
    return r->counters_ok && r->frames != 0 && r->complete && r->rejected == 0 ? 0 : 1;
  }
  if (residency)
    if (const auto r = measure_residency(bytes, bytes.size())) print(st::report(*r));

  const st::Facts facts = st::analyze(bytes);
  print(st::report(facts));
  if (facts.decode_error) return decode_failed(*facts.decode_error);
  return facts.rejected ? 1 : 0;
}
