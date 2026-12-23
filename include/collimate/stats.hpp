#pragma once
// W1 evidence for SPEC §6 assumptions A1..A9. analyze() makes one pass over a
// day via V0Book and a Delta tap so peaks and distances reflect accepted book
// state. findings() builds the table shared by the text report and the TSV.
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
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

// Live levels for one side of one locate, sorted best first. Sub-cent prices
// stay separate because DenseLadder always sends them to overflow (SPEC §5.4).
struct SideLevels {
  static constexpr i64 kUnanchored = std::numeric_limits<i64>::min();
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

  u64 overflow(u32 w) const noexcept { return whole.empty() ? sub.size() : overflow_at(whole.front(), w); }

  // SPEC §5.4 anchor policy: when the side's best leaves [anchor, anchor + W ticks),
  // put its whole-cent tick at W/8. Returns true only when an existing anchor moved.
  bool recenter(i64& anchor, u32 w, Side s) const noexcept {
    if (empty()) return false;
    const u32 best_key = best();
    if (anchor != kUnanchored && i64(best_key) >= anchor && i64(best_key) < anchor + i64(w) * kCent) return false;
    const u32 px = key_of(s, best_key);
    // 64-bit: a bid tick rounds up and can pass UINT32_MAX, giving a negative key.
    const u64 tick = s == Side::Ask ? u64(px) / kCent * kCent : (u64(px) + kCent - 1) / kCent * kCent;
    const i64 tick_key = s == Side::Ask ? i64(tick) : i64(~u32(0)) - i64(tick);
    const bool moved = anchor != kUnanchored;
    anchor = tick_key - i64(w / 8) * kCent;
    return moved;
  }

  u64 overflow_at(i64 anchor, u32 w) const noexcept {
    const auto key = [](u32 k) { return i64(k); };
    const auto lo = std::ranges::lower_bound(whole, anchor, {}, key);
    const auto hi = std::ranges::lower_bound(whole, anchor + i64(w) * kCent, {}, key);
    return u64(whole.size()) - u64(hi - lo) + sub.size();
  }
};

// SPEC §5.4 RingRefIndex occupancy for one k. Each live order sits in either its
// ring slot or the spill, so a counter suffices for spill occupancy.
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
    if (u32& s = slot(ref); s == tag(ref)) s = 0;
    else --spill_;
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
  // u32 tags keep all 11 rings at ~0.5 GB; real ITCH refs stay below 2^34.
  u32 tag(u64 ref) const noexcept {
    const u64 t = (ref >> k_) + 1;
    if (t > ~u32(0)) std::abort();
    return static_cast<u32>(t);
  }

  unsigned k_;
  std::vector<u32> slot_;
  u64 lookups_ = 0, spill_lookups_ = 0, evictions_ = 0, spill_ = 0, peak_spill_ = 0;
};

// SPEC §6.4 gate: S open ('Q'..'M'), H state 'T', and no NASDAQ operational halt.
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
  u64 ref, prev_max, timestamp;
};

struct Usage {
  u64 major_faults = 0, pageins = 0, disk_read_bytes = 0;
  bool clean() const noexcept { return major_faults == 0 && pageins == 0 && disk_read_bytes == 0; }
  friend Usage operator-(const Usage& a, const Usage& b) noexcept {
    return {a.major_faults - b.major_faults, a.pageins - b.pageins, a.disk_read_bytes - b.disk_read_bytes};
  }
};

struct Window {
  u64 first_frame = 0, frames = 0, first_byte = 0, bytes = 0;
};

struct Residency {
  u64 file_bytes = 0, mapped_bytes = 0, page_bytes = 0;
  Usage pretouch, replay;
  u64 pretouch_ms = 0, replay_ms = 0, frames = 0, rejected = 0;
  bool complete = false, counters_ok = true;
  u64 chunk_frames = 0, chunks = 0, clean_chunks = 0;
  Window largest_clean;
  u64 peak_rss_bytes = 0, resident_bytes_after = 0, memsize_bytes = 0;
};

struct Crossed {
  u16 loc;
  Top bid, ask;
  char state;
};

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

  // A1, A5
  u64 refs_issued = 0, refs_non_increasing = 0, refs_reused = 0;
  u64 refs_non_increasing_in_locate = 0, level_inserts = 0, level_non_tail_inserts = 0;
  std::optional<RefStep> first_non_increasing, first_in_locate, first_non_tail_insert, first_off_model;
  u64 ref_min = ~u64(0), ref_max = 0;
  bool reuse_exact = true;

  // A2
  u64 priced = 0, priced_ge_dollar = 0, priced_ge_dollar_whole = 0;

  // A3
  std::vector<RingFacts> rings;
  Histogram removal_issue_distance, removal_span;

  // A4, A6, v0
  u64 max_level_qty = 0, live_lookups = 0, rejected = 0;
  Violations violations;

  // A7
  u64 peak_live_orders = 0, peak_live_levels = 0, peak_side_levels = 0;
  u16 peak_side_levels_loc = 0, max_locate = 0;
  std::array<u64, kWindows.size()> peak_overflow{}, policy_peak_overflow{}, policy_recenters{};
  std::array<u16, kWindows.size()> peak_overflow_loc{}, policy_peak_overflow_loc{};

  // A8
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
  std::vector<std::string> names;
  std::optional<Residency> residency;
};

class Analyzer {
 public:
  Analyzer() : book_(kLocates, Tap{this}), sides_(kLocates), last_ref_(kLocates) {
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
    for (const RingSim& g : rings_)
      f_.rings.push_back({g.k(), g.lookups(), g.ring_lookups(), g.evictions(), g.peak_spill()});
    return std::move(f_);
  }

 private:
  // Level keys vary in their high (locate) bits; mix them because libc++ uses
  // power-of-two buckets with identity std::hash<u64>.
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
  struct TrackedSide : SideLevels {
    std::array<i64, kWindows.size()> anchor;
    TrackedSide() { anchor.fill(kUnanchored); }
  };

  static u64 level_key(u16 loc, Side s, u32 px) noexcept { return u64(loc) << 33 | u64(s) << 32 | px; }

  static void note_first(std::optional<RefStep>& dst, u64 frame, char tag, u64 ref, u64 prev, u64 ts) {
    if (!dst) dst = RefStep{frame, tag, ref, prev, ts};
  }
  static void bump_max(u64& peak, u16& peak_loc, u64 val, u16 loc) noexcept {
    if (val > peak) {
      peak = val;
      peak_loc = loc;
    }
  }

  template <class M>
  bool apply_priced(const M& m, u64 ref, Side s, u32 px, u64 frame) {
    const u16 loc = m.locate();
    const SideLevels& L = sides_[loc][static_cast<std::size_t>(s)];
    const std::optional<u32> best = L.empty() ? std::nullopt : std::optional(L.best());
    if (!wire::project(book_, m)) return false;
    ++f_.level_inserts;
    if (const Links l = book_.links(ref); l.next_ref != 0) {
      ++f_.level_non_tail_inserts;
      note_first(f_.first_non_tail_insert, frame, M::tag, ref, book_.level(l.locate, l.side, l.price).tail_ref,
                 m.timestamp());
      reordered_levels_.insert(level_key(l.locate, l.side, l.price));
    }
    ++f_.priced;
    if (px >= kDollar) {
      ++f_.priced_ge_dollar;
      f_.priced_ge_dollar_whole += px % kCent == 0;
    }
    if (px % kCent != 0) {
      ++f_.dist_sub_penny;
    } else if (!best) {
      ++f_.dist_empty_side;
    } else {
      const u32 key = key_of(s, px);
      f_.dist_improves += key < *best;
      const u64 d = ticks_from_best(*best, key);
      f_.distance.add(d);
      if (gate_.continuous(loc)) f_.distance_continuous.add(d);
    }
    return true;
  }

  template <class M>
  bool on_book(const M& m, u64 frame) {
    const u16 loc = m.locate();
    if constexpr (std::same_as<M, wire::AddOrder> || std::same_as<M, wire::AddOrderMpid>) {
      issue(loc, m.ref(), M::tag, frame, m.timestamp());
      return apply_priced(m, m.ref(), m.side(), m.price(), frame);
    } else if constexpr (std::same_as<M, wire::OrderReplace>) {
      lookup(m.ref());
      issue(loc, m.new_ref(), M::tag, frame, m.timestamp());
      return apply_priced(m, m.new_ref(), book_.links(m.ref()).side, m.price(), frame);
    }
    lookup(m.ref());
    if constexpr (std::same_as<M, wire::OrderExecuted>) {
      const Links o = book_.links(m.ref());
      const u64 head = o.live ? book_.level(o.locate, o.side, o.price).head_ref : 0;
      const u64 min_ref = o.live ? min_ref_of(o, head) : 0;
      const bool cont = gate_.continuous(loc);
      book_.set_continuous_trading(cont);
      const bool ok = wire::project(book_, m);
      f_.exec_all += ok;
      f_.exec_all_at_head += ok && head == m.ref();
      f_.exec_behind_younger_head += ok && head > m.ref();
      f_.exec_all_at_min_ref += ok && min_ref == m.ref();
      f_.exec_gated_at_min_ref += ok && cont && min_ref == m.ref();
      if (ok && cont && min_ref != m.ref()) note_first(f_.first_off_model, frame, M::tag, m.ref(), min_ref, m.timestamp());
      return ok;
    }
    return wire::project(book_, m);
  }

  void lookup(u64 ref) {
    if (!book_.live(ref)) return;
    ++f_.live_lookups;
    for (RingSim& r : rings_) r.lookup(ref);
  }

  // Levels that only took tail inserts have arrival order == ref order. Walk
  // reordered levels explicitly so min_ref does not rely on v0's queue order.
  u64 min_ref_of(const Links& o, u64 head) const {
    if (!reordered_levels_.contains(level_key(o.locate, o.side, o.price))) return head;
    u64 lo = head;
    for (u64 r = head; r != 0; r = book_.links(r).next_ref) lo = std::min(lo, r);
    return lo;
  }

  void issue(u16 loc, u64 ref, char tag, u64 frame, u64 ts) {
    if (f_.refs_issued++ != 0 && ref <= f_.ref_max) {
      ++f_.refs_non_increasing;
      note_first(f_.first_non_increasing, frame, tag, ref, f_.ref_max, ts);
    }
    if (u64& last = last_ref_[loc]; ref <= last) {
      ++f_.refs_non_increasing_in_locate;
      note_first(f_.first_in_locate, frame, tag, ref, last, ts);
    } else {
      last = ref;
    }
    f_.ref_min = std::min(f_.ref_min, ref);
    f_.ref_max = std::max(f_.ref_max, ref);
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

  void on_delta(const Delta& d) {
    const u64 k = level_key(d.locate, d.side, d.price);
    u64& q = level_qty_[k];
    const bool created = q == 0;
    q = q + d.new_qty - d.old_qty;
    f_.max_level_qty = std::max(f_.max_level_qty, q);
    SideLevels& L = sides_[d.locate][static_cast<std::size_t>(d.side)];
    if (created) {
      L.insert(d.price, key_of(d.side, d.price));
      touched_[n_touched_++] = {d.locate, d.side};
    } else if (q == 0) {
      level_qty_.erase(k);
      reordered_levels_.erase(k);
      L.erase(d.price, key_of(d.side, d.price));
      touched_[n_touched_++] = {d.locate, d.side};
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

  void settle() {
    f_.peak_live_orders = std::max<u64>(f_.peak_live_orders, book_.live_orders());
    f_.peak_live_levels = std::max<u64>(f_.peak_live_levels, level_qty_.size());
    for (unsigned t = 0; t < n_touched_; ++t) {
      const auto [loc, s] = touched_[t];
      TrackedSide& L = sides_[loc][static_cast<std::size_t>(s)];
      bump_max(f_.peak_side_levels, f_.peak_side_levels_loc, L.size(), loc);
      for (std::size_t w = 0; w < kWindows.size(); ++w) {
        bump_max(f_.peak_overflow[w], f_.peak_overflow_loc[w], L.overflow(kWindows[w]), loc);
        f_.policy_recenters[w] += L.recenter(L.anchor[w], kWindows[w], s);
        bump_max(f_.policy_peak_overflow[w], f_.policy_peak_overflow_loc[w], L.overflow_at(L.anchor[w], kWindows[w]), loc);
      }
    }
    n_touched_ = 0;
  }

  Facts f_;
  V0Book<Tap> book_;
  TradingGate gate_;
  std::vector<std::array<TrackedSide, 2>> sides_;
  std::unordered_map<u64, u64, Mix> level_qty_, add_seq_;
  std::unordered_set<u64, Mix> reordered_levels_;
  std::vector<u64> seen_, last_ref_;
  std::vector<RingSim> rings_;
  u64 issued_max_ = 0, added_ = 0;
  std::array<std::pair<u16, Side>, 4> touched_{};
  unsigned n_touched_ = 0;
};

inline Facts analyze(wire::Bytes bytes) {
  const auto a = std::make_unique<Analyzer>();
  Facts f = a->finish(wire::scan(bytes, *a));
  f.bytes = bytes.size();
  return f;
}

enum class Verdict : u8 { pass, fail, info, unmeasured };

inline const char* name(Verdict v) noexcept {
  constexpr std::array<const char*, 4> names = {"PASS", "FAIL", "INFO", "UNMEASURED"};
  return names[static_cast<std::size_t>(v)];
}

struct Number {
  std::string key;
  u64 value;
};

struct Finding {
  std::string id, claim;
  Verdict verdict;
  std::vector<Number> numbers;
  std::vector<std::string> notes;
};

inline u64 ppm(u64 part, u64 whole) noexcept { return whole ? part * 1'000'000 / whole : 0; }

inline std::string pct(u64 part, u64 whole) {
  const u64 x = ppm(part, whole);
  return std::format("{}.{:04}%", x / 10000, x % 10000);
}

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
  auto seen = [&](u64 obs, bool ok) { return obs ? pass_if(ok) : Verdict::unmeasured; };
  auto add_quantiles = [](Finding& r, std::string_view pre, const Histogram& h) {
    r.numbers.insert(r.numbers.end(), {{std::format("{}p50", pre), h.quantile(1, 2)},
                                       {std::format("{}p99", pre), h.quantile(99, 100)},
                                       {std::format("{}p999", pre), h.quantile(999, 1000)},
                                       {std::format("{}max", pre), h.max()}});
  };
  auto first_k = [](auto pred) -> unsigned {
    for (unsigned k = kRingMin; k <= kRingMax; ++k)
      if (pred(k)) return k;
    return 0;
  };
  u64 book_messages = 0;
  for (const char tag : {'A', 'F', 'E', 'C', 'X', 'D', 'U'}) book_messages += f.types[static_cast<u8>(tag)];

  {
    Finding& r = row("frames", "the whole file decodes", pass_if(!f.decode_error));
    r.numbers = {{"frames", f.frames}, {"bytes", f.bytes}};
    if (const auto& e = f.decode_error) {
      constexpr std::array faults = {"truncated", "zero_length", "unknown_tag", "bad_length",
                                     "bad_side",  "bad_printable", "rejected"};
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
    Finding& r = row("A1", "every gated E hits the smallest live ref of its level (v0 head)",
                     seen(m.execs, f.exec_gated_at_min_ref == m.execs && m.at_head == m.execs));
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
    r.notes.push_back(std::format("gated E at min ref {}, at v0 head {}", pct(f.exec_gated_at_min_ref, m.execs),
                                  pct(m.at_head, m.execs)));
    auto step = [&](std::string_view what, const std::optional<RefStep>& s, std::string_view rel) {
      if (s)
        r.notes.push_back(std::format("first {}: frame {} ({}) ref {} {} {} at t={}ns", what, s->frame, s->tag, s->ref,
                                      rel, s->prev_max, s->timestamp));
    };
    step("off-model gated E", f.first_off_model, "while min ref is");
    step("day-wide decrease", f.first_non_increasing, "after day max");
    step("within-locate decrease", f.first_in_locate, "after locate max");
    step("non-tail insert", f.first_non_tail_insert, "ahead of tail");
    if (!f.reuse_exact) r.notes.push_back("day-wide reuse is a lower bound (refs exceeded 2^34 bitset)");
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
    const Histogram& d = f.removal_issue_distance;
    const bool ok = d.below(u64(1) << kRingDefault) * 100 >= 99 * d.count();
    Finding& r = row("A3", "most removals are within 2^22 book adds of their add", seen(d.count(), ok));
    auto within = [&](u64 num, u64 den) {
      return d.count() ? first_k([&](unsigned k) { return d.below(u64(1) << k) * den >= num * d.count(); }) : 0u;
    };
    r.numbers = {{"a3.removal_k_99", within(99, 100)}, {"a3.removal_k_999", within(999, 1000)}};
    for (unsigned k = kRingMin; k <= kRingMax; ++k)
      r.numbers.push_back({std::format("a3.k{}.removals_within_ppm", k), ppm(d.below(u64(1) << k), d.count())});
    r.numbers.push_back({"a3.removals", d.count()});
    add_quantiles(r, "a3.issue_distance_", d);
    add_quantiles(r, "a3.span_", f.removal_span);
  }
  {
    const auto def = std::ranges::find(f.rings, kRingDefault, &RingFacts::k);
    const bool ok = def != f.rings.end() && def->ring_lookups * 100 >= 99 * def->lookups;
    Finding& r = row("A3-ring", "most E/C/X/D/U lookups hit the 2^22 ring", seen(f.live_lookups, ok));
    auto hit_k = [&](u64 num, u64 den) -> unsigned {
      if (f.live_lookups == 0) return 0;
      for (const RingFacts& g : f.rings)
        if (g.ring_lookups * den >= num * g.lookups) return g.k;
      return 0;
    };
    r.numbers = {{"a3.k_99", hit_k(99, 100)}, {"a3.k_999", hit_k(999, 1000)}};
    for (const RingFacts& g : f.rings)
      r.numbers.insert(r.numbers.end(), {{std::format("a3.k{}.ring_hit_ppm", g.k), ppm(g.ring_lookups, g.lookups)},
                                         {std::format("a3.k{}.evictions", g.k), g.evictions},
                                         {std::format("a3.k{}.peak_spill", g.k), g.peak_spill}});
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
    Finding& r = row("A7", "peaks fit u32 pool indices and u16 locates (SPEC §5.2)", seen(f.peak_live_orders, fits));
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
  }
  {
    const auto w = window_w(f.distance);
    Finding& r = row("A8", "p99.9 of A/F/U distance-from-best fits a supported W (64..4096)",
                     seen(f.distance.count(), w.has_value()));
    r.numbers = {{"a8.W", w.value_or(kWindows.back())}};
    auto dist = [&](std::string_view pre, const Histogram& g) {
      r.numbers.push_back({std::format("{}samples", pre), g.count()});
      add_quantiles(r, pre, g);
      r.numbers.push_back({std::format("{}W_rule", pre), window_w(g).value_or(0)});
      for (const u32 x : kWindows)
        r.numbers.push_back({std::format("{}below_W{}_ppm", pre, x), ppm(g.below(x), g.count())});
    };
    dist("a8.", f.distance);
    dist("a8.continuous.", f.distance_continuous);
    r.numbers.insert(r.numbers.end(), {{"a8.improves_best", f.dist_improves},
                                       {"a8.excluded_sub_penny", f.dist_sub_penny},
                                       {"a8.excluded_empty_side", f.dist_empty_side}});
  }
  if (const auto& res = f.residency) {
    const Usage& d = res->replay;
    const std::string scope = res->mapped_bytes == res->file_bytes
                                  ? std::string("the full day stays")
                                  : std::format("the first {} bytes stay", res->mapped_bytes);
    const Verdict v = !res->counters_ok                      ? Verdict::unmeasured
                      : !res->complete || res->rejected != 0 ? Verdict::fail
                      : res->frames == 0                     ? Verdict::unmeasured
                                                             : pass_if(d.clean());
    Finding& r = row("A9", std::format("{} resident during scan + v0 replay (provisional until W4)", scope), v);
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
  } else {
    row("A9", "full day stays resident on 16 GB (not measured)", Verdict::unmeasured);
  }
  {
    const ShareFlow& s = f.shares;
    Finding& r = row("shares", "share flow reconciles at EOF (SPEC §6.5)", seen(s.added, f.reconciles));
    r.numbers = {{"shares.added", s.added},          {"shares.executed_E", s.executed},
                 {"shares.executed_C", s.executed_px}, {"shares.cancelled_X", s.cancelled},
                 {"shares.deleted_D", s.deleted},      {"shares.replaced_U_old", s.replaced},
                 {"shares.live_eof", f.live_shares}};
  }
  {
    Finding& r = row("crossed", "books crossed or locked at S 'Q', S 'M', and EOF", Verdict::info);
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
  }
  {
    const ExecModel& m = f.exec_gated;
    Finding& r = row("exec_at_head", "E hits the head of its level during continuous trading (SPEC §6.4)",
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
    r.notes.push_back(std::format("v0 head: gated {}, all E {}", pct(m.at_head, m.execs),
                                  pct(f.exec_all_at_head, f.exec_all)));
    r.notes.push_back(std::format("min ref: gated {}, all E {}", pct(f.exec_gated_at_min_ref, m.execs),
                                  pct(f.exec_all_at_min_ref, f.exec_all)));
  }
  return t;
}

}  // namespace collimate::stats
