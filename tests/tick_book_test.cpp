// The partition book of v5 against v0, one update at a time, with both queues of every level compared.
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <initializer_list>
#include <vector>

#include "book_fixture.hpp"
#include "check.hpp"
#include "collimate/tick_book.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

template <u32 W>
using Tick = TickBook<DigestSink, W>;
// A ring of 64 slots, so many orders are not in their home slot.
template <u32 W>
Tick<W> tick(u32 levels_per_side = kTraceCaps.levels_per_side) {
  return Tick<W>({kTraceCaps.orders, kTraceCaps.levels, kTraceLocates, levels_per_side}, ShardRefIndex(kTraceCaps.orders, 6));
}

// Applies one update to both books and compares everything.
template <u32 W>
bool same(V0Book<DigestSink>& v0, Tick<W>& book, const Event& e) {
  const bool ok = apply(v0, e);
  CHECK_EQ(apply(book, e), ok);
  if (!ok) return false;
  CHECK(book.consistent());
  CHECK_EQ(book.sink().value(), v0.sink().value());
  CHECK(rows(book) == rows(v0));
  for (const Side s : {Side::Bid, Side::Ask}) CHECK(book.top(e.loc, s) == v0.top(e.loc, s));
  return true;
}

template <u32 W>
void replay(std::initializer_list<Event> events, u64 recenters) {
  V0Book<DigestSink> v0(kTraceLocates);
  auto book = tick<W>();
  for (const Event& e : events) CHECK(same(v0, book, e));
  CHECK_EQ(book.recenters(), recenters);
}

Event add(u64 ref, u32 px, Side s = Side::Ask) { return {ref, 0, 5, px, 1, 'A', u8(s)}; }
Event del(u64 ref) { return {ref, 0, 0, 0, 1, 'D', 0}; }

// True if a book with room for two overflow levels on each side aborts.
bool aborts(std::initializer_list<Event> events) {
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    auto book = tick<64>(2);
    for (const Event& e : events) if (!apply(book, e)) _exit(1);
    _exit(0);
  }
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFSIGNALED(status) || WEXITSTATUS(status) == 0);
  return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

}  // namespace

int main() {
  // One book for all traces, so clear() must leave nothing behind.
  auto narrow = tick<64>();
  auto wide = tick<1024>();
  u64 moved = 0;
  for (u64 seed = 1; seed <= 40; ++seed) {
    V0Book<DigestSink> a(kTraceLocates), b(kTraceLocates);
    auto fresh = tick<64>();
    for (const Event& e : make_trace(seed, 600)) CHECK(same(a, narrow, e) && same(b, wide, e) && apply(fresh, e));
    CHECK_EQ(narrow.recenters(), fresh.recenters());
    moved += narrow.recenters();
    narrow.clear(), wide.clear();
    narrow.sink() = {}, wide.sink() = {};
    CHECK(narrow.consistent() && rows(narrow).empty() && narrow.recenters() == 0);
  }
  CHECK(moved > 200);

  // The window starts 8 ticks better than the first price and holds 64. The last tick inside, the
  // first one outside on each side, and a queue on each that grows, shrinks and empties.
  for (const u32 px : {99'200u, 99'100u, 105'500u, 105'600u})
    replay<64>({add(10, 100'000), add(20, px), add(30, px), add(25, px), {20, 0, 2, 0, 1, 'X', 0}, del(25), del(20),
                del(30), del(10)}, px == 99'100 ? 2 : 1);

  // Two ticks 64 apart use the same place. The one that leaves must make room before the other comes
  // in, with its queue and on both sides.
  replay<64>({add(1, 100'000), add(2, 100'000), add(3, 106'400), add(4, 93'600), del(3), add(5, 100'000), del(1),
              del(4), del(2), del(5)}, 2);
  replay<64>({add(1, 100'000, Side::Bid), add(2, 100'000, Side::Bid), add(3, 93'600, Side::Bid),
              add(4, 106'400, Side::Bid), del(1), del(3), del(4), del(2)}, 2);
  // The window moves from 992 to 928, so tick 991 stays in it and tick 992 just leaves.
  replay<64>({add(1, 100'000), add(2, 99'200), add(3, 99'300), add(4, 93'600), add(5, 99'100), add(6, 99'200), del(2),
              del(6), del(5), del(3), del(1), del(4)}, 2);

  // An empty window with levels in the overflow. The next add moves the window to the best of them.
  replay<64>({add(1, 100'000), add(2, 200'000), add(3, 200'100), del(1), add(4, 200'000), add(5, 300'000), del(2),
              del(4), del(3), del(5)}, 2);
  // A sub-penny best stays in the overflow, and prices at both ends of the range work.
  replay<64>({add(1, 100'000), add(2, 99'999), add(3, 0), add(4, ~0u), add(5, 4'294'967'200u), add(6, 1), del(3),
              del(2), del(1), del(6), del(5), del(4)}, 2);
  replay<64>({add(1, 0, Side::Bid), add(2, 4'294'967'200u, Side::Bid), add(3, ~0u, Side::Bid), del(3), del(2),
              del(1)}, 2);

  // A full overflow aborts, whether an add or a moving window fills it.
  CHECK(!aborts({add(1, 100'000), add(2, 200'000), add(3, 200'100)}));
  CHECK(aborts({add(1, 100'000), add(2, 200'000), add(3, 200'100), add(4, 200'200)}));
  CHECK(!aborts({add(1, 100'000), add(2, 50'000)}));
  CHECK(aborts({add(1, 100'000), add(2, 100'100), add(3, 100'200), add(4, 50'000)}));

  // Bad updates.
  constexpr u32 kMax = ~u32{0};
  const std::vector<Event> bad = {
      {30, 0, 0, 500, 1, 'A', 0},         {30, 0, 1, 500, kTraceLocates, 'A', 0},
      {30, 0, 1, 500, 0xFFFF, 'A', 0},    {10, 0, 1, 700, 1, 'A', 0},
      {30, 0, kMax - 4, 500, 1, 'A', 0},  {30, 0, kMax - 4, 501, 1, 'A', 0},
      {99, 0, 1, 0, 1, 'E', 0},           {10, 0, 1, 0, 2, 'E', 0},
      {10, 0, 0, 0, 1, 'X', 0},           {10, 0, 6, 0, 1, 'X', 0},
      {99, 0, 0, 0, 1, 'D', 0},           {10, 0, 0, 0, 2, 'D', 0},
      {99, 30, 1, 500, 1, 'U', 0},        {10, 30, 0, 500, 1, 'U', 0},
      {10, 20, 1, 500, 1, 'U', 0},        {10, 10, 1, 500, 1, 'U', 0},
  };
  for (const Event& e : bad) {
    V0Book<DigestSink> v0(kTraceLocates);
    auto book = tick<64>();
    for (const Event& ok : {add(10, 500, Side::Bid), add(20, 501, Side::Bid)}) CHECK(same(v0, book, ok));
    CHECK(!same(v0, book, e));
  }
}
