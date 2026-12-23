// stats: W1 evidence for SPEC §6 assumptions A1..A9 on one ITCH day, as TSV on stdout.
//   stats [--no-residency] FILE
//   stats --window BYTES FILE    A9 only, on the first BYTES of FILE
//   stats --manifest FILE        one data/MANIFEST.tsv row body, for scripts/fetch.sh
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/sysctl.h>
#endif

#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <optional>
#include <string>

#include "collimate/stats.hpp"

using namespace collimate;
namespace st = collimate::stats;

namespace {

class Mapping {
 public:
  explicit Mapping(const char* path) {
    const int fd = ::open(path, O_RDONLY);
    struct stat sb{};
    if (fd < 0 || ::fstat(fd, &sb) != 0) fail(path);
    n_ = static_cast<std::size_t>(sb.st_size);
    if (n_ != 0) {
      void* p = ::mmap(nullptr, n_, PROT_READ, MAP_SHARED, fd, 0);
      if (p == MAP_FAILED) fail(path);
      p_ = static_cast<const std::byte*>(p);
    }
    ::close(fd);
  }
  ~Mapping() {
    if (p_) ::munmap(const_cast<std::byte*>(p_), n_);
  }
  Mapping(const Mapping&) = delete;
  Mapping& operator=(const Mapping&) = delete;
  wire::Bytes bytes() const noexcept { return {p_, n_}; }

 private:
  [[noreturn]] static void fail(const char* path) {
    std::fprintf(stderr, "stats: %s: %s\n", path, std::strerror(errno));
    std::exit(2);
  }
  const std::byte* p_ = nullptr;
  std::size_t n_ = 0;
};

// Whole frames within `limit` bytes. Bytes past the limit are never read; a
// decode error inside it keeps the whole input, so the replay reaches it and fails.
wire::Bytes prefix(wire::Bytes b, u64 limit) {
  if (limit >= b.size()) return b;
  const wire::Bytes cut = b.first(static_cast<std::size_t>(limit));
  const wire::Result r = wire::scan(cut, [](const auto&) { return true; });
  if (r) return cut;
  return r.error().fault == wire::Fault::truncated ? cut.first(static_cast<std::size_t>(r.error().offset)) : b;
}

#if defined(__APPLE__)
std::optional<st::Residency> measure_residency(wire::Bytes b, u64 file_bytes) {
  using Clock = std::chrono::steady_clock;
  auto ms_since = [](Clock::time_point t0) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count());
  };
  st::Residency r;
  auto sample = [&r] {
    rusage ru{};
    rusage_info_v4 ri{};
    if (::getrusage(RUSAGE_SELF, &ru) != 0 ||
        ::proc_pid_rusage(::getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri)) != 0)
      r.counters_ok = false;
    r.peak_rss_bytes = static_cast<u64>(ru.ru_maxrss);
    r.resident_bytes_after = ri.ri_resident_size;
    return st::Usage{static_cast<u64>(ru.ru_majflt), ri.ri_pageins, ri.ri_diskio_bytesread};
  };
  r.file_bytes = file_bytes;
  r.mapped_bytes = b.size();
  std::size_t mlen = sizeof r.memsize_bytes;
  ::sysctlbyname("hw.memsize", &r.memsize_bytes, &mlen, nullptr, 0);

  ::madvise(const_cast<std::byte*>(b.data()), b.size(), MADV_WILLNEED);
  const auto page = static_cast<std::size_t>(::getpagesize());
  const st::Usage u0 = sample();
  auto t0 = Clock::now();
  for (std::size_t off = 0; off < b.size(); off += page) (void)*static_cast<const volatile std::byte*>(&b[off]);
  r.pretouch_ms = ms_since(t0);
  const st::Usage u1 = sample();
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
