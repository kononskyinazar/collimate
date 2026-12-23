// stats over hand-built feeds, histogram/ring/anchor units, and A9 verdicts.
#include "check.hpp"

#include <collimate/stats.hpp>

#include <algorithm>
#include <string_view>
#include <vector>

using namespace collimate;
using namespace collimate::stats;

namespace {

class Feed {
 public:
  Feed& sys(char code) { return head('S', 12, 0).ch(code); }
  Feed& state(u16 loc, std::string_view stock, char s) { return head('H', 25, loc).text(stock).ch(s).pad(5); }
  Feed& add(u16 loc, u64 ref, Side s, u32 qty, u32 px) {
    return head('A', 36, loc).num(ref).ch(s == Side::Bid ? 'B' : 'S').num(qty).text("X").num(px);
  }
  Feed& exec(u16 loc, u64 ref, u32 n) { return head('E', 31, loc).num(ref).num(n).num(u64(0)); }
  Feed& cancel(u16 loc, u64 ref, u32 n) { return head('X', 23, loc).num(ref).num(n); }
  Feed& del(u16 loc, u64 ref) { return head('D', 19, loc).num(ref); }
  Feed& replace(u16 loc, u64 ref, u64 new_ref, u32 qty, u32 px) {
    return head('U', 35, loc).num(ref).num(new_ref).num(qty).num(px);
  }
  Facts run() {
    CHECK_EQ(b_.size(), end_);
    return analyze(b_);
  }

 private:
  Feed& head(char tag, u16 len, u16 loc) {
    CHECK_EQ(b_.size(), end_);
    end_ = b_.size() + 2 + len;
    return num(len).ch(tag).num(loc).num(u16(0)).num(u16(0)).num(u32(0));
  }
  template <class T>
  Feed& num(T v) {
    for (unsigned i = sizeof(T); i-- > 0;) b_.push_back(std::byte(u8(v >> (8 * i))));
    return *this;
  }
  Feed& ch(char c) { return num(u8(c)); }
  Feed& text(std::string_view s) {
    for (unsigned i = 0; i < 8; ++i) ch(i < s.size() ? s[i] : ' ');
    return *this;
  }
  Feed& pad(unsigned n) {
    while (n--) ch(' ');
    return *this;
  }
  std::vector<std::byte> b_;
  std::size_t end_ = 0;
};

std::string_view value(const Report& r, std::string_view key) {
  const auto it = std::ranges::find(r.rows, key, [](const auto& kv) -> const std::string& { return kv.first; });
  CHECK(it != r.rows.end());
  return it->second;
}

void clean_day() {
  constexpr u16 L = 1;
  Feed feed;
  feed.sys('O').state(L, "AAPL", 'T').sys('Q');
  feed.add(L, 1, Side::Bid, 100, 100000)   // empty side
      .add(L, 2, Side::Bid, 100, 99900)    // d = 1
      .add(L, 3, Side::Bid, 100, 99000)    // d = 10
      .add(L, 4, Side::Bid, 100, 90000)    // d = 100 (outside W=64)
      .add(L, 5, Side::Bid, 100, 100100)   // improves best, d = 0
      .add(L, 6, Side::Bid, 50, 99955)     // sub-penny >= $1
      .add(L, 7, Side::Ask, 100, 101000)   // empty side
      .exec(L, 5, 100)
      .add(L, 8, Side::Bid, 10, 100000)    // d = 0
      .exec(L, 1, 10)
      .del(L, 2)
      .replace(L, 3, 9, 100, 99800);       // d = 2
  feed.state(2, "MSFT", 'H').add(2, 10, Side::Bid, 5, 50000).add(2, 11, Side::Ask, 5, 49900);
  feed.state(3, "QQQ", 'T').add(3, 12, Side::Bid, 7, 30000).add(3, 13, Side::Ask, 9, 30000);
  const Facts f = feed.run();

  CHECK(!f.decode_error && f.frames == 21 && f.types['A'] == 12);
  CHECK(f.refs_issued == 13 && f.refs_non_increasing == 0 && f.refs_reused == 0);
  CHECK(f.priced_ge_dollar == 13 && f.priced_ge_dollar_whole == 12);

  // Distances {1, 10, 100, 0, 0, 2}: 5/6 < 64, 6/6 < 128.
  CHECK(f.distance.count() == 6 && f.distance.quantile(1, 2) == 1 && f.distance.max() == 100);
  CHECK(f.dist_improves == 1 && f.dist_sub_penny == 1 && f.dist_empty_side == 6);
  CHECK_EQ(window_w(f.distance), u32(128));

  CHECK(f.peak_side_levels == 6 && f.peak_overflow[0] == 2);
  for (std::size_t w = 1; w < kWindows.size(); ++w) CHECK_EQ(f.peak_overflow[w], u64(1));
  for (const u64 n : f.recenters) CHECK_EQ(n, u64(0));
  CHECK(f.peak_live_orders == 10 && f.peak_live_levels == 9);

  CHECK(f.level_inserts == 13 && f.level_non_tail_inserts == 0 && f.refs_non_increasing_in_locate == 0);
  CHECK(f.max_level_qty == 110 && f.violations.total() == 0 && f.reconciles);

  CHECK(f.execs == (ExecModel{2, 2}) && f.crossed.size() == 2 && f.crossed[0].at == "SQ" && f.crossed[0].examples.empty());
  const CrossSnapshot& eof = f.crossed[1];
  CHECK(eof.crossed_other == 1 && eof.locked_trading == 1 && eof.examples.size() == 2);
  CHECK(eof.examples[0] == "MSFT     locate=2 state=H bid=50000x5 ask=49900x5");
  CHECK_EQ(f.rings.size(), std::size_t{kRingMax - kRingMin + 1});
  for (const RingFacts& g : f.rings) CHECK(g.evictions == 0 && g.hits == f.live_lookups);

  const Report t = report(f);
  for (const char* id : {"frames.verdict", "A1.verdict", "A3.verdict", "A4.verdict", "A5.verdict", "A6.verdict",
                         "A7.verdict", "A8.verdict", "v0.verdict", "shares.verdict"})
    CHECK(value(t, id) == "PASS");
  CHECK(value(t, "A2.verdict") == "FAIL" && value(t, "a2.ge_dollar_sub_penny") == "1");
}

void older_ref_keeps_priority() {
  Feed feed;
  feed.add(1, 20, Side::Bid, 100, 10000).add(1, 30, Side::Bid, 100, 10000)
      .add(1, 10, Side::Bid, 100, 10000).add(1, 25, Side::Bid, 100, 10000)
      .exec(1, 10, 100).exec(1, 20, 40);
  const Facts f = feed.run();

  CHECK(f.refs_non_increasing == 2 && f.level_inserts == 4 && f.level_non_tail_inserts == 2);
  CHECK(f.execs == (ExecModel{2, 2}));
  CHECK(value(report(f), "A1.verdict") == "PASS");
}

void broken_day() {
  Feed feed;
  feed.add(1, 10, Side::Bid, 100, 10000)
      .add(1, 5, Side::Bid, 100, 10000)
      .add(1, 10, Side::Ask, 100, 10100)  // A5 live duplicate
      .exec(2, 5, 1)                      // A6 wrong locate
      .del(1, 5)
      .add(1, 5, Side::Bid, 1, 10000)     // A5 day-wide reuse
      .exec(1, 10, 1)                     // A1 not the head
      .exec(1, 5, 1);
  const Facts f = feed.run();

  CHECK(f.refs_issued == 4 && f.refs_non_increasing == 3 && f.refs_reused == 2 && f.refs_non_increasing_in_locate == 3);
  CHECK(f.level_inserts == 3 && f.level_non_tail_inserts == 2);
  CHECK(f.violations.duplicate_ref == 1 && f.violations.wrong_locate == 1 && f.violations.total() == 2 && f.rejected == 2);
  CHECK(f.execs == (ExecModel{2, 1}) && f.reconciles);

  const Report t = report(f);
  for (const char* id : {"A1.verdict", "A5.verdict", "A6.verdict", "v0.verdict"}) CHECK(value(t, id) == "FAIL");
  CHECK(value(t, "A4.verdict") == "PASS");

  Feed beyond_bitset;
  beyond_bitset.add(1, u64{1} << 34, Side::Bid, 1, 10000);
  CHECK(value(report(beyond_bitset.run()), "A5.verdict") == "UNMEASURED");
}

void units_and_anchor_policy() {
  Histogram h;
  for (u64 v = 0; v < 1000; ++v) h.add(v * 1000);
  for (unsigned k = 7; k < 20; ++k) CHECK_EQ(h.below(u64(1) << k), ((u64(1) << k) + 999) / 1000);
  const u64 p50 = h.quantile(1, 2);
  CHECK(p50 >= 499000 && p50 <= 499000 + 499000 / 64 && h.quantile(1, 1) == 999000);

  Histogram tail;  // 99.5% at 0, so p99.9 is 100
  for (unsigned i = 0; i < 1000; ++i) tail.add(i < 995 ? 0 : 100);
  CHECK_EQ(window_w(tail), u32(128));

  RingSim ring(2);
  ring.insert(1);
  ring.insert(5);
  ring.lookup(1);
  ring.lookup(5);
  ring.remove(1);
  ring.insert(9);
  CHECK(ring.facts().evictions == 2 && ring.facts().peak_spill == 1 && ring.facts().hits == 1);

  static_assert(ticks_from_best(10001, 10100) == 1 && ticks_from_best(10001, 16400) == 64);
  static_assert(ticks_from_best(10100, 10001) == 0);

  // SPEC §5.4 anchor policy at W = kWindows[0] = 64 on Ask and Bid.
  SideLevels ask{Side::Ask};
  ask.insert(10000);
  CHECK(!ask.recenter(0) && ask.anchor[0] == 10000 - 8 * 100);
  ask.insert(15500);
  ask.insert(15600);
  CHECK(!ask.recenter(0) && ask.overflow(0) == 1);
  ask.insert(9100);
  CHECK(ask.recenter(0) && ask.anchor[0] == 9100 - 8 * 100 && ask.overflow(0) == 2);
  ask.erase(9100);
  CHECK(!ask.recenter(0) && ask.anchor[0] == 9100 - 8 * 100 && ask.overflow(0) == 2);
  ask.insert(10001);
  CHECK(!ask.recenter(0) && ask.overflow(0) == 3);

  SideLevels bid{Side::Bid};
  bid.insert(10000);
  CHECK(!bid.recenter(0));
  bid.insert(10800);
  CHECK(!bid.recenter(0));
  bid.insert(10900);
  CHECK(bid.recenter(0) && bid.overflow(0) == 0);

  // Sub-cent best recenters (end-to-end, Bid, sub-cent-only Ask, and UINT32_MAX Bid wrap).
  const Facts sub_f = Feed{}.add(1, 1, Side::Ask, 100, 10000).add(1, 2, Side::Ask, 100, 15500).add(1, 3, Side::Ask, 100, 9101).run();
  CHECK(sub_f.recenters[0] == 1 && sub_f.peak_overflow[0] == 2);

  SideLevels sbid{Side::Bid};
  sbid.insert(10000);
  CHECK(!sbid.recenter(0));
  sbid.insert(10750);
  CHECK(!sbid.recenter(0));
  sbid.insert(10801);
  CHECK(sbid.recenter(0) && sbid.anchor[0] == i64(key_of(Side::Bid, 10900)) - 8 * 100 && sbid.overflow(0) == 2);

  SideLevels sask{Side::Ask};
  sask.insert(5055);
  CHECK(!sask.recenter(0) && sask.anchor[0] == 5000 - 8 * 100);

  SideLevels top{Side::Bid};
  top.insert(~u32(0));
  CHECK(!top.recenter(0) && top.anchor[0] == -5 - 8 * 100);
  top.insert(~u32(0) - 95);
  CHECK(!top.recenter(0) && top.overflow(0) == 1);
}

void edge_cases_and_verdicts() {
  // Rejected prices are not A2/A8 samples; accepted replace uses pre-message best.
  {
    const Report t = report(Feed{}.add(1, 1, Side::Ask, 0, 10000).run());
    CHECK(value(t, "v0.verdict") == "FAIL" && value(t, "A2.verdict") == "UNMEASURED" &&
          value(t, "A8.verdict") == "UNMEASURED");

    const Facts f = Feed{}.add(1, 1, Side::Ask, 100, 10000).add(1, 2, Side::Ask, 0, 10100)
                          .add(1, 3, Side::Ask, 0, 10050).replace(1, 9, 10, 100, 10200)
                          .replace(1, 1, 4, 100, 10300).run();
    CHECK(f.rejected == 3 && f.level_inserts == 2 && f.priced_ge_dollar_whole == 2 && f.dist_sub_penny == 0 &&
          f.dist_empty_side == 1 && f.distance.count() == 1 && f.distance.max() == 3);
  }

  // A ring hit at the smallest k reports that k.
  {
    const Report t = report(Feed{}.add(1, 1, Side::Ask, 100, 10000).cancel(1, 1, 10).run());
    CHECK(value(t, "A3.verdict") == "PASS" && value(t, "a3.k_99") == "16");
  }

  // A3 needs 99% of lookups in the default ring.
  {
    Facts f = Feed{}.run();
    f.live_lookups = 100;
    for (const u64 hits : {u64(98), u64(99)}) {
      f.rings[kRingDefault - kRingMin].hits = hits;
      CHECK(value(report(f), "A3.verdict") == (hits == 99 ? "PASS" : "FAIL"));
    }
  }

  // A feed whose only book message is rejected observes no assumption.
  {
    const Facts f = Feed{}.del(1, 7).run();
    CHECK(f.rejected == 1 && f.live_lookups == 0);
    const Report t = report(f);
    CHECK(value(t, "frames.verdict") == "PASS" && value(t, "v0.verdict") == "FAIL" && value(t, "a3.k_99") == "0");
    for (const char* id : {"A1.verdict", "A2.verdict", "A3.verdict", "A4.verdict", "A5.verdict", "A6.verdict",
                           "A7.verdict", "A8.verdict", "shares.verdict"})
      CHECK(value(t, id) == "UNMEASURED");
  }

  // A9 verdict table.
  struct Case {
    u64 frames, rejected, pageins;
    bool complete, counters_ok;
    const char* want;
  };
  for (const Case& c : std::initializer_list<Case>{
           {10, 0, 0, true, true, "PASS"},
           {0, 0, 0, false, true, "FAIL"},
           {10, 1, 0, true, true, "FAIL"},
           {0, 0, 0, true, true, "UNMEASURED"},
           {10, 0, 0, true, false, "UNMEASURED"},
           {10, 0, 1, true, true, "FAIL"},
       }) {
    Residency r;
    r.frames = c.frames;
    r.rejected = c.rejected;
    r.replay.pageins = c.pageins;
    r.complete = c.complete;
    r.counters_ok = c.counters_ok;
    CHECK(value(report(r), "A9.verdict") == c.want);
  }
}

}  // namespace

int main() {
  clean_day();
  older_ref_keeps_priority();
  broken_day();
  units_and_anchor_policy();
  edge_cases_and_verdicts();
}
