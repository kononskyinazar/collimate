// What a trace of valid updates cannot show: malformed updates are rejected,
// and the replay path of v2 and v2b does not allocate.
#include <cstdlib>
#include <new>

#include "check.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {
std::size_t allocations = 0;
}

void* operator new(std::size_t n) {
  ++allocations;
  if (void* p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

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

template <class Book>
std::size_t replay_allocations(Book book, const std::vector<Event>& trace) {
  const std::size_t before = allocations;
  for (const Event& e : trace) CHECK(apply(book, e));
  return allocations - before;
}

}  // namespace

int main() {
  rejects_malformed([] { return V1Book<>(kCaps, StdRefIndex(256)); });
  rejects_malformed([] { return V2Book<>(kCaps, FlatRefIndex(256)); });
  rejects_malformed([] { return V2bBook<>(kCaps, RingRefIndex(6, 256)); });

  const auto trace = make_trace(11, 50'000);
  CHECK(replay_allocations(V1Book<>(kCaps, StdRefIndex(256)), trace) > 0);  // the counter works
  CHECK_EQ(replay_allocations(V2Book<>(kCaps, FlatRefIndex(256)), trace), 0u);
  CHECK_EQ(replay_allocations(V2bBook<>(kCaps, RingRefIndex(6, 256)), trace), 0u);
}
