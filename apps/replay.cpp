// replay: run one ITCH day through a book.
//   replay --book=v0|v1|v2|v2b FILE    prints frames, live orders and the digest
//   replay --book=diff FILE            v1, v2 and v2b against v0 after every update
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string_view>
#include <vector>

#include "collimate/fast_book.hpp"
#include "collimate/mapping.hpp"
#include "collimate/verify.hpp"
#include "collimate/wire.hpp"

using namespace collimate;
using ull = unsigned long long;

namespace {

constexpr int kRingBits = 22;
constexpr u64 kWalkEvery = 5'000'000;
constexpr const char* kNames[] = {"v1", "v2", "v2b"};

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
int run(wire::Bytes bytes, Book book) {
  const auto start = std::chrono::steady_clock::now();
  const wire::Result r = scan_into(bytes, book, [] { return true; });
  const auto ns = u64(std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count());
  if (!r) return failed(r.error());
  std::size_t live = 0;
  book.walk([&](const OrderRow&) { ++live; });
  // Unwarmed and unpinned, page faults included. Not a benchmark (SPEC §7).
  std::printf("frames\t%llu\nlive_orders\t%zu\ndigest\t%016llx\nconsistent\t%d\nrough_ns_per_frame\t%llu\n", ull(*r),
              live, ull(book.sink().value()), book.consistent(), ull(*r ? ns / *r : 0));
  return book.consistent() ? 0 : 1;
}

void print(const Event& e) {
  std::printf("  {%llu, %llu, %u, %u, %u, '%c', %u},\n", ull(e.ref), ull(e.aux), e.qty, e.px, e.loc, e.tag, e.flag);
}

// The locate's last 32 updates, after the older updates that created their
// orders or rested at the last update's price.
void dump_history(wire::Bytes bytes, u64 last_frame) {
  Event last{};
  u64 frame = 0;
  EventBook find_last{[&](const Event& e) { return last = e, true; }};
  (void)scan_into(bytes, find_last, [&] { return frame++ < last_frame; });

  std::vector<Event> history;
  frame = 0;
  EventBook collect{[&](const Event& e) {
    if (e.loc == last.loc) history.push_back(e);
    return true;
  }};
  (void)scan_into(bytes, collect, [&] { return frame++ < last_frame; });

  const std::size_t tail = history.size() - std::min<std::size_t>(history.size(), 32);
  std::printf("updates of locate %u as Events, origins first:\n", last.loc);
  for (std::size_t i = 0; i < tail; ++i) {
    const Event& h = history[i];
    if (h.tag != 'A' && h.tag != 'U') continue;
    const u64 created = h.tag == 'A' ? h.ref : h.aux;
    if (h.px == last.px || std::any_of(history.begin() + std::ptrdiff_t(tail), history.end(),
                                       [&](const Event& e) { return e.ref == created; }))
      print(h);
  }
  for (std::size_t i = tail; i < history.size(); ++i) print(history[i]);
}

int diff(wire::Bytes bytes) {
  const Caps& c = kDayCaps;
  Lockstep books(c.locates, V1Book<AuditSink>(c, StdRefIndex(c.orders)), V2Book<AuditSink>(c, FlatRefIndex(c.orders)),
                 V2bBook<AuditSink>(c, RingRefIndex(kRingBits, c.orders)));
  EventBook lockstep{[&](const Event& e) { return books.step(e); }};
  u64 frame = 0, walks = 0;
  auto every_frame = [&] { return ++frame % kWalkEvery != 0 || (++walks, books.walk()); };
  const wire::Result r = scan_into(bytes, lockstep, every_frame);
  const bool ok = r && books.walk();
  if (const auto& m = books.mismatch()) {
    std::printf("MISMATCH %s: %s\n", kNames[m->book], m->what);
    dump_history(bytes, r ? *r : r.error().frame);
  }
  if (!r) return failed(r.error());

  const auto& v0 = books.v0();
  std::printf("frames\t%llu\nfull_walks\t%llu\nmismatches\t%d\nv0_violations\t%llu\nshares_reconcile\t%d\n"
              "execs_at_head\t%llu of %llu\nlive_orders\t%zu\ndigest\t%016llx\n",
              ull(*r), ull(walks + 1), !ok, ull(v0.violations().total()), v0.reconciles(), ull(v0.exec_model().at_head),
              ull(v0.exec_model().execs), v0.live_orders(), ull(v0.sink().digest.value()));
  return ok && v0.violations().total() == 0 && v0.reconciles() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string_view book = argc == 3 ? argv[1] : "";
  if (!book.starts_with("--book=")) {
    std::fputs("usage: replay --book=v0|v1|v2|v2b|diff FILE\n", stderr);
    return 2;
  }
  const Mapping map(argv[2]);
  const wire::Bytes bytes = map.bytes();
  const std::string_view name = book.substr(7);
  const Caps& c = kDayCaps;
  if (name == "diff") return diff(bytes);
  if (name == "v0") return run(bytes, V0Book<DigestSink>(c.locates));
  if (name == "v1") return run(bytes, V1Book<DigestSink>(c, StdRefIndex(c.orders)));
  if (name == "v2") return run(bytes, V2Book<DigestSink>(c, FlatRefIndex(c.orders)));
  if (name == "v2b") return run(bytes, V2bBook<DigestSink>(c, RingRefIndex(kRingBits, c.orders)));
  std::fprintf(stderr, "replay: unknown book %s\n", argv[1] + 7);
  return 2;
}
