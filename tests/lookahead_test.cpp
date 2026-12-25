// v4 gives the same result as v3 at every prefetch distance, errors included, and the
// cursor stays inside the input when frames are damaged or cut (checked by ASan).
#include <random>
#include <vector>

#include "check.hpp"
#include "collimate/fast_book.hpp"
#include "collimate/lookahead.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

struct Small : V3Book<DigestSink, 64> {
  Small() : V3Book<DigestSink, 64>(kTraceCaps, RingRefIndex(kTraceCaps.orders, 6)) {}
};

auto consumer(Small& book) {
  static auto rest = [](const auto&) { return true; };
  return wire::book_consumer(book, rest);
}

// Hints change no result, so only this sees a cursor that drifts.
struct Hints {
  mutable std::vector<u64> index, order;
  void prefetch_index(u64 ref) const { index.push_back(ref); }
  void prefetch_order(u64 ref) const { order.push_back(ref); }
};
void hints_lead_by(std::size_t distance) {
  std::vector<Event> events;
  for (u64 i = 0; i < 300; ++i) events.push_back({1'000 + i, 0, 5, 500, 1, "AEXDU"[i % 5], 0});
  const auto bytes = encode(events);
  std::vector<u64> refs;  // per frame, 0 for one that is not an update
  CHECK(wire::scan(bytes, [&]<class M>(const M& m) {
    if constexpr (wire::BookMessage<M>) refs.push_back(m.ref());
    else refs.push_back(0);
    return true;
  }).has_value());
  Hints hints;
  CHECK(scan_ahead(bytes, hints, [](const auto&) { return true; }, distance).has_value());
  CHECK(hints.index.size() == refs.size() && hints.order.size() == refs.size());
  for (std::size_t i = 0; i < refs.size(); ++i) {
    if (i + distance < refs.size() && refs[i + distance]) CHECK_EQ(hints.order[i], refs[i + distance]);
    if (i + 2 * distance < refs.size() && refs[i + 2 * distance]) CHECK_EQ(hints.index[i], refs[i + 2 * distance]);
  }
}

// Returns true if the input is accepted.
bool every_distance(wire::Bytes bytes) {
  Small v3;
  const wire::Result want = wire::scan(bytes, consumer(v3));
  for (const std::size_t distance : {std::size_t{0}, std::size_t{1}, kDistance, Lookahead<Small>::kMaxDistance}) {
    Small v4;
    CHECK(scan_ahead(bytes, v4, consumer(v4), distance) == want);
    CHECK(v4.sink().value() == v3.sink().value());
    if (want) CHECK(v4.consistent() && walk_digest(v4) == v4.sink().value());
  }
  return want.has_value();
}

}  // namespace

int main() {
  for (const std::size_t distance : {0u, 1u, 8u, 31u}) hints_lead_by(distance);
  for (u64 seed = 1; seed <= 3; ++seed) CHECK(every_distance(encode(make_trace(seed, 20'000))));

  // Every cut, so the input ends between frames and at every byte of one.
  const auto tiny = encode(make_trace(4, 80));
  for (std::size_t n = 0; n <= tiny.size(); ++n) {
    const std::vector<std::byte> cut(tiny.begin(), tiny.begin() + std::ptrdiff_t(n));  // a copy, so ASan sees its end
    (void)every_distance(cut);
  }

  // One damaged byte: bad locates, references, quantities, tags and lengths.
  std::mt19937_64 rng(6);
  std::size_t rejected = 0;
  for (int i = 0; i < 2'000; ++i) {
    auto damaged = encode(make_trace(100 + u64(i) % 20, 120));
    damaged[rng() % damaged.size()] ^= std::byte(1 + rng() % 255);
    rejected += !every_distance(damaged);
  }
  CHECK(rejected > 500 && rejected < 2'000);

  // A cleared book replays like a new one.
  Small book;
  const auto first = encode(make_trace(8, 5'000));
  CHECK(wire::scan(first, consumer(book)).has_value());
  const u64 digest = book.sink().value(), recenters = book.recenters();
  CHECK(recenters > 0);
  book.clear();
  book.sink() = {};
  CHECK(book.consistent() && walk_digest(book) == 0 && book.recenters() == 0);
  CHECK(wire::scan(first, consumer(book)).has_value());
  CHECK(book.consistent() && book.sink().value() == digest && book.recenters() == recenters);
}
