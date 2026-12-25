// FlatRefIndex, RingRefIndex and ShardRefIndex against std::unordered_map, held near full load,
// with references that share their low 32 bits or their ring slot.
#include <random>
#include <unordered_map>
#include <vector>

#include "check.hpp"
#include "collimate/fast_book.hpp"

using namespace collimate;

namespace {

constexpr u32 kLive = 512;

template <RefIndex Index>
void stress(Index index, u64 seed, u64 low_mask) {
  std::mt19937_64 rng(seed);
  Pool<Order, &Order::next> pool(kLive);
  std::unordered_map<u64, u32> want;
  std::vector<u64> live;

  for (int step = 0; step < 200'000; ++step) {
    if (live.empty() || (live.size() < kLive && rng() % 100 < 60)) {
      const u64 hi = rng() & ~u64{0xFFFFFFFF};
      const u64 ref = hi | (rng() & low_mask);
      if (want.contains(ref)) continue;
      const u32 i = pool.alloc("test");
      pool[i].ref = ref;
      CHECK(index.insert(ref, i, pool.data()));
      want[ref] = i;
      live.push_back(ref);
    } else {
      const std::size_t at = rng() % live.size();
      const u64 ref = live[at];
      CHECK_EQ(index.find(ref, pool.data()), want[ref]);
      CHECK_EQ(index.take(ref, pool.data()), want[ref]);
      CHECK_EQ(index.find(ref, pool.data()), 0u);
      CHECK_EQ(index.take(ref, pool.data()), 0u);
      pool.free(want[ref]);
      want.erase(ref);
      live[at] = live.back();
      live.pop_back();
    }
    if (step % 500 == 0) {
      CHECK_EQ(index.count(), want.size());
      for (const auto& [ref, i] : want) CHECK_EQ(index.find(ref, pool.data()), i);
    }
  }
}

}  // namespace

int main() {
  for (const u64 low_mask : {u64{0xFFFFFFFF}, u64{0xFF}, u64{0}}) {
    stress(FlatRefIndex(kLive), 1, low_mask);
    stress(FlatRefIndex(kLive, true), 8, low_mask);
    stress(RingRefIndex(kLive, 2), 6, low_mask);
    stress(RingRefIndex(kLive, 6), 2, low_mask);
    stress(RingRefIndex(kLive, 12), 3, low_mask);
    stress(ShardRefIndex(kLive, 2), 7, low_mask);
    stress(ShardRefIndex(kLive, 6), 4, low_mask);
    stress(ShardRefIndex(kLive, 12), 5, low_mask);
  }

  // Closed XOR group: 8 colliding refs fit in the group, a 9th spills, and a neighbour
  // home displacing an evicted entry keeps every live ref reachable.
  {
    std::vector<Order> gpool(12);
    RingRefIndex g(12, 6);
    for (u32 i = 1; i <= 9; ++i) {
      gpool[i].ref = u64(i) * 64;  // all map to slot 0
      CHECK(g.insert(gpool[i].ref, i, gpool.data()));
    }
    gpool[10].ref = 1;  // home slot 1, displaces whoever sits in 0 ^ 1
    CHECK(g.insert(gpool[10].ref, 10, gpool.data()));
    CHECK_EQ(g.count(), 10u);
    for (u32 i = 1; i <= 10; ++i) CHECK_EQ(g.find(gpool[i].ref, gpool.data()), i);
    for (u32 i = 1; i <= 10; ++i) CHECK_EQ(g.take(gpool[i].ref, gpool.data()), i);
    CHECK_EQ(g.count(), 0u);
  }

  std::vector<Order> pool(3);
  pool[1].ref = 5;
  FlatRefIndex flat(2);
  RingRefIndex ring(2, 6);
  CHECK(flat.insert(5, 1, pool.data()) && !flat.insert(5, 2, pool.data()));
  CHECK(ring.insert(5, 1, pool.data()) && !ring.insert(5, 2, pool.data()));

  // 4 and 5 share a slot and are not duplicates. A cleared index forgets the ring and the spill.
  pool[2].ref = 4;
  ShardRefIndex shard(2, 6);
  CHECK(shard.ring_slot(4) == shard.ring_slot(5) && shard.ring_slot(4) != shard.ring_slot(8));
  CHECK(shard.insert(5, 1, pool.data()) && !shard.insert(5, 2, pool.data()) && shard.insert(4, 2, pool.data()));
  CHECK(shard.find(5, pool.data()) == 1 && shard.find(4, pool.data()) == 2 && shard.count() == 2);
  shard.clear();
  CHECK(shard.count() == 0 && !shard.find(5, pool.data()) && !shard.find(4, pool.data()));
}
