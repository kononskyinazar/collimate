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
  Feed& dir(u16 loc, std::string_view stock) { return head('R', 39, loc).text(stock).pad(20); }
  Feed& state(u16 loc, char s) { return head('H', 25, loc).text("X").ch(s).ch(' ').pad(4); }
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

const Finding& row(const std::vector<Finding>& t, std::string_view id) {
  const auto it = std::ranges::find(t, id, &Finding::id);
  CHECK(it != t.end());
  return *it;
}

u64 number(const Finding& f, std::string_view key) {
  const auto it = std::ranges::find(f.numbers, key, &Number::key);
  CHECK(it != f.numbers.end());
  return it->value;
}

void clean_day() {
  constexpr u16 L = 1;
  Feed feed;
  feed.sys('O').dir(L, "AAPL").state(L, 'T').sys('Q');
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
  feed.dir(2, "MSFT").state(2, 'H').add(2, 10, Side::Bid, 5, 50000).add(2, 11, Side::Ask, 5, 49900);
  feed.dir(3, "QQQ").state(3, 'T').add(3, 12, Side::Bid, 7, 30000).add(3, 13, Side::Ask, 9, 30000);
  const Facts f = feed.run();

  CHECK(!f.decode_error && f.frames == 24 && f.types['A'] == 12);
  CHECK(f.refs_issued == 13 && f.refs_non_increasing == 0 && f.refs_reused == 0);
  CHECK(f.priced_ge_dollar == 13 && f.priced_ge_dollar_whole == 12);

  // Distances {1, 10, 100, 0, 0, 2}: 5/6 < 64, 6/6 < 128.
  CHECK(f.distance.count() == 6 && f.distance.quantile(1, 2) == 1 && f.distance.max() == 100);
  CHECK(f.dist_improves == 1 && f.dist_sub_penny == 1 && f.dist_empty_side == 6);
  CHECK_EQ(window_w(f.distance).value(), u32(128));

  CHECK(f.peak_side_levels == 6 && f.peak_overflow[0] == 2);
  for (std::size_t w = 1; w < kWindows.size(); ++w) CHECK_EQ(f.peak_overflow[w], u64(1));
  CHECK(f.policy_peak_overflow == f.peak_overflow);
  for (const u64 n : f.policy_recenters) CHECK_EQ(n, u64(0));
  CHECK(f.peak_live_orders == 10 && f.peak_live_levels == 9);

  CHECK(f.removal_span.count() == 3 && f.removal_span.max() == 6);
  CHECK(f.removal_issue_distance.count() == 3 && f.removal_issue_distance.max() == 6);
  CHECK_EQ(f.removal_issue_distance.below(6), u64(2));
  CHECK(f.level_inserts == 13 && f.level_non_tail_inserts == 0 && f.refs_non_increasing_in_locate == 0);
  CHECK(f.max_level_qty == 110 && f.violations.total() == 0 && f.reconciles);

  CHECK(f.exec_gated == (ExecModel{2, 2}) && f.exec_behind_younger_head == 0 && f.exec_gated_at_min_ref == 2);
  CHECK(!f.first_off_model && f.crossed.size() == 2 && f.crossed[0].at == "S 'Q'" && f.crossed[0].examples.empty());
  const CrossSnapshot& eof = f.crossed[1];
  CHECK(eof.crossed_other == 1 && eof.locked_trading == 1 && eof.examples.size() == 2);
  CHECK(f.names[eof.examples[0].loc] == "MSFT");
  CHECK_EQ(f.rings.size(), std::size_t{kRingMax - kRingMin + 1});
  for (const RingFacts& g : f.rings) CHECK(g.evictions == 0 && g.ring_lookups == g.lookups);

  const auto t = findings(f);
  for (const char* id : {"frames", "A1", "A2", "A3", "A3-ring", "A4", "A5", "A6", "A7", "A8", "v0", "shares"})
    CHECK(row(t, id).verdict == (std::string_view(id) == "A2" ? Verdict::fail : Verdict::pass));
  CHECK(row(t, "A9").verdict == Verdict::unmeasured);
}

void older_ref_keeps_priority() {
  Feed feed;
  feed.sys('Q').state(1, 'T')
      .add(1, 20, Side::Bid, 100, 10000).add(1, 30, Side::Bid, 100, 10000)
      .add(1, 10, Side::Bid, 100, 10000).add(1, 25, Side::Bid, 100, 10000)
      .exec(1, 10, 100).exec(1, 20, 40);
  const Facts f = feed.run();

  CHECK(f.refs_non_increasing == 2 && f.level_inserts == 4 && f.level_non_tail_inserts == 2);
  CHECK(f.first_non_tail_insert->ref == 10 && f.first_non_tail_insert->prev_max == 30);
  CHECK(f.exec_gated == (ExecModel{2, 2}) && f.exec_gated_at_min_ref == 2 && !f.first_off_model);
  CHECK(f.removal_issue_distance.count() == 1 && f.removal_issue_distance.max() == 1 && f.removal_span.max() == 20);
  CHECK(row(findings(f), "A1").verdict == Verdict::pass);
}

void broken_day() {
  Feed feed;
  feed.sys('Q').state(1, 'T')
      .add(1, 10, Side::Bid, 100, 10000)
      .add(1, 5, Side::Bid, 100, 10000)
      .add(1, 10, Side::Ask, 100, 10100)  // A5 live duplicate
      .exec(2, 5, 1)                      // A6 wrong locate
      .del(1, 5)
      .add(1, 5, Side::Bid, 1, 10000)     // A5 day-wide reuse
      .exec(1, 10, 1)                     // A1 off-model
      .exec(1, 5, 1);
  const Facts f = feed.run();

  CHECK(f.refs_issued == 4 && f.refs_non_increasing == 3 && f.refs_reused == 2 && f.refs_non_increasing_in_locate == 3);
  CHECK(f.first_non_increasing && f.first_non_increasing->frame == 3 && f.first_non_increasing->ref == 5 &&
        f.first_non_increasing->prev_max == 10);
  CHECK(f.level_inserts == 3 && f.level_non_tail_inserts == 2 && f.first_non_tail_insert->ref == 5 &&
        f.first_non_tail_insert->prev_max == 10);
  CHECK(f.violations.duplicate_ref == 1 && f.violations.wrong_locate == 1 && f.violations.total() == 2 && f.rejected == 2);
  CHECK(f.exec_all == 2 && f.exec_all_at_head == 1 && f.exec_behind_younger_head == 0 && f.exec_all_at_min_ref == 1);
  CHECK(f.exec_gated == (ExecModel{2, 1}) && f.exec_gated_at_min_ref == 1 && f.reconciles);
  CHECK(f.first_off_model->frame == 8 && f.first_off_model->ref == 10 && f.first_off_model->prev_max == 5);

  const auto t = findings(f);
  for (const char* id : {"A1", "A5", "A6", "v0"}) CHECK(row(t, id).verdict == Verdict::fail);
  CHECK(row(t, "A4").verdict == Verdict::pass);
}

void units_and_anchor_policy() {
  Histogram h;
  for (u64 v = 0; v < 1000; ++v) h.add(v * 1000);
  for (unsigned k = 7; k < 20; ++k) CHECK_EQ(h.below(u64(1) << k), ((u64(1) << k) + 999) / 1000);
  const u64 p50 = h.quantile(1, 2);
  CHECK(p50 >= 499000 && p50 <= 499000 + 499000 / 64 && h.quantile(1, 1) == 999000);

  RingSim ring(2);
  ring.insert(1);
  ring.insert(5);
  ring.lookup(1);
  ring.lookup(5);
  ring.remove(1);
  ring.insert(9);
  const RingFacts rf = ring.facts();
  CHECK(rf.evictions == 2 && rf.peak_spill == 1 && rf.lookups == 2 && rf.ring_lookups == 1);

  static_assert(ticks_from_best(10001, 10100) == 1 && ticks_from_best(10001, 16400) == 64);
  static_assert(ticks_from_best(10100, 10001) == 0);
  auto put = [](SideLevels& L, Side s, u32 px) { L.insert(px, key_of(s, px)); };
  auto drop = [](SideLevels& L, Side s, u32 px) { L.erase(px, key_of(s, px)); };

  SideLevels sub;
  put(sub, Side::Ask, 10001);
  put(sub, Side::Ask, 10100);
  put(sub, Side::Ask, 16400);
  CHECK(sub.overflow(64) == 1 && sub.overflow(128) == 1);

  // SPEC §5.4 anchor policy at W = 64 on Ask and Bid.
  constexpr u32 W = 64;
  SideLevels ask;
  i64 anchor = SideLevels::kUnanchored;
  put(ask, Side::Ask, 10000);
  CHECK(!ask.recenter(anchor, W, Side::Ask) && anchor == 10000 - 8 * 100);
  put(ask, Side::Ask, 15500);
  put(ask, Side::Ask, 15600);
  CHECK(!ask.recenter(anchor, W, Side::Ask) && ask.overflow_at(anchor, W) == 1 && ask.overflow(W) == 0);
  put(ask, Side::Ask, 9100);
  CHECK(ask.recenter(anchor, W, Side::Ask) && anchor == 9100 - 8 * 100 && ask.overflow_at(anchor, W) == 2);
  drop(ask, Side::Ask, 9100);
  CHECK(!ask.recenter(anchor, W, Side::Ask) && anchor == 9100 - 8 * 100 && ask.overflow_at(anchor, W) == 2 && ask.overflow(W) == 0);
  put(ask, Side::Ask, 10001);
  CHECK(!ask.recenter(anchor, W, Side::Ask) && ask.overflow_at(anchor, W) == 3);

  SideLevels bid;
  i64 bid_anchor = SideLevels::kUnanchored;
  put(bid, Side::Bid, 10000);
  CHECK(!bid.recenter(bid_anchor, W, Side::Bid));
  put(bid, Side::Bid, 10800);
  CHECK(!bid.recenter(bid_anchor, W, Side::Bid));
  put(bid, Side::Bid, 10900);
  CHECK(bid.recenter(bid_anchor, W, Side::Bid) && bid.overflow_at(bid_anchor, W) == 0);

  // Sub-cent best recenters (end-to-end, Bid, sub-cent-only Ask, and UINT32_MAX Bid wrap).
  const Facts sub_f = Feed{}.add(1, 1, Side::Ask, 100, 10000).add(1, 2, Side::Ask, 100, 15500).add(1, 3, Side::Ask, 100, 9101).run();
  CHECK(sub_f.policy_recenters[0] == 1 && sub_f.policy_peak_overflow[0] == 2 && sub_f.peak_overflow[0] == 1);

  SideLevels sbid;
  i64 sa = SideLevels::kUnanchored;
  put(sbid, Side::Bid, 10000);
  CHECK(!sbid.recenter(sa, W, Side::Bid));
  put(sbid, Side::Bid, 10750);
  CHECK(!sbid.recenter(sa, W, Side::Bid));
  put(sbid, Side::Bid, 10801);
  CHECK(sbid.recenter(sa, W, Side::Bid) && sa == i64(key_of(Side::Bid, 10900)) - 8 * 100 && sbid.overflow_at(sa, W) == 2);

  SideLevels sask;
  i64 saska = SideLevels::kUnanchored;
  put(sask, Side::Ask, 5055);
  CHECK(!sask.recenter(saska, W, Side::Ask) && saska == 5000 - 8 * 100);

  SideLevels top;
  i64 topa = SideLevels::kUnanchored;
  put(top, Side::Bid, ~u32(0));
  CHECK(!top.recenter(topa, W, Side::Bid) && topa == -5 - 8 * 100);
  put(top, Side::Bid, ~u32(0) - 95);
  CHECK(!top.recenter(topa, W, Side::Bid) && top.overflow_at(topa, W) == 1);
}

void edge_cases_and_verdicts() {
  // Rejected prices are not A2/A8 samples; accepted replace uses pre-message best.
  {
    const auto t = findings(Feed{}.add(1, 1, Side::Ask, 0, 10000).run());
    CHECK(row(t, "v0").verdict == Verdict::fail && row(t, "A2").verdict == Verdict::unmeasured &&
          row(t, "A8").verdict == Verdict::unmeasured);

    const Facts f = Feed{}.add(1, 1, Side::Ask, 100, 10000).add(1, 2, Side::Ask, 0, 10100)
                          .add(1, 3, Side::Ask, 0, 10050).replace(1, 9, 10, 100, 10200)
                          .replace(1, 1, 4, 100, 10300).run();
    CHECK(f.rejected == 3 && f.priced == 2 && f.priced_ge_dollar_whole == 2 && f.dist_sub_penny == 0 &&
          f.dist_empty_side == 1 && f.distance.count() == 1 && f.distance.max() == 3);
  }

  // Partial cancel observes A3-ring but not A3's removal claim.
  {
    const Facts f = Feed{}.add(1, 1, Side::Ask, 100, 10000).cancel(1, 1, 10).run();
    CHECK_EQ(f.removal_issue_distance.count(), u64(0));
    const auto t = findings(f);
    CHECK(row(t, "A3").verdict == Verdict::unmeasured && number(row(t, "A3"), "a3.removal_k_99") == 0 &&
          number(row(t, "A3"), "a3.removal_k_999") == 0);
    CHECK(row(t, "A3-ring").verdict == Verdict::pass && number(row(t, "A3-ring"), "a3.k_99") == kRingMin);
  }

  // A feed whose only book message is rejected observes no assumption.
  {
    const Facts f = Feed{}.sys('Q').state(1, 'T').del(1, 7).run();
    CHECK(f.rejected == 1 && f.live_lookups == 0);
    const auto t = findings(f);
    CHECK(row(t, "frames").verdict == Verdict::pass && row(t, "v0").verdict == Verdict::fail);
    for (const char* id : {"A1", "A2", "A3", "A3-ring", "A4", "A5", "A6", "A7", "A8", "A9", "shares"})
      CHECK(row(t, id).verdict == Verdict::unmeasured);
  }

  // A9 verdict table.
  struct Case {
    u64 frames, rejected, pageins;
    bool complete, counters_ok;
    Verdict want;
  };
  for (const Case& c : std::initializer_list<Case>{
           {10, 0, 0, true, true, Verdict::pass},
           {0, 0, 0, false, true, Verdict::fail},
           {10, 1, 0, true, true, Verdict::fail},
           {0, 0, 0, true, true, Verdict::unmeasured},
           {10, 0, 0, true, false, Verdict::unmeasured},
           {10, 0, 1, true, true, Verdict::fail},
       }) {
    Facts f;
    Residency r;
    r.frames = c.frames;
    r.rejected = c.rejected;
    r.replay.pageins = c.pageins;
    r.complete = c.complete;
    r.counters_ok = c.counters_ok;
    f.residency = r;
    CHECK(row(findings(f), "A9").verdict == c.want);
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
