#pragma once
// W1 evidence for SPEC §6 assumptions A1..A9. analyze() makes one pass over a
// day via V0Book and a Delta tap so peaks and distances reflect accepted book
// state. report() turns the facts into key/value rows for docs/stats.
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "collimate/book.hpp"
#include "collimate/wire.hpp"

namespace collimate::stats {

inline constexpr std::size_t kLocates = 65536;
inline constexpr std::array<u32, 7> kWindows = {64, 128, 256, 512, 1024, 2048, 4096};
inline constexpr unsigned kRingMin = 16, kRingMax = 26, kRingDefault = 22;
inline constexpr u32 kDollar = 10000;  // Price(4)
inline constexpr u32 kCent = 100;
using i64 = std::int64_t;

// SPEC §5.2: smaller key = better price on both sides.
inline constexpr u32 key_of(Side s, u32 px) noexcept { return px ^ (u32(s) - 1u); }

// Distance behind the side's best in $0.01 ticks rounded up; 0 at or better than best.
inline constexpr u64 ticks_from_best(u32 best_key, u32 key) noexcept {
  return key <= best_key ? 0 : (u64(key - best_key) + kCent - 1) / kCent;
}

// Log-linear histogram: exact below 2^(S+1), then 2^S sub-buckets per power of
// two so every power of two is an exact boundary.
class Histogram {
 public:
  static constexpr unsigned S = 6;

  void add(u64 v) noexcept {
    ++n_[index(v)];
    ++count_;
    max_ = std::max(max_, v);
  }
  u64 count() const noexcept { return count_; }
  u64 max() const noexcept { return max_; }

  u64 below(u64 x) const noexcept {
    u64 s = 0;
    for (unsigned i = 0; i < index(x); ++i) s += n_[i];
    return s;
  }

  // Bucket upper bound at ceil(num/den * count), capped at max().
  u64 quantile(u64 num, u64 den) const noexcept {
    if (count_ == 0) return 0;
    const u64 rank = std::max<u64>(1, (num * count_ + den - 1) / den);
    u64 s = 0;
    for (unsigned i = 0; i < n_.size(); ++i)
      if ((s += n_[i]) >= rank) return std::min(upper(i), max_);
    return max_;
  }

 private:
  static constexpr u64 kSub = u64(1) << S;
  static unsigned index(u64 v) noexcept {
    if (v < kSub) return unsigned(v);
    const auto e = unsigned(63 - std::countl_zero(v));
    return unsigned((e - S + 1) << S) | unsigned((v >> (e - S)) & (kSub - 1));
  }
  static u64 upper(unsigned i) noexcept {
    const unsigned b = i >> S;
    if (b == 0) return i;
    const unsigned shift = b - 1;
    return ((kSub + (i & (kSub - 1))) << shift) + ((u64(1) << shift) - 1);
  }
  std::array<u64, (64 - S + 1) << S> n_{};
  u64 count_ = 0, max_ = 0;
};

// Live levels for one side of one locate as sorted keys, best first, plus one
// dense-window anchor per entry of kWindows. Sub-cent prices stay separate
// because DenseLadder always sends them to overflow (SPEC §5.4).
struct SideLevels {
  Side side;
  std::vector<u32> whole{}, sub{};
  std::array<std::optional<i64>, kWindows.size()> anchor{};

  std::size_t size() const noexcept { return whole.size() + sub.size(); }
  void insert(u32 px) {
    const u32 key = key_of(side, px);
    auto& v = px % kCent == 0 ? whole : sub;
    v.insert(std::ranges::lower_bound(v, key), key);
  }
  void erase(u32 px) {
    auto& v = px % kCent == 0 ? whole : sub;
    v.erase(std::ranges::lower_bound(v, key_of(side, px)));
  }

  // SPEC §5.4 anchor policy: when the side's best leaves [anchor, anchor + W ticks),
  // put its whole-cent tick at W/8. Returns true only when an existing anchor moved.
  bool recenter(std::size_t w) noexcept {
    if (size() == 0) return false;
    const u32 best = std::min(whole.empty() ? ~u32(0) : whole.front(), sub.empty() ? ~u32(0) : sub.front());
    const i64 span = i64(kWindows[w]) * kCent;
    if (anchor[w] && best >= *anchor[w] && best < *anchor[w] + span) return false;
    const u32 px = key_of(side, best);
    // 64-bit: a bid tick rounds up and can pass UINT32_MAX, giving a negative key.
    const i64 tick_key = side == Side::Ask ? i64(px / kCent) * kCent
                                           : i64(~u32(0)) - (i64(px) + kCent - 1) / kCent * kCent;
    return std::exchange(anchor[w], tick_key - span / 8).has_value();
  }

  // Levels outside window w. Needs a prior recenter(w).
  u64 overflow(std::size_t w) const noexcept {
    const auto key = [](u32 k) { return i64(k); };
    const auto lo = std::ranges::lower_bound(whole, *anchor[w], {}, key);
    const auto hi = std::ranges::lower_bound(whole, *anchor[w] + i64(kWindows[w]) * kCent, {}, key);
    return size() - u64(hi - lo);
  }
};

struct RingFacts {
  unsigned k;
  u64 hits = 0, evictions = 0, peak_spill = 0;
};

// SPEC §5.4 RingRefIndex occupancy for one k. Each live order sits in either its
// ring slot or the spill, so a counter suffices for spill occupancy.
class RingSim {
 public:
  explicit RingSim(unsigned k) : f_{k}, slot_(std::size_t(1) << k) {}

  void insert(u64 ref) {
    u32& s = slot(ref);
    if (s != 0) {
      ++f_.evictions;
      f_.peak_spill = std::max(f_.peak_spill, ++spill_);
    }
    s = tag(ref);
  }
  void remove(u64 ref) {
    if (u32& s = slot(ref); s == tag(ref)) s = 0;
    else --spill_;
  }
  void lookup(u64 ref) { f_.hits += slot(ref) == tag(ref); }
  const RingFacts& facts() const noexcept { return f_; }

 private:
  u32& slot(u64 ref) noexcept { return slot_[static_cast<std::size_t>(ref & (slot_.size() - 1))]; }
  // u32 tags keep all 11 rings at ~0.5 GB; real ITCH refs stay below 2^34.
  u32 tag(u64 ref) const noexcept {
    const u64 t = (ref >> f_.k) + 1;
    if (t > ~u32(0)) std::abort();
    return static_cast<u32>(t);
  }

  RingFacts f_;
  std::vector<u32> slot_;
  u64 spill_ = 0;
};

struct CrossSnapshot {
  std::string at;
  u64 locked_trading = 0, locked_other = 0, crossed_trading = 0, crossed_other = 0;
  std::vector<std::string> examples{};
};

struct Facts {
  u64 bytes = 0, frames = 0;
  std::optional<wire::Error> decode_error;
  std::array<u64, 128> types{};

  // A1, A5
  ExecModel execs;
  u64 refs_issued = 0, refs_non_increasing = 0, refs_reused = 0;
  u64 refs_non_increasing_in_locate = 0, level_inserts = 0, level_non_tail_inserts = 0;
  bool reuse_exact = true;

  // A2
  u64 priced_ge_dollar = 0, priced_ge_dollar_whole = 0;

  // A3
  std::vector<RingFacts> rings;

  // A4, A6, v0
  u64 max_level_qty = 0, live_lookups = 0, rejected = 0;
  Violations violations;

  // A7
  u64 peak_live_orders = 0, peak_live_levels = 0, peak_side_levels = 0;
  u16 max_locate = 0;
  std::array<u64, kWindows.size()> peak_overflow{}, recenters{};

  // A8
  Histogram distance;
  u64 dist_sub_penny = 0, dist_empty_side = 0, dist_improves = 0;

  // EOF
  ShareFlow shares;
  u64 live_shares = 0, live_orders_eof = 0, live_levels_eof = 0;
  bool reconciles = false;
  std::vector<CrossSnapshot> crossed;
};

// Keeps message views, so the scanned bytes must outlive it.
class Analyzer {
 public:
  Analyzer()
      : book_(kLocates, Tap{this}),
        sides_(kLocates, {SideLevels{Side::Bid}, SideLevels{Side::Ask}}),
        last_ref_(kLocates),
        last_h_(kLocates) {
    for (unsigned k = kRingMin; k <= kRingMax; ++k) rings_.emplace_back(k);
  }
  Analyzer(const Analyzer&) = delete;
  Analyzer& operator=(const Analyzer&) = delete;

  template <class M>
  bool operator()(const M& m) {
    ++f_.frames;
    ++f_.types[static_cast<u8>(M::tag)];
    f_.max_locate = std::max(f_.max_locate, m.locate());
    if constexpr (wire::BookMessage<M>) {
      f_.rejected += !on_book(m);
      settle();
    } else if constexpr (std::same_as<M, wire::SystemEvent>) {
      if (m.event_code() == 'Q' || m.event_code() == 'M') snapshot(std::format("S{}", m.event_code()));
    } else if constexpr (std::same_as<M, wire::TradingAction>) {
      last_h_[m.locate()] = m;
    }
    return true;
  }

  Facts finish(const wire::Result& r) {
    if (!r) f_.decode_error = r.error();
    f_.violations = book_.violations();
    f_.shares = book_.shares();
    f_.live_shares = book_.live_shares();
    f_.reconciles = book_.reconciles();
    f_.execs = book_.exec_model();
    f_.live_orders_eof = book_.live_orders();
    f_.live_levels_eof = live_levels_;
    snapshot("EOF");
    for (const RingSim& g : rings_) f_.rings.push_back(g.facts());
    return std::move(f_);
  }

 private:
  struct Tap {
    Analyzer* a;
    void on_delta(const Delta& d) { a->on_delta(d); }
    void on_fill(const Fill&) noexcept {}
  };

  template <class M>
  bool on_book(const M& m) {
    if constexpr (std::same_as<M, wire::AddOrder> || std::same_as<M, wire::AddOrderMpid>) {
      return apply_priced(m, m.ref(), m.side());
    } else {
      lookup(m.ref());
      if constexpr (std::same_as<M, wire::OrderReplace>) return apply_priced(m, m.new_ref(), book_.links(m.ref()).side);
      else return wire::project(book_, m);
    }
  }

  template <class M>
  bool apply_priced(const M& m, u64 ref, Side s) {
    issue(m.locate(), ref);
    const Top best = book_.top(m.locate(), s);
    if (!wire::project(book_, m)) return false;
    ++f_.level_inserts;
    f_.level_non_tail_inserts += book_.links(ref).next_ref != 0;
    const u32 px = m.price();
    const bool whole = px % kCent == 0;
    if (px >= kDollar) {
      ++f_.priced_ge_dollar;
      f_.priced_ge_dollar_whole += whole;
    }
    if (!whole) {
      ++f_.dist_sub_penny;
    } else if (best.qty == 0) {
      ++f_.dist_empty_side;
    } else {
      const u32 key = key_of(s, px), best_key = key_of(s, best.price);
      f_.dist_improves += key < best_key;
      f_.distance.add(ticks_from_best(best_key, key));
    }
    return true;
  }

  void lookup(u64 ref) {
    if (!book_.live(ref)) return;
    ++f_.live_lookups;
    for (RingSim& r : rings_) r.lookup(ref);
  }

  void issue(u16 loc, u64 ref) {
    ++f_.refs_issued;
    f_.refs_non_increasing += ref <= max_ref_;
    f_.refs_non_increasing_in_locate += ref <= last_ref_[loc];
    max_ref_ = std::max(max_ref_, ref);
    last_ref_[loc] = std::max(last_ref_[loc], ref);
    // 2 GiB bitset cap; larger refs turn reuse into a lower bound.
    if (ref >= (u64(1) << 34)) {
      f_.reuse_exact = false;
      return;
    }
    const auto w = static_cast<std::size_t>(ref >> 6);
    if (w >= seen_.size()) seen_.resize(std::max(w + 1, seen_.size() * 2));
    const u64 bit = u64(1) << (ref & 63);
    f_.refs_reused += (seen_[w] & bit) != 0;
    seen_[w] |= bit;
  }

  // V0Book updates the level total before it emits the delta and erases an
  // empty level after, so level() is valid here.
  void on_delta(const Delta& d) {
    const u64 q = book_.level(d.locate, d.side, d.price).qty;
    f_.max_level_qty = std::max(f_.max_level_qty, q);
    SideLevels& L = sides_[d.locate][static_cast<std::size_t>(d.side)];
    if (q == 0) {
      --live_levels_;
      L.erase(d.price);
      touched_ = &L;
    } else if (d.old_qty == 0 && q == d.new_qty) {
      ++live_levels_;
      L.insert(d.price);
      touched_ = &L;
    }
    if (d.old_qty == 0)
      for (RingSim& r : rings_) r.insert(d.ref);
    if (d.new_qty == 0)
      for (RingSim& r : rings_) r.remove(d.ref);
  }

  void snapshot(std::string at) {
    CrossSnapshot c{std::move(at)};
    for (std::size_t i = 0; i < kLocates; ++i) {
      const auto loc = static_cast<u16>(i);
      const Top bid = book_.top(loc, Side::Bid), ask = book_.top(loc, Side::Ask);
      if (bid.qty == 0 || ask.qty == 0 || bid.price < ask.price) continue;
      const bool locked = bid.price == ask.price;
      const char state = last_h_[i] ? last_h_[i]->trading_state() : '?';
      ++(locked ? (state == 'T' ? c.locked_trading : c.locked_other)
                : (state == 'T' ? c.crossed_trading : c.crossed_other));
      if (c.examples.size() < 4)
        c.examples.push_back(std::format("{} locate={} state={} bid={}x{} ask={}x{}",
                                         last_h_[i] ? last_h_[i]->stock() : "?", loc, state, bid.price, bid.qty,
                                         ask.price, ask.qty));
    }
    f_.crossed.push_back(std::move(c));
  }

  // Peaks are per message, so the inside of a U does not count.
  void settle() {
    f_.peak_live_orders = std::max<u64>(f_.peak_live_orders, book_.live_orders());
    f_.peak_live_levels = std::max(f_.peak_live_levels, live_levels_);
    if (!touched_) return;
    f_.peak_side_levels = std::max<u64>(f_.peak_side_levels, touched_->size());
    for (std::size_t w = 0; w < kWindows.size(); ++w) {
      f_.recenters[w] += touched_->recenter(w);
      f_.peak_overflow[w] = std::max(f_.peak_overflow[w], touched_->overflow(w));
    }
    touched_ = nullptr;
  }

  Facts f_;
  V0Book<Tap> book_;
  std::vector<std::array<SideLevels, 2>> sides_;
  std::vector<u64> seen_, last_ref_;
  std::vector<std::optional<wire::TradingAction>> last_h_;
  std::vector<RingSim> rings_;
  u64 max_ref_ = 0, live_levels_ = 0;
  SideLevels* touched_ = nullptr;  // the one side whose level set this message changed
};

inline Facts analyze(wire::Bytes bytes) {
  Analyzer a;
  Facts f = a.finish(wire::scan(bytes, a));
  f.bytes = bytes.size();
  return f;
}

struct Usage {
  u64 major_faults = 0, pageins = 0, disk_read_bytes = 0;
  friend Usage operator-(const Usage& a, const Usage& b) noexcept {
    return {a.major_faults - b.major_faults, a.pageins - b.pageins, a.disk_read_bytes - b.disk_read_bytes};
  }
};

struct Residency {
  u64 file_bytes = 0, mapped_bytes = 0, memsize_bytes = 0;
  Usage pretouch, replay;
  u64 pretouch_ms = 0, replay_ms = 0, frames = 0, rejected = 0;
  bool complete = false, counters_ok = true;
  u64 peak_rss_bytes = 0, resident_bytes_after = 0;
};

struct Report {
  std::vector<std::pair<std::string, std::string>> rows;

  void add(std::string key, std::string value) { rows.emplace_back(std::move(key), std::move(value)); }
  void add(std::string key, u64 value) { add(std::move(key), std::to_string(value)); }
  void verdict(std::string_view id, bool observed, bool ok) {
    add(std::format("{}.verdict", id), !observed ? "UNMEASURED" : ok ? "PASS" : "FAIL");
  }
};

inline u64 ppm(u64 part, u64 whole) noexcept { return whole ? part * 1'000'000 / whole : 0; }

// Smallest supported W covering p99.9; 0 if none does.
inline u32 window_w(const Histogram& h) noexcept {
  for (const u32 w : kWindows)
    if (h.below(w) * 1000 >= 999 * h.count()) return w;
  return 0;
}

inline Report report(const Facts& f) {
  Report r;
  const Violations& v = f.violations;

  r.verdict("frames", true, !f.decode_error);
  r.add("frames", f.frames);
  r.add("bytes", f.bytes);
  for (const wire::Spec& s : wire::specs)
    r.add(std::format("types.{}.{}", s.tag, s.name), f.types[static_cast<u8>(s.tag)]);

  r.verdict("A1", f.execs.execs, f.execs.at_head == f.execs.execs);
  r.add("a1.execs", f.execs.execs);
  r.add("a1.execs_at_head", f.execs.at_head);
  r.add("a1.issued", f.refs_issued);
  r.add("a1.non_increasing", f.refs_non_increasing);
  r.add("a1.non_increasing_within_locate", f.refs_non_increasing_in_locate);
  r.add("a1.level_inserts", f.level_inserts);
  r.add("a1.level_non_tail_inserts", f.level_non_tail_inserts);

  r.verdict("A2", f.priced_ge_dollar, f.priced_ge_dollar_whole == f.priced_ge_dollar);
  r.add("a2.priced", f.level_inserts);
  r.add("a2.ge_dollar", f.priced_ge_dollar);
  r.add("a2.ge_dollar_whole_cent", f.priced_ge_dollar_whole);
  r.add("a2.ge_dollar_sub_penny", f.priced_ge_dollar - f.priced_ge_dollar_whole);
  r.add("a2.whole_cent_ppm", ppm(f.priced_ge_dollar_whole, f.priced_ge_dollar));

  // Smallest k whose ring serves num/den of the lookups; 0 if none does.
  auto hit_k = [&](u64 num, u64 den) -> unsigned {
    for (const RingFacts& g : f.rings)
      if (f.live_lookups && g.hits * den >= num * f.live_lookups) return g.k;
    return 0;
  };
  r.verdict("A3", f.live_lookups, f.rings[kRingDefault - kRingMin].hits * 100 >= 99 * f.live_lookups);
  r.add("a3.k_99", hit_k(99, 100));
  r.add("a3.k_999", hit_k(999, 1000));
  for (const RingFacts& g : f.rings) {
    r.add(std::format("a3.k{}.ring_hit_ppm", g.k), ppm(g.hits, f.live_lookups));
    r.add(std::format("a3.k{}.evictions", g.k), g.evictions);
    r.add(std::format("a3.k{}.peak_spill", g.k), g.peak_spill);
  }

  r.verdict("A4", f.level_inserts, f.max_level_qty < (u64(1) << 32) && v.level_overflow == 0);
  r.add("a4.max_level_qty", f.max_level_qty);
  r.add("a4.v0_level_overflow", v.level_overflow);

  const bool reused = v.duplicate_ref != 0 || f.refs_reused != 0;
  r.verdict("A5", reused || f.reuse_exact ? f.refs_issued : 0, !reused);
  r.add("a5.v0_duplicate_live_ref", v.duplicate_ref);
  r.add("a5.reused_day_wide", f.refs_reused);

  r.verdict("A6", f.live_lookups, v.wrong_locate == 0);
  r.add("a6.v0_wrong_locate", v.wrong_locate);
  r.add("a6.live_lookups", f.live_lookups);

  r.verdict("v0", f.level_inserts + f.rejected, v.total() == 0);
  r.add("v0.bad_locate", v.bad_locate);
  r.add("v0.unknown_ref", v.unknown_ref);
  r.add("v0.wrong_locate", v.wrong_locate);
  r.add("v0.bad_shares", v.bad_shares);
  r.add("v0.zero_qty", v.zero_qty);
  r.add("v0.level_overflow", v.level_overflow);
  r.add("v0.duplicate_ref", v.duplicate_ref);
  r.add("v0.rejected_messages", f.rejected);

  r.verdict("A7", f.peak_live_orders, f.peak_live_orders < (u64(1) << 32) && f.peak_live_levels < (u64(1) << 32));
  r.add("a7.peak_live_orders", f.peak_live_orders);
  r.add("a7.peak_live_levels", f.peak_live_levels);
  r.add("a7.peak_levels_one_side", f.peak_side_levels);
  r.add("a7.max_locate", f.max_locate);
  r.add("a7.live_orders_eof", f.live_orders_eof);
  r.add("a7.live_levels_eof", f.live_levels_eof);
  for (std::size_t w = 0; w < kWindows.size(); ++w) {
    r.add(std::format("a7.policy.peak_overflow_W{}", kWindows[w]), f.peak_overflow[w]);
    r.add(std::format("a7.policy.recenters_W{}", kWindows[w]), f.recenters[w]);
  }

  const Histogram& d = f.distance;
  const u32 w = window_w(d);
  r.verdict("A8", d.count(), w != 0);
  r.add("a8.W", w ? w : kWindows.back());
  r.add("a8.samples", d.count());
  r.add("a8.p50_upper_bound", d.quantile(1, 2));
  r.add("a8.p99_upper_bound", d.quantile(99, 100));
  r.add("a8.p999_upper_bound", d.quantile(999, 1000));
  r.add("a8.max", d.max());
  r.add("a8.W_rule", w);
  for (const u32 x : kWindows) r.add(std::format("a8.below_W{}_ppm", x), ppm(d.below(x), d.count()));
  r.add("a8.improves_best", f.dist_improves);
  r.add("a8.excluded_sub_penny", f.dist_sub_penny);
  r.add("a8.excluded_empty_side", f.dist_empty_side);

  r.verdict("shares", f.shares.added, f.reconciles);
  r.add("shares.added", f.shares.added);
  r.add("shares.executed_E", f.shares.executed);
  r.add("shares.executed_C", f.shares.executed_px);
  r.add("shares.cancelled_X", f.shares.cancelled);
  r.add("shares.deleted_D", f.shares.deleted);
  r.add("shares.replaced_U_old", f.shares.replaced);
  r.add("shares.live_eof", f.live_shares);

  for (const CrossSnapshot& c : f.crossed) {
    r.add(std::format("crossed.{}.locked_trading", c.at), c.locked_trading);
    r.add(std::format("crossed.{}.locked_not_trading", c.at), c.locked_other);
    r.add(std::format("crossed.{}.crossed_trading", c.at), c.crossed_trading);
    r.add(std::format("crossed.{}.crossed_not_trading", c.at), c.crossed_other);
    for (const std::string& x : c.examples) r.add(std::format("crossed.{}.example", c.at), x);
  }
  return r;
}

// PASS needs readable counters and a clean, complete replay with no faults or reads.
inline Report report(const Residency& x) {
  Report r;
  const bool broken = !x.complete || x.rejected != 0;
  r.verdict("A9", x.counters_ok && (broken || x.frames != 0),
            !broken && x.replay.major_faults + x.replay.pageins + x.replay.disk_read_bytes == 0);
  r.add("a9.file_bytes", x.file_bytes);
  r.add("a9.mapped_bytes", x.mapped_bytes);
  r.add("a9.memsize_bytes", x.memsize_bytes);
  r.add("a9.replay_major_faults", x.replay.major_faults);
  r.add("a9.replay_pageins", x.replay.pageins);
  r.add("a9.replay_diskio_bytesread", x.replay.disk_read_bytes);
  r.add("a9.pretouch_major_faults", x.pretouch.major_faults);
  r.add("a9.pretouch_pageins", x.pretouch.pageins);
  r.add("a9.pretouch_diskio_bytesread", x.pretouch.disk_read_bytes);
  r.add("a9.pretouch_ms", x.pretouch_ms);
  r.add("a9.replay_ms", x.replay_ms);
  r.add("a9.replay_frames", x.frames);
  r.add("a9.replay_complete", x.complete);
  r.add("a9.replay_rejected", x.rejected);
  r.add("a9.counters_ok", x.counters_ok);
  r.add("a9.peak_rss_bytes", x.peak_rss_bytes);
  r.add("a9.resident_bytes_after", x.resident_bytes_after);
  return r;
}

}  // namespace collimate::stats
