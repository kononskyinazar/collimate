// Random valid and invalid traffic; after every message the digest recomputed
// by a full walk must equal the incremental one, and every structural and
// share invariant must hold. usage: v0_random_test [ops] [seed]
#include <cstdlib>
#include <random>
#include <unordered_map>

#include "book_fixture.hpp"

using namespace fixture;

namespace {

constexpr u16 kLocates = 3;

struct Model {
  struct Live {
    u16 loc;
    u32 qty;
  };
  std::unordered_map<u64, Live> live;
  std::vector<u64> refs;

  void put(u64 ref, u16 loc, u32 qty) {
    live[ref] = {loc, qty};
    refs.push_back(ref);
  }
  void drop(u64 ref) {
    live.erase(ref);
    std::erase(refs, ref);
  }
};

// Refs only ever increase, so FIFO order within a level is ascending ref.
bool levels_ascend(const V0Book<DigestSink>& b) {
  bool ok = true;
  OrderRow last{};
  b.walk([&](const OrderRow& r) {
    if (last.ref && last.locate == r.locate && last.side == r.side && last.price == r.price) ok &= last.ref < r.ref;
    last = r;
  });
  return ok;
}

}  // namespace

int main(int argc, char** argv) {
  const std::size_t n_ops = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 300'000;
  const u64 seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;

  std::mt19937_64 rng(seed);
  auto pick = [&](u64 lo, u64 hi) { return std::uniform_int_distribution<u64>(lo, hi)(rng); };
  auto side = [&] { return pick(0, 1) ? Side::Bid : Side::Ask; };
  // Eight ticks per locate, so ties, crosses and same-price U are common.
  auto price = [&] { return u32(10'000 + 100 * pick(0, 7)); };
  auto qty = [&] { return u32(pick(1, 4)) == 1 ? u32(pick(1, 5)) : u32(pick(1, 1000)); };

  V0Book<DigestSink> b(kLocates);
  Model m;
  u64 next_ref = 1;
  u64 rejected = 0;

  for (std::size_t i = 0; i < n_ops; ++i) {
    const bool want_valid = m.refs.empty() || pick(0, 99) >= 4;
    const u64 roll = pick(0, 99);
    bool expect = want_valid;
    bool got = false;
    if (m.refs.empty() || (roll < 50 && m.refs.size() < 400) || m.refs.size() < 20) {
      const u16 loc = u16(pick(0, kLocates - 1));
      const u64 ref = next_ref;
      next_ref += pick(1, 3);
      const u32 q = qty();
      if (want_valid) {
        got = b.add(loc, ref, side(), q, price());
        m.put(ref, loc, q);
      } else {
        switch (pick(0, 2)) {
          case 0: got = b.add(loc, ref, side(), 0, price()); break;
          case 1: got = b.add(kLocates, ref, side(), q, price()); break;
          default: got = b.add(loc, m.refs[pick(0, m.refs.size() - 1)], side(), q, price()); break;
        }
      }
    } else {
      const u64 ref = m.refs[pick(0, m.refs.size() - 1)];
      Model::Live& o = m.live[ref];
      const bool bad_shares = !want_valid && roll >= 70 && pick(0, 1);
      const bool bad_address = !want_valid && !bad_shares;
      const u16 loc = bad_address ? u16((o.loc + pick(1, kLocates - 1)) % kLocates) : o.loc;
      const u64 target = bad_address && pick(0, 1) ? next_ref + 1'000'000 : ref;
      if (roll < 55) {
        got = b.del(loc, target);
        if (expect) m.drop(ref);
      } else if (roll < 70) {
        const u64 new_ref = next_ref;
        next_ref += pick(1, 3);
        const u32 q = qty();
        const u32 px = pick(0, 1) ? price() : b.links(ref).price;
        got = b.replace(loc, target, new_ref, q, px);
        if (expect) {
          const u16 owner = o.loc;
          m.drop(ref);
          m.put(new_ref, owner, q);
        }
      } else {
        u32 shares = pick(0, 1) ? o.qty : u32(pick(1, o.qty));
        if (bad_shares) shares = pick(0, 1) ? 0 : o.qty + u32(pick(1, 10));
        if (roll < 82)
          got = b.exec(loc, target, shares, i);
        else if (roll < 91)
          got = b.exec_px(loc, target, shares, i, price(), pick(0, 1) == 1);
        else
          got = b.cancel(loc, target, shares);
        if (expect && (o.qty -= shares) == 0) m.drop(ref);
      }
    }
    if (got != expect) std::fprintf(stderr, "op %zu: got %d want %d\n", i, got, expect);
    CHECK(got == expect);
    rejected += !got;
    CHECK_EQ(b.live_orders(), m.live.size());
    CHECK_EQ(walk_digest(b), b.sink().value());
    CHECK(b.reconciles());
    if (i % 32 == 0 || i + 1 == n_ops) {
      CHECK(b.consistent());
      CHECK(levels_ascend(b));
    }
  }
  CHECK_EQ(b.violations().total(), rejected);
  CHECK(rejected > n_ops / 50);
  std::printf("ok: %zu ops, %llu rejected, %zu live\n", n_ops, (unsigned long long)rejected, b.live_orders());
}
