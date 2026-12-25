// bench: times one book on one window of a trading day (SPEC §7). One variant per process.
//   bench reference BYTES FILE        prints the window's row for bench/reference.tsv (runs v0)
//   bench b1|b2|b3 [options] FILE     b1 decode only, b2 book only, b3 decode and book
//     --book=v0|v1|v2|v2b|v3|v4       b2 and b3
//     --depth=0..31                   v4 prefetch distance, default 8
//     --bytes=N                       window size, which must have a row in the reference file
//     --trials=N                      accepted repetitions, default 5
//     --digest                        keep the state digest inside the timed loop
//     --tails                         b3: also time every batch of 64 frames
//     --counters                      CPU counters (macOS, root)
//     --reference=PATH                default bench/reference.tsv
// Exit: 0 = enough accepted trials, 1 = not, 2 = bad usage or window.
#if defined(__APPLE__)
#include <pthread.h>
#include <sys/sysctl.h>
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <numeric>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "collimate/alloc_count.hpp"
#include "collimate/event.hpp"
#include "collimate/fast_book.hpp"
#include "collimate/mapping.hpp"
#include "collimate/measure.hpp"
#include "collimate/lookahead.hpp"
#if defined(__APPLE__) && defined(__aarch64__)
#include "collimate/pmu_mac.hpp"
#endif

using namespace collimate;
using ull = unsigned long long;

namespace {

constexpr std::size_t kBatch = 64;

[[noreturn]] void die(const std::string& why) {
  std::fprintf(stderr, "bench: %s\n", why.c_str());
  std::exit(2);
}

// B1's work: every field that reaches a book, one wrapping sum each.
struct FieldSums {
  std::array<u64, 7> sum{};  // updates, ref, aux, qty, px, loc, flag
  bool on(const Event& e) noexcept {
    const std::array<u64, 7> x{1, e.ref, e.aux, e.qty, e.px, e.loc, e.flag};
    for (std::size_t i = 0; i < sum.size(); ++i) sum[i] += x[i];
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

// What v0 says about a window. Every trial must reproduce it.
struct Reference {
  u64 bytes = 0, frames = 0, digest = 0, live_orders = 0;
  FieldSums fields;

  std::string row(std::string_view file) const {
    std::ostringstream o;
    o << file << '\t' << bytes << '\t' << frames << '\t' << digest << '\t' << live_orders;
    for (const u64 s : fields.sum) o << '\t' << s;
    return o.str();
  }
  static Reference find(const std::string& path, std::string_view file, u64 bytes) {
    std::ifstream in(path);
    if (!in) die("cannot read " + path);
    for (std::string line; std::getline(in, line);) {
      std::istringstream cells(line);
      std::string name;
      Reference r;
      if (!(cells >> name >> r.bytes >> r.frames >> r.digest >> r.live_orders)) continue;  // the header
      for (u64& s : r.fields.sum) cells >> s;
      if (!cells) die("bad row in " + path);
      if (name == file && r.bytes == bytes) return r;
    }
    die("no row for this file and --bytes in " + path);
  }
};

struct Options {
  std::string_view mode, book = "v3";
  std::string reference = "bench/reference.tsv";
  u64 bytes = 0, depth = kDistance, trials = 5;
  bool digest = false, tails = false, counters = false;
};

#if defined(__APPLE__) && defined(__aarch64__)
class Counters {
 public:
  explicit Counters(bool on) : on_(on) {
    if (!on) return;
    check(session_.open());
    check(session_.start());
  }
  pmu::Counts read() const { return on_ ? *check(session_.read()) : pmu::Counts{}; }
  void still_armed() const {
    if (on_) check(session_.armed());
  }
  static constexpr const auto& names = pmu::event_names;

 private:
  template <class R>
  static R check(R r) {
    if (!r) die("counters: " + r.error().step + " " + r.error().detail + " (they need root)");
    return r;
  }
  bool on_;
  pmu::Session session_;
};
#else
class Counters {
 public:
  explicit Counters(bool on) {
    if (on) die("--counters needs an Apple silicon Mac");
  }
  std::array<u64, 0> read() const { return {}; }
  void still_armed() const {}
  static constexpr std::array<const char*, 0> names{};
};
#endif

struct Bench {
  const Options& opt;
  wire::Bytes window;
  Reference want;
  Counters counters;

  std::vector<std::size_t> batch_ends;  // --tails: exclusive byte offsets
  std::vector<u64> stamps;

  Bench(const Options& o, wire::Bytes w, const Reference& r) : opt(o), window(w), want(r), counters(o.counters) {
    // Reads every byte, so it also pulls the window into memory.
    FieldSums got;
    const auto frames = scan_events(window, [&](const Event& e) { return got.on(e); });
    if (!frames || *frames != want.frames || got != want.fields) die("the window does not match its reference row");
    if (!opt.tails) return;
    std::size_t at = 0;
    for (u64 frame = 0; frame < want.frames; ++frame) {
      at += 2 + wire::detail::load_be<u16>(window.data() + at);
      if ((frame + 1) % kBatch == 0) batch_ends.push_back(at);
    }
    stamps.resize(batch_ends.size() + 1);
  }

  // Runs work(), which returns the units done, until enough trials pass. reset() and
  // correct() are not timed. The first run warms up and is checked but not timed either.
  int run(const char* unit, u64 units, bool may_allocate, auto&& reset, auto&& work, auto&& correct) {
    reset();
    if (work() != units || !correct()) {
      std::fputs("bench: the warm-up gave a wrong result\n", stderr);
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

      const Usage used = before && after ? after->usage - before->usage : Usage{};
      const char* result = !before || !after || t1 <= t0       ? "REJECTED no measurement"
                           : done != units                     ? "REJECTED incomplete"
                           : used.read_from_disk()             ? "REJECTED read from disk"
                           : allocs != 0 && !may_allocate      ? "REJECTED allocated"
                           : !correct()                        ? "REJECTED wrong result"
                                                               : "ok";
      const u64 ns = ticks_to_ns(t1 - t0);
      std::printf("%llu\t%s\t%s\t%llu\t%llu\t%zu", ull(attempt), result, milli(ns, units).c_str(), ull(ns / 1'000'000),
                  ull(used.minor_faults), allocs);
      // Counters start just below 2^64, so only the modular difference is meaningful.
      if (opt.counters)
        for (std::size_t i = 0; i < c0.size(); ++i) std::printf("\t%s", milli(c1[i] - c0[i], units).c_str());
      std::printf("\n");
      std::fflush(stdout);
      if (std::string_view(result) != "ok") continue;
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
      auto at = [&](u64 per_mille) { return ull(ticks_to_ns(batch_ticks[(batch_ticks.size() - 1) * per_mille / 1000])); };
      std::printf("batch_of_64_ns\tp50\t%llu\tp99\t%llu\tp99.9\t%llu\tmax\t%llu\tbatches\t%zu\n", at(500), at(990),
                  at(999), at(1000), batch_ticks.size());
    }
    if (const auto p = process_state()) std::printf("peak_rss_bytes\t%llu\n", ull(p->peak_rss_bytes));
    return 0;
  }

  int decode() {
    FieldSums got;
    return run(
        "frame", want.frames, false, [&] { got = {}; },
        [&] { return scan_events(window, [&](const Event& e) { return got.on(e); }).value_or(0); },
        [&] { return got == want.fields; });
  }

  // Times book, with a Lookahead if ahead is set. reset() returns the book to empty.
  template <class Book>
  int with(Book& book, auto&& reset, bool may_allocate, bool ahead = false) {
    const bool b2 = opt.mode == "b2";
    std::vector<Event> events;
    if (b2) {
      events.reserve(want.fields.sum[0]);
      (void)scan_events(window, [&](const Event& e) { return events.push_back(e), true; });
    }
    auto rest = [](const auto&) { return true; };
    auto consume = wire::book_consumer(book, rest);
    // The units done, or 0 if the book rejected an update.
    auto scan = [&](auto&& each) -> u64 {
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
          Lookahead look(window, book, d);
          return scan([&](const auto& m) {
            look.advance();
            return consume(m);
          });
        }
      }
      if (!b2) return scan(consume);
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
    const int rc = run(b2 ? "update" : "frame", b2 ? events.size() : want.frames, may_allocate, reset, work, correct);
    if constexpr (requires { book.recenters(); }) std::printf("recenters\t%llu\n", ull(book.recenters()));
    return rc;
  }

  template <class S>
  int book_run() {
    const Caps& c = kDayCaps;
    if (opt.book == "v0") {
      V0Book<S> book(c.locates);
      return with(book, [&] { book = V0Book<S>(c.locates); }, true);
    }
    auto fast = [&]<class Book>(Book book, bool may_allocate = false, bool ahead = false) {
      return with(book, [&] {
        book.clear();
        book.sink() = {};
      }, may_allocate, ahead);
    };
    if (opt.book == "v1") return fast(V1Book<S>(c), true);
    if (opt.book == "v2") return fast(V2Book<S>(c));
    if (opt.book == "v2b") return fast(V2bBook<S>(c));
    if (opt.book == "v3") return fast(V3Book<S>(c));
    if (opt.book == "v4") return fast(V3Book<S>(c), false, true);
    die("unknown book");
  }
};

int make_reference(wire::Bytes bytes, std::string_view file) {
  Reference r;
  r.bytes = bytes.size();
  V0Book<> book(kDayCaps.locates);
  const auto frames = scan_events(bytes, [&](const Event& e) { return r.fields.on(e) && apply(book, e); });
  if (!frames) die("v0 rejected the window");
  r.frames = *frames;
  r.live_orders = book.live_orders();
  r.digest = walk_digest(book);
  std::printf("%s\n", r.row(file).c_str());
  return 0;
}

u64 number(std::string_view s) {
  u64 x = 0;
  const auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), x);
  if (err != std::errc{} || end != s.data() + s.size() || x == 0) {
    if (s != "0") die("bad number: " + std::string(s));
  }
  return x;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) die("usage: bench reference BYTES FILE | bench b1|b2|b3 [options] FILE");
  const std::string_view path = argv[argc - 1];
  const std::string_view file = path.substr(path.rfind('/') + 1);
  const Mapping map(argv[argc - 1]);
  Options o{.mode = argv[1]};
  if (o.mode == "reference" && argc == 4) return make_reference(prefix(map.bytes(), number(argv[2])), file);
  if (o.mode != "b1" && o.mode != "b2" && o.mode != "b3") die("unknown mode");
  for (int i = 2; i < argc - 1; ++i) {
    const std::string_view a = argv[i];
    auto value = [&](std::string_view key, auto&& set) { return a.starts_with(key) && (set(a.substr(key.size())), true); };
    if (a == "--digest") o.digest = true;
    else if (a == "--tails") o.tails = true;
    else if (a == "--counters") o.counters = true;
    else if (!value("--book=", [&](auto v) { o.book = v; }) && !value("--depth=", [&](auto v) { o.depth = number(v); }) &&
             !value("--bytes=", [&](auto v) { o.bytes = number(v); }) &&
             !value("--trials=", [&](auto v) { o.trials = number(v); }) &&
             !value("--reference=", [&](auto v) { o.reference = v; }))
      die("unknown option " + std::string(a));
  }
  if (o.tails && o.mode != "b3") die("--tails needs b3");
  if (o.depth > 31) die("--depth must be at most 31");
  if (o.trials == 0) die("--trials must be at least 1");
  if (o.bytes > map.bytes().size()) die("--bytes is larger than the file");
#if defined(__APPLE__)
  // macOS has no pinning. This asks for the performance cores (SPEC §3).
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  u64 memory = 0;
  std::size_t n = sizeof memory;
  ::sysctlbyname("hw.memsize", &memory, &n, nullptr, 0);
  if (o.bytes + (u64{6} << 30) > memory) die("the window leaves less than 6 GiB for the books and the system");
#endif
  const Reference want = Reference::find(o.reference, file, o.bytes);
  Bench bench(o, map.bytes().first(o.bytes), want);
  std::printf("run\t%.*s\tbook\t%s\tdepth\t%s\tdigest\t%d\tframes\t%llu\tupdates\t%llu\n", int(o.mode.size()),
              o.mode.data(), o.mode == "b1" ? "-" : std::string(o.book).c_str(),
              o.book == "v4" ? std::to_string(o.depth).c_str() : "-", o.digest, ull(want.frames),
              ull(want.fields.sum[0]));
  if (o.mode == "b1") return bench.decode();
  return o.digest ? bench.book_run<DigestSink>() : bench.book_run<NullSink>();
}
