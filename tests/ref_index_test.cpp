// FlatRefIndex and RingRefIndex against std::unordered_map, held near full load,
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
  std::vector<Order> pool(kLive + 1);
  std::vector<u32> free_slots;
  for (u32 i = 1; i <= kLive; ++i) free_slots.push_back(i);
  std::unordered_map<u64, u32> want;
  std::vector<u64> live;

  for (int step = 0; step < 200'000; ++step) {
    if (live.empty() || (live.size() < kLive && rng() % 100 < 60)) {
      const u64 ref = (rng() & ~u64{0xFFFFFFFF}) | (rng() & low_mask);
      if (want.contains(ref)) continue;
      const u32 i = free_slots.back();
      free_slots.pop_back();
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
      free_slots.push_back(want[ref]);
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
    stress(RingRefIndex(6, kLive), 2, low_mask);
    stress(RingRefIndex(12, kLive), 3, low_mask);
  }

  std::vector<Order> pool(3);
  pool[1].ref = 5;
  FlatRefIndex flat(2);
  RingRefIndex ring(6, 2);
  CHECK(flat.insert(5, 1, pool.data()) && !flat.insert(5, 2, pool.data()));
  CHECK(ring.insert(5, 1, pool.data()) && !ring.insert(5, 2, pool.data()));
}
