#pragma once
// W1 evidence for the SPEC §6 assumption table. analyze() makes one pass over
// a day: the decoder drives V0Book, and a Tap on the book's Delta stream keeps
// a shadow of every level, so peaks and distances come from accepted book
// state, not from message fields. findings() is the one table that both the
// human report and the TSV print from.
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdlib>
#include <limits>

#include "collimate/book.hpp"
#include "collimate/wire.hpp"

namespace collimate::stats {

// Every u16 locate is in range, so v0's bad_locate cannot fire and A7 reports
// the real maximum.
inline constexpr std::size_t kLocates = 65536;
inline constexpr std::array<u32, 7> kWindows = {64, 128, 256, 512, 1024, 2048, 4096};
inline constexpr unsigned kRingMin = 16, kRingMax = 26, kRingDefault = 22;
inline constexpr u32 kDollar = 10000;  // Price(4)
inline constexpr u32 kCent = 100;
using i64 = std::int64_t;

// SPEC §5.2: smaller key = better price on both sides.
inline constexpr u32 key_of(Side s, u32 px) noexcept { return px ^ (u32(s) - 1u); }

// Distance from the side's best, in ticks of $0.01 rounded up; 0 at or
// better than best. A DenseLadder<W> window starting at best holds [0, W).
inline constexpr u64 ticks_from_best(u32 best_key, u32 key) noexcept {
  return key <= best_key ? 0 : (u64(key - best_key) + kCent - 1) / kCent;
}

// Log-linear histogram: exact below 2^(S+1), then 2^S sub-buckets per power
// of two, so every power of two is a bucket boundary and below(2^k) is exact.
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

  // Samples < x; exact whenever x is a bucket boundary (any power of two).
  u64 below(u64 x) const noexcept {
    u64 s = 0;
    for (unsigned i = 0; i < index(x); ++i) s += n_[i];
    return s;
  }
  // Smallest bucket upper bound u with at least ceil(num/den · count)
  // samples <= u, capped at max(): the quantile is "≤ u", exact below 128.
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
  u64 count_ = 0;
  u64 max_ = 0;
};

// One side of one locate's live levels, kept sorted by key (best first).
// Non-whole-cent levels are kept apart because DenseLadder sends them all to
// overflow (SPEC §5.4).
struct SideLevels {
  std::vector<u32> whole, sub;

  bool empty() const noexcept { return whole.empty() && sub.empty(); }
  std::size_t size() const noexcept { return whole.size() + sub.size(); }
  u32 best() const noexcept {
    if (whole.empty()) return sub.front();
    if (sub.empty()) return whole.front();
    return std::min(whole.front(), sub.front());
  }
  void insert(u32 px, u32 key) {
    auto& v = px % kCent == 0 ? whole : sub;
    v.insert(std::ranges::lower_bound(v, key), key);
  }
  void erase(u32 px, u32 key) {
    auto& v = px % kCent == 0 ? whole : sub;
    v.erase(std::ranges::lower_bound(v, key));
  }
  // Levels a window of W ticks starting at the best whole-cent level cannot
  // hold: whole-cent levels W or more ticks behind it, plus every
  // non-whole-cent level. A lower bound on overflow_at() for any anchor that
  // keeps that level in the window.
  u64 overflow(u32 w) const noexcept {
    if (whole.empty()) return sub.size();
    return overflow_at(whole.front(), w);
  }

  // SPEC 5.4 anchor policy for one W: when the side's best is outside
  // [anchor, anchor + W ticks), move the anchor so the best's tick sits at
  // W/8. A non-whole-cent best stays in overflow, but it is the side's best:
  // its tick is the nearest whole-cent price at or better than it, so it lies
  // inside the new window. Returns whether an existing anchor moved (a first
  // anchoring is not a recenter).
  static constexpr i64 kUnanchored = std::numeric_limits<i64>::min();
  bool recenter(i64& anchor, u32 w, Side s) const noexcept {
    if (empty()) return false;
    const u32 best_key = best();
    if (anchor != kUnanchored && i64(best_key) >= anchor && i64(best_key) < anchor + i64(w) * kCent) return false;
    const u32 px = key_of(s, best_key);  // key_of is its own inverse
    // 64-bit: a bid's tick rounds up and can pass UINT32_MAX; its key is then negative.
    const u64 tick = s == Side::Ask ? u64(px) / kCent * kCent : (u64(px) + kCent - 1) / kCent * kCent;
    const i64 tick_key = s == Side::Ask ? i64(tick) : i64(std::numeric_limits<u32>::max()) - i64(tick);
    const bool moved = anchor != kUnanchored;
    anchor = tick_key - i64(w / 8) * kCent;
    return moved;
  }
  // Levels outside the window [anchor, anchor + W ticks) in key space.
  u64 overflow_at(i64 anchor, u32 w) const noexcept {
    const auto key = [](u32 k) { return i64(k); };
    const auto lo = std::ranges::lower_bound(whole, anchor, {}, key);
    const auto hi = std::ranges::lower_bound(whole, anchor + i64(w) * kCent, {}, key);
    return u64(whole.size()) - u64(hi - lo) + sub.size();
  }
};

// SPEC §5.4 RingRefIndex occupancy for one k: slot = ref & (2^k - 1); an
// insert into an occupied slot evicts the older live order into the spill.
// An order is in exactly one of its slot or the spill, so the spill size is
// a counter and no spill set is needed.
class RingSim {
 public:
  explicit RingSim(unsigned k) : k_(k), slot_(std::size_t(1) << k) {}

  void insert(u64 ref) {
    u32& s = slot(ref);
    if (s != 0) {
      ++evictions_;
      peak_spill_ = std::max(peak_spill_, ++spill_);
    }
    s = tag(ref);
  }
  void remove(u64 ref) {
    u32& s = slot(ref);
    if (s == tag(ref))
      s = 0;
    else
      --spill_;
  }
  void lookup(u64 ref) {
    ++lookups_;
    spill_lookups_ += slot(ref) != tag(ref);
  }

  unsigned k() const noexcept { return k_; }
  u64 lookups() const noexcept { return lookups_; }
  u64 ring_lookups() const noexcept { return lookups_ - spill_lookups_; }
  u64 evictions() const noexcept { return evictions_; }
  u64 peak_spill() const noexcept { return peak_spill_; }

 private:
  u32& slot(u64 ref) noexcept { return slot_[static_cast<std::size_t>(ref & ((u64(1) << k_) - 1))]; }
  // u32 tags keep the 11 simulated rings at ~0.5 GB; real refs are < 2^34.
  u32 tag(u64 ref) const noexcept {
    const u64 t = (ref >> k_) + 1;
    if (t > std::numeric_limits<u32>::max()) std::abort();
    return static_cast<u32>(t);
  }

  unsigned k_;
  std::vector<u32> slot_;
  u64 lookups_ = 0, spill_lookups_ = 0, evictions_ = 0, spill_ = 0, peak_spill_ = 0;
};

// SPEC §6.4 gate: market hours from S ('Q' opens, 'M' closes) and the
// stock's own state, H trading state 'T' and no NASDAQ operational halt.
class TradingGate {
 public:
  void system(char code) noexcept {
    if (code == 'Q') open_ = true;
    if (code == 'M') open_ = false;
  }
  void trading(u16 loc, char state) noexcept { state_[loc] = state; }
  void operational(u16 loc, char market, char action) noexcept {
    if (market == 'Q') op_halted_[loc] = action == 'H';
  }
  bool continuous(u16 loc) const noexcept { return open_ && state_[loc] == 'T' && !op_halted_[loc]; }
  char state(u16 loc) const noexcept { return state_[loc] ? state_[loc] : '?'; }

 private:
  bool open_ = false;
  std::array<char, kLocates> state_{};
  std::array<bool, kLocates> op_halted_{};
};

struct RefStep {
  u64 frame;
  char tag;
  u64 ref;
  u64 prev_max;
  u64 timestamp;
};

struct Usage {
  u64 major_faults = 0;
  u64 pageins = 0;
  u64 disk_read_bytes = 0;
  bool clean() const noexcept { return major_faults == 0 && pageins == 0 && disk_read_bytes == 0; }
  friend Usage operator-(const Usage& a, const Usage& b) noexcept {
    return {a.major_faults - b.major_faults, a.pageins - b.pageins, a.disk_read_bytes - b.disk_read_bytes};
  }
};

struct Window {
  u64 first_frame = 0, frames = 0;
  u64 first_byte = 0, bytes = 0;
};

// A9, measured by the app around a plain scan + V0Book replay of a
// pre-touched read-only mapping.
struct Residency {
  u64 file_bytes = 0, mapped_bytes = 0;  // mapped_bytes < file_bytes: a prefix window
  u64 page_bytes = 0;
  Usage pretouch;
  Usage replay;
  u64 pretouch_ms = 0, replay_ms = 0, frames = 0;
  u64 rejected = 0;         // book messages v0 rejected during the replay
  bool complete = false;    // the scan reached the end without a decode error
  bool counters_ok = true;  // every getrusage / proc_pid_rusage read succeeded
  u64 chunk_frames = 0, chunks = 0, clean_chunks = 0;
  Window largest_clean;
  u64 peak_rss_bytes = 0, resident_bytes_after = 0, memsize_bytes = 0;
};

struct Crossed {
  u16 loc;
  Top bid, ask;
  char state;
};

// Books with best bid >= best ask at one instant, split by locked/crossed and
// by whether the stock's last H state is 'T'.
struct CrossSnapshot {
  std::string at;
  u64 locked_trading = 0, locked_other = 0, crossed_trading = 0, crossed_other = 0;
  std::vector<Crossed> examples;
};

struct RingFacts {
  unsigned k;
  u64 lookups, ring_lookups, evictions, peak_spill;
};

struct Facts {
  u64 bytes = 0, frames = 0;
  std::optional<wire::Error> decode_error;
  std::array<u64, 128> types{};

  // A1, A5. What the book relies on: every E hits the smallest live ref of
  // its level. Day-wide and per-locate ref order, and how often an insert
  // lands ahead of the tail, are information only.
  u64 refs_issued = 0, refs_non_increasing = 0, refs_reused = 0;
  u64 refs_non_increasing_in_locate = 0, level_inserts = 0, level_non_tail_inserts = 0;
  std::optional<RefStep> first_in_locate, first_non_tail_insert, first_off_model;
  u64 ref_min = ~u64(0), ref_max = 0;
  bool reuse_exact = true;
  std::optional<RefStep> first_non_increasing;

  // A2: prices of A/F/U the book accepted
  u64 priced = 0, priced_ge_dollar = 0, priced_ge_dollar_whole = 0;

  // A3: the ring itself, per k. At each removal (D, E/C/X to zero, U-old):
  // issue distance = refs the book added after this order's add and before
  // its removal; span (for reference) = highest ref added so far - its ref.
  std::vector<RingFacts> rings;
  Histogram removal_issue_distance, removal_span;

  // A4, A6 + every v0 counter; live_lookups = E/C/X/D/U whose ref is live
  u64 max_level_qty = 0, live_lookups = 0;
  Violations violations;
  u64 rejected = 0;

  // A7
  u64 peak_live_orders = 0, peak_live_levels = 0, peak_side_levels = 0;
  u16 peak_side_levels_loc = 0, max_locate = 0;
  std::array<u64, kWindows.size()> peak_overflow{};  // window at the best whole-cent level: lower bound
  std::array<u16, kWindows.size()> peak_overflow_loc{};
  std::array<u64, kWindows.size()> policy_peak_overflow{}, policy_recenters{};  // SPEC 5.4 anchor policy
  std::array<u16, kWindows.size()> policy_peak_overflow_loc{};

  // A8: whole-cent accepted A/F/U prices against the side's best before the message
  Histogram distance, distance_continuous;
  u64 dist_sub_penny = 0, dist_empty_side = 0, dist_improves = 0;

  // EOF
  ShareFlow shares;
  u64 live_shares = 0, live_orders_eof = 0, live_levels_eof = 0;
  bool reconciles = false;
  ExecModel exec_gated;
  u64 exec_all = 0, exec_all_at_head = 0, exec_behind_younger_head = 0;
  u64 exec_gated_at_min_ref = 0, exec_all_at_min_ref = 0;
  std::vector<CrossSnapshot> crossed;
  std::vector<std::string> names;  // R stock symbol per locate, trimmed

  std::optional<Residency> residency;
};

class Analyzer {
 public:
  Analyzer() : book_(kLocates, Tap{this}), sides_(kLocates), anchors_(kLocates), last_ref_(kLocates) {
    for (auto& sides : anchors_)
      for (Anchors& a : sides) a.fill(SideLevels::kUnanchored);
    f_.names.resize(kLocates);
    level_qty_.reserve(1u << 20);
    add_seq_.reserve(1u << 22);
    for (unsigned k = kRingMin; k <= kRingMax; ++k) rings_.emplace_back(k);
  }
  Analyzer(const Analyzer&) = delete;
  Analyzer& operator=(const Analyzer&) = delete;

  template <class M>
  bool operator()(const M& m) {
    const u64 frame = f_.frames++;
    ++f_.types[static_cast<u8>(M::tag)];
    f_.max_locate = std::max(f_.max_locate, m.locate());
    if constexpr (wire::BookMessage<M>) {
      if (!on_book(m, frame)) ++f_.rejected;
      settle();
    } else if constexpr (std::same_as<M, wire::SystemEvent>) {
      gate_.system(m.event_code());
      if (m.event_code() == 'Q' || m.event_code() == 'M') snapshot(std::format("S '{}'", m.event_code()));
    } else if constexpr (std::same_as<M, wire::TradingAction>) {
      gate_.trading(m.locate(), m.trading_state());
    } else if constexpr (std::same_as<M, wire::OperationalHalt>) {
      gate_.operational(m.locate(), m.market_code(), m.halt_action());
    } else if constexpr (std::same_as<M, wire::StockDirectory>) {
      std::string s(m.stock());
      s.erase(s.find_last_not_of(' ') + 1);
      f_.names[m.locate()] = std::move(s);
    }
    return true;
  }

  Facts finish(const wire::Result& r) {
    if (!r) f_.decode_error = r.error();
    f_.violations = book_.violations();
    f_.shares = book_.shares();
    f_.live_shares = book_.live_shares();
    f_.reconciles = book_.reconciles();
    f_.exec_gated = book_.exec_model();
    f_.live_orders_eof = book_.live_orders();
    f_.live_levels_eof = level_qty_.size();
    snapshot("EOF");
    for (const RingSim& g : rings_) f_.rings.push_back({g.k(), g.lookups(), g.ring_lookups(), g.evictions(), g.peak_spill()});
    return std::move(f_);
  }

 private:
  // Level keys differ mostly in their high (locate) bits; libc++ keeps a
  // power-of-two bucket count and std::hash<u64> is the identity, so an
  // unmixed key would bucket by its low price bits alone.
  struct Mix {
    std::size_t operator()(u64 x) const noexcept {
      x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
      x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
      return static_cast<std::size_t>(x ^ (x >> 31));
    }
  };

  struct Tap {
    Analyzer* a;
    void on_delta(const Delta& d) { a->on_delta(d); }
    void on_fill(const Fill&) noexcept {}
  };

  template <class M>
  bool on_book(const M& m, u64 frame) {
    const u16 loc = m.locate();
    if constexpr (std::same_as<M, wire::AddOrder> || std::same_as<M, wire::AddOrderMpid>) {
      issue(loc, m.ref(), M::tag, frame, m.timestamp());
      const PricePoint p = price_point(loc, m.side(), m.price());
      const bool ok = inserted(wire::project(book_, m), m.ref(), M::tag, frame, m.timestamp());
      if (ok) priced(p);
      return ok;
    } else if constexpr (std::same_as<M, wire::OrderReplace>) {
      lookup(m.ref());
      issue(loc, m.new_ref(), M::tag, frame, m.timestamp());
      const Links o = book_.links(m.ref());
      const PricePoint p = price_point(loc, o.side, m.price());
      const bool ok = inserted(wire::project(book_, m), m.new_ref(), M::tag, frame, m.timestamp());
      if (ok) priced(p);
      return ok;
    }
    lookup(m.ref());
    if constexpr (std::same_as<M, wire::OrderExecuted>) {
      const Links o = book_.links(m.ref());
      const u64 head_ref = o.live ? book_.level(o.locate, o.side, o.price).head_ref : 0;
      const u64 min_ref = o.live ? min_ref_of(o, head_ref) : 0;
      const bool continuous = gate_.continuous(loc);
      book_.set_continuous_trading(continuous);
      const bool ok = wire::project(book_, m);
      f_.exec_all += ok;
      f_.exec_all_at_head += ok && head_ref == m.ref();
      f_.exec_behind_younger_head += ok && head_ref > m.ref();
      f_.exec_all_at_min_ref += ok && min_ref == m.ref();
      f_.exec_gated_at_min_ref += ok && continuous && min_ref == m.ref();
      if (ok && continuous && min_ref != m.ref() && !f_.first_off_model)
        f_.first_off_model = RefStep{frame, M::tag, m.ref(), min_ref, m.timestamp()};
      return ok;
    }
    return wire::project(book_, m);
  }

  // A lookup of a dead ref says nothing about where live orders sit.
  void lookup(u64 ref) {
    if (!book_.live(ref)) return;
    ++f_.live_lookups;
    for (RingSim& r : rings_) r.lookup(ref);
  }

  static u64 level_key(u16 loc, Side s, u32 px) noexcept { return u64(loc) << 33 | u64(s) << 32 | px; }

  // An insert that lands ahead of the tail is where ref priority and arrival
  // order part (SPEC §5.2).
  bool inserted(bool ok, u64 ref, char tag, u64 frame, u64 ts) {
    if (!ok) return false;
    ++f_.level_inserts;
    if (const Links l = book_.links(ref); l.next_ref != 0) {
      ++f_.level_non_tail_inserts;
      if (!f_.first_non_tail_insert)
        f_.first_non_tail_insert = RefStep{frame, tag, ref, book_.level(l.locate, l.side, l.price).tail_ref, ts};
      reordered_levels_.insert(level_key(l.locate, l.side, l.price));
    }
    return true;
  }

  // A level that only ever took inserts at its tail has arrival order equal
  // to ref order, so its head is its minimum; only the other levels are
  // walked, and the walk's minimum does not depend on v0's queue order.
  u64 min_ref_of(const Links& o, u64 head_ref) const {
    if (!reordered_levels_.contains(level_key(o.locate, o.side, o.price))) return head_ref;
    u64 lo = head_ref;
    for (u64 r = head_ref; r != 0; r = book_.links(r).next_ref) lo = std::min(lo, r);
    return lo;
  }

  void issue(u16 loc, u64 ref, char tag, u64 frame, u64 ts) {
    if (f_.refs_issued++ != 0 && ref <= f_.ref_max) {
      ++f_.refs_non_increasing;
      if (!f_.first_non_increasing) f_.first_non_increasing = RefStep{frame, tag, ref, f_.ref_max, ts};
    }
    if (u64& last = last_ref_[loc]; ref <= last) {
      ++f_.refs_non_increasing_in_locate;
      if (!f_.first_in_locate) f_.first_in_locate = RefStep{frame, tag, ref, last, ts};
    } else {
      last = ref;
    }
    f_.ref_min = std::min(f_.ref_min, ref);
    f_.ref_max = std::max(f_.ref_max, ref);
    // A 2 GiB bitset bounds the day-wide reuse check; refs beyond it make
    // the reuse count a lower bound.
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

  // An A/F/U price and its side's best before the book applies the message;
  // A2 and A8 count it only once the book accepts the message.
  struct PricePoint {
    u16 loc;
    u32 px, key;
    std::optional<u32> best;
  };
  PricePoint price_point(u16 loc, Side s, u32 px) const {
    const SideLevels& L = sides_[loc][static_cast<std::size_t>(s)];
    return {loc, px, key_of(s, px), L.empty() ? std::nullopt : std::optional(L.best())};
  }

  void priced(const PricePoint& p) {
    ++f_.priced;
    if (p.px >= kDollar) {
      ++f_.priced_ge_dollar;
      f_.priced_ge_dollar_whole += p.px % kCent == 0;
    }
    if (p.px % kCent != 0) {
      ++f_.dist_sub_penny;
      return;
    }
    if (!p.best) {
      ++f_.dist_empty_side;
      return;
    }
    f_.dist_improves += p.key < *p.best;
    f_.distance.add(ticks_from_best(*p.best, p.key));
    if (gate_.continuous(p.loc)) f_.distance_continuous.add(ticks_from_best(*p.best, p.key));
  }

  void on_delta(const Delta& d) {
    const u64 k = level_key(d.locate, d.side, d.price);
    u64& q = level_qty_[k];
    const bool created = q == 0;
    q = q + d.new_qty - d.old_qty;
    f_.max_level_qty = std::max(f_.max_level_qty, q);
    SideLevels& L = sides_[d.locate][static_cast<std::size_t>(d.side)];
    if (created) {
      L.insert(d.price, key_of(d.side, d.price));
      touch(d.locate, d.side);
    } else if (q == 0) {
      level_qty_.erase(k);
      reordered_levels_.erase(k);
      L.erase(d.price, key_of(d.side, d.price));
      touch(d.locate, d.side);
    }
    if (d.old_qty == 0) {
      issued_max_ = std::max(issued_max_, d.ref);
      add_seq_.emplace(d.ref, added_++);
      for (RingSim& r : rings_) r.insert(d.ref);
    }
    if (d.new_qty == 0) {
      const auto seq = add_seq_.find(d.ref);
      f_.removal_issue_distance.add(added_ - seq->second - 1);
      add_seq_.erase(seq);
      f_.removal_span.add(issued_max_ - d.ref);
      for (RingSim& r : rings_) r.remove(d.ref);
    }
  }

  void snapshot(std::string at) {
    CrossSnapshot& c = f_.crossed.emplace_back(CrossSnapshot{std::move(at), 0, 0, 0, 0, {}});
    for (std::size_t i = 0; i < kLocates; ++i) {
      const auto loc = static_cast<u16>(i);
      const Top bid = book_.top(loc, Side::Bid), ask = book_.top(loc, Side::Ask);
      if (bid.qty == 0 || ask.qty == 0 || bid.price < ask.price) continue;
      const bool locked = bid.price == ask.price, trading = gate_.state(loc) == 'T';
      ++(locked ? (trading ? c.locked_trading : c.locked_other) : (trading ? c.crossed_trading : c.crossed_other));
      if (c.examples.size() < 4) c.examples.push_back({loc, bid, ask, gate_.state(loc)});
    }
  }

  // Level counts and overflow change only when a level appears or vanishes
  // (best moves only then too), so only those sides are re-measured.
  void touch(u16 loc, Side s) noexcept { touched_[n_touched_++] = {loc, s}; }

  void settle() {
    f_.peak_live_orders = std::max<u64>(f_.peak_live_orders, book_.live_orders());
    f_.peak_live_levels = std::max<u64>(f_.peak_live_levels, level_qty_.size());
    for (unsigned t = 0; t < n_touched_; ++t) {
      const auto [loc, s] = touched_[t];
      const SideLevels& L = sides_[loc][static_cast<std::size_t>(s)];
      if (L.size() > f_.peak_side_levels) {
        f_.peak_side_levels = L.size();
        f_.peak_side_levels_loc = loc;
      }
      Anchors& anchor = anchors_[loc][static_cast<std::size_t>(s)];
      for (std::size_t w = 0; w < kWindows.size(); ++w) {
        if (const u64 o = L.overflow(kWindows[w]); o > f_.peak_overflow[w]) {
          f_.peak_overflow[w] = o;
          f_.peak_overflow_loc[w] = loc;
        }
        f_.policy_recenters[w] += L.recenter(anchor[w], kWindows[w], s);
        if (const u64 o = L.overflow_at(anchor[w], kWindows[w]); o > f_.policy_peak_overflow[w]) {
          f_.policy_peak_overflow[w] = o;
          f_.policy_peak_overflow_loc[w] = loc;
        }
      }
    }
    n_touched_ = 0;
  }

  Facts f_;
  V0Book<Tap> book_;
  TradingGate gate_;
  std::vector<std::array<SideLevels, 2>> sides_;
  using Anchors = std::array<i64, kWindows.size()>;
  std::vector<std::array<Anchors, 2>> anchors_;
  std::unordered_map<u64, u64, Mix> level_qty_;
  std::unordered_set<u64, Mix> reordered_levels_;
  std::vector<u64> seen_;
  std::vector<u64> last_ref_;
  std::vector<RingSim> rings_;
  std::unordered_map<u64, u64, Mix> add_seq_;  // live ref -> its ordinal among book adds
  u64 issued_max_ = 0, added_ = 0;
  std::array<std::pair<u16, Side>, 4> touched_{};
  unsigned n_touched_ = 0;
};

inline Facts analyze(wire::Bytes bytes) {
  const auto a = std::make_unique<Analyzer>();
  const wire::Result r = wire::scan(bytes, *a);
  Facts f = a->finish(r);
  f.bytes = bytes.size();
  return f;
}

enum class Verdict : u8 { pass, fail, info, unmeasured };

inline std::string_view name(Verdict v) noexcept {
  constexpr std::array<std::string_view, 4> names = {"PASS", "FAIL", "INFO", "UNMEASURED"};
  return names[static_cast<std::size_t>(v)];
}

struct Number {
  std::string key;
  u64 value;
};

struct Finding {
  std::string id;
  std::string claim;
  Verdict verdict;
  std::vector<Number> numbers;
  std::vector<std::string> notes;
};

inline u64 ppm(u64 part, u64 whole) noexcept { return whole ? part * 1'000'000 / whole : 0; }

inline std::string pct(u64 part, u64 whole) {
  const u64 x = ppm(part, whole);
  return std::format("{}.{:04}%", x / 10000, x % 10000);
}

// SPEC §5.4: smallest supported pow2 W with at least 99.9% of distances < W.
inline std::optional<u32> window_w(const Histogram& h) {
  for (const u32 w : kWindows)
    if (h.below(w) * 1000 >= 999 * h.count()) return w;
  return std::nullopt;
}

inline std::string stock_of(const Facts& f, u16 loc) {
  const bool named = loc < f.names.size() && !f.names[loc].empty();
  return std::format("{}({})", named ? f.names[loc] : "?", loc);
}

inline std::vector<Finding> findings(const Facts& f) {
  std::vector<Finding> t;
  auto row = [&](std::string id, std::string claim, Verdict v) -> Finding& {
    return t.emplace_back(Finding{std::move(id), std::move(claim), v, {}, {}});
  };
  auto pass_if = [](bool ok) { return ok ? Verdict::pass : Verdict::fail; };
  // An assumption with no valid observation in the input is not evidence.
  auto seen = [&](u64 observations, bool ok) { return observations ? pass_if(ok) : Verdict::unmeasured; };
  u64 book_messages = 0;
  for (const char tag : {'A', 'F', 'E', 'C', 'X', 'D', 'U'}) book_messages += f.types[static_cast<u8>(tag)];

  {
    Finding& r = row("frames", "the whole file decodes", pass_if(!f.decode_error));
    r.numbers = {{"frames", f.frames}, {"bytes", f.bytes}};
    if (const auto& e = f.decode_error) {
      constexpr std::array<std::string_view, 7> faults = {"truncated",  "zero_length",   "unknown_tag", "bad_length",
                                                          "bad_side",   "bad_printable", "rejected"};
      r.notes.push_back(std::format("decode error {} at frame {} offset {}", faults[static_cast<std::size_t>(e->fault)],
                                    e->frame, e->offset));
    }
  }
  {
    Finding& r = row("types", "per-type frame histogram", Verdict::info);
    for (const wire::Spec& s : wire::specs)
      r.numbers.push_back({std::format("types.{}.{}", s.tag, s.name), f.types[static_cast<u8>(s.tag)]});
  }
  {
    const ExecModel& m = f.exec_gated;
    const bool ok = f.exec_gated_at_min_ref == m.execs && m.at_head == m.execs;
    Finding& r = row("A1", "NASDAQ priority within a level is ascending ref: every gated E hits the smallest live ref "
                           "of its level, which is v0's head",
                     seen(m.execs, ok));
    r.numbers = {{"a1.gated_execs", m.execs},
                 {"a1.gated_at_min_ref", f.exec_gated_at_min_ref},
                 {"a1.gated_at_min_ref_ppm", ppm(f.exec_gated_at_min_ref, m.execs)},
                 {"a1.gated_at_v0_head", m.at_head},
                 {"a1.issued", f.refs_issued},
                 {"a1.non_increasing", f.refs_non_increasing},
                 {"a1.non_increasing_within_locate", f.refs_non_increasing_in_locate},
                 {"a1.level_inserts", f.level_inserts},
                 {"a1.level_non_tail_inserts", f.level_non_tail_inserts},
                 {"a1.reused_day_wide", f.refs_reused},
                 {"a1.ref_min", f.refs_issued ? f.ref_min : 0},
                 {"a1.ref_max", f.ref_max},
                 {"a1.density_ppm", f.refs_issued ? ppm(f.refs_issued, f.ref_max - f.ref_min + 1) : 0}};
    r.notes.push_back(std::format("gated E at the smallest live ref {}, at v0's head {}",
                                  pct(f.exec_gated_at_min_ref, m.execs), pct(m.at_head, m.execs)));
    auto step = [&](std::string_view what, const std::optional<RefStep>& s, std::string_view than) {
      if (s)
        r.notes.push_back(std::format("first {}: frame {} ({}) ref {} {} {} at t={}ns", what, s->frame, s->tag, s->ref,
                                      than, s->prev_max, s->timestamp));
    };
    step("gated E off the ref-priority model", f.first_off_model, "while the smallest live ref is");
    step("day-wide decrease", f.first_non_increasing, "after day max");
    step("within-locate decrease", f.first_in_locate, "after locate max");
    step("non-tail insert", f.first_non_tail_insert, "ahead of tail");
    r.notes.push_back("smallest live ref = the head in a level that only took tail inserts, else the minimum over a "
                      "walk of the level's orders; gate as in exec_at_head");
    r.notes.push_back("non_increasing (day-wide) and non_increasing_within_locate are information: refs are not "
                      "monotone, so v0 inserts each A/F/U at its ascending-ref place in the level (SPEC 5.2)");
    r.notes.push_back("level_non_tail_inserts = accepted A/F/U that landed ahead of a live order in its level: where "
                      "ref priority and arrival order differ");
    r.notes.push_back(f.reuse_exact ? "day-wide reuse is exact (bitset over every issued ref)"
                                    : "day-wide reuse is a lower bound: some refs exceed the 2^34 bitset");
    r.notes.push_back("density = issued / (ref_max - ref_min + 1)");
  }
  {
    const u64 n = f.priced_ge_dollar, w = f.priced_ge_dollar_whole;
    Finding& r = row("A2", "displayed A/F/U prices >= $1 are whole-cent", seen(n, n == w));
    r.numbers = {{"a2.priced", f.priced},
                 {"a2.ge_dollar", n},
                 {"a2.ge_dollar_whole_cent", w},
                 {"a2.ge_dollar_sub_penny", n - w},
                 {"a2.whole_cent_ppm", ppm(w, n)}};
    r.notes.push_back(std::format("{} of prices >= $1 are whole-cent", pct(w, n)));
  }
  {
    const Histogram& dist = f.removal_issue_distance;
    auto within_k = [&](u64 num, u64 den) -> unsigned {
      if (dist.count() == 0) return 0;
      for (unsigned k = kRingMin; k <= kRingMax; ++k)
        if (dist.below(u64(1) << k) * den >= num * dist.count()) return k;
      return 0;
    };
    const bool ok = dist.below(u64(1) << kRingDefault) * 100 >= 99 * dist.count();
    Finding& r = row("A3", "most removals are within 2^k book adds of their add (k = 22)", seen(dist.count(), ok));
    r.numbers = {{"a3.removal_k_99", within_k(99, 100)}, {"a3.removal_k_999", within_k(999, 1000)}};
    for (unsigned k = kRingMin; k <= kRingMax; ++k)
      r.numbers.push_back(
          {std::format("a3.k{}.removals_within_ppm", k), ppm(dist.below(u64(1) << k), dist.count())});
    const Histogram& h = f.removal_span;
    r.numbers.insert(r.numbers.end(), {{"a3.removals", dist.count()},
                                       {"a3.issue_distance_p50", dist.quantile(1, 2)},
                                       {"a3.issue_distance_p99", dist.quantile(99, 100)},
                                       {"a3.issue_distance_p999", dist.quantile(999, 1000)},
                                       {"a3.issue_distance_max", dist.max()},
                                       {"a3.span_p50", h.quantile(1, 2)},
                                       {"a3.span_p99", h.quantile(99, 100)},
                                       {"a3.span_p999", h.quantile(999, 1000)},
                                       {"a3.span_max", h.max()}});
    r.notes.push_back("verdict: PASS iff a3.k22.removals_within_ppm >= 990000; UNMEASURED with no removal. A3-ring "
                      "is the ring's own speed gate");
    r.notes.push_back("issue distance = number of orders the book added after this order's add and before its "
                      "removal (A, F, U-new; >= 0, so no absolute value is needed); removals_within = exact share of "
                      "removals with issue distance < 2^k; removal_k_99 / removal_k_999 = smallest k in 16..26 with "
                      ">= 99% / 99.9% within (0 = none)");
    r.notes.push_back("span = highest ref added so far - removed ref, at each D, E/C/X to zero, U-old; a ring metric "
                      "only if refs increase day-wide (a1.non_increasing = 0), kept for reference; quantiles are bucket upper bounds");
  }
  {
    auto hit_k = [&](u64 num, u64 den) -> unsigned {
      if (f.live_lookups == 0) return 0;
      for (const RingFacts& g : f.rings)
        if (g.ring_lookups * den >= num * g.lookups) return g.k;
      return 0;
    };
    const auto def = std::ranges::find(f.rings, kRingDefault, &RingFacts::k);
    const bool ok = def != f.rings.end() && def->ring_lookups * 100 >= 99 * def->lookups;
    Finding& r = row("A3-ring", "most E/C/X/D/U lookups find their order in the 2^k ring (k = 22)",
                     seen(f.live_lookups, ok));
    r.numbers = {{"a3.k_99", hit_k(99, 100)}, {"a3.k_999", hit_k(999, 1000)}};
    for (const RingFacts& g : f.rings) {
      r.numbers.push_back({std::format("a3.k{}.ring_hit_ppm", g.k), ppm(g.ring_lookups, g.lookups)});
      r.numbers.push_back({std::format("a3.k{}.evictions", g.k), g.evictions});
      r.numbers.push_back({std::format("a3.k{}.peak_spill", g.k), g.peak_spill});
    }
    r.notes.push_back("ring = exact replay of RingRefIndex occupancy (slot = ref & (2^k - 1), an insert evicts a live "
                      "occupant to the spill); ring_hit = lookups whose order sits in its slot, not the spill");
    r.notes.push_back("verdict: PASS iff a3.k22.ring_hit_ppm >= 990000; UNMEASURED with no live lookup");
    r.notes.push_back("k_99 / k_999 = smallest k in 16..26 with >= 99% / 99.9% ring hits (0 = none)");
  }
  {
    Finding& r = row("A4", "max level total < 2^32",
                     seen(f.level_inserts, f.max_level_qty < (u64(1) << 32) && f.violations.level_overflow == 0));
    r.numbers = {{"a4.max_level_qty", f.max_level_qty}, {"a4.v0_level_overflow", f.violations.level_overflow}};
  }
  {
    Finding& r = row("A5", "no duplicate refs in a day",
                     seen(f.refs_issued, f.violations.duplicate_ref == 0 && f.refs_reused == 0 && f.reuse_exact));
    r.numbers = {{"a5.v0_duplicate_live_ref", f.violations.duplicate_ref}, {"a5.reused_day_wide", f.refs_reused}};
  }
  {
    Finding& r = row("A6", "E/C/X/D/U locate equals the order's locate",
                     seen(f.live_lookups, f.violations.wrong_locate == 0));
    r.numbers = {{"a6.v0_wrong_locate", f.violations.wrong_locate}, {"a6.live_lookups", f.live_lookups}};
  }
  {
    const Violations& v = f.violations;
    Finding& r = row("v0", "every v0 violation counter is 0", seen(book_messages, v.total() == 0));
    r.numbers = {{"v0.bad_locate", v.bad_locate},     {"v0.unknown_ref", v.unknown_ref},
                 {"v0.wrong_locate", v.wrong_locate}, {"v0.bad_shares", v.bad_shares},
                 {"v0.zero_qty", v.zero_qty},         {"v0.level_overflow", v.level_overflow},
                 {"v0.duplicate_ref", v.duplicate_ref}, {"v0.rejected_messages", f.rejected}};
  }
  {
    const bool fits = f.peak_live_orders < (u64(1) << 32) && f.peak_live_levels < (u64(1) << 32);
    Finding& r = row("A7", "peaks fit the u32 pool indices and u16 locates of SPEC 5.2", seen(f.peak_live_orders, fits));
    r.numbers = {{"a7.peak_live_orders", f.peak_live_orders},
                 {"a7.peak_live_levels", f.peak_live_levels},
                 {"a7.peak_levels_one_side", f.peak_side_levels},
                 {"a7.max_locate", f.max_locate},
                 {"a7.live_orders_eof", f.live_orders_eof},
                 {"a7.live_levels_eof", f.live_levels_eof}};
    for (std::size_t w = 0; w < kWindows.size(); ++w)
      r.numbers.insert(r.numbers.end(),
                       {{std::format("a7.policy.peak_overflow_W{}", kWindows[w]), f.policy_peak_overflow[w]},
                        {std::format("a7.policy.recenters_W{}", kWindows[w]), f.policy_recenters[w]},
                        {std::format("a7.lower_bound.peak_overflow_W{}", kWindows[w]), f.peak_overflow[w]}});
    r.notes.push_back(std::format("peak levels on one side: {}", stock_of(f, f.peak_side_levels_loc)));
    for (std::size_t w = 0; w < kWindows.size(); ++w)
      r.notes.push_back(std::format("W={} overflow peak at {} (policy), {} (lower bound)", kWindows[w],
                                    stock_of(f, f.policy_peak_overflow_loc[w]), stock_of(f, f.peak_overflow_loc[w])));
    r.notes.push_back("policy = SPEC 5.4 replayed per (locate, side, W): the window is W whole-cent ticks from an "
                      "anchor; when the side's best leaves it, the anchor moves so the best's tick sits at tick W/8, "
                      "and otherwise the anchor stays. A non-whole-cent best moves the anchor too, from the nearest "
                      "whole-cent price at or better than it (ask rounds down, bid rounds up), and its level stays in "
                      "overflow. overflow = whole-cent levels outside the window plus all non-whole-cent levels. "
                      "recenters count anchor moves, not a side's first anchoring");
    r.notes.push_back("lower_bound = the same count with the window starting at the best whole-cent level on every "
                      "update; no anchor that keeps that level in the window overflows less");
    r.notes.push_back("peaks are over the day and all sides, re-measured whenever a level appears or vanishes");
  }
  {
    const Histogram& h = f.distance;
    const auto w = window_w(h);
    Finding& r = row("A8", "p99.9 of A/F/U distance-from-best fits a supported W (64..4096)",
                     seen(h.count(), w.has_value()));
    auto dist = [&](std::string_view pre, const Histogram& g) {
      r.numbers.insert(r.numbers.end(), {{std::format("{}samples", pre), g.count()},
                                         {std::format("{}p50", pre), g.quantile(1, 2)},
                                         {std::format("{}p99", pre), g.quantile(99, 100)},
                                         {std::format("{}p999", pre), g.quantile(999, 1000)},
                                         {std::format("{}max", pre), g.max()},
                                         {std::format("{}W_rule", pre), window_w(g).value_or(0)}});
      for (const u32 x : kWindows) r.numbers.push_back({std::format("{}below_W{}_ppm", pre, x), ppm(g.below(x), g.count())});
    };
    r.numbers = {{"a8.W", w.value_or(kWindows.back())}};
    dist("a8.", h);
    dist("a8.continuous.", f.distance_continuous);
    r.numbers.insert(r.numbers.end(), {{"a8.improves_best", f.dist_improves},
                                       {"a8.excluded_sub_penny", f.dist_sub_penny},
                                       {"a8.excluded_empty_side", f.dist_empty_side}});
    r.notes.push_back("distance = ceil((key(px) - best_key)/100) ticks of $0.01 against the side's best before the "
                      "message, 0 when at or better than best; whole-cent prices of accepted A/F/U on a non-empty side only");
    r.notes.push_back("W_rule = smallest pow2 in 64..4096 with >= 99.9% of distances < W (0 = none); a8.W clamps to "
                      "4096 as SPEC 5.4 says; continuous = the exec_at_head gate held for the stock");
  }
  if (const auto& res = f.residency) {
    const Usage& d = res->replay;
    const std::string scope = res->mapped_bytes == res->file_bytes
                                  ? std::string("the full day stays")
                                  : std::format("the first {} bytes stay", res->mapped_bytes);
    const Verdict v = !res->counters_ok                     ? Verdict::unmeasured
                      : !res->complete || res->rejected != 0 ? Verdict::fail
                      : res->frames == 0                      ? Verdict::unmeasured
                                                              : pass_if(d.clean());
    Finding& r = row("A9", std::format("{} resident during scan + v0 replay (PROVISIONAL until W4)", scope), v);
    r.numbers = {{"a9.file_bytes", res->file_bytes},
                 {"a9.mapped_bytes", res->mapped_bytes},
                 {"a9.memsize_bytes", res->memsize_bytes},
                 {"a9.replay_major_faults", d.major_faults},
                 {"a9.replay_pageins", d.pageins},
                 {"a9.replay_diskio_bytesread", d.disk_read_bytes},
                 {"a9.pretouch_major_faults", res->pretouch.major_faults},
                 {"a9.pretouch_pageins", res->pretouch.pageins},
                 {"a9.pretouch_diskio_bytesread", res->pretouch.disk_read_bytes},
                 {"a9.pretouch_ms", res->pretouch_ms},
                 {"a9.replay_ms", res->replay_ms},
                 {"a9.replay_frames", res->frames},
                 {"a9.replay_complete", res->complete},
                 {"a9.replay_rejected", res->rejected},
                 {"a9.counters_ok", res->counters_ok},
                 {"a9.chunk_frames", res->chunk_frames},
                 {"a9.chunks", res->chunks},
                 {"a9.clean_chunks", res->clean_chunks},
                 {"a9.largest_clean_first_frame", res->largest_clean.first_frame},
                 {"a9.largest_clean_frames", res->largest_clean.frames},
                 {"a9.largest_clean_first_byte", res->largest_clean.first_byte},
                 {"a9.largest_clean_bytes", res->largest_clean.bytes},
                 {"a9.peak_rss_bytes", res->peak_rss_bytes},
                 {"a9.resident_bytes_after", res->resident_bytes_after}};
    r.notes.push_back("PASS needs every counter read to succeed, a nonempty replay that decodes to the end with no "
                      "rejected book message, and all three replay deltas 0; a failed read or an empty replay is "
                      "UNMEASURED, an incomplete or rejected replay FAIL");
    r.notes.push_back("deltas across the replay only, after a read of one byte per page of the measured bytes");
    r.notes.push_back("largest clean window = longest run of consecutive chunks with all three deltas 0");
    r.notes.push_back("provisional: v0's std containers stand in for the real arenas; re-run in W4");
  } else {
    row("A9", "full day stays resident on 16 GB (not measured in this run)", Verdict::unmeasured);
  }
  {
    const ShareFlow& s = f.shares;
    Finding& r = row("shares", "share flow reconciles at EOF (SPEC 6.5)", seen(s.added, f.reconciles));
    r.numbers = {{"shares.added", s.added},          {"shares.executed_E", s.executed},
                 {"shares.executed_C", s.executed_px}, {"shares.cancelled_X", s.cancelled},
                 {"shares.deleted_D", s.deleted},      {"shares.replaced_U_old", s.replaced},
                 {"shares.live_eof", f.live_shares}};
  }
  {
    Finding& r = row("crossed", "books crossed or locked at S 'Q', S 'M' and EOF, classified", Verdict::info);
    for (const CrossSnapshot& c : f.crossed) {
      std::string at = c.at;
      std::erase_if(at, [](char x) { return x == ' ' || x == '\''; });
      r.numbers.insert(r.numbers.end(), {{std::format("crossed.{}.locked_trading", at), c.locked_trading},
                                         {std::format("crossed.{}.locked_not_trading", at), c.locked_other},
                                         {std::format("crossed.{}.crossed_trading", at), c.crossed_trading},
                                         {std::format("crossed.{}.crossed_not_trading", at), c.crossed_other}});
      for (const Crossed& x : c.examples)
        r.notes.push_back(std::format("at {}: {} {} state={} bid {}x{} ask {}x{}", c.at, stock_of(f, x.loc),
                                      x.bid.price == x.ask.price ? "locked" : "crossed", x.state, x.bid.price,
                                      x.bid.qty, x.ask.price, x.ask.qty));
    }
    r.notes.push_back("trading = last H trading state 'T'; prices are Price(4)");
  }
  {
    const ExecModel& m = f.exec_gated;
    Finding& r = row("exec_at_head", "E hits the head of its level during continuous trading (SPEC 6.4)",
                     Verdict::info);
    r.numbers = {{"exec.gated", m.execs},
                 {"exec.gated_at_head", m.at_head},
                 {"exec.gated_at_head_ppm", ppm(m.at_head, m.execs)},
                 {"exec.all", f.exec_all},
                 {"exec.all_at_head", f.exec_all_at_head},
                 {"exec.ungated", f.exec_all - m.execs},
                 {"exec.ungated_at_head", f.exec_all_at_head - m.at_head},
                 {"exec.not_head_older_than_head", f.exec_behind_younger_head},
                 {"exec.gated_at_min_ref", f.exec_gated_at_min_ref},
                 {"exec.gated_at_min_ref_ppm", ppm(f.exec_gated_at_min_ref, m.execs)},
                 {"exec.all_at_min_ref", f.exec_all_at_min_ref}};
    r.notes.push_back(std::format("gated share {}, all E {}", pct(m.at_head, m.execs),
                                  pct(f.exec_all_at_head, f.exec_all)));
    r.notes.push_back(std::format("ref-priority model (head = smallest live ref in the level): gated {}, all E {}",
                                  pct(f.exec_gated_at_min_ref, m.execs), pct(f.exec_all_at_min_ref, f.exec_all)));
    r.notes.push_back("not_head_older_than_head = all E (gated or not) whose order is not v0's head but has a "
                      "smaller ref than the head; v0 orders each level by ref, so this is 0 unless v0 is wrong");
    r.notes.push_back("gate: an accepted E counts iff market hours are open (last S event 'Q', until 'M') and its "
                      "locate's last H trading state is 'T' and no NASDAQ (market 'Q') operational halt is active");
  }
  return t;
}

}  // namespace collimate::stats
