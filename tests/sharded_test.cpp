// v5 ends with v0's books at every cut, gives v4's verdict on damaged input, and never
// hangs when a run fails. CI also runs this under TSan.
#include <array>
#include <random>
#include <vector>

#include "check.hpp"
#include "collimate/fast_book.hpp"
#include "collimate/lookahead.hpp"
#include "collimate/sharded.hpp"
#include "collimate/verify_sharded.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

constexpr u16 kLocates = 5;  // enough that each of 3 or 4 shards gets one
constexpr u16 kManyLocates = 32;
using Oracle = V3Book<DigestSink, 64>;
using Small = ShardBook<DigestSink, 64>;
constexpr Caps caps(u16 locates) { return {kTraceCaps.orders, kTraceCaps.levels, locates, kTraceCaps.levels_per_side}; }
Oracle oracle(u16 locates) { return Oracle(caps(locates), RingRefIndex(kTraceCaps.orders, 6)); }
Small small(u16 locates, u32 p, u32 parts) { return Small(caps(locates), ShardRefIndex(kTraceCaps.orders, 6), {}, {p, parts}); }

// Small chunks, so that the long traces below need more than there are and the router waits.
template <class Observer = NoObserver>
using Shards = Sharded<Small, Observer, 1024>;

u64 digest_of(auto& v5) {
  u64 sum = 0;
  for (u32 s = 0; s < v5.size(); ++s) sum += v5.book(s).sink().value();
  return sum;
}

void check_verified(const ShardedReport& r) {
  if (r.mismatch) std::fprintf(stderr, "mismatch: %s\n", r.mismatch);
  CHECK(r.frames.has_value() && !r.mismatch);
}

}  // namespace

int main() {
  for (u32 shards = 1; shards <= Shards<>::kMaxPartitions; ++shards) {
    std::vector<u32> locates(shards);
    for (u32 loc = 0; loc < 10'000; ++loc) ++locates[shard_of(u16(loc), shards)];
    for (const u32 n : locates) CHECK(n > 9'000 / shards && n < 11'000 / shards);
    // Each locate has one ladder in its own shard, and one that is out of range has none.
    for (u32 loc = 0; loc < 65'536; ++loc) {
      const u32 s = shard_of(u16(loc), shards);
      const ShardLocates mine(s, shards);
      CHECK(mine.locate(mine.index(u16(loc))) == loc);
      CHECK((mine.index(u16(loc)) < mine.count(10'000)) == (loc < 10'000));
      CHECK(loc >= 10'000 || mine.count(10'000) == locates[s]);
    }
  }

  // Two orders that come and go. A worker that decodes the first pair twice and never the
  // second ends with the right count and the right, empty book.
  {
    Shards<FrameCheck> v5(1, 1, [](u32 p) { return small(kLocates, p, 1); });
    const auto pairs = encode({{1, 0, 5, 500, 1, 'A', 0}, {1, 0, 0, 0, 1, 'D', 0}, {2, 0, 5, 500, 1, 'A', 0}, {2, 0, 0, 0, 1, 'D', 0}});
    const auto once = verify_sharded(pairs, kLocates, v5, 4);
    CHECK(once.frames == wire::Result(4) && !once.mismatch);
  }

  const auto day = encode(make_trace(1, 120'000, kLocates));
  CHECK(day.size() > 3 * 1024 * 1024);  // the chunks hold 512 KB
  for (const u32 shards : {1u, 2u, 3u, 4u}) {
    Shards<FrameCheck> v5(shards, shards, [=](u32 p) { return small(kLocates, p, shards); });
    const auto whole = verify_sharded(day, kLocates, v5, ~u64{0});
    check_verified(whole);
    CHECK_EQ(whole.cuts, 1u);
    for (const u64 n : whole.shard_frames) CHECK(n > 0);
    v5.clear();
    const auto pieces = verify_sharded(day, kLocates, v5, 9'973);
    check_verified(pieces);
    CHECK(pieces.cuts > 10 && pieces.digest == whole.digest);
  }

  Shards<> v5(3, 3, [](u32 p) { return small(kLocates, p, 3); });
  auto same_verdict = [&](const std::vector<std::byte>& bytes) {
    Oracle v4 = oracle(kLocates);  // a new one each time, so it does not rely on clear() as v5 does
    auto rest = [](const auto&) { return true; };
    const bool accepted = scan_ahead(bytes, v4, wire::book_consumer(v4, rest)).has_value();
    v5.clear();
    CHECK_EQ(v5.run(bytes).has_value(), accepted);
    if (accepted) CHECK_EQ(digest_of(v5), v4.sink().value());
    return accepted;
  };

  // The first update of a long file is bad, so the router runs out of chunks behind the dead worker.
  auto bad = day;
  bad[2 + 11 + 8] = std::byte{'?'};  // its side
  CHECK(!same_verdict(bad));
  CHECK(same_verdict(day));  // and the object still works

  const auto tiny = encode(make_trace(4, 12, kLocates));
  for (std::size_t n = 0; n <= tiny.size(); ++n)
    (void)same_verdict({tiny.begin(), tiny.begin() + std::ptrdiff_t(n)});  // a copy, so ASan sees its end

  const u64 tiny_digest = digest_of(v5);

  std::mt19937_64 rng(6);
  std::size_t rejected = 0;
  for (int i = 0; i < 500; ++i) {
    auto damaged = encode(make_trace(100 + u64(i) % 20, 120, kLocates));
    damaged[rng() % damaged.size()] ^= std::byte(1 + rng() % 255);
    rejected += !same_verdict(damaged);
  }
  CHECK(rejected > 100 && rejected < 500);

  // Fewer workers than partitions, so partitions move between workers.
  const auto wide = encode(make_trace(2, 120'000, kManyLocates));
  for (const auto& [workers, parts] : {std::pair{2u, 6u}, {3u, 12u}, {4u, 16u}}) {
    Shards<FrameCheck> many(workers, parts, [=](u32 p) { return small(kManyLocates, p, parts); });
    const auto whole = verify_sharded(wide, kManyLocates, many, ~u64{0});
    check_verified(whole);
    for (const u64 n : whole.shard_frames) CHECK(n > 0);
    many.clear();
    const auto pieces = verify_sharded(wide, kManyLocates, many, 9'973);
    check_verified(pieces);
    CHECK(pieces.cuts > 10 && pieces.digest == whole.digest);
    many.clear();
    CHECK(!many.run(bad).has_value());
    many.clear();
    CHECK(many.run(day).has_value());
  }

  // Control frames of a partition that has no locates, enough of them for hints.
  {
    Shards<> empty(1, 8, [](u32 p) { return small(kLocates, p, 8); });
    std::vector<std::byte> events;
    for (int i = 0; i < 64; ++i) {
      std::array<std::byte, 14> event{};  // length, tag, locate 7
      event[1] = std::byte{12};
      event[2] = std::byte{'S'};
      event[4] = std::byte{7};
      events.insert(events.end(), event.begin(), event.end());
    }
    CHECK(empty.run(events) == std::optional(u64{64}));
  }

  // Chunks of a few frames, so partitions are claimed and given up all the time, with more
  // threads than cores to stop workers at any point. A chunk that is applied twice, or never,
  // changes the digest or the verdict.
  const auto short_day = encode(make_trace(9, 4'000, kManyLocates));
  Oracle v4 = oracle(kManyLocates);
  auto rest = [](const auto&) { return true; };
  const auto want = scan_ahead(short_day, v4, wire::book_consumer(v4, rest));
  CHECK(want.has_value());
  for (const auto& [workers, parts] : {std::pair{4u, 4u}, {4u, 16u}, {16u, 32u}}) {
    Sharded<Small, NoObserver, 256> busy(workers, parts, [=](u32 p) { return small(kManyLocates, p, parts); });
    for (int i = 0; i < 1'500; ++i) {
      busy.clear();
      CHECK(busy.run(short_day) == std::optional(*want));
      CHECK_EQ(digest_of(busy), v4.sink().value());
    }
  }

  // One frame per chunk. While the worker is busy with a long run of locate 1, the router runs out of
  // chunks and applies all four of locate 0, so it must give that partition up, not hand it back.
  {
    std::vector<Event> events;
    u64 ref = 0;
    auto pairs = [&](u16 loc, int n) {
      for (int i = 0; i < n; ++i, ++ref) {
        events.push_back({ref + 1, 0, 5, 500, loc, 'A', 0});
        events.push_back({ref + 1, 0, u32(loc == 0 ? 2 : 5), 0, loc, 'X', 0});
      }
    };
    for (int block = 0; block < 20; ++block) pairs(0, 2), pairs(1, 300);
    const auto uneven = encode(events);
    Oracle v3 = oracle(kLocates);
    const auto frames = wire::scan(uneven, wire::book_consumer(v3, rest));
    CHECK(frames.has_value());
    Sharded<Small, NoObserver, 64> tight(1, 2, [](u32 p) { return small(kLocates, p, 2); });
    for (int i = 0; i < 300; ++i) {
      tight.clear();
      CHECK(tight.run(uneven) == std::optional(*frames));
      CHECK_EQ(digest_of(tight), v3.sink().value());
    }
  }

  // One worker, which looks for work while the router publishes the last chunk of a tiny file.
  Shards<> one(1, 1, [](u32 p) { return small(kLocates, p, 1); });
  for (int i = 0; i < 20'000; ++i) {
    one.clear();
    CHECK(one.run(tiny).has_value());
    CHECK_EQ(digest_of(one), tiny_digest);
  }
}
