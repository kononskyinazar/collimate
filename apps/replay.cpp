// replay: run one ITCH day through a book.
//   replay --book=v0|v1|v2|v2b|v3|v4 FILE  prints frames, live orders and the digest
//   replay --book=diff FILE            every other book against v0 after every update
#include <algorithm>
#include <cstdio>
#include <string_view>
#include <vector>

#include "collimate/fast_book.hpp"
#include "collimate/mapping.hpp"
#include "collimate/measure.hpp"
#include "collimate/pipeline.hpp"
#include "collimate/verify.hpp"
#include "collimate/wire.hpp"

using namespace collimate;
using ull = unsigned long long;

namespace {

constexpr u64 kWalkEvery = 5'000'000;
constexpr const char* kNames[] = {"v1", "v2", "v2b", "v3", "v4"};
constexpr unsigned kDepth = 4;  // v4

template <class Book>
wire::Result scan_into(wire::Bytes bytes, Book& book, auto&& every_frame) {
  auto rest = [](const auto&) { return true; };
  auto consume = wire::book_consumer(book, rest);
  return wire::scan(bytes, [&](const auto& m) { return consume(m) && every_frame(); });
}

int failed(const wire::Error& e) {
  std::fprintf(stderr, "replay: stopped at frame %llu, offset %llu: %s\n", ull(e.frame), ull(e.offset),
               e.fault == wire::Fault::rejected ? "update rejected or books differ" : "malformed frame");
  return 1;
}

template <class Book>
int run(wire::Bytes bytes, Book book, auto&& scan) {
  const u64 start = ticks();
  const wire::Result r = scan(bytes, book);
  const u64 ns = ticks_to_ns(ticks() - start);
  if (!r) return failed(r.error());
  const bool ok = book.consistent();
  std::size_t live = 0;
  if (ok) book.walk([&](const OrderRow&) { ++live; });
  // Unwarmed and unpinned, page faults included. Not a benchmark (SPEC §7).
  std::printf("frames\t%llu\nlive_orders\t%zu\ndigest\t%016llx\nconsistent\t%d\nrough_ns_per_frame\t%llu\n", ull(*r),
              live, ull(book.sink().value()), ok, ull(*r ? ns / *r : 0));
  if constexpr (requires { book.recenters(); }) std::printf("recenters\t%llu\n", ull(book.recenters()));
  return ok ? 0 : 1;
}

template <class Book>
int run(wire::Bytes bytes, Book book) {
  return run(bytes, std::move(book), [](wire::Bytes b, Book& to) { return scan_into(b, to, [] { return true; }); });
}

// Events that rebuild the failing locate: its live orders, then its last 32 updates.
void dump_history(wire::Bytes bytes, u64 last_frame) {
  auto scan_to = [&](auto on_event) {
    u64 frame = 0;
    EventBook book{on_event};
    (void)scan_into(bytes, book, [&] { return frame++ < last_frame; });
  };
  Event last{};
  scan_to([&](const Event& e) { return last = e, true; });
  std::vector<Event> history;
  scan_to([&](const Event& e) {
    if (e.loc == last.loc) history.push_back(e);
    return true;
  });

  auto print = [](const Event& e) {
    std::printf("  {%llu, %llu, %u, %u, %u, '%c', %u},\n", ull(e.ref), ull(e.aux), e.qty, e.px, e.loc, e.tag, e.flag);
  };
  const std::size_t tail = history.size() - std::min<std::size_t>(history.size(), 32);
  V0Book<> before(std::size_t{last.loc} + 1);
  for (std::size_t i = 0; i < tail; ++i) (void)apply(before, history[i]);
  std::printf("locate %u, live orders, then its last updates:\n", last.loc);
  before.walk([&](const OrderRow& r) { print({r.ref, 0, r.qty, r.price, r.locate, 'A', u8(r.side)}); });
  for (std::size_t i = tail; i < history.size(); ++i) print(history[i]);
}

// Every book behind v4's pipeline. The prefetch stages read the last one, which is v4.
template <class Books>
struct DiffTarget {
  Books& books;
  StreamHash seen;
  u64 updates = 0, walks = 0;
  void prefetch_index(const Event& e) const noexcept { v4().prefetch_index(e); }
  void prefetch_node(const Event& e) const noexcept { v4().prefetch_node(e); }
  void prefetch_neighbours(const Event& e) const noexcept { v4().prefetch_neighbours(e); }
  friend bool apply(DiffTarget& t, const Event& e) {
    t.seen.on(e);
    return t.books.step(e) && (++t.updates % kWalkEvery != 0 || (++t.walks, t.books.walk()));
  }

 private:
  const auto& v4() const noexcept { return books.template book<4>(); }
};

int diff(wire::Bytes bytes) {
  const Caps& c = kDayCaps;
  Lockstep books(c.locates, V1Book<AuditSink>(c), V2Book<AuditSink>(c), V2bBook<AuditSink>(c),
                 V3Book<AuditSink>(c), V3Book<AuditSink>(c));
  DiffTarget<decltype(books)> target{books, {}};
  const wire::Result r = scan_pipelined<kDepth>(bytes, target);
  const bool ok = r && books.walk();
  if (const auto& m = books.mismatch()) {
    std::printf("MISMATCH %s: %s\n", kNames[m->book], m->what);
    // A walk finds damage that the latest update need not have caused.
    if (!std::string_view(m->what).starts_with("walk")) dump_history(bytes, r.error().frame);
  }
  if (!r) return failed(r.error());

  // The pipeline must hand over exactly what a plain scan decodes, in the same order.
  StreamHash decoded;
  EventBook plain{[&](const Event& e) { return decoded.on(e); }};
  const bool in_order = scan_into(bytes, plain, [] { return true; }) == r && decoded.value() == target.seen.value();

  const auto& v0 = books.v0();
  const bool rec = v0.reconciles();
  std::printf("frames\t%llu\nfull_walks\t%llu\nmismatches\t%d\nupdates_in_order\t%d\nv0_violations\t%llu\nshares_reconcile\t%d\n"
              "execs_at_head\t%llu of %llu\nlive_orders\t%zu\ndigest\t%016llx\n",
              ull(*r), ull(target.walks + 1), !ok, in_order, ull(v0.violations().total()), rec, ull(v0.exec_model().at_head),
              ull(v0.exec_model().execs), v0.live_orders(), ull(v0.sink().digest.value()));
  return ok && in_order && v0.violations().total() == 0 && rec ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string_view book = argc == 3 ? argv[1] : "";
  if (!book.starts_with("--book=")) {
    std::fputs("usage: replay --book=v0|v1|v2|v2b|v3|v4|diff FILE\n", stderr);
    return 2;
  }
  const Mapping map(argv[2]);
  const wire::Bytes bytes = map.bytes();
  const std::string_view name = book.substr(7);
  const Caps& c = kDayCaps;
  if (name == "diff") return diff(bytes);
  if (name == "v0") return run(bytes, V0Book<DigestSink>(c.locates));
  if (name == "v1") return run(bytes, V1Book<DigestSink>(c));
  if (name == "v2") return run(bytes, V2Book<DigestSink>(c));
  if (name == "v2b") return run(bytes, V2bBook<DigestSink>(c));
  if (name == "v3") return run(bytes, V3Book<DigestSink>(c));
  if (name == "v4")
    return run(bytes, V3Book<DigestSink>(c), [](wire::Bytes b, auto& to) { return scan_pipelined<kDepth>(b, to); });
  std::fprintf(stderr, "replay: unknown book %s\n", argv[1] + 7);
  return 2;
}
