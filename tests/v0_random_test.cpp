// Random valid and invalid traffic with non-monotone refs against an
// independent ascending-ref shadow model. usage: v0_random_test [ops] [seed]
#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <tuple>
#include <unordered_map>

#include "book_fixture.hpp"

using namespace fixture;

namespace {

constexpr u16 kLocates = 3;

struct Model {
  struct Live {
    u16 loc;
    Side side;
    u32 px, qty;
  };
  std::unordered_map<u64, Live> live;
  std::vector<u64> refs;
  std::map<std::tuple<u16, Side, u32>, std::set<u64>> levels;

  void put(u64 ref, u16 loc, Side s, u32 px, u32 qty) {
    live[ref] = {loc, s, px, qty};
    refs.push_back(ref);
    levels[{loc, s, px}].insert(ref);
  }
  void drop(u64 ref) {
    const Live o = live.at(ref);
    auto it = levels.find({o.loc, o.side, o.px});
    it->second.erase(ref);
    if (it->second.empty()) levels.erase(it);
    live.erase(ref);
    std::erase(refs, ref);
  }
  bool is_head(u64 ref) const {
    const Live& o = live.at(ref);
    return *levels.at({o.loc, o.side, o.px}).begin() == ref;
  }
  std::vector<OrderRow> rows() const {
    std::vector<OrderRow> v;
    for (u16 loc = 0; loc < kLocates; ++loc)
      for (const Side s : {Side::Bid, Side::Ask}) {
        auto emit = [&](const auto& kv) {
          for (const u64 r : kv.second) v.push_back({loc, s, std::get<2>(kv.first), r, live.at(r).qty});
        };
        const auto lo = levels.lower_bound({loc, s, 0}), hi = levels.upper_bound({loc, s, ~u32(0)});
        if (s == Side::Bid) std::for_each(std::make_reverse_iterator(hi), std::make_reverse_iterator(lo), emit);
        else std::for_each(lo, hi, emit);
      }
    return v;
  }
};

}  // namespace

int main(int argc, char** argv) {
  const std::size_t n_ops = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 300'000;
  const u64 seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;

  std::mt19937_64 rng(seed);
  auto pick = [&](u64 lo, u64 hi) { return std::uniform_int_distribution<u64>(lo, hi)(rng); };
  auto side = [&] { return pick(0, 1) ? Side::Bid : Side::Ask; };
  auto price = [&] { return u32(10'000 + 100 * pick(0, 7)); };
  auto qty = [&] { return u32(pick(1, 4)) == 1 ? u32(pick(1, 5)) : u32(pick(1, 1000)); };

  V0Book<DigestSink> b(kLocates);
  b.set_continuous_trading(true);
  Model m;
  u64 next_ref = 1, rejected = 0, execs = 0, at_head = 0;
  auto fresh_ref = [&] {
    if (next_ref > 1 && pick(0, 3) == 0)
      for (int tries = 0; tries < 8; ++tries)
        if (const u64 r = pick(1, next_ref - 1); !m.live.contains(r)) return r;
    const u64 r = next_ref;
    next_ref += pick(1, 3);
    return r;
  };

  for (std::size_t i = 0; i < n_ops; ++i) {
    const bool valid = m.refs.empty() || pick(0, 99) >= 4;
    const u64 roll = pick(0, 99);
    bool got = false;
    if (m.refs.empty() || (roll < 50 && m.refs.size() < 400) || m.refs.size() < 20) {
      const u16 loc = u16(pick(0, kLocates - 1));
      const u64 ref = fresh_ref();
      const u32 q = qty(), px = price();
      const Side s = side();
      if (valid) {
        got = b.add(loc, ref, s, q, px);
        m.put(ref, loc, s, px, q);
      } else {
        const u64 k = pick(0, 2);
        got = k == 0   ? b.add(loc, ref, s, 0, px)
              : k == 1 ? b.add(kLocates, ref, s, q, px)
                       : b.add(loc, m.refs[pick(0, m.refs.size() - 1)], s, q, px);
      }
    } else {
      const u64 ref = m.refs[pick(0, m.refs.size() - 1)];
      Model::Live& o = m.live[ref];
      const bool bad_shares = !valid && roll >= 70 && pick(0, 1);
      const bool bad_addr = !valid && !bad_shares;
      const u16 loc = bad_addr ? u16((o.loc + pick(1, kLocates - 1)) % kLocates) : o.loc;
      const u64 target = bad_addr && pick(0, 1) ? next_ref + 1'000'000 : ref;
      if (roll < 55) {
        got = b.del(loc, target);
        if (valid) m.drop(ref);
      } else if (roll < 70) {
        const u64 new_ref = fresh_ref();
        const u32 q = qty(), px = pick(0, 1) ? price() : o.px;
        got = b.replace(loc, target, new_ref, q, px);
        if (valid) {
          const Model::Live old = o;
          m.drop(ref);
          m.put(new_ref, old.loc, old.side, px, q);
        }
      } else {
        u32 shares = pick(0, 1) ? o.qty : u32(pick(1, o.qty));
        if (bad_shares) shares = pick(0, 1) ? 0 : o.qty + u32(pick(1, 10));
        if (roll < 82) {
          const bool head = m.is_head(ref);
          got = b.exec(loc, target, shares, i);
          execs += got;
          at_head += got && head;
        } else if (roll < 91) {
          got = b.exec_px(loc, target, shares, i, price(), pick(0, 1) == 1);
        } else {
          got = b.cancel(loc, target, shares);
        }
        if (valid && (o.qty -= shares) == 0) m.drop(ref);
      }
    }
    CHECK(got == valid);
    rejected += !got;
    CHECK_EQ(b.live_orders(), m.live.size());
    CHECK_EQ(walk_digest(b), b.sink().value());
    CHECK(b.reconciles());
    CHECK(b.exec_model() == (ExecModel{execs, at_head}));
    if (i % 32 == 0 || i + 1 == n_ops) {
      CHECK(b.consistent());
      CHECK(rows(b) == m.rows());
    }
  }
  CHECK(at_head < execs);
  CHECK_EQ(b.violations().total(), rejected);
  CHECK(rejected > n_ops / 50);
  std::printf("ok: %zu ops, %llu rejected, %zu live\n", n_ops, static_cast<unsigned long long>(rejected), b.live_orders());
}
