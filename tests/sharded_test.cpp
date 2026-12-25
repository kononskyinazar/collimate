// v5 ends with v0's books at every cut, gives v4's verdict on damaged input, and never
// hangs when a run fails. CI also runs this under TSan.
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
using Small = V3Book<DigestSink, 64>;
Small small() { return Small({kTraceCaps.orders, kTraceCaps.levels, kLocates, kTraceCaps.levels_per_side}, RingRefIndex(kTraceCaps.orders, 6)); }

void check_verified(const ShardedReport& r) {
  if (r.mismatch) std::fprintf(stderr, "mismatch: %s\n", r.mismatch);
  CHECK(r.frames.has_value() && !r.mismatch);
}

}  // namespace

int main() {
  for (u32 shards = 1; shards <= Sharded<Small>::kMaxShards; ++shards) {
    std::vector<u32> locates(shards);
    for (u32 loc = 0; loc < 10'000; ++loc) ++locates[shard_of(u16(loc), shards)];
    for (const u32 n : locates) CHECK(n > 9'000 / shards && n < 11'000 / shards);
  }

  // Two orders that come and go. A worker that decodes the first pair twice and never the
  // second ends with the right count and the right, empty book.
  {
    Sharded<Small, FrameCheck> v5(1, small);
    const auto pairs = encode({{1, 0, 5, 500, 1, 'A', 0}, {1, 0, 0, 0, 1, 'D', 0}, {2, 0, 5, 500, 1, 'A', 0}, {2, 0, 0, 0, 1, 'D', 0}});
    const auto once = verify_sharded(pairs, kLocates, v5, 4);
    CHECK(once.frames == wire::Result(4) && !once.mismatch);
  }

  // More than one ring of chunks, so the router also waits for the workers.
  const auto day = encode(make_trace(1, 120'000, kLocates));
  CHECK(day.size() > 3 * 1024 * 1024);
  for (const u32 shards : {1u, 2u, 3u, 4u}) {
    Sharded<Small, FrameCheck> v5(shards, small);
    const auto whole = verify_sharded(day, kLocates, v5, ~u64{0});
    check_verified(whole);
    CHECK_EQ(whole.cuts, 1u);
    for (const u64 n : whole.shard_frames) CHECK(n > 0);
    v5.clear();
    const auto pieces = verify_sharded(day, kLocates, v5, 9'973);
    check_verified(pieces);
    CHECK(pieces.cuts > 10 && pieces.digest == whole.digest);
  }

  Sharded<Small> v5(3, small);
  auto same_verdict = [&](const std::vector<std::byte>& bytes) {
    Small v4 = small();  // a new one each time, so it does not rely on clear() as v5 does
    auto rest = [](const auto&) { return true; };
    const bool accepted = scan_ahead(bytes, v4, wire::book_consumer(v4, rest)).has_value();
    v5.clear();
    CHECK_EQ(v5.run(bytes).has_value(), accepted);
    if (accepted) {
      u64 sum = 0;
      for (u32 s = 0; s < v5.size(); ++s) sum += v5.book(s).sink().value();
      CHECK_EQ(sum, v4.sink().value());
    }
    return accepted;
  };

  // The first update of a long file is bad, so the router fills the dead worker's ring.
  auto bad = day;
  bad[2 + 11 + 8] = std::byte{'?'};  // its side
  CHECK(!same_verdict(bad));
  CHECK(same_verdict(day));  // and the object still works

  const auto tiny = encode(make_trace(4, 12, kLocates));
  for (std::size_t n = 0; n <= tiny.size(); ++n)
    (void)same_verdict({tiny.begin(), tiny.begin() + std::ptrdiff_t(n)});  // a copy, so ASan sees its end

  std::mt19937_64 rng(6);
  std::size_t rejected = 0;
  for (int i = 0; i < 500; ++i) {
    auto damaged = encode(make_trace(100 + u64(i) % 20, 120, kLocates));
    damaged[rng() % damaged.size()] ^= std::byte(1 + rng() % 255);
    rejected += !same_verdict(damaged);
  }
  CHECK(rejected > 100 && rejected < 500);

  // Decoupled workers < partitions with PartitionLadder + LadderPool (verified and TSan checked).
  {
    constexpr u16 kManyLocates = 32;
    using PartSmall = ShardedV3Book<DigestSink, 64>;
    const auto wide = encode(make_trace(2, 120'000, kManyLocates));
    for (const auto [workers, parts] : std::array<std::pair<u32, u32>, 3>{{{2, 6}, {3, 12}, {4, 16}}}) {
      LadderPool<DenseLadder<64>> ladders(kManyLocates, parts);
      Sharded<PartSmall, FrameCheck> vp(workers, parts, [&](u32 p) {
        auto sc = ladders.scope(p);
        return PartSmall({kTraceCaps.orders, kTraceCaps.levels, kManyLocates, kTraceCaps.levels_per_side},
                         RingRefIndex(kTraceCaps.orders, 6));
      });
      const auto whole = verify_sharded(wide, kManyLocates, vp, ~u64{0});
      check_verified(whole);
      for (const u64 n : whole.shard_frames) CHECK(n > 0);
      vp.clear();
      const auto pieces = verify_sharded(wide, kManyLocates, vp, 9'973);
      check_verified(pieces);
      CHECK(pieces.cuts > 10 && pieces.digest == whole.digest);
    }

    // Error propagation & recovery with workers < partitions.
    LadderPool<DenseLadder<64>> ladders(kLocates, 5);
    Sharded<PartSmall> vp(2, 5, [&](u32 p) {
      auto sc = ladders.scope(p);
      return PartSmall({kTraceCaps.orders, kTraceCaps.levels, kLocates, kTraceCaps.levels_per_side},
                       RingRefIndex(kTraceCaps.orders, 6));
    });
    CHECK(!vp.run(bad).has_value());
    vp.clear();
    const auto ok = vp.run(day);
    CHECK(ok.has_value());
  }
}
