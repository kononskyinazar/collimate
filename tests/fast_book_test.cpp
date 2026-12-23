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

// Three adds at three prices, in a child process.
bool aborts(const Caps& c, u32 index_orders) {
  const pid_t pid = fork();
  if (pid == 0) {
    V2Book<> b(c, FlatRefIndex(index_orders));
    for (u32 i = 1; i <= 3; ++i) (void)b.add(1, i, Side::Bid, 1, i);
    _exit(0);
  }
  int status = 0;
  return waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

}  // namespace

int main() {
  rejects_malformed([] { return V1Book<>(kCaps); });
  rejects_malformed([] { return V2Book<>(kCaps); });
  rejects_malformed([] { return V2bBook<>(kCaps, RingRefIndex(kCaps.orders, 6)); });

  Pool<Level, &Level::head> pool(3);
  (void)pool.alloc("level"), (void)pool.alloc("level");
  pool.free(2);
  CHECK(pool.partitioned({false, true, false, false}));
  CHECK(!pool.partitioned({false, true, true, false}));   // slot 2 is live and free
  CHECK(!pool.partitioned({false, false, false, false}));  // slot 1 is neither

  CHECK(!aborts({3, 3, 2, 3}, 4));
  CHECK(aborts({2, 3, 2, 3}, 4));  // orders
  CHECK(aborts({3, 2, 2, 3}, 4));  // levels
  CHECK(aborts({3, 3, 2, 2}, 4));  // levels on one side
  CHECK(aborts({3, 3, 2, 3}, 2));  // reference index
}
