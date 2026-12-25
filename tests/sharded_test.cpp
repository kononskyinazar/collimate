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

void clear(auto& v5) {
  v5.clear();
  for (u32 s = 0; s < v5.size(); ++s) v5.book(s).sink() = {};
}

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
    clear(v5);
    const auto pieces = verify_sharded(day, kLocates, v5, 9'973);
    check_verified(pieces);
    CHECK(pieces.cuts > 10 && pieces.digest == whole.digest);
  }

  Sharded<Small> v5(3, small);
  auto v4_accepts = [](wire::Bytes bytes, u64& digest) {
    Small v4 = small();
    auto rest = [](const auto&) { return true; };
    const auto r = scan_ahead(bytes, v4, wire::book_consumer(v4, rest));
    digest = v4.sink().value();
    return r.has_value();
  };
  auto same_verdict = [&](const std::vector<std::byte>& bytes) {
    u64 want = 0;
    const bool accepted = v4_accepts(bytes, want);
    clear(v5);
    CHECK_EQ(v5.run(bytes).has_value(), accepted);
    if (accepted) CHECK_EQ(digest_of(v5), want);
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
}
