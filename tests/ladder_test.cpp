// Both price ladders against std::map, with a full comparison after every step.
// The touch jumps around, so the dense window keeps moving.
#include <map>
#include <memory>
#include <random>
#include <vector>

#include "check.hpp"
#include "collimate/fast_book.hpp"

using namespace collimate;

namespace {

constexpr u32 kLevels = 400;

template <PriceLadder Ladder>
void compare(const Ladder& ladder, const std::map<u32, u32>& want, Side s) {
  std::vector<u32> levels, expected;
  for (const auto& [key, lvl] : want) expected.push_back(lvl);
  CHECK(ladder.audit(s));
  ladder.for_each(s, [&](u32 lvl) { levels.push_back(lvl); });
  CHECK(levels == expected);
  CHECK_EQ(ladder.best(s), expected.empty() ? 0 : expected.front());
}

template <PriceLadder Ladder>
void stress(u64 seed, u32 width) {
  std::mt19937_64 rng(seed);
  auto ladder = std::make_unique<Ladder>();
  ladder->reserve(kLevels);
  std::map<u32, u32> want[2];  // key -> level
  u32 center = 5'000, next_level = 0;

  for (int step = 0; step < 60'000; ++step) {
    if (rng() % 200 == 0) center = u32(rng() % 40'000);
    const Side s = Side(rng() % 2);
    auto& side = want[u8(s)];
    u32 px = (center + u32(rng() % width)) * 100;
    if (const u64 kind = rng() % 40; kind < 4) px += u32(rng() % 100);
    else if (kind == 4) px = ~0u - u32(rng() % 200);
    else if (kind == 5) px = u32(rng() % 200);

    const auto it = side.find(key_of(s, px));
    CHECK_EQ(ladder->find(s, px), it == side.end() ? 0 : it->second);
    // Slow swings between a nearly empty and a crowded side.
    if (!side.empty() && (side.size() == kLevels || rng() % 100 < (step / 5'000 % 2 ? 60u : 40u))) {
      auto gone = side.lower_bound(key_of(s, px));
      if (gone == side.end()) gone = side.begin();
      ladder->erase(s, key_of(s, gone->first));
      side.erase(gone);
    } else {
      const u32 lvl = ladder->find_or_create(s, px, [&] { return ++next_level; });
      CHECK_EQ(lvl, side.try_emplace(key_of(s, px), next_level).first->second);
    }
    compare(*ladder, side, s);
  }
  if constexpr (requires { ladder->recenters(); }) CHECK(ladder->recenters() > 50);
}

}  // namespace

int main() {
  stress<SortedLadder>(1, 100);
  stress<DenseLadder<64>>(2, 100);
  stress<DenseLadder<256>>(3, 400);
  stress<DenseLadder<4096>>(4, 6'000);

  // A better price outside the window moves it once. The old best goes to the overflow.
  DenseLadder<64> l;
  l.reserve(8);
  u32 n = 0;
  auto make = [&] { return ++n; };
  (void)l.find_or_create(Side::Bid, 100'000, make);
  CHECK_EQ(l.recenters(), 1u);
  (void)l.find_or_create(Side::Bid, 100'700, make);  // 7 ticks better, still inside
  (void)l.find_or_create(Side::Bid, 100, make);      // far worse, stays in the overflow
  (void)l.find_or_create(Side::Bid, 100'750, make);  // a sub-penny best does not move it
  CHECK_EQ(l.recenters(), 1u);
  CHECK_EQ(l.best(Side::Bid), 4u);
  (void)l.find_or_create(Side::Bid, 900'000, make);
  CHECK_EQ(l.recenters(), 2u);
  CHECK(l.best(Side::Bid) == 5 && l.find(Side::Bid, 100'000) == 1 && l.audit(Side::Bid));

  // A high ask should occupy its slot. A duplicate should not recenter again.
  for (int i = 0; i < 2; ++i) (void)l.find_or_create(Side::Ask, 4'294'967'200u, make);
  CHECK_EQ(l.recenters(), 3u);
  (void)l.find_or_create(Side::Ask, 4'294'966'300u, make);  // nine ticks better
  CHECK_EQ(l.recenters(), 4u);

  // Feed the audits deliberately invalid input.
  SortedSide sorted;
  sorted.reserve(2);
  sorted.merge(2, [] { return SortedSide::Entry{1, 1}; });
  CHECK(!sorted.audit());
  DenseLadder<64> broken;
  (void)broken.find_or_create(Side::Ask, 6300, [] { return 0u; });  // bit 63 without a level
  CHECK(!broken.audit(Side::Ask));
}
