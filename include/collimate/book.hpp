#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <list>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include "collimate/sinks.hpp"
#include "collimate/types.hpp"

namespace collimate {

// Query views shared by every rung, so diff mode compares rungs with ==.
// An absent level, empty side, or dead ref reads as all zeros.
struct Top {
  u32 price;
  u64 qty;
  friend bool operator==(const Top&, const Top&) = default;
};

struct LevelView {
  u64 qty;
  u64 head_ref;
  u64 tail_ref;
  friend bool operator==(const LevelView&, const LevelView&) = default;
};

struct Links {
  u64 prev_ref;
  u64 next_ref;
  u32 price;
  u16 locate;
  Side side;
  bool live;
  friend bool operator==(const Links&, const Links&) = default;
};

struct OrderRow {
  u16 locate;
  Side side;
  u32 price;
  u64 ref;
  u32 qty;
  friend bool operator==(const OrderRow&, const OrderRow&) = default;
};

// The digest recomputed from a full walk; equals the incremental DigestSink
// value whenever the book emitted faithful Deltas.
template <class B>
u64 walk_digest(const B& book) {
  u64 d = 0;
  book.walk([&](const OrderRow& r) { d += u64(r.qty) * DigestSink::G(r.ref, r.price, r.locate, r.side); });
  return d;
}

// One counter per §5.3 check; a rejected message bumps exactly one.
struct Violations {
  u64 bad_locate = 0;      // locate >= locate count
  u64 unknown_ref = 0;     // E/C/X/D/U ref not live
  u64 wrong_locate = 0;    // ref live on another locate (A6)
  u64 bad_shares = 0;      // E/C/X shares outside [1, remaining]
  u64 zero_qty = 0;        // A/F/U with qty 0
  u64 level_overflow = 0;  // level total would exceed u32 (A4)
  u64 duplicate_ref = 0;   // A/F/U new ref already live (A5)

  u64 total() const noexcept {
    return bad_locate + unknown_ref + wrong_locate + bad_shares + zero_qty + level_overflow + duplicate_ref;
  }
  friend bool operator==(const Violations&, const Violations&) = default;
};

// Global share flow of accepted messages (SPEC §6.5).
struct ShareFlow {
  u64 added = 0;        // A + F + U-new
  u64 executed = 0;     // E
  u64 executed_px = 0;  // C
  u64 cancelled = 0;    // X
  u64 deleted = 0;      // D residual
  u64 replaced = 0;     // U-old residual
  friend bool operator==(const ShareFlow&, const ShareFlow&) = default;
};

// SPEC §6.4: accepted E messages during continuous trading, and how many hit
// the head of their level before the fill.
struct ExecModel {
  u64 execs = 0;
  u64 at_head = 0;
  friend bool operator==(const ExecModel&, const ExecModel&) = default;
};

// v0: the oracle. Standard containers only and no code shared with the fast
// rungs. Every message is fully validated before any mutation, so a rejected
// message leaves the book unchanged and v0 can keep counting violations past
// the first one.
template <Sink S = NullSink>
class V0Book {
  struct Resting {
    u64 ref;
    u32 qty;
  };
  using Queue = std::list<Resting>;
  struct Level {
    u64 qty = 0;
    Queue queue;
  };
  using Ladder = std::map<u32, Level>;
  struct Locator {
    u16 loc;
    Side side;
    u32 price;
    Queue::iterator pos;
  };

 public:
  explicit V0Book(std::size_t locate_count, S sink = {}) : books_(locate_count), sink_(std::move(sink)) {}
  // refs_ holds iterators into the queues: a copy would point into the source
  // book. A move transfers the list nodes, so the iterators stay valid.
  V0Book(const V0Book&) = delete;
  V0Book& operator=(const V0Book&) = delete;
  V0Book(V0Book&&) = default;
  V0Book& operator=(V0Book&&) = default;

  bool add(u16 loc, u64 ref, Side s, u32 qty, u32 px) {
    if (loc >= books_.size()) return reject(violations_.bad_locate);
    if (qty == 0) return reject(violations_.zero_qty);
    if (refs_.contains(ref)) return reject(violations_.duplicate_ref);
    if (!fits(ladder(loc, s), px, 0, qty)) return reject(violations_.level_overflow);
    insert(loc, ref, s, qty, px);
    return true;
  }

  bool exec(u16 loc, u64 ref, u32 n, u64 match) {
    Locator* o = find(loc, ref);
    if (!o) return false;
    if (!shares_ok(*o, n)) return reject(violations_.bad_shares);
    if (continuous_) {
      ++model_.execs;
      model_.at_head += level_of(*o).queue.begin() == o->pos;
    }
    sink_.on_fill({ref, match, n, o->price, loc, o->side, true});
    flow_.executed += n;
    reduce(ref, *o, n);
    return true;
  }

  bool exec_px(u16 loc, u64 ref, u32 n, u64 match, u32 px, bool printable) {
    Locator* o = find(loc, ref);
    if (!o) return false;
    if (!shares_ok(*o, n)) return reject(violations_.bad_shares);
    sink_.on_fill({ref, match, n, px, loc, o->side, printable});
    flow_.executed_px += n;
    reduce(ref, *o, n);
    return true;
  }

  bool cancel(u16 loc, u64 ref, u32 n) {
    Locator* o = find(loc, ref);
    if (!o) return false;
    if (!shares_ok(*o, n)) return reject(violations_.bad_shares);
    flow_.cancelled += n;
    reduce(ref, *o, n);
    return true;
  }

  bool del(u16 loc, u64 ref) {
    Locator* o = find(loc, ref);
    if (!o) return false;
    const u32 residual = o->pos->qty;
    flow_.deleted += residual;
    reduce(ref, *o, residual);
    return true;
  }

  // Remove-then-add, so new_ref == old_ref is not a duplicate.
  bool replace(u16 loc, u64 old_ref, u64 new_ref, u32 qty, u32 px) {
    Locator* o = find(loc, old_ref);
    if (!o) return false;
    if (qty == 0) return reject(violations_.zero_qty);
    if (new_ref != old_ref && refs_.contains(new_ref)) return reject(violations_.duplicate_ref);
    const u32 residual = o->pos->qty;
    if (!fits(ladder(loc, o->side), px, o->price == px ? residual : 0, qty))
      return reject(violations_.level_overflow);
    const Side s = o->side;
    flow_.replaced += residual;
    reduce(old_ref, *o, residual);
    insert(loc, new_ref, s, qty, px);
    return true;
  }

  // The driver flips this from S/H state; E outside continuous trading is not
  // part of the published exec_at_head share.
  void set_continuous_trading(bool on) noexcept { continuous_ = on; }

  Top top(u16 loc, Side s) const {
    if (loc >= books_.size()) return {};
    const Ladder& lad = ladder(loc, s);
    if (lad.empty()) return {};
    const auto& [px, L] = s == Side::Bid ? *lad.rbegin() : *lad.begin();
    return {px, L.qty};
  }

  LevelView level(u16 loc, Side s, u32 px) const {
    if (loc >= books_.size()) return {};
    const Ladder& lad = ladder(loc, s);
    const auto it = lad.find(px);
    if (it == lad.end()) return {};
    const Level& L = it->second;
    return {L.qty, L.queue.front().ref, L.queue.back().ref};
  }

  Links links(u64 ref) const {
    const auto it = refs_.find(ref);
    if (it == refs_.end()) return {};
    const Locator& o = it->second;
    const Queue& q = level_of(o).queue;
    const u64 prev = o.pos == q.begin() ? 0 : std::prev(o.pos)->ref;
    const u64 next = std::next(o.pos) == q.end() ? 0 : std::next(o.pos)->ref;
    return {prev, next, o.price, o.loc, o.side, true};
  }

  bool live(u64 ref) const { return refs_.contains(ref); }
  std::size_t live_orders() const noexcept { return refs_.size(); }
  std::size_t locate_count() const noexcept { return books_.size(); }

  // Visits one side best price first, ascending ref (priority) within a level.
  template <class F>
  void walk(u16 loc, Side s, F&& f) const {
    if (loc >= books_.size()) return;
    const Ladder& lad = ladder(loc, s);
    auto visit = [&](const auto& kv) {
      for (const Resting& r : kv.second.queue) f(OrderRow{loc, s, kv.first, r.ref, r.qty});
    };
    if (s == Side::Bid)
      std::for_each(lad.rbegin(), lad.rend(), visit);
    else
      std::for_each(lad.begin(), lad.end(), visit);
  }

  // Visits every live order: locate ascending, Bid then Ask.
  template <class F>
  void walk(F&& f) const {
    for (std::size_t loc = 0; loc < books_.size(); ++loc)
      for (const Side s : {Side::Bid, Side::Ask}) walk(static_cast<u16>(loc), s, f);
  }

  u64 live_shares() const {
    u64 n = 0;
    walk([&](const OrderRow& r) { n += r.qty; });
    return n;
  }

  // SPEC §6.5: added = E + C + X + D residual + U-old residual + live.
  bool reconciles() const {
    const ShareFlow& f = flow_;
    return f.added == f.executed + f.executed_px + f.cancelled + f.deleted + f.replaced + live_shares();
  }

  // Structural self-check: no empty level, strictly ascending refs within a
  // level, level totals equal their queues, and the ref index and the queues
  // describe the same set of orders.
  bool consistent() const {
    std::size_t seen = 0;
    for (std::size_t loc = 0; loc < books_.size(); ++loc)
      for (const Side s : {Side::Bid, Side::Ask})
        for (const auto& [px, L] : ladder(static_cast<u16>(loc), s)) {
          if (L.queue.empty()) return false;
          u64 sum = 0;
          for (auto it = L.queue.begin(); it != L.queue.end(); ++it) {
            const auto r = refs_.find(it->ref);
            if (it->qty == 0 || r == refs_.end()) return false;
            if (it != L.queue.begin() && std::prev(it)->ref >= it->ref) return false;
            const Locator& o = r->second;
            if (o.loc != loc || o.side != s || o.price != px || o.pos != it) return false;
            sum += it->qty;
            ++seen;
          }
          if (sum != L.qty) return false;
        }
    return seen == refs_.size();
  }

  const Violations& violations() const noexcept { return violations_; }
  const ShareFlow& shares() const noexcept { return flow_; }
  const ExecModel& exec_model() const noexcept { return model_; }
  S& sink() noexcept { return sink_; }
  const S& sink() const noexcept { return sink_; }

 private:
  static bool reject(u64& counter) noexcept {
    ++counter;
    return false;
  }

  Ladder& ladder(u16 loc, Side s) { return books_[loc][static_cast<std::size_t>(s)]; }
  const Ladder& ladder(u16 loc, Side s) const { return books_[loc][static_cast<std::size_t>(s)]; }
  Level& level_of(const Locator& o) { return ladder(o.loc, o.side).at(o.price); }
  const Level& level_of(const Locator& o) const { return ladder(o.loc, o.side).at(o.price); }

  Locator* find(u16 loc, u64 ref) {
    u64* failed = nullptr;
    const auto it = refs_.find(ref);
    if (loc >= books_.size())
      failed = &violations_.bad_locate;
    else if (it == refs_.end())
      failed = &violations_.unknown_ref;
    else if (it->second.loc != loc)
      failed = &violations_.wrong_locate;
    if (!failed) return &it->second;
    ++*failed;
    return nullptr;
  }

  static bool shares_ok(const Locator& o, u32 n) noexcept { return n >= 1 && n <= o.pos->qty; }

  // Whether the level at px can take `add` more shares after giving up `leaving`.
  static bool fits(const Ladder& lad, u32 px, u32 leaving, u32 add) {
    const auto it = lad.find(px);
    const u64 now = it == lad.end() ? 0 : it->second.qty;
    return now - leaving + add <= std::numeric_limits<u32>::max();
  }

  // NASDAQ priority within a level is ascending ref (SPEC A1), not arrival:
  // an order entered before the open arrives at the open with its older ref.
  // Nearly every insert lands at the tail, so the search starts there.
  void insert(u16 loc, u64 ref, Side s, u32 qty, u32 px) {
    Level& L = ladder(loc, s)[px];
    auto pos = L.queue.end();
    while (pos != L.queue.begin() && std::prev(pos)->ref > ref) --pos;
    L.qty += qty;
    refs_.emplace(ref, Locator{loc, s, px, L.queue.insert(pos, {ref, qty})});
    flow_.added += qty;
    sink_.on_delta({ref, px, 0, qty, loc, s});
  }

  void reduce(u64 ref, Locator& o, u32 n) {
    Level& L = level_of(o);
    const u32 old = o.pos->qty;
    o.pos->qty = old - n;
    L.qty -= n;
    sink_.on_delta({ref, o.price, old, old - n, o.loc, o.side});
    if (old != n) return;
    L.queue.erase(o.pos);
    if (L.queue.empty()) ladder(o.loc, o.side).erase(o.price);
    refs_.erase(ref);
  }

  std::vector<std::array<Ladder, 2>> books_;
  std::unordered_map<u64, Locator> refs_;
  S sink_;
  Violations violations_;
  ShareFlow flow_;
  ExecModel model_;
  bool continuous_ = false;
};

}  // namespace collimate
