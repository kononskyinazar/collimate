// stats: the W1 evidence for SPEC §6 assumptions A1–A9 on one ITCH day.
//
//   stats [--no-residency] [--tsv PATH] FILE   report, optional key\tvalue TSV
//   stats --window BYTES FILE                  A9 only, on the file's first BYTES
//   stats --manifest FILE                      bytes\tframes\thistogram (fetch.sh)
//
// A9 runs first in the same process: pre-touch the whole read-only mapping,
// then a plain scan + V0Book replay with no stats collectors, so the fault
// deltas belong to the workload the headline will time, not to this tool.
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
#include <vector>

#include "collimate/stats.hpp"

using namespace collimate;
namespace st = collimate::stats;

namespace {

class Mapping {
 public:
  explicit Mapping(const char* path) {
    const int fd = ::open(path, O_RDONLY);
    if (fd < 0) fail(path);
    struct stat sb{};
    if (::fstat(fd, &sb) != 0) fail(path);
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

u64 ms_since(std::chrono::steady_clock::time_point t0) {
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
}

#if defined(__APPLE__)
st::Usage sample(bool& ok) {
  rusage ru{};
  rusage_info_v4 ri{};
  ok = ::getrusage(RUSAGE_SELF, &ru) == 0 &&
       ::proc_pid_rusage(::getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri)) == 0 && ok;
  return {static_cast<u64>(ru.ru_majflt), ri.ri_pageins, ri.ri_diskio_bytesread};
}

u64 resident_bytes() {
  rusage_info_v4 ri{};
  ::proc_pid_rusage(::getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ri));
  return ri.ri_resident_size;
}

u64 memsize() {
  u64 m = 0;
  std::size_t len = sizeof m;
  ::sysctlbyname("hw.memsize", &m, &len, nullptr, 0);
  return m;
}

// The longest whole-frame prefix of at most `limit` bytes. A budget that
// covers the file cuts nothing, so a frame truncated at EOF reaches the scan.
wire::Bytes prefix(wire::Bytes b, u64 limit) {
  if (limit >= b.size()) return b;
  std::size_t off = 0;
  while (off + 2 <= b.size()) {
    const std::size_t next =
        off + 2 + (std::to_integer<std::size_t>(b[off]) << 8 | std::to_integer<std::size_t>(b[off + 1]));
    if (next > limit || next > b.size()) break;
    off = next;
  }
  return b.first(off);
}

// Byte offset of every chunk-th frame, plus the end; the replay sees frame
// ordinals only.
std::vector<u64> chunk_offsets(wire::Bytes b, u64 chunk) {
  std::vector<u64> out{0};
  u64 frame = 0;
  for (std::size_t off = 0; off + 2 <= b.size();) {
    off += 2 + (std::to_integer<std::size_t>(b[off]) << 8 | std::to_integer<std::size_t>(b[off + 1]));
    if (++frame % chunk == 0 || off >= b.size()) out.push_back(off);
  }
  return out;
}

volatile u64 touched_sum;  // keeps the pre-touch reads observable

st::Residency measure_residency(wire::Bytes b, u64 file_bytes) {
  constexpr u64 kChunk = u64(1) << 20;
  st::Residency r;
  r.file_bytes = file_bytes;
  r.mapped_bytes = b.size();
  r.page_bytes = static_cast<u64>(::getpagesize());
  r.memsize_bytes = memsize();
  r.chunk_frames = kChunk;

  ::madvise(const_cast<std::byte*>(b.data()), b.size(), MADV_WILLNEED);
  const st::Usage u0 = sample(r.counters_ok);
  auto t0 = std::chrono::steady_clock::now();
  u64 touch = 0;
  for (std::size_t off = 0; off < b.size(); off += r.page_bytes) touch += std::to_integer<u64>(b[off]);
  touched_sum = touch;
  r.pretouch_ms = ms_since(t0);
  const st::Usage u1 = sample(r.counters_ok);
  r.pretouch = u1 - u0;

  std::vector<st::Usage> marks;
  marks.reserve(b.size() / (kChunk * 16) + 16);
  marks.push_back(u1);
  u64 walkable = b.size();
  {
    const auto book = std::make_unique<V0Book<>>(st::kLocates);
    u64 n = 0;
    auto consume = [&]<class M>(const M& m) -> bool {
      if constexpr (wire::BookMessage<M>) r.rejected += !wire::project(*book, m);
      if (++n % kChunk == 0) marks.push_back(sample(r.counters_ok));
      return true;
    };
    t0 = std::chrono::steady_clock::now();
    const wire::Result res = wire::scan(b, consume);
    r.replay_ms = ms_since(t0);
    if (n % kChunk != 0) marks.push_back(sample(r.counters_ok));
    r.complete = res.has_value();
    if (!res) walkable = res.error().offset;
    r.frames = res.value_or(n);
  }
  r.replay = marks.back() - u1;

  // Walk only the decoded prefix: a frame truncated at EOF is not walkable.
  const std::vector<u64> offsets = chunk_offsets(b.first(static_cast<std::size_t>(walkable)), kChunk);
  r.chunks = marks.size() - 1;
  u64 start = 0;
  for (u64 i = 0; i < r.chunks; ++i) {
    if (!(marks[i + 1] - marks[i]).clean()) {
      start = i + 1;
      continue;
    }
    ++r.clean_chunks;
    const u64 first = start * kChunk, end = std::min((i + 1) * kChunk, r.frames);
    if (end - first > r.largest_clean.frames)
      r.largest_clean = {first, end - first, offsets[start], offsets[i + 1] - offsets[start]};
  }

  rusage ru{};
  ::getrusage(RUSAGE_SELF, &ru);
  r.peak_rss_bytes = static_cast<u64>(ru.ru_maxrss);  // bytes on macOS
  r.resident_bytes_after = resident_bytes();
  return r;
}
#endif

int manifest(wire::Bytes b) {
  std::array<u64, 128> types{};
  const wire::Result r = wire::scan(b, [&]<class M>(const M&) {
    ++types[static_cast<u8>(M::tag)];
    return true;
  });
  if (!r) {
    std::fprintf(stderr, "stats: decode error at frame %llu offset %llu\n",
                 static_cast<unsigned long long>(r.error().frame), static_cast<unsigned long long>(r.error().offset));
    return 1;
  }
  std::string hist;
  for (const wire::Spec& s : wire::specs)
    hist += std::format("{}{}={}", hist.empty() ? "" : ",", s.tag, types[static_cast<u8>(s.tag)]);
  std::printf("%zu\t%llu\t%s\n", b.size(), static_cast<unsigned long long>(*r), hist.c_str());
  return 0;
}

void print(const std::vector<st::Finding>& table, const char* path) {
  std::printf("collimate stats: %s\n\n", path);
  for (const st::Finding& f : table)
    std::printf("  %-13s %-10s %s\n", f.id.c_str(), std::string(st::name(f.verdict)).c_str(), f.claim.c_str());
  for (const st::Finding& f : table) {
    std::printf("\n[%s] %s: %s\n", f.id.c_str(), std::string(st::name(f.verdict)).c_str(), f.claim.c_str());
    for (const st::Number& n : f.numbers)
      std::printf("  %-36s %llu\n", n.key.c_str(), static_cast<unsigned long long>(n.value));
    for (const std::string& s : f.notes) std::printf("  - %s\n", s.c_str());
  }
}

bool write_tsv(const std::vector<st::Finding>& table, const char* path, const char* input) {
  FILE* out = std::fopen(path, "w");
  if (!out) return false;
  std::fprintf(out, "file\t%s\n", input);
  for (const st::Finding& f : table) {
    std::fprintf(out, "%s.verdict\t%s\n", f.id.c_str(), std::string(st::name(f.verdict)).c_str());
    for (const st::Number& n : f.numbers)
      std::fprintf(out, "%s\t%llu\n", n.key.c_str(), static_cast<unsigned long long>(n.value));
  }
  return std::fclose(out) == 0;
}

}  // namespace

int main(int argc, char** argv) {
  bool residency = true, manifest_mode = false;
  std::optional<u64> window;
  const char* tsv = nullptr;
  const char* path = nullptr;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--no-residency")
      residency = false;
    else if (a == "--manifest")
      manifest_mode = true;
    else if (a == "--tsv" && i + 1 < argc)
      tsv = argv[++i];
    else if (a == "--window" && i + 1 < argc)
      window = std::strtoull(argv[++i], nullptr, 10);
    else if (!path && !a.starts_with("--"))
      path = argv[i];
    else
      path = nullptr, i = argc;
  }
  if (!path) {
    std::fputs("usage: stats [--no-residency] [--tsv PATH] FILE\n       stats --window BYTES [--tsv PATH] FILE\n"
               "       stats --manifest FILE\n",
               stderr);
    return 2;
  }
  const Mapping map(path);
  if (manifest_mode) return manifest(map.bytes());
#if defined(__APPLE__)
  if (window) {
    st::Facts facts;
    facts.residency = measure_residency(prefix(map.bytes(), *window), map.bytes().size());
    std::vector<st::Finding> table = st::findings(facts);
    std::erase_if(table, [](const st::Finding& f) { return f.id != "A9"; });
    print(table, path);
    if (tsv && !write_tsv(table, tsv, path)) return 2;
    const st::Residency& r = *facts.residency;
    return r.counters_ok && r.frames != 0 && r.complete && r.rejected == 0 ? 0 : 1;
  }
#endif

  std::optional<st::Residency> res;
#if defined(__APPLE__)
  if (residency) res = measure_residency(map.bytes(), map.bytes().size());
#else
  if (residency) std::fputs("stats: A9 needs proc_pid_rusage (macOS); not measured\n", stderr);
#endif

  const auto t0 = std::chrono::steady_clock::now();
  st::Facts facts = st::analyze(map.bytes());
  const u64 stats_ms = ms_since(t0);
  facts.residency = res;

  std::vector<st::Finding> table = st::findings(facts);
  st::Finding& rt = table.emplace_back(st::Finding{"runtime", "wall time of this run", st::Verdict::info, {}, {}});
  rt.numbers = {{"runtime.stats_pass_ms", stats_ms},
                {"runtime.stats_pass_ns_per_frame", facts.frames ? stats_ms * 1'000'000 / facts.frames : 0}};
  if (res)
    rt.numbers.push_back({"runtime.v0_replay_ns_per_frame", res->frames ? res->replay_ms * 1'000'000 / res->frames : 0});
  rt.notes.push_back("stats pass = scan + V0Book + collectors; v0 replay = scan + V0Book (the A9 phase)");

  print(table, path);
  if (tsv && !write_tsv(table, tsv, path)) {
    std::fprintf(stderr, "stats: cannot write %s\n", tsv);
    return 2;
  }
  if (facts.rejected)
    std::fprintf(stderr, "stats: v0 rejected %llu book messages\n", static_cast<unsigned long long>(facts.rejected));
  return facts.decode_error || facts.rejected ? 1 : 0;
}
