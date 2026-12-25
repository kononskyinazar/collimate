// Malformed updates are rejected, and a full book aborts.
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>

#include "check.hpp"
#include "collimate/fast_book.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

constexpr Caps kCaps{256, 64, kTraceLocates, 32};
constexpr u8 kBid = u8(Side::Bid);

template <class Make>
void rejects_malformed(Make&& make) {
  constexpr u32 kMax = ~u32{0};
  const std::vector<Event> setup{{10, 0, 100, 500, 1, 'A', kBid}, {20, 0, 50, 600, 1, 'A', kBid}};
  const Event bad[] = {
      {30, 0, 0, 500, 1, 'A', kBid},                // zero quantity
      {30, 0, 1, 500, kTraceLocates, 'A', kBid},    // locate out of range
      {10, 0, 1, 700, 1, 'A', kBid},                // duplicate reference
      {30, 0, kMax - 99, 500, 1, 'A', kBid},        // level total passes 2^32 - 1
      {99, 0, 1, 0, 1, 'E', 0},                     // unknown reference
      {10, 0, 1, 0, 2, 'E', 0},                     // another symbol's order
      {10, 0, 1, 0, 0xFFFF, 'E', 0},                // locate out of range
      {10, 0, 0, 0, 1, 'E', 0},                     // zero shares
      {10, 0, 101, 0, 1, 'E', 0},                   // more shares than the order has
      {10, 0, 101, 5, 1, 'C', 1},  {10, 0, 101, 0, 1, 'X', 0}, {99, 0, 0, 0, 1, 'D', 0}, {10, 0, 0, 0, 2, 'D', 0},
      {99, 30, 1, 500, 1, 'U', 0},                  // unknown reference
      {10, 30, 0, 500, 1, 'U', 0},                  // zero quantity
      {10, 20, 1, 500, 1, 'U', 0},                  // new reference is live
      {10, 10, 1, 500, 1, 'U', 0},                  // new reference is the old one
      {20, 30, kMax - 99, 500, 1, 'U', 0},          // level total passes 2^32 - 1
  };
  for (const Event& e : bad) {
    V0Book<> v0(kTraceLocates);
    auto book = make();
    for (const Event& ok : setup) CHECK(apply(v0, ok) && apply(book, ok));
    CHECK(!apply(v0, e));
    CHECK(!apply(book, e));
  }
  // The largest level total that fits.
  auto book = make();
  for (const Event& ok : setup) CHECK(apply(book, ok));
  CHECK(book.add(1, 30, Side::Bid, kMax - 100, 500) && book.level(1, Side::Bid, 500).qty == kMax && book.consistent());
}

// Runs work in a child process.
template <class Work>
bool aborts(Work&& work) {
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    const bool ok = work();
    _exit(ok ? 0 : 2);
  }
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) == 0));
  return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

template <class Book>
bool add_bids(Book book, std::initializer_list<u32> prices) {
  u64 ref = 0;
  for (const u32 px : prices) if (!book.add(1, ++ref, Side::Bid, 1, px)) return false;
  return true;
}
bool v2_aborts(const Caps& c, u32 index_orders) {
  return aborts([&] { return add_bids(V2Book<>(c, FlatRefIndex(index_orders)), {1, 2, 3}); });
}
bool v3_aborts(u32 levels_per_side, std::initializer_list<u32> prices) {
  return aborts([&] { return add_bids(V3Book<NullSink, 64>({9, 9, 2, levels_per_side}, RingRefIndex(9, 6)), prices); });
}

}  // namespace

int main() {
  rejects_malformed([] { return V1Book<>(kCaps); });
  rejects_malformed([] { return V2Book<>(kCaps); });
  rejects_malformed([] { return V2bBook<>(kCaps, RingRefIndex(kCaps.orders, 6)); });
  rejects_malformed([] { return V3Book<NullSink, 64>(kCaps, RingRefIndex(kCaps.orders, 6)); });

  Pool<Level, &Level::head> pool(3);
  (void)pool.alloc("level"), (void)pool.alloc("level");
  pool.free(2);
  CHECK(pool.partitioned({false, true, false, false}));
  CHECK(!pool.partitioned({false, true, true, false}));   // slot 2 is live and free
  CHECK(!pool.partitioned({false, false, false, false}));  // slot 1 is neither
  CHECK(!pool.partitioned({false, true, false, true}));    // slot 3 is live and was never given out

  // A new or cleared pool gives out every slot once, in order. Then it is full, and only an alloc that takes a slot aborts.
  for (int round = 0; round < 2; ++round) {
    pool.clear();
    CHECK(pool.partitioned({false, false, false, false}));
    for (u32 i = 1; i <= 3; ++i) CHECK(pool.alloc("level") == i);
    CHECK(pool.free_head() == 0 && pool.partitioned({false, true, true, true}));
    CHECK(!aborts([&] { return pool.alloc_if(false, "level"), true; }));
  }

  // Exercise capacity before any caller can dereference an out-of-range index.
  CHECK(aborts([] {
    Pool<Level, &Level::head> one(1);
    (void)one.alloc("level");
    (void)one.alloc("level");
    return true;
  }));
  CHECK(!v2_aborts({3, 3, 2, 3}, 4));
  CHECK(v2_aborts({2, 3, 2, 3}, 4));  // orders
  CHECK(v2_aborts({3, 2, 2, 3}, 4));  // levels
  CHECK(v2_aborts({3, 3, 2, 2}, 4));  // levels on one side
  CHECK(v2_aborts({3, 3, 2, 3}, 2));  // reference index
  // With every level in use, an old level still takes orders. A freed one can be used again.
  CHECK(!aborts([] { return add_bids(V2Book<>({3, 1, 2, 3}, FlatRefIndex(4)), {100, 100, 100}); }));
  CHECK(!aborts([] {
    V3Book<NullSink, 64> book({3, 1, 2, 3}, RingRefIndex(9, 6));
    return book.add(1, 1, Side::Bid, 5, 100) && book.add(1, 2, Side::Bid, 5, 100) && book.replace(1, 1, 3, 7, 100) &&
           book.consistent() && book.del(1, 2) && book.replace(1, 3, 4, 7, 200) && book.consistent() &&
           book.replace(1, 4, 5, 9, 200) && book.consistent() && book.del(1, 5) && book.consistent() &&
           book.add(1, 6, Side::Ask, 2, 300) && book.level(1, Side::Ask, 300) == LevelView{2, 6, 6} && book.consistent();
  }));

  CHECK(!v3_aborts(3, {1, 2, 3}));
  CHECK(v3_aborts(2, {1, 2, 3}));  // sub-penny levels go to the overflow
  // Three window levels, then a price far above them recenters all four.
  CHECK(!v3_aborts(4, {100'000, 99'900, 99'800, 900'000}));
  CHECK(v3_aborts(3, {100'000, 99'900, 99'800, 900'000}));

  // The rare paths in one short trace: spill, non-tail insert, an overflow level emptied by a replace, full and partial fills.
  {
    V3Book<DigestSink, 64> book({16, 16, 4, 16}, RingRefIndex(16, 4));  // 16-slot ring forces collisions
    V0Book<DigestSink> v0(4);
    auto step = [&](const Event& e) { CHECK(apply(v0, e) && apply(book, e) && book.consistent()); };
    step({1, 0, 5, 10'000, 1, 'A', kBid});
    step({1, 0, 0, 0, 1, 'D', 0});
    // Non-tail insert (ref 20 then ref 10 at the same price).
    step({20, 0, 5, 10'000, 1, 'A', kBid});
    step({10, 0, 7, 10'000, 1, 'A', kBid});
    // Ring collision (refs 10 and 26 share slot 10 in a 16-slot ring) -> spill insert, spill reduce, spill del.
    step({26, 0, 3, 10'100, 1, 'A', kBid});
    step({10, 1, 2, 0, 1, 'E', 0});          // partial fill from spill
    step({10, 2, 5, 10'000, 1, 'C', 1});     // full fill from spill
    // Sub-penny overflow add, then replace emptying the overflow level , then spill replace.
    step({42, 0, 4, 10'050, 1, 'A', kBid});  // collides with 26 (slot 10), sits in overflow
    step({42, 50, 6, 10'200, 1, 'U', 0});    // ring hit, empties overflow level, places in window
    step({26, 60, 8, 10'250, 1, 'U', 0});    // spill hit replace into overflow
    step({60, 0, 0, 0, 1, 'D', 0});          // ring hit del emptying overflow level
    step({50, 3, 6, 0, 1, 'E', 0});          // full fill from ring
    CHECK_EQ(book.sink().value(), v0.sink().value());
    CHECK_EQ(walk_digest(book), walk_digest(v0));
  }
}
