// stats over hand-built feeds: one clean day with a known distance, span and
// overflow profile, one whose refs go back in time and still keep ref
// priority, and one that breaks A1, A5 and A6.
#include "check.hpp"

#include <collimate/stats.hpp>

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
  // Stock fields are 8 bytes, space padded.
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
  for (const Finding& f : t)
    if (f.id == id) return f;
  CHECK(false);
  std::abort();
}

u64 number(const Finding& f, std::string_view key) {
  for (const Number& n : f.numbers)
    if (n.key == key) return n.value;
  CHECK(false);
  std::abort();
}

void clean_day() {
  constexpr u16 L = 1;
  Feed feed;
  feed.sys('O').dir(L, "AAPL").state(L, 'T').sys('Q');
  feed.add(L, 1, Side::Bid, 100, 100000)   // $10.00, empty side: no distance
      .add(L, 2, Side::Bid, 100, 99900)    // d = 1
      .add(L, 3, Side::Bid, 100, 99000)    // d = 10
      .add(L, 4, Side::Bid, 100, 90000)    // d = 100: outside W=64
      .add(L, 5, Side::Bid, 100, 100100)   // improves best, d = 0
      .add(L, 6, Side::Bid, 50, 99955)     // sub-penny >= $1
      .add(L, 7, Side::Ask, 100, 101000)   // empty side
      .exec(L, 5, 100)                     // head of its level
      .add(L, 8, Side::Bid, 10, 100000)    // d = 0, queued behind ref 1
      .exec(L, 1, 10)                      // head, partial
      .del(L, 2)
      .replace(L, 3, 9, 100, 99800);       // d = 2 against best 100000
  feed.dir(2, "MSFT").state(2, 'H').add(2, 10, Side::Bid, 5, 50000).add(2, 11, Side::Ask, 5, 49900);
  feed.dir(3, "QQQ").state(3, 'T').add(3, 12, Side::Bid, 7, 30000).add(3, 13, Side::Ask, 9, 30000);
  const Facts f = feed.run();

  CHECK(!f.decode_error);
  CHECK_EQ(f.frames, u64(24));
  CHECK_EQ(f.types['A'], u64(12));
  CHECK_EQ(f.refs_issued, u64(13));
  CHECK_EQ(f.refs_non_increasing, u64(0));
  CHECK_EQ(f.refs_reused, u64(0));

  CHECK_EQ(f.priced_ge_dollar, u64(13));
  CHECK_EQ(f.priced_ge_dollar_whole, u64(12));

  // Distances {1, 10, 100, 0, 0, 2}: 5 of 6 < 64, all < 128.
  CHECK_EQ(f.distance.count(), u64(6));
  CHECK_EQ(f.distance.quantile(1, 2), u64(1));
  CHECK_EQ(f.distance.max(), u64(100));
  CHECK_EQ(f.dist_improves, u64(1));
  CHECK_EQ(f.dist_sub_penny, u64(1));
  CHECK_EQ(f.dist_empty_side, u64(6));
  CHECK_EQ(window_w(f.distance).value(), u32(128));

  // Bid side at peak: 100100 100000 99955(sub) 99900 99000 90000.
  CHECK_EQ(f.peak_side_levels, u64(6));
  CHECK_EQ(f.peak_overflow[0], u64(2));  // W=64: 90000 and the sub-penny level
  for (std::size_t w = 1; w < kWindows.size(); ++w) CHECK_EQ(f.peak_overflow[w], u64(1));
  // Best moves at most 1 tick from where each side was first anchored.
  CHECK(f.policy_peak_overflow == f.peak_overflow);
  for (const u64 n : f.policy_recenters) CHECK_EQ(n, u64(0));
  CHECK_EQ(f.peak_live_orders, u64(10));
  CHECK_EQ(f.peak_live_levels, u64(9));

  // Removal spans: E5 at max 7 -> 2, D2 -> 6, U-old 3 -> 5. Refs are dense
  // and increasing, so issue distances are the same {2, 6, 5}.
  CHECK_EQ(f.removal_span.count(), u64(3));
  CHECK_EQ(f.removal_span.max(), u64(6));
  CHECK_EQ(f.removal_issue_distance.count(), u64(3));
  CHECK_EQ(f.removal_issue_distance.max(), u64(6));
  CHECK_EQ(f.removal_issue_distance.below(6), u64(2));
  CHECK_EQ(f.level_inserts, u64(13));
  CHECK_EQ(f.level_non_tail_inserts, u64(0));
  CHECK_EQ(f.refs_non_increasing_in_locate, u64(0));

  CHECK_EQ(f.max_level_qty, u64(110));
  CHECK_EQ(f.violations.total(), u64(0));
  CHECK(f.reconciles);

  CHECK_EQ(f.exec_gated.execs, u64(2));
  CHECK_EQ(f.exec_gated.at_head, u64(2));
  CHECK_EQ(f.exec_behind_younger_head, u64(0));
  CHECK_EQ(f.exec_gated_at_min_ref, u64(2));
  CHECK(!f.first_off_model);
  CHECK_EQ(f.crossed.size(), std::size_t{2});
  CHECK(f.crossed[0].at == "S 'Q'" && f.crossed[0].examples.empty());
  const CrossSnapshot& eof = f.crossed[1];
  CHECK_EQ(eof.crossed_other, u64(1));
  CHECK_EQ(eof.locked_trading, u64(1));
  CHECK_EQ(eof.examples.size(), std::size_t{2});
  CHECK(f.names[eof.examples[0].loc] == "MSFT");
  CHECK_EQ(f.rings.size(), std::size_t{kRingMax - kRingMin + 1});
  for (const RingFacts& g : f.rings) CHECK(g.evictions == 0 && g.ring_lookups == g.lookups);

  const auto t = findings(f);
  for (const char* id : {"frames", "A1", "A2", "A3", "A3-ring", "A4", "A5", "A6", "A7", "A8", "v0", "shares"})
    CHECK(row(t, id).verdict == (std::string_view(id) == "A2" ? Verdict::fail : Verdict::pass));
  CHECK(row(t, "A9").verdict == Verdict::unmeasured);
}

// Orders entered before the open arrive at the open with their entry-time
// refs; NASDAQ fills them first, and so does v0.
void older_ref_keeps_priority() {
  Feed feed;
  feed.sys('Q').state(1, 'T');
  feed.add(1, 20, Side::Bid, 100, 10000)
      .add(1, 30, Side::Bid, 100, 10000)
      .add(1, 10, Side::Bid, 100, 10000)  // ahead of 20 and 30
      .add(1, 25, Side::Bid, 100, 10000)  // between 20 and 30
      .exec(1, 10, 100)
      .exec(1, 20, 40);
  const Facts f = feed.run();

  CHECK_EQ(f.refs_non_increasing, u64(2));
  CHECK_EQ(f.level_inserts, u64(4));
  CHECK_EQ(f.level_non_tail_inserts, u64(2));
  CHECK_EQ(f.first_non_tail_insert->ref, u64(10));
  CHECK_EQ(f.first_non_tail_insert->prev_max, u64(30));
  CHECK(f.exec_gated == (ExecModel{2, 2}));
  CHECK_EQ(f.exec_gated_at_min_ref, u64(2));
  CHECK(!f.first_off_model);
  // Ref 10 dies after 25 was added: one later add, though 20 below the max ref.
  CHECK_EQ(f.removal_issue_distance.count(), u64(1));
  CHECK_EQ(f.removal_issue_distance.max(), u64(1));
  CHECK_EQ(f.removal_span.max(), u64(20));
  const auto t = findings(f);
  CHECK(row(t, "A1").verdict == Verdict::pass);
}

void broken_day() {
  Feed feed;
  feed.sys('Q').state(1, 'T');
  feed.add(1, 10, Side::Bid, 100, 10000)
      .add(1, 5, Side::Bid, 100, 10000)   // below the day max: lands ahead of 10
      .add(1, 10, Side::Ask, 100, 10100)  // A5: live duplicate, rejected by v0
      .exec(2, 5, 1)                      // A6: ref 5 lives on locate 1
      .del(1, 5)
      .add(1, 5, Side::Bid, 1, 10000)     // A5 day-wide: 5 again after it died, ahead of 10 again
      .exec(1, 10, 1)                     // A1: 5 is the smallest live ref, yet 10 fills
      .exec(1, 5, 1);
  const Facts f = feed.run();

  CHECK_EQ(f.refs_issued, u64(4));
  CHECK_EQ(f.refs_non_increasing, u64(3));
  CHECK(f.first_non_increasing.has_value());
  CHECK_EQ(f.first_non_increasing->frame, u64(3));
  CHECK_EQ(f.first_non_increasing->ref, u64(5));
  CHECK_EQ(f.first_non_increasing->prev_max, u64(10));
  CHECK_EQ(f.refs_reused, u64(2));
  CHECK_EQ(f.refs_non_increasing_in_locate, u64(3));
  CHECK_EQ(f.level_inserts, u64(3));
  CHECK_EQ(f.level_non_tail_inserts, u64(2));
  CHECK_EQ(f.first_non_tail_insert->ref, u64(5));
  CHECK_EQ(f.first_non_tail_insert->prev_max, u64(10));
  CHECK_EQ(f.violations.duplicate_ref, u64(1));
  CHECK_EQ(f.violations.wrong_locate, u64(1));
  CHECK_EQ(f.violations.total(), u64(2));
  CHECK_EQ(f.rejected, u64(2));
  CHECK_EQ(f.exec_all, u64(2));
  CHECK_EQ(f.exec_all_at_head, u64(1));
  CHECK_EQ(f.exec_behind_younger_head, u64(0));
  CHECK_EQ(f.exec_all_at_min_ref, u64(1));
  CHECK(f.exec_gated == (ExecModel{2, 1}));
  CHECK_EQ(f.exec_gated_at_min_ref, u64(1));
  CHECK_EQ(f.first_off_model->frame, u64(8));
  CHECK_EQ(f.first_off_model->ref, u64(10));
  CHECK_EQ(f.first_off_model->prev_max, u64(5));
  CHECK(f.reconciles);

  const auto t = findings(f);
  for (const char* id : {"A1", "A5", "A6", "v0"}) CHECK(row(t, id).verdict == Verdict::fail);
  CHECK(row(t, "A4").verdict == Verdict::pass);
}

void histogram_bounds() {
  Histogram h;
  for (u64 v = 0; v < 1000; ++v) h.add(v * 1000);
  for (unsigned k = 7; k < 20; ++k) {
    const u64 x = u64(1) << k;
    CHECK_EQ(h.below(x), (x + 999) / 1000);
  }
  const u64 p50 = h.quantile(1, 2);
  CHECK(p50 >= 499000 && p50 <= 499000 + 499000 / 64);
  CHECK_EQ(h.quantile(1, 1), u64(999000));

  RingSim ring(2);
  ring.insert(1);
  ring.insert(5);  // same slot: 1 goes to the spill
  ring.lookup(1);
  ring.lookup(5);
  ring.remove(1);
  ring.insert(9);  // evicts 5
  CHECK_EQ(ring.evictions(), u64(2));
  CHECK_EQ(ring.peak_spill(), u64(1));
  CHECK_EQ(ring.lookups(), u64(2));
  CHECK_EQ(ring.ring_lookups(), u64(1));

  SideLevels ask;
  ask.insert(10001, key_of(Side::Ask, 10001));  // sub-penny best
  ask.insert(10100, key_of(Side::Ask, 10100));  // ceil(99/100) = 1 tick
  ask.insert(16400, key_of(Side::Ask, 16400));  // ceil(6399/100) = 64 ticks
  static_assert(ticks_from_best(10001, 10100) == 1 && ticks_from_best(10001, 16400) == 64);
  static_assert(ticks_from_best(10100, 10001) == 0);
  CHECK_EQ(ask.overflow(64), u64(1));  // from 10100, 16400 is tick 63: only the sub-penny level is out
  CHECK_EQ(ask.overflow(128), u64(1));
}

// SPEC 5.4 at W = 64: the anchor puts the best whole-cent level at tick 8 and
// stays until that level leaves the window, so the window reaches 55 ticks
// behind best, not 63.
void anchor_policy_at_w64() {
  constexpr u32 W = 64;
  SideLevels ask;
  i64 anchor = SideLevels::kUnanchored;
  auto put = [&](u32 px) { ask.insert(px, key_of(Side::Ask, px)); };
  auto drop = [&](u32 px) { ask.erase(px, key_of(Side::Ask, px)); };

  put(10000);
  CHECK(!ask.recenter(anchor, W, Side::Ask));  // first anchoring
  CHECK_EQ(anchor, i64(10000 - 8 * 100));
  put(15500);  // 55 ticks behind: tick 63, inside
  put(15600);  // 56 ticks behind: tick 64, outside
  CHECK(!ask.recenter(anchor, W, Side::Ask));
  CHECK_EQ(ask.overflow_at(anchor, W), u64(1));
  CHECK_EQ(ask.overflow(W), u64(0));  // the lower bound misses it

  put(9100);  // best moves 9 ticks below the anchor's 8
  CHECK(ask.recenter(anchor, W, Side::Ask));
  CHECK_EQ(anchor, i64(9100 - 8 * 100));
  CHECK_EQ(ask.overflow_at(anchor, W), u64(2));  // 15500 and 15600: window ends at 14600
  drop(9100);  // best back at 10000, tick 17: inside, so the anchor stays
  CHECK(!ask.recenter(anchor, W, Side::Ask));
  CHECK_EQ(anchor, i64(9100 - 8 * 100));
  CHECK_EQ(ask.overflow_at(anchor, W), u64(2));
  CHECK_EQ(ask.overflow(W), u64(0));

  put(10001);  // non-whole-cent behind best: overflow, and the anchor stays
  CHECK(!ask.recenter(anchor, W, Side::Ask));
  CHECK_EQ(ask.overflow_at(anchor, W), u64(3));

  SideLevels bid;  // bid keys run the other way: a higher price is a smaller key
  i64 bid_anchor = SideLevels::kUnanchored;
  bid.insert(10000, key_of(Side::Bid, 10000));
  CHECK(!bid.recenter(bid_anchor, W, Side::Bid));
  bid.insert(10800, key_of(Side::Bid, 10800));  // 8 ticks better: tick 0, inside
  CHECK(!bid.recenter(bid_anchor, W, Side::Bid));
  bid.insert(10900, key_of(Side::Bid, 10900));  // 9 ticks better: outside
  CHECK(bid.recenter(bid_anchor, W, Side::Bid));
  CHECK_EQ(bid.overflow_at(bid_anchor, W), u64(0));
}

// A2 and A8 sample a price only once the book accepts its message, against
// the side's best before it.
void rejected_prices_are_not_samples() {
  Feed only_rejected;
  only_rejected.add(1, 1, Side::Ask, 0, 10000);  // zero quantity
  const auto t = findings(only_rejected.run());
  CHECK(row(t, "v0").verdict == Verdict::fail);
  CHECK(row(t, "A2").verdict == Verdict::unmeasured);
  CHECK(row(t, "A8").verdict == Verdict::unmeasured);

  Feed feed;
  feed.add(1, 1, Side::Ask, 100, 10000)  // empty side
      .add(1, 2, Side::Ask, 0, 10100)    // zero quantity
      .add(1, 3, Side::Ask, 0, 10050)    // zero quantity, sub-penny
      .replace(1, 9, 10, 100, 10200)     // unknown ref
      .replace(1, 1, 4, 100, 10300);     // accepted: 3 ticks behind the best before it, its own old order
  const Facts f = feed.run();
  CHECK_EQ(f.rejected, u64(3));
  CHECK_EQ(f.priced, u64(2));
  CHECK_EQ(f.priced_ge_dollar_whole, u64(2));
  CHECK_EQ(f.dist_sub_penny, u64(0));
  CHECK_EQ(f.dist_empty_side, u64(1));
  CHECK_EQ(f.distance.count(), u64(1));
  CHECK_EQ(f.distance.max(), u64(3));
}

// A partial cancel is a ring lookup but no removal: the ring gate has
// evidence, SPEC A3's removal claim has none.
void lookup_without_removal() {
  Feed feed;
  feed.add(1, 1, Side::Ask, 100, 10000).cancel(1, 1, 10);
  const Facts f = feed.run();
  CHECK_EQ(f.removal_issue_distance.count(), u64(0));
  const auto t = findings(f);
  CHECK(row(t, "A3").verdict == Verdict::unmeasured);
  CHECK_EQ(number(row(t, "A3"), "a3.removal_k_99"), u64(0));
  CHECK_EQ(number(row(t, "A3"), "a3.removal_k_999"), u64(0));
  CHECK(row(t, "A3-ring").verdict == Verdict::pass);
  CHECK_EQ(number(row(t, "A3-ring"), "a3.k_99"), u64(kRingMin));
}

// SPEC 5.4 recenters when the side's best leaves the window, and a
// non-whole-cent best is the side's best too: the anchor moves so its tick
// (the nearest whole-cent price at or better than it) sits at W/8.
void sub_cent_best_recenters() {
  constexpr u16 L = 1;
  Feed feed;
  feed.add(L, 1, Side::Ask, 100, 10000)  // anchor 9200: window [9200, 15600)
      .add(L, 2, Side::Ask, 100, 15500)  // tick 63, inside
      .add(L, 3, Side::Ask, 100, 9101);  // best below the anchor: tick 9100, anchor 8300
  const Facts f = feed.run();
  CHECK_EQ(f.policy_recenters[0], u64(1));
  CHECK_EQ(f.policy_peak_overflow[0], u64(2));  // 9101 and 15500: window ends at 14700
  CHECK_EQ(f.peak_overflow[0], u64(1));         // from 10000, only 9101 is out

  constexpr u32 W = 64;
  SideLevels bid;
  i64 anchor = SideLevels::kUnanchored;
  bid.insert(10000, key_of(Side::Bid, 10000));
  CHECK(!bid.recenter(anchor, W, Side::Bid));
  bid.insert(10750, key_of(Side::Bid, 10750));  // tick 10800: 8 ticks better, inside
  CHECK(!bid.recenter(anchor, W, Side::Bid));
  bid.insert(10801, key_of(Side::Bid, 10801));  // tick 10900: outside
  CHECK(bid.recenter(anchor, W, Side::Bid));
  CHECK_EQ(anchor, i64(key_of(Side::Bid, 10900)) - 8 * 100);
  CHECK_EQ(bid.overflow_at(anchor, W), u64(2));  // both non-whole-cent levels

  SideLevels ask;  // a side with only non-whole-cent levels anchors on its best's tick
  i64 ask_anchor = SideLevels::kUnanchored;
  ask.insert(5055, key_of(Side::Ask, 5055));
  CHECK(!ask.recenter(ask_anchor, W, Side::Ask));
  CHECK_EQ(ask_anchor, i64(5000 - 8 * 100));

  SideLevels top;  // a bid's tick rounds up past UINT32_MAX without wrapping
  i64 top_anchor = SideLevels::kUnanchored;
  top.insert(4294967295u, key_of(Side::Bid, 4294967295u));
  CHECK(!top.recenter(top_anchor, W, Side::Bid));
  CHECK_EQ(top_anchor, i64(-5 - 8 * 100));
  top.insert(4294967200u, key_of(Side::Bid, 4294967200u));
  CHECK(!top.recenter(top_anchor, W, Side::Bid));
  CHECK_EQ(top.overflow_at(top_anchor, W), u64(1));
}

// A feed whose only book message is rejected observes no assumption.
void rejected_only() {
  Feed feed;
  feed.sys('Q').state(1, 'T').del(1, 7);
  const Facts f = feed.run();
  CHECK_EQ(f.rejected, u64(1));
  CHECK_EQ(f.live_lookups, u64(0));
  const auto t = findings(f);
  CHECK(row(t, "frames").verdict == Verdict::pass);
  CHECK(row(t, "v0").verdict == Verdict::fail);
  for (const char* id : {"A1", "A2", "A3", "A3-ring", "A4", "A5", "A6", "A7", "A8", "A9", "shares"})
    CHECK(row(t, id).verdict == Verdict::unmeasured);
}

// A9 passes only a replay that ran: counters read, the whole input decoded,
// no book message rejected, at least one frame.
void residency_verdicts() {
  auto a9 = [](Residency r) {
    Facts f;
    f.residency = r;
    return row(findings(f), "A9").verdict;
  };
  Residency clean;
  clean.frames = 10;
  clean.complete = true;
  CHECK(a9(clean) == Verdict::pass);
  Residency zero_length = clean;  // a two-byte zero-length frame: nothing replayed
  zero_length.frames = 0;
  zero_length.complete = false;
  CHECK(a9(zero_length) == Verdict::fail);
  Residency rejected = clean;
  rejected.rejected = 1;
  CHECK(a9(rejected) == Verdict::fail);
  Residency empty = clean;
  empty.frames = 0;
  CHECK(a9(empty) == Verdict::unmeasured);
  Residency unread = clean;
  unread.counters_ok = false;
  CHECK(a9(unread) == Verdict::unmeasured);
  Residency faulted = clean;
  faulted.replay.pageins = 1;
  CHECK(a9(faulted) == Verdict::fail);
}

}  // namespace

int main() {
  clean_day();
  older_ref_keeps_priority();
  broken_day();
  histogram_bounds();
  residency_verdicts();
  anchor_policy_at_w64();
  sub_cent_best_recenters();
  lookup_without_removal();
  rejected_prices_are_not_samples();
  rejected_only();
}
