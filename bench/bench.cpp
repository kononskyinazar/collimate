#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "collimate/alloc_count.hpp"
#include "collimate/event.hpp"
#include "collimate/fast_book.hpp"
#include "collimate/lookahead.hpp"
#include "collimate/mapping.hpp"
#include "collimate/measure.hpp"
#include "collimate/sharded.hpp"
#if defined(__APPLE__) && defined(__aarch64__)
#include "collimate/pmu_mac.hpp"
#endif

using namespace collimate;
using ull = unsigned long long;

namespace {

constexpr std::size_t kBatch = 64;

[[noreturn]] void die(const std::string& why) {
  throw std::runtime_error(why);  // not exit, so that ~Session gives the CPU counters back
}

u64 parse_u64(std::string_view s) {
  u64 x = 0;
  const auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), x);
  if (err != std::errc{} || end != s.data() + s.size()) die("bad number: " + std::string(s));
  return x;
}

// B1's work: one wrapping sum per field that reaches a book.
struct FieldSums {
  std::array<u64, 7> sum{};  // updates, ref, aux, qty, px, loc, flag
  bool on(const Event& e) noexcept {
    const std::array<u64, 7> v{1, e.ref, e.aux, e.qty, e.px, e.loc, e.flag};
    for (std::size_t i = 0; i < v.size(); ++i) sum[i] += v[i];
    return true;
  }
  bool operator==(const FieldSums&) const = default;
};

template <class F>
wire::Result scan_events(wire::Bytes bytes, F&& f) {
  EventBook book{f};
  auto rest = [](const auto&) { return true; };
  return wire::scan(bytes, wire::book_consumer(book, rest));
}

// Identifies a window. Reading every byte also pulls it into memory.
u64 hash_of(wire::Bytes b) noexcept {
  u64 h = b.size();
  for (std::size_t i = 0; i < b.size(); i += 8) {
    u64 word = 0;
    std::memcpy(&word, &b[i], std::min<std::size_t>(8, b.size() - i));
    h = (std::rotl(h, 23) ^ word) * 0x9E3779B97F4A7C15ull;
  }
  return h;
}

// What v0 says about a window. Every trial must reproduce it.
struct Reference {
  u64 bytes = 0, hash = 0, frames = 0, digest = 0, live_orders = 0;
  FieldSums fields;

  static Reference find(const std::string& path, std::string_view file, u64 bytes) {
    std::ifstream in(path);
    if (!in) die("cannot read " + path);
    for (std::string line; std::getline(in, line);) {
      std::istringstream cells(line);
      std::string name;
      Reference r;
      if (!(cells >> name >> r.bytes >> r.hash >> r.frames >> r.digest >> r.live_orders)) continue;  // the header
      for (u64& s : r.fields.sum) cells >> s;
      if (!cells) die("bad row in " + path);
      if (name == file && r.bytes == bytes) return r;
    }
    die("no row for this file and --bytes in " + path);
  }
};

struct Options {
  std::string_view mode;
  const char* book = "v3";
  std::string reference = "bench/reference.tsv";
  u64 bytes = 0, depth = kDistance, trials = 5, shards = 3;
  bool digest = false, tails = false, counters = false;
};

struct Counters {
#if defined(__APPLE__) && defined(__aarch64__)
  static constexpr const auto& names = pmu::event_names;
  bool on_;
  pmu::Session session_;

  explicit Counters(bool on) : on_(on) {
    if (!on) return;
    check(session_.open());
    check(session_.start());
  }
  pmu::Counts read() const { return on_ ? *check(session_.read()) : pmu::Counts{}; }
  void still_armed() const {
    if (on_) check(session_.armed());
  }
  template <class R>
  static R check(R r) {
    if (!r) die("counters: " + r.error().step + " " + r.error().detail + " (needs root)");
    return r;
  }
#else
  static constexpr std::array<const char*, 0> names{};
  explicit Counters(bool on) {
    if (on) die("--counters needs an Apple silicon Mac");
  }
  std::array<u64, 0> read() const { return {}; }
  void still_armed() const {}
#endif
};

struct Bench {
  const Options& opt;
  wire::Bytes window;
  Reference want;
  Counters counters;
  std::vector<std::size_t> batch_ends;  // --tails: exclusive byte offsets
  std::vector<u64> stamps;

  Bench(const Options& o, wire::Bytes w, const Reference& r) : opt(o), window(w), want(r), counters(o.counters) {
    if (hash_of(window) != want.hash) die("the window does not match its reference row");
    if (!opt.tails) return;
    // The loop below trusts the frame lengths and the count.
    if (wire::scan(window, [](const auto&) { return true; }) != wire::Result(want.frames)) die("wrong frame count");
    std::size_t at = 0;
    for (u64 frame = 0; frame < want.frames; ++frame) {
      at += 2u + wire::detail::load_be<u16>(window.data() + at);
      if ((frame + 1) % kBatch == 0) batch_ends.push_back(at);
    }
    stamps.resize(batch_ends.size() + 1);
  }

  // Frames done, or 0 if the book rejected an update.
  template <class Each>
  u64 scan_window(Each&& each) {
    if (!opt.tails) return wire::scan(window, each).value_or(0);
    u64 frames = 0;
    std::size_t from = 0;
    stamps[0] = ticks();
    for (std::size_t i = 0; i < batch_ends.size(); ++i) {
      const auto r = wire::scan(window.subspan(from, batch_ends[i] - from), each);
      if (!r) return 0;
      frames += *r;
      from = batch_ends[i];
      stamps[i + 1] = ticks();
    }
    const auto r = wire::scan(window.subspan(from), each);
    return r ? frames + *r : 0;
  }

  // Runs work(), which returns the units done, until enough trials pass. reset() and
  // correct() are not timed. The first run warms up and is checked but not timed either.
  int run(const char* unit, u64 units, bool may_allocate, auto&& reset, auto&& work, auto&& correct) {
    if (units == 0) die("the window has no work to time");
    reset();
    if (work() != units || !correct()) {
      std::fputs("bench: warm-up gave a wrong result\n", stderr);
      return 1;
    }
    std::printf("trial\tresult\tns_per_%s\tms\tminor_faults\tallocations", unit);
    if (opt.counters)
      for (const char* n : counters.names) std::printf("\t%s", n);
    std::printf("\n");

    std::vector<u64> picos;
    std::vector<u32> batch_ticks;
    for (u64 attempt = 1; attempt <= 2 * opt.trials && picos.size() < opt.trials; ++attempt) {
      reset();
      const auto before = process_state();
      const std::size_t allocated = allocations;
      const auto c0 = counters.read();
      const u64 t0 = ticks();
      const u64 done = work();
      const u64 t1 = ticks();
      const auto c1 = counters.read();
      const std::size_t allocs = allocations - allocated;
      const auto after = process_state();
      counters.still_armed();

      const Trial trial{.measured = before && after && t1 > t0,
                        .complete = done == units,
                        .correct = done == units && correct(),
                        .used = before && after ? after->usage - before->usage : Usage{},
                        .forbidden_allocations = may_allocate ? 0 : allocs};
      const char* rejected = trial.rejected();
      const u64 ns = t1 > t0 ? ticks_to_ns(t1 - t0) : 0;
      std::printf("%llu\t%s%s\t%s\t%llu\t%llu\t%zu", ull(attempt), rejected ? "REJECTED " : "", rejected ? rejected : "ok",
                  milli(ns, units).c_str(), ull(ns / 1'000'000), ull(trial.used.minor_faults), allocs);
      // Counters start just below 2^64, so only the modular difference is meaningful.
      if (opt.counters)
        for (std::size_t i = 0; i < c0.size(); ++i) std::printf("\t%s", milli(c1[i] - c0[i], units).c_str());
      std::printf("\n");
      std::fflush(stdout);
      // Not a bad measurement but a bug, so another trial must not hide it.
      if (!trial.correct) {
        std::printf("summary\tFAILED\twrong result\n");
        return 1;
      }
      if (rejected) continue;
      picos.push_back(ns * 1000 / units);
      for (std::size_t i = 1; i < stamps.size(); ++i) batch_ticks.push_back(u32(stamps[i] - stamps[i - 1]));
    }
    if (picos.size() < opt.trials) {
      std::printf("summary\tFAILED\t%zu of %llu trials accepted\n", picos.size(), ull(opt.trials));
      return 1;
    }
    std::ranges::sort(picos);
    std::printf("summary\tmedian\t%s\tmin\t%s\tmax\t%s\tns_per_%s\n", milli(picos[picos.size() / 2], 1000).c_str(),
                milli(picos.front(), 1000).c_str(), milli(picos.back(), 1000).c_str(), unit);
    if (!batch_ticks.empty()) {
      std::ranges::sort(batch_ticks);
      auto at = [&](u64 pm) { return ull(ticks_to_ns(batch_ticks[(batch_ticks.size() - 1) * pm / 1000])); };
      std::printf("batch_of_64_ns\tp50\t%llu\tp99\t%llu\tp99.9\t%llu\tmax\t%llu\tbatches\t%zu\n", at(500), at(990),
                  at(999), at(1000), batch_ticks.size());
    }
    if (const auto p = process_state()) std::printf("peak_rss_bytes\t%llu\n", ull(p->peak_rss_bytes));
    return 0;
  }

  // ahead makes v3 into v4.
  template <class Book>
  int time_book(bool may_allocate = false, bool ahead = false) {
    Book book = [] {
      if constexpr (requires { Book(kDayCaps); }) return Book(kDayCaps);
      else return Book(kDayCaps.locates);
    }();
    const bool b2 = opt.mode == "b2";
    std::vector<Event> events;
    if (b2) {
      events.reserve(want.fields.sum[0]);
      const auto r = scan_events(window, [&](const Event& e) { return events.push_back(e), true; });
      if (!r || events.size() != want.fields.sum[0]) die("the window does not decode to its reference row");
    }
    auto rest = [](const auto&) { return true; };
    auto consume = wire::book_consumer(book, rest);
    auto reset = [&] {
      if constexpr (requires { book.clear(); }) {
        book.clear();
        book.sink() = {};
      } else {
        book = Book(kDayCaps.locates);
      }
    };
    auto work = [&]() -> u64 {
      const std::size_t d = opt.depth, n = events.size();
      if constexpr (requires { book.prefetch_order(u64{}); }) {
        if (ahead && b2) {
          for (std::size_t i = 0; i < n; ++i) {
            book.prefetch_index(events[std::min(i + 2 * d, n - 1)].ref);
            book.prefetch_order(events[std::min(i + d, n - 1)].ref);
            if (!apply(book, events[i])) return 0;
          }
          return n;
        }
        if (ahead) {
          if (!opt.tails && d == kDistance) return scan_ahead(window, book, consume).value_or(0);  // as v5 calls it
          if (!opt.tails) return scan_ahead(window, book, consume, d).value_or(0);
          u64 frame = 0;
          stamps[0] = ticks();
          return scan_ahead(window, book, [&](const auto& m) {
            const bool ok = consume(m);
            if (++frame % kBatch == 0) stamps[frame / kBatch] = ticks();
            return ok;
          }, d).value_or(0);
        }
      }
      if (!b2) return scan_window(consume);
      for (const Event& e : events)
        if (!apply(book, e)) return 0;
      return n;
    };
    auto correct = [&] {
      u64 live = 0;
      book.walk([&](const OrderRow&) { ++live; });
      bool ok = live == want.live_orders && walk_digest(book) == want.digest;
      if constexpr (requires { book.sink().value(); }) ok = ok && book.sink().value() == want.digest;
      return ok;
    };
    const int rc = run(b2 ? "update" : "frame", b2 ? want.fields.sum[0] : want.frames, may_allocate, reset, work, correct);
    if constexpr (requires { book.recenters(); }) std::printf("recenters\t%llu\n", ull(book.recenters()));
    return rc;
  }

  // B4: from the first frame routed until the last worker finishes.
  template <class S>
  int time_shards() {
    const u32 n = u32(opt.shards);
    const u32 parts = default_partitions(n);
    Sharded<ShardBook<S>> v5(n, parts, [&](u32 p) { return shard_book<S>(kDayCaps, p, parts); });
    auto correct = [&] {
      u64 live = 0, digest = 0;
      for (u32 s = 0; s < v5.size(); ++s) {
        v5.book(s).walk([&](const OrderRow&) { ++live; });
        const u64 walked = walk_digest(v5.book(s));
        if constexpr (requires { v5.book(s).sink().value(); })
          if (v5.book(s).sink().value() != walked) return false;
        digest += walked;
      }
      return live == want.live_orders && digest == want.digest;
    };
    const int rc = run("frame", want.frames, false, [&] { v5.clear(); }, [&] { return v5.run(window).value_or(0); }, correct);
    std::printf("threads\t%u\tpartitions\t%u\tframes_per_partition", n + 1, parts);
    for (u32 s = 0; s < v5.size(); ++s) std::printf("\t%llu", ull(v5.frames(s)));
    std::printf("\n");
    return rc;
  }

  template <class S>
  int book_run() {
    if (opt.mode == "b4") return time_shards<S>();
    const std::string_view b = opt.book;
    if (b == "v0") return time_book<V0Book<S>>(true);
    if (b == "v1") return time_book<V1Book<S>>(true);
    if (b == "v2") return time_book<V2Book<S>>();
    if (b == "v2b") return time_book<V2bBook<S>>();
    if (b == "v3") return time_book<V3Book<S>>();
    if (b == "v4") return time_book<V3Book<S>>(false, true);
    die("unknown book");
  }
};

int make_reference(wire::Bytes bytes, std::string_view file) {
  FieldSums fields;
  V0Book<> book(kDayCaps.locates);
  const auto frames = scan_events(bytes, [&](const Event& e) { return fields.on(e) && apply(book, e); });
  if (!frames) die("v0 rejected the window");
  std::printf("%.*s\t%zu\t%llu\t%llu\t%llu\t%zu", int(file.size()), file.data(), bytes.size(), ull(hash_of(bytes)),
              ull(*frames), ull(walk_digest(book)), book.live_orders());
  for (const u64 s : fields.sum) std::printf("\t%llu", ull(s));
  std::printf("\n");
  return 0;
}

}  // namespace

int main(int argc, char** argv) try {
  constexpr const char* kUsage = "usage: bench reference BYTES FILE | bench b1|b2|b3|b4 [options] FILE";
  if (argc < 3) die(kUsage);
  const std::string_view path = argv[argc - 1];
  const std::string_view file = path.substr(path.rfind('/') + 1);
  const Mapping map(argv[argc - 1]);
  Options o{.mode = argv[1]};
  if (o.mode == "b4") o.book = "v5";
  if (o.mode == "reference") {
    if (argc != 4) die(kUsage);
    return make_reference(prefix(map.bytes(), parse_u64(argv[2])), file);
  }
  if (o.mode != "b1" && o.mode != "b2" && o.mode != "b3" && o.mode != "b4") die("unknown mode");
  for (int i = 2; i < argc - 1; ++i) {
    const std::string_view a = argv[i];
    if (a == "--digest") o.digest = true;
    else if (a == "--tails") o.tails = true;
    else if (a == "--counters") o.counters = true;
    else if (a.starts_with("--book=")) o.book = argv[i] + 7;
    else if (a.starts_with("--depth=")) o.depth = parse_u64(a.substr(8));
    else if (a.starts_with("--bytes=")) o.bytes = parse_u64(a.substr(8));
    else if (a.starts_with("--shards=")) o.shards = parse_u64(a.substr(9));
    else if (a.starts_with("--trials=")) o.trials = parse_u64(a.substr(9));
    else if (a.starts_with("--reference=")) o.reference = a.substr(12);
    else die("unknown option " + std::string(a));
  }
  if (o.digest && o.mode == "b1") die("--digest needs b2, b3 or b4");
  if (o.tails && o.mode != "b3") die("--tails needs b3");
  if (o.depth > 31) die("--depth must be at most 31");
  if (o.mode == "b4") {
    if (std::string_view(o.book) != "v5" || o.depth != kDistance) die("b4 takes no --book or --depth");
    if (o.counters) die("--counters sees one thread, so it cannot measure b4");
    if (o.shards == 0 || o.shards > 16) die("--shards must be 1 to 16");
  }
  if (o.trials == 0) die("--trials must be at least 1");
  if (o.bytes > map.bytes().size()) die("--bytes exceeds file size");
  const Reference want = Reference::find(o.reference, file, o.bytes);
  ask_for_fast_core();
#if defined(__APPLE__)
  u64 memory = 0;
  std::size_t n = sizeof memory;
  ::sysctlbyname("hw.memsize", &memory, &n, nullptr, 0);
  const u64 events = o.mode == "b2" ? want.fields.sum[0] * sizeof(Event) : 0;
  if (o.bytes + events + (u64{6} << 30) > memory) die("the window leaves less than 6 GiB for the books and the system");
#endif
  Bench bench(o, map.bytes().first(o.bytes), want);
  const std::string depth_str = std::string_view(o.book) == "v4" || o.mode == "b4" ? std::to_string(o.depth) : "-";
  std::printf("run\t%.*s\tbook\t%s\tdepth\t%s\tdigest\t%d\tframes\t%llu\tupdates\t%llu\tbytes\t%llu\thash\t%016llx\n", int(o.mode.size()),
              o.mode.data(), o.mode == "b1" ? "-" : o.book, depth_str.c_str(), o.digest, ull(want.frames),
              ull(want.fields.sum[0]), ull(want.bytes), ull(want.hash));
  if (o.mode == "b1") {
    FieldSums got;
    return bench.run(
        "frame", want.frames, false, [&] { got = {}; },
        [&] { return scan_events(bench.window, [&](const Event& e) { return got.on(e); }).value_or(0); },
        [&] { return got == want.fields; });
  }
  return o.digest ? bench.book_run<DigestSink>() : bench.book_run<NullSink>();
} catch (const std::exception& e) {
  std::fprintf(stderr, "bench: %s\n", e.what());
  return 2;
}
