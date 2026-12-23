// v1, v2 and v2b against v0 on generated traces, with a full walk after every
// update. Then planted bugs, which the same comparison must find and shrink.
// usage: diff_test [updates] [seeds]
#include <cstdlib>

#include "check.hpp"
#include "collimate/fast_book.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

constexpr Caps kCaps{256, 64, kTraceLocates, 32};
constexpr int kRingBits = 6;

// Forgets an order when a newer one takes its ring slot.
struct LeakyRing {
  std::array<u32, 64> ring{};
  u32 find(u64 ref, const Order* pool) const {
    const u32 i = ring[ref % 64];
    return i && pool[i].ref == ref ? i : 0;
  }
  bool insert(u64 ref, u32 i, const Order*) { return ring[ref % 64] = i, true; }
  u32 take(u64 ref, const Order* pool) {
    const u32 i = find(ref, pool);
    if (i) ring[ref % 64] = 0;
    return i;
  }
  std::size_t count() const { return 0; }
};

// Leaves emptied levels in place.
struct StickyLadder : SortedLadder {
  void erase(Side, u32) {}
};

// Single-property mutants that verify each Lockstep comparison fires.
using AuditedV2 = V2Book<AuditSink>;
struct BadFill : AuditedV2 {
  using AuditedV2::AuditedV2;
  bool exec_px(u16 l, u64 r, u32 n, u64 m, u32 px, bool p) noexcept { return AuditedV2::exec_px(l, r, n, m, px, !p); }
};
struct BadTop : AuditedV2 { using AuditedV2::AuditedV2; Top top(u16, Side) const noexcept { return {}; } };
struct BadLevel : AuditedV2 { using AuditedV2::AuditedV2; LevelView level(u16, Side, u32) const noexcept { return {}; } };
struct BadLinks : AuditedV2 { using AuditedV2::AuditedV2; Links links(u64) const noexcept { return {}; } };
struct BadStruct : AuditedV2 { using AuditedV2::AuditedV2; bool consistent() const { return false; } };

template <class Book>
void lockstep_catches() {
  Lockstep run(kTraceLocates, Book(kCaps));
  const bool ok = run.step({10, 0, 50, 500, 1, 'A', u8(Side::Bid)}) &&
                  run.step({10, 1, 10, 500, 1, 'C', 1}) && run.walk();
  CHECK(!ok && run.mismatch());
}

template <class Make>
void finds_and_shrinks(const char* name, std::size_t at_most, Make&& make) {
  auto fails = [&](const std::vector<Event>& events) {
    Lockstep run(kTraceLocates, make());
    for (const Event& e : events) {
      run.step(e);  // an update that v0 rejects reaches no book, so it is skipped
      if (run.mismatch()) return true;
    }
    return false;
  };
  const auto trace = make_trace(7, 5'000);
  CHECK(fails(trace));
  const auto small = shrink(trace, fails);
  std::printf("%s: shrunk %zu updates to %zu\n", name, trace.size(), small.size());
  CHECK(fails(small) && small.size() <= at_most);
}

}  // namespace

int main(int argc, char** argv) {
  const std::size_t updates = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 20'000;
  const u64 seeds = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 3;
  for (u64 seed = 1; seed <= seeds; ++seed) {
    Lockstep run(kTraceLocates, V1Book<AuditSink>(kCaps), V2Book<AuditSink>(kCaps),
                 V2bBook<AuditSink>(kCaps, RingRefIndex(kCaps.orders, kRingBits)));
    for (const Event& e : make_trace(seed, updates)) {
      const bool same = run.step(e) && run.walk();
      if (const auto& m = run.mismatch()) std::fprintf(stderr, "seed %llu, book %zu: %s\n", (unsigned long long)seed, m->book, m->what);
      CHECK(same);
    }
    CHECK(run.v0().violations().total() == 0 && run.v0().reconciles());
  }

  finds_and_shrinks("leaky ring", 3, [] { return FastBook<LeakyRing, SortedLadder, AuditSink>(kCaps, {}); });
  finds_and_shrinks("sticky ladder", 2, [] {
    return FastBook<FlatRefIndex, StickyLadder, AuditSink>({256, 60'000, kTraceLocates, 60'000});
  });
  lockstep_catches<BadFill>();
  lockstep_catches<BadTop>();
  lockstep_catches<BadLevel>();
  lockstep_catches<BadLinks>();
  lockstep_catches<BadStruct>();
}
