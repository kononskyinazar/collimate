// v4 gives the same result as v3 at every prefetch distance, errors included, and reading
// ahead stays inside the input when frames are damaged or cut (checked by ASan).
#include <random>
#include <utility>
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

// Hints change no result, so only this sees hints that drift, come late or stop early.
struct Hints {
  mutable std::vector<u64> index, order;
  mutable std::vector<u16> ladder;
  void prefetch_index(u64 ref) const { index.push_back(ref); }
  void prefetch_order(u64 ref) const { order.push_back(ref); }
  void prefetch_ladder(u16 loc) const { ladder.push_back(loc); }
};
void hints_lead_by(std::size_t distance) {
  std::vector<Event> events;
  for (u64 i = 0; i < 300; ++i) events.push_back({1'000 + i, 0, 5, 500, u16(i % 7), "AEXDU"[i % 5], 0});
  const auto bytes = encode(events);
  std::vector<u64> refs;  // per frame, 0 for one that is not an update
  std::vector<u16> locates;
  CHECK(wire::scan(bytes, [&]<class M>(const M& m) {
    locates.push_back(m.locate());
    if constexpr (wire::BookMessage<M>) refs.push_back(m.ref());
    else refs.push_back(0);
    return true;
  }).has_value());
  Hints hints;
  std::size_t applied = 0, late = 0;
  CHECK(scan_ahead(bytes, hints, [&](const auto&) {
    late += hints.index.size() <= applied++ && applied + 2 * distance + 20 < refs.size();
    return true;
  }, distance).has_value());
  CHECK_EQ(applied, refs.size());
  CHECK_EQ(late, std::size_t{0});
  CHECK(hints.index.size() == hints.order.size() && hints.index.size() == hints.ladder.size());
  CHECK(hints.index.size() + 2 * distance <= refs.size());
  for (std::size_t i = 0; i < hints.index.size(); ++i) {
    if (refs[i + distance]) CHECK_EQ(hints.order[i], refs[i + distance]);
    CHECK_EQ(hints.ladder[i], locates[i + 2 * distance]);
    if (refs[i + 2 * distance]) CHECK_EQ(hints.index[i], refs[i + 2 * distance]);
  }
}

// Returns true if the input is accepted.
bool every_distance(wire::Bytes bytes) {
  Small v3;
  const wire::Result want = wire::scan(bytes, consumer(v3));
  for (const std::size_t distance : {std::size_t{0}, std::size_t{1}, std::size_t{5}, kDistance, kMaxDistance}) {
    Small v4;
    CHECK(scan_ahead(bytes, v4, consumer(v4), distance) == want);
    CHECK(v4.sink().value() == v3.sink().value());
    if (want) CHECK(v4.consistent() && walk_digest(v4) == v4.sink().value());
  }
  return want.has_value();
}

// Every message type reaches the consumer with its own view, in file order, as from wire::scan.
void every_type_in_order() {
  std::mt19937_64 rng(9);
  std::vector<std::byte> bytes;
  for (int i = 0; i < 4'000; ++i) {
    const wire::Spec& spec = wire::specs[rng() % wire::specs.size()];
    const std::size_t at = bytes.size();
    bytes.resize(at + 2 + spec.length);
    bytes[at + 1] = std::byte(spec.length);
    bytes[at + 2] = std::byte(spec.tag);
    // Valid as a side and as a printable flag, whichever the type has.
    if (spec.tag == 'C') bytes[at + 2 + 31] = std::byte{'N'};
    else if (spec.length > 19) bytes[at + 2 + 19] = std::byte{'S'};
  }
  using Seen = std::vector<std::pair<char, const std::byte*>>;
  auto into = [](Seen& seen) {
    return [&seen]<class M>(const M& m) { return seen.emplace_back(M::tag, m.payload().data()), true; };
  };
  Seen want, got;
  CHECK(wire::scan(bytes, into(want)) == wire::Result(4'000));
  CHECK(scan_ahead(bytes, Hints{}, into(got)) == wire::Result(4'000));
  CHECK(got == want);

  // A consumer that rejects frame n has seen every frame up to n once, wherever n is in its group.
  for (std::size_t n = 0; n < 40; ++n) {
    auto reject = [n, into](Seen& seen) {
      return [n, &seen, each = into(seen)](const auto& m) { return each(m) && seen.size() <= n; };
    };
    want.clear();
    got.clear();
    const wire::Result r = wire::scan(bytes, reject(want));
    CHECK(!r && r.error().frame == n && want.size() == n + 1);
    CHECK(scan_ahead(bytes, Hints{}, reject(got)) == r);
    CHECK(got == want);
  }
}

// Each kind of damage at every frame, so at every place in a group.
void damage_everywhere() {
  const auto good = encode(make_trace(5, 60));
  std::size_t frame = 0, rejected = 0;
  for (std::size_t at = 0; at < good.size(); at += 2u + wire::detail::load_be<u16>(&good[at]), ++frame)
    // Length high and low byte, tag, locate, reference, side of an A, quantity of an A.
    for (const std::size_t byte : {0u, 1u, 2u, 3u, 13u, 21u, 22u})
      for (const std::byte flip : {std::byte{1}, std::byte{0x40}, std::byte{0xff}}) {
        auto bad = good;
        if (at + byte >= bad.size()) continue;
        bad[at + byte] ^= flip;
        rejected += !every_distance(bad);
      }
  CHECK(frame >= 60 && rejected > 10 * frame);
}

}  // namespace

int main() {
  every_type_in_order();
  damage_everywhere();
  for (const std::size_t distance : {std::size_t{0}, std::size_t{1}, std::size_t{8}, kDistance, kMaxDistance})
    hints_lead_by(distance);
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
