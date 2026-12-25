#pragma once
// The book of one v5 partition (SPEC §5.6). It has v4's orders and reference ring, but a price near the
// best keeps its queue in the ladder itself, at a place that follows from the symbol, the side and the
// price. So an update finds its level without a load, and a level that empties needs no branch: its
// queue is zero by then, and only its bit is left to clear.
// It does not use Caps::levels. The levels live in the windows, and levels_per_side limits each overflow.
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <utility>
#include <vector>

#include "collimate/book.hpp"
#include "collimate/fast_book.hpp"
#include "collimate/sinks.hpp"
#include "collimate/types.hpp"

namespace collimate {

// The orders of one price level. All zero = empty.
struct Queue {
  u32 head, tail;
  u32 qty;
};
static_assert(sizeof(Queue) == 12);

// The levels of one side that are outside its window, sorted worst to best.
class FarLevels {
 public:
  struct Entry {
    u32 key;  // key_of(side, price)
    Queue q;
  };
  void reserve(u32 levels) { v_.reserve(levels); }
  void clear() noexcept { v_.clear(); }
  bool empty() const noexcept { return v_.empty(); }
  const Entry& best() const noexcept { return v_.back(); }
  const std::vector<Entry>& entries() const noexcept { return v_; }

  const Queue* find(u32 key) const noexcept {
    const std::size_t i = after(key);
    return i && v_[i - 1].key == key ? &v_[i - 1].q : nullptr;
  }
  // The key must be here.
  Queue& at(u32 key) noexcept { return v_[after(key) - 1].q; }
  void erase(u32 key) noexcept { v_.erase(v_.begin() + std::ptrdiff_t(after(key)) - 1); }

  Queue& find_or_insert(u32 key) noexcept {
    const std::size_t i = after(key);
    if (i && v_[i - 1].key == key) return v_[i - 1].q;
    if (v_.size() == v_.capacity()) [[unlikely]] out_of_capacity("price ladder");
    return v_.insert(v_.begin() + std::ptrdiff_t(i), {key, {}})->q;
  }
  // Merges in n entries that next() yields best to worst. Works in place from the best end.
  void merge(std::size_t n, auto&& next) noexcept {
    std::size_t from = v_.size(), to = from + n;
    if (to > v_.capacity()) [[unlikely]] out_of_capacity("price ladder");
    v_.resize(to);
    while (n--) {
      const Entry e = next();
      while (from && v_[from - 1].key < e.key) v_[--to] = v_[--from];
      v_[--to] = e;
    }
  }
  void extract(auto&& take) noexcept { std::erase_if(v_, take); }

 private:
  // One past the last entry whose key is >= key.
  std::size_t after(u32 key) const noexcept {
    const Entry* const base = v_.data();
    std::size_t lo = 0, len = v_.size();
    for (int k = 0; k < 4; ++k) {
      if (len == 0 || base[len - 1].key >= key) return len;
      --len;
    }
    while (len > 1) {
      const std::size_t mid = len / 2;
      lo += base[lo + mid - 1].key >= key ? mid : 0;
      len -= mid;
    }
    return lo + (len && base[lo].key >= key);
  }
  std::vector<Entry> v_;
};

// The levels of one side of a symbol: a window of W whole-cent ticks, and a sorted overflow for every
// other price. A tick's place in the window is its key modulo W, so a window that moves leaves the
// levels that stay inside where they are.
template <u32 W>
  requires(std::has_single_bit(W) && W >= 64 && W <= 4096)
struct TickSide {
  static constexpr u32 kTick = 100;           // one cent in Price(4)
  static constexpr u32 kInv25 = 0xC28F5C29u;  // 25 * kInv25 == 1 (mod 2^32)
  static constexpr u32 kMaxTick = ~u32{0} / kTick;
  // Tick keys are at most kMaxTick away from 0 or 2^32. So no window ever covers kNoTick, and the
  // first window covers no key.
  static constexpr u32 kNoTick = u32{1} << 31, kNoWindow = u32{1} << 30;

  u32 anchor = kNoWindow;  // tick key of the best price that the window can hold
  u32 recenters = 0;
  std::array<u64, W / 64> used{};  // bit k is set when near[k] has orders
  std::array<Queue, W> near{};
  FarLevels far;

  // Exact whole-cent tick via the mod-2^32 inverse of 25. Any other price gives kNoTick.
  static u32 tick_key(Side s, u32 px) noexcept {
    const u32 tick = std::rotr(px, 2) * kInv25;
    return tick <= kMaxTick ? key_of(s, tick) : kNoTick;
  }
  bool covers(u32 key) const noexcept { return key - anchor < W; }
  Queue& queue(u32 key) noexcept { return near[key % W]; }
  const Queue& queue(u32 key) const noexcept { return near[key % W]; }
  void use(u32 key) noexcept { used[key % W / 64] |= u64{1} << (key % 64); }
  void drop_if(bool empty, u32 key) noexcept { used[key % W / 64] &= ~(u64{empty} << (key % 64)); }

  // The first used place at or after r places from the anchor, or W.
  u32 next(u32 r) const noexcept {
    while (r < W) {
      const u32 at = (anchor + r) % W;
      if (const u64 word = used[at / 64] >> (at % 64)) return std::min(W, r + u32(std::countr_zero(word)));
      r += 64 - at % 64;
    }
    return W;
  }
  u32 price_key(Side s, u32 r) const noexcept { return key_of(s, key_of(s, anchor + r) * kTick); }
  // True if the best overflow price beats place r, the window's best (W = empty window).
  bool far_leads(Side s, u32 r) const noexcept { return !far.empty() && (r == W || far.best().key < price_key(s, r)); }

  const Queue* find(Side s, u32 px) const noexcept {
    const u32 key = tick_key(s, px);
    return covers(key) ? &queue(key) : far.find(key_of(s, px));
  }
  // key is tick_key(s, px).
  Queue& find_or_insert(Side s, u32 px, u32 key) noexcept {
    if (!covers(key)) {
      const u32 best = next(0);
      if (best == W && far.empty() && key != kNoTick) {
        ++recenters;
        anchor = key - W / 8;
      } else {
        Queue& q = far.find_or_insert(key_of(s, px));
        // The side's best left the window. A sub-penny best cannot be in a window, so it stays.
        if (!far_leads(s, best) || tick_key(s, key_of(s, far.best().key)) == kNoTick) return q;
        recenter(s);
        if (!covers(key)) return far.at(key_of(s, px));
      }
    }
    use(key);
    return queue(key);
  }
  // f(price, queue), best to worst.
  template <class F>
  void for_each(Side s, F&& f) const {
    const auto& v = far.entries();
    std::size_t i = v.size();
    for (u32 r = next(0);; r = next(r + 1)) {
      while (i && (r == W || v[i - 1].key < price_key(s, r))) --i, f(key_of(s, v[i].key), v[i].q);
      if (r == W) return;
      f(key_of(s, price_key(s, r)), queue(anchor + r));
    }
  }
  bool audit(Side s) const noexcept {
    bool ok = true;
    for (u32 k = 0; k < W; ++k) {
      const bool live = used[k / 64] >> (k % 64) & 1;
      ok = ok && live == (near[k].head != 0) && (live || (near[k].tail | near[k].qty) == 0);
    }
    for (const auto& e : far.entries()) ok = ok && !covers(tick_key(s, key_of(s, e.key)));
    return ok;
  }

  // Moves the window so that the overflow's best lands W/8 places after the anchor, leaving room for
  // the price to improve. Moves the levels that leave the window or come in, and no order.
  [[gnu::noinline]] void recenter(Side s) noexcept {
    ++recenters;
    const u32 to = tick_key(s, key_of(s, far.best().key)) - W / 8;
    auto next_leaving = [&](u32 r) {
      for (r = next(r); r < W && anchor + r - to < W;) r = next(r + 1);
      return r;
    };
    std::size_t n = 0;
    for (u32 r = next_leaving(0); r < W; r = next_leaving(r + 1)) ++n;
    far.merge(n, [&, r = next_leaving(0)] mutable {
      const u32 key = anchor + r;
      const FarLevels::Entry e{price_key(s, r), std::exchange(queue(key), Queue{})};
      drop_if(true, key);
      r = next_leaving(r + 1);
      return e;
    });
    anchor = to;
    far.extract([&](const FarLevels::Entry& e) {
      const u32 key = tick_key(s, key_of(s, e.key));
      if (!covers(key)) return false;
      queue(key) = e.q;
      use(key);
      return true;
    });
  }
};

// Handlers return false on malformed input, as FastBook's do. An order keeps its tick key in Order::lvl.
template <Sink S = NullSink, u32 W = 1024, class Locates = AllLocates>
class TickBook {
  using Half = TickSide<W>;

 public:
  TickBook(const Caps& c, ShardRefIndex refs, S sink = {}, Locates mine = {})
      : orders_(c.orders),
        refs_(std::move(refs)),
        mine_(mine),
        locates_(mine.count(c.locates)),
        halves_(std::size_t(2) * locates_),
        sink_(std::move(sink)) {
    for (Half& h : halves_) h.far.reserve(c.levels_per_side);
  }
  // Move only. A copied overflow would lose its reserved capacity.
  TickBook(TickBook&&) = default;

  [[nodiscard]] bool add(u16 loc, u64 ref, Side s, u32 qty, u32 px) noexcept {
    const u32 at = mine_.index(loc);
    if ((at >= locates_) | (qty == 0)) [[unlikely]] return false;
    return place(orders_.alloc("order"), loc, ref, s, qty, px);
  }

  [[nodiscard, gnu::always_inline]] bool exec(u16 loc, u64 ref, u32 n, u64 match) noexcept {
    return reduce(loc, ref, n, [&](const Order& o) { sink_.on_fill({ref, match, n, o.price, loc, o.side, true}); });
  }
  [[nodiscard, gnu::always_inline]] bool exec_px(u16 loc, u64 ref, u32 n, u64 match, u32 px, bool printable) noexcept {
    return reduce(loc, ref, n, [&](const Order& o) { sink_.on_fill({ref, match, n, px, loc, o.side, printable}); });
  }
  [[nodiscard, gnu::always_inline]] bool cancel(u16 loc, u64 ref, u32 n) noexcept {
    return reduce(loc, ref, n, [](const Order&) {});
  }

  [[nodiscard]] bool del(u16 loc, u64 ref) noexcept {
    const u32 i = refs_.take_home(ref, orders_.data());
    if (!i) [[unlikely]] return del_slow(loc, ref);
    if (!owns(i, loc, 1)) [[unlikely]] return false;
    const Order o = orders_[i];
    Half& h = half(loc, o.side);
    if (!h.covers(o.lvl)) [[unlikely]] return remove_slow(i);
    orders_.free(i);
    unlink_near(o, h);
    return true;
  }

  // Keeps the pool slot.
  [[nodiscard]] bool replace(u16 loc, u64 old_ref, u64 new_ref, u32 qty, u32 px) noexcept {
    const u32 i = refs_.take_home(old_ref, orders_.data());
    if (!i) [[unlikely]] return replace_slow(loc, old_ref, new_ref, qty, px);
    if (!owns(i, loc, 1) | (qty == 0) | (new_ref == old_ref)) [[unlikely]] return false;
    const Order o = orders_[i];
    Half& h = half(loc, o.side);
    if (!h.covers(o.lvl)) [[unlikely]] return replace_far(i, new_ref, qty, px);
    unlink_near(o, h);
    return place(i, loc, new_ref, o.side, qty, px);
  }

  Top top(u16 loc, Side s) const noexcept {
    if (mine_.index(loc) >= locates_) return {};
    const Half& h = half(loc, s);
    const u32 r = h.next(0);
    if (h.far_leads(s, r)) return {key_of(s, h.far.best().key), h.far.best().q.qty};
    return r < W ? Top{key_of(s, h.price_key(s, r)), h.queue(h.anchor + r).qty} : Top{};
  }
  LevelView level(u16 loc, Side s, u32 px) const noexcept {
    if (mine_.index(loc) >= locates_) return {};
    const Queue* const q = half(loc, s).find(s, px);
    return q ? LevelView{q->qty, orders_[q->head].ref, orders_[q->tail].ref} : LevelView{};
  }
  Links links(u64 ref) const noexcept {
    const u32 i = refs_.find(ref, orders_.data());
    if (!i) return {};
    const Order& o = orders_[i];
    return {orders_[o.prev].ref, orders_[o.next].ref, o.price, o.loc, o.side, true};
  }

  template <class F>
  void walk(F&& f) const {
    for (u32 k = 0; k < halves_.size(); ++k) {
      const Side s = Side(k % 2);
      halves_[k].for_each(s, [&](u32 px, const Queue& q) {
        for (u32 i = q.head; i; i = orders_[i].next)
          f(OrderRow{mine_.locate(k / 2), s, px, orders_[i].ref, orders_[i].qty});
      });
    }
  }

  // Structural walk (SPEC §6.3).
  bool consistent() const {
    bool ok = true;
    std::size_t n_orders = 0;
    std::vector<bool> live(orders_.size());
    for (u32 k = 0; k < halves_.size(); ++k) {
      const Side s = Side(k % 2);
      const Half& h = halves_[k];
      const u16 loc = mine_.locate(k / 2);
      if (!h.audit(s)) return false;
      u32 last = 0;
      bool first = true;
      h.for_each(s, [&](u32 px, const Queue& q) {
        ok = ok && q.head && h.find(s, px) == &q && (first ? top(loc, s) == Top{px, q.qty} : last < key_of(s, px));
        first = false;
        last = key_of(s, px);
        u64 qty = 0;
        u32 prev = 0;
        for (u32 i = q.head; ok && i; prev = i, i = orders_[i].next) {
          const Order& o = orders_[i];
          ok = o.prev == prev && o.price == px && o.lvl == Half::tick_key(s, px) && o.loc == loc && o.side == s &&
               o.qty && (!prev || orders_[prev].ref < o.ref) && refs_.find(o.ref, orders_.data()) == i;
          qty += o.qty;
          live[i] = true;
          ++n_orders;
        }
        ok = ok && q.tail == prev && q.qty == qty;
      });
      if (first) ok = ok && top(loc, s) == Top{};
    }
    return ok && refs_.count() == n_orders && orders_.partitioned(std::move(live));
  }

  // Back to a new book. The memory stays resident, and the sink is untouched.
  void clear() noexcept {
    orders_.clear();
    refs_.clear();
    for (Half& h : halves_) {
      h.anchor = Half::kNoWindow;
      h.recenters = 0;
      h.used = {};
      h.near = {};
      h.far.clear();
    }
  }

  // Hints for scan_ahead, for any ref, live or not. The second reads what the first loaded. There is
  // none for the ladder, because it costs more here than it saves.
  void prefetch_index(u64 ref) const noexcept { __builtin_prefetch(refs_.ring_slot(ref), 1); }
  void prefetch_order(u64 ref) const noexcept { __builtin_prefetch(&orders_[*refs_.ring_slot(ref)], 1); }

  u64 recenters() const noexcept {
    u64 n = 0;
    for (const Half& h : halves_) n += h.recenters;
    return n;
  }
  S& sink() noexcept { return sink_; }
  const S& sink() const noexcept { return sink_; }

 private:
  Half& half(u16 loc, Side s) noexcept { return halves_[2 * mine_.index(loc) + u32(s)]; }
  const Half& half(u16 loc, Side s) const noexcept { return halves_[2 * mine_.index(loc) + u32(s)]; }

  // Slot 0 has qty 0, so an absent order fails the share check.
  bool owns(u32 i, u16 loc, u32 n) const noexcept {
    const Order& o = orders_[i];
    return (o.loc == loc) & (n - 1u < o.qty);
  }

  // The usual case: a price in the window, and the highest reference of its queue. Every other case is a
  // tail call, so the hot path saves no registers.
  [[gnu::always_inline]] bool place(u32 i, u16 loc, u64 ref, Side s, u32 qty, u32 px) noexcept {
    Half& h = half(loc, s);
    const u32 key = Half::tick_key(s, px);
    if (!h.covers(key)) [[unlikely]] return place_slow(i, loc, ref, s, qty, px);
    Queue& q = h.queue(key);
    const u32 prev = q.tail;
    if (orders_[prev].ref > ref) [[unlikely]] return place_slow(i, loc, ref, s, qty, px);
    if (q.qty + qty < qty) [[unlikely]] return false;
    q.qty += qty;
    orders_[i] = {ref, qty, key, prev, 0, px, loc, s};
    u32* const before[]{&q.head, &orders_[prev].next};
    *before[prev != 0] = i;
    q.tail = i;
    h.use(key);
    u32* const slot = refs_.ring_slot(ref);
    if (*slot) [[unlikely]] return index_slow(i);
    *slot = i;
    sink_.on_delta({ref, px, 0, qty, loc, s});
    return true;
  }
  // Any price, and any position in the queue (SPEC §5.2).
  [[gnu::noinline]] bool place_slow(u32 i, u16 loc, u64 ref, Side s, u32 qty, u32 px) noexcept {
    const u32 key = Half::tick_key(s, px);
    Queue& q = half(loc, s).find_or_insert(s, px, key);
    if (q.qty + qty < qty) return false;
    q.qty += qty;
    u32 prev = q.tail;
    while (prev && orders_[prev].ref > ref) prev = orders_[prev].prev;
    const u32 next = prev ? orders_[prev].next : q.head;
    orders_[i] = {ref, qty, key, prev, next, px, loc, s};
    (prev ? orders_[prev].next : q.head) = i;
    (next ? orders_[next].prev : q.tail) = i;
    return index_slow(i);
  }
  [[gnu::noinline]] bool index_slow(u32 i) noexcept {
    const Order& o = orders_[i];
    if (!refs_.insert(o.ref, i, orders_.data())) return false;
    sink_.on_delta({o.ref, o.price, 0, o.qty, o.loc, o.side});
    return true;
  }

  // Takes o out of its queue. o is a copy, because its slot may already be free.
  // Picks addresses instead of branching (SPEC §7).
  [[gnu::always_inline]] void dequeue(Queue& q, const Order& o) noexcept {
    u32* const before[]{&q.head, &orders_[o.prev].next};
    u32* const after[]{&q.tail, &orders_[o.next].prev};
    *before[o.prev != 0] = o.next;
    *after[o.next != 0] = o.prev;
    q.qty -= o.qty;
  }
  [[gnu::always_inline]] void unlink_near(const Order& o, Half& h) noexcept {
    sink_.on_delta({o.ref, o.price, o.qty, 0, o.loc, o.side});
    dequeue(h.queue(o.lvl), o);
    h.drop_if((o.prev | o.next) == 0, o.lvl);
  }
  void unlink(const Order& o) noexcept {
    Half& h = half(o.loc, o.side);
    if (h.covers(o.lvl)) return unlink_near(o, h);
    sink_.on_delta({o.ref, o.price, o.qty, 0, o.loc, o.side});
    const u32 key = key_of(o.side, o.price);
    dequeue(h.far.at(key), o);
    if ((o.prev | o.next) == 0) h.far.erase(key);
  }
  [[gnu::noinline]] bool remove_slow(u32 i) noexcept {
    const Order o = orders_[i];
    orders_.free(i);
    unlink(o);
    return true;
  }
  [[gnu::noinline]] bool replace_far(u32 i, u64 new_ref, u32 qty, u32 px) noexcept {
    const Order o = orders_[i];
    unlink(o);
    return place(i, o.loc, new_ref, o.side, qty, px);
  }
  [[gnu::noinline, gnu::cold]] bool del_slow(u16 loc, u64 ref) noexcept {
    const u32 i = refs_.take_slow(ref, orders_.data());
    return owns(i, loc, 1) && remove_slow(i);
  }
  [[gnu::noinline, gnu::cold]] bool replace_slow(u16 loc, u64 old_ref, u64 new_ref, u32 qty, u32 px) noexcept {
    const u32 i = refs_.take_slow(old_ref, orders_.data());
    return owns(i, loc, 1) && qty != 0 && new_ref != old_ref && replace_far(i, new_ref, qty, px);
  }

  [[gnu::always_inline]] bool reduce(u16 loc, u64 ref, u32 n, auto&& before) noexcept {
    const u32 i = refs_.find(ref, orders_.data());
    if (!owns(i, loc, n)) [[unlikely]] return false;
    Order& o = orders_[i];
    before(o);
    if (n == o.qty) return del(loc, ref);
    sink_.on_delta({o.ref, o.price, o.qty, o.qty - n, o.loc, o.side});
    o.qty -= n;
    Half& h = half(loc, o.side);
    (h.covers(o.lvl) ? h.queue(o.lvl) : h.far.at(key_of(o.side, o.price))).qty -= n;
    return true;
  }

  Pool<Order, &Order::next> orders_;
  ShardRefIndex refs_;
  [[no_unique_address]] Locates mine_;
  u32 locates_;
  std::vector<Half> halves_;  // bid and ask of each locate
  [[no_unique_address]] S sink_;
};

}  // namespace collimate
