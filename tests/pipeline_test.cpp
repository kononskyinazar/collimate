// v4 gives the same result as v3 at every prefetch distance: the same updates in the
// same order, the same final book, and the same error for damaged input.
#include <random>
#include <vector>

#include "check.hpp"
#include "collimate/pipeline.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

// Records what reaches the book.
struct Recorder : V3Book<DigestSink, 64> {
  std::vector<Event> applied;
  Recorder() : V3Book<DigestSink, 64>(kTraceCaps, RingRefIndex(kTraceCaps.orders, 6)) {}
  friend bool apply(Recorder& r, const Event& e) {
    r.applied.push_back(e);
    return collimate::apply(static_cast<V3Book<DigestSink, 64>&>(r), e);
  }
};

bool same(const Event& a, const Event& b) {
  return a.ref == b.ref && a.aux == b.aux && a.qty == b.qty && a.px == b.px && a.loc == b.loc && a.tag == b.tag &&
         a.flag == b.flag;
}

wire::Result plain(wire::Bytes bytes, Recorder& book) {
  EventBook each{[&](const Event& e) { return apply(book, e); }};
  auto rest = [](const auto&) { return true; };
  return wire::scan(bytes, wire::book_consumer(each, rest));
}

template <unsigned D>
void matches(wire::Bytes bytes, const wire::Result& want, const Recorder& scalar) {
  Recorder book;
  CHECK(scan_pipelined<D>(bytes, book) == want);
  CHECK(std::ranges::equal(book.applied, scalar.applied, same));
  CHECK(book.sink().value() == scalar.sink().value());
  if (want) CHECK(book.consistent() && walk_digest(book) == book.sink().value());
}

// Returns true if the input is accepted.
bool every_distance(wire::Bytes bytes) {
  Recorder scalar;
  const wire::Result want = plain(bytes, scalar);
  matches<0>(bytes, want, scalar);
  matches<1>(bytes, want, scalar);
  matches<4>(bytes, want, scalar);
  matches<16>(bytes, want, scalar);
  matches<21>(bytes, want, scalar);  // the longest a 64-slot ring allows
  return want.has_value();
}

}  // namespace

int main() {
  for (u64 seed = 1; seed <= 3; ++seed) CHECK(every_distance(encode(make_trace(seed, 20'000))));

  // Every cut, so the input ends with the ring empty, part full, and inside a frame.
  const auto tiny = encode(make_trace(4, 80));
  for (std::size_t n = 0; n <= tiny.size(); ++n) (void)every_distance(wire::Bytes(tiny).first(n));

  // A rejected update, then a malformed frame that the decoder reaches first.
  auto events = make_trace(5, 200);
  events.insert(events.begin() + 150, {~u64{0}, 0, 0, 0, 1, 'D', 0});
  auto bytes = encode(events);
  Recorder until_bad;
  const wire::Result bad = plain(bytes, until_bad);
  CHECK(!bad && bad.error().fault == wire::Fault::rejected && until_bad.applied.size() == 151);
  bytes.resize(bad.error().offset + 21 + 3);  // the rejected frame and part of the next one
  CHECK(!every_distance(bytes));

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
  V3Book<DigestSink, 64> book(kTraceCaps, RingRefIndex(kTraceCaps.orders, 6));
  const auto first = encode(make_trace(8, 5'000));
  CHECK(scan_pipelined<4>(first, book).has_value());
  const u64 digest = book.sink().value(), recenters = book.recenters();
  CHECK(recenters > 0);
  book.clear();
  book.sink() = {};
  CHECK(book.consistent() && walk_digest(book) == 0 && book.recenters() == 0);
  CHECK(scan_pipelined<4>(first, book).has_value());
  CHECK(book.consistent() && book.sink().value() == digest && book.recenters() == recenters);
}
