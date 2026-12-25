#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "collimate/book.hpp"
#include "collimate/sinks.hpp"
#include "collimate/types.hpp"

namespace collimate {

// Capacity exhaustion aborts in every build (SPEC §5.3).
[[noreturn, gnu::cold, gnu::noinline]] inline void out_of_capacity(const char* what) noexcept {
  std::fprintf(stderr, "collimate: %s capacity exhausted\n", what);
  std::abort();
}

// Smaller key = better price on both sides. Its own inverse.
constexpr u32 key_of(Side s, u32 x) noexcept { return x ^ (u32(s) - 1u); }

struct alignas(32) Order {
  u64 ref;
  u32 qty;
  u32 lvl;
  u32 prev, next;  // queue neighbours, 0 = none; next is also the free-list link
  u32 price;       // resting level price (fits in tail padding)
  u16 loc;
  Side side;
};
static_assert(sizeof(Order) == 32 && std::is_trivially_copyable_v<Order>);

struct Level {
  u32 head, tail;  // head is also the free-list link
  u32 price;
  u32 qty;
};
static_assert(sizeof(Level) == 16 && std::is_trivially_copyable_v<Level>);

// Fixed-capacity pool. Slot 0 stays zeroed, so index 0 reads as "none". The
// free list is LIFO, so an alloc reuses the most recently freed line.
template <class T, u32 T::*Link>
class Pool {
 public:
  explicit Pool(u32 cap) : v_(std::size_t(cap) + 1) {}
  T& operator[](u32 i) noexcept { return v_[i]; }
  const T& operator[](u32 i) const noexcept { return v_[i]; }
  const T* data() const noexcept { return v_.data(); }

  // The slot that the next alloc returns. At full capacity it is out of range, and alloc aborts.
  u32 peek() const noexcept { return free_ ? free_ : bump_; }
  u32 free_head() const noexcept { return free_; }
  [[gnu::always_inline]] u32 pop_free() noexcept {
    const u32 i = free_;
    free_ = v_[i].*Link;
    return i;
  }
  [[gnu::always_inline]] void pop_free_if(u32 head, bool used) noexcept {
    const u32 next = v_[head].*Link;
    free_ = used ? next : head;
  }
  // Takes the peeked slot if used. Does not branch on used.
  void alloc_if(bool used, const char* what) noexcept {
    if (free_) [[likely]] {
      pop_free_if(free_, used);
    } else {
      if (used && bump_ == v_.size()) [[unlikely]] out_of_capacity(what);
      bump_ += used;
    }
  }
  u32 alloc(const char* what) noexcept {
    const u32 i = peek();
    alloc_if(true, what);
    return i;
  }
  void free(u32 i) noexcept { v_[i].*Link = std::exchange(free_, i); }
  std::size_t size() const noexcept { return v_.size(); }
  // Back to a new pool. The memory stays resident.
  void clear() noexcept {
    std::ranges::fill(v_, T{});
    free_ = 0;
    bump_ = 1;
  }
  // Audit only. True if every slot handed out so far is either flagged in live
  // or on the free list, and none is both.
  bool partitioned(std::vector<bool> live) const {
    for (u32 i = free_; i; i = v_[i].*Link) {
      if (i >= bump_ || live[i]) return false;
      live[i] = true;
    }
    return std::all_of(live.begin() + 1, live.begin() + bump_, [](bool b) { return b; });
  }

 private:
  std::vector<T> v_;
  u32 free_ = 0, bump_ = 1;
};

// Order reference -> pool index, 0 = absent. The full reference is checked in
// the pool, on the line the handler needs next.
template <class R>
concept RefIndex = requires(R& r, const R& cr, u64 ref, u32 i, const Order* pool) {
  { cr.find(ref, pool) } -> std::same_as<u32>;
  { r.insert(ref, i, pool) } -> std::same_as<bool>;  // false = duplicate seen on the way
  { r.take(ref, pool) } -> std::same_as<u32>;        // find and erase
  { cr.count() } -> std::same_as<std::size_t>;       // audit only
};

// v1. Allocates one node per insert.
class StdRefIndex {
 public:
  explicit StdRefIndex(u32 max_live) { m_.reserve(max_live); }
  u32 find(u64 ref, const Order*) const {
    const auto it = m_.find(ref);
    return it == m_.end() ? 0 : it->second;
  }
  bool insert(u64 ref, u32 i, const Order*) { return m_.emplace(ref, i).second; }
  u32 take(u64 ref, const Order*) {
    const auto it = m_.find(ref);
    if (it == m_.end()) return 0;
    const u32 i = it->second;
    m_.erase(it);
    return i;
  }
  std::size_t count() const noexcept { return m_.size(); }
  void clear() noexcept { m_.clear(); }

 private:
  std::unordered_map<u64, u32> m_;
};

// v2. Linear probing at load <= 0.5. Deletion shifts later entries back
// (Knuth 6.4 Algorithm R), so there are no tombstones and probe lengths depend
// only on the live orders.
class FlatRefIndex {
 public:
  explicit FlatRefIndex(u32 max_live, bool compact = false)
      : t_(std::bit_ceil(std::max<std::size_t>(
            compact ? std::size_t(max_live) + max_live / 4 + 1 : 2 * std::size_t(max_live), 2))),
        mask_(t_.size() - 1),
        shift_(64 - std::countr_zero(t_.size())),
        cap_(compact ? max_live : (mask_ >> 1) + 1) {}

  u32 find(u64 ref, const Order* pool) const noexcept { return t_[probe(ref, pool)].idx; }

  bool insert(u64 ref, u32 idx, const Order* pool) noexcept {
    const std::size_t i = probe(ref, pool);
    if (t_[i].idx) [[unlikely]] return false;
    if (++live_ > cap_) [[unlikely]] out_of_capacity("ref index");
    t_[i] = {u32(ref), idx};
    return true;
  }

  u32 take(u64 ref, const Order* pool) noexcept {
    std::size_t hole = probe(ref, pool);
    const u32 idx = t_[hole].idx;
    if (!idx) [[unlikely]] return 0;
    --live_;
    for (std::size_t j = (hole + 1) & mask_; t_[j].idx; j = (j + 1) & mask_) {
      // An entry may fill the hole only if its home slot is not after the hole.
      if (((j - home(t_[j].tag)) & mask_) < ((j - hole) & mask_)) continue;
      t_[hole] = t_[j];
      hole = j;
    }
    t_[hole] = {};
    return idx;
  }

  std::size_t count() const noexcept {
    return std::size_t(std::ranges::count_if(t_, [](Slot s) { return s.idx != 0; }));
  }
  void clear() noexcept {
    std::ranges::fill(t_, Slot{});
    live_ = 0;
  }

 private:
  struct Slot {
    u32 tag, idx;  // idx 0 = empty
  };
  std::size_t home(u32 tag) const noexcept { return std::size_t((u64(tag) * 0x9E3779B97F4A7C15ull) >> shift_); }
  // The slot that holds ref, or the empty slot where it belongs.
  std::size_t probe(u64 ref, const Order* pool) const noexcept {
    std::size_t i = home(u32(ref));
    while (t_[i].idx && !(t_[i].tag == u32(ref) && pool[t_[i].idx].ref == ref)) i = (i + 1) & mask_;
    return i;
  }

  std::vector<Slot> t_;
  std::size_t mask_;
  int shift_;
  std::size_t cap_;
  std::size_t live_ = 0;
};

// v2b. Direct-mapped by the low bits of the reference. An insert into an occupied slot moves
// the older live order to an empty slot in the same 8-slot XOR group (one cache line), or to
// the spill table if the group is full.
// The day's references come from several streams that each count up by 4, so neighbours of
// one symbol are at least 4 apart. kShift = 2 packs them into fewer cache lines, which pays
// in a shard, where most slots stay empty.
template <int kShift, int kBits>
class BasicRingRefIndex {
 public:
  explicit BasicRingRefIndex(u32 max_live, int bits = kBits)
      : ring_(std::size_t(1) << bits), mask_(ring_.size() - 1), spill_(max_live, true) {}

  // The _slow half of each operation is for an order that is not in its home slot.
  [[gnu::always_inline]] u32 find(u64 ref, const Order* pool) const noexcept {
    const u32 i = *ring_slot(ref);
    return i && pool[i].ref == ref ? i : find_slow(ref, pool);
  }
  // Misses a duplicate that sits outside its home slot; v0 catches it (SPEC §5.3).
  [[gnu::always_inline]] bool insert(u64 ref, u32 idx, const Order* pool) noexcept {
    u32& slot = *ring_slot(ref);
    if (slot) [[unlikely]] return insert_slow(ref, idx, pool);
    slot = idx;
    return true;
  }
  [[gnu::always_inline]] u32 take(u64 ref, const Order* pool) noexcept {
    const u32 i = take_home(ref, pool);
    return i ? i : take_slow(ref, pool);
  }
  // 0 if ref is not in its home slot.
  [[gnu::always_inline]] u32 take_home(u64 ref, const Order* pool) noexcept {
    u32& slot = *ring_slot(ref);
    return slot && pool[slot].ref == ref ? std::exchange(slot, 0u) : 0;
  }
  [[gnu::noinline, gnu::cold]] u32 find_slow(u64 ref, const Order* pool) const noexcept {
    const u64 h = home(ref);
    for (u64 k = 1; k < group_; ++k)
      if (const u32 i = ring_[h ^ k]; i && pool[i].ref == ref) return i;
    return spill_.find(ref, pool);
  }
  [[gnu::noinline, gnu::cold]] bool insert_slow(u64 ref, u32 idx, const Order* pool) noexcept {
    const u64 h = home(ref);
    const u32 old = ring_[h];
    if (pool[old].ref == ref) return false;
    u64 k = 1;
    while (k < group_ && ring_[h ^ k]) ++k;
    if (k < group_) ring_[h ^ k] = old;
    else if (!spill_.insert(pool[old].ref, old, pool)) return false;
    ring_[h] = idx;
    return true;
  }
  [[gnu::noinline, gnu::cold]] u32 take_slow(u64 ref, const Order* pool) noexcept {
    const u64 h = home(ref);
    for (u64 k = 1; k < group_; ++k)
      if (u32& slot = ring_[h ^ k]; slot && pool[slot].ref == ref) return std::exchange(slot, 0u);
    return spill_.take(ref, pool);
  }
  std::size_t count() const noexcept {
    return ring_.size() - std::size_t(std::ranges::count(ring_, 0u)) + spill_.count();
  }
  void clear() noexcept {
    std::ranges::fill(ring_, 0u);
    spill_.clear();
  }
  // The home slot of ref, which may hold another order.
  const u32* ring_slot(u64 ref) const noexcept { return &ring_[home(ref)]; }
  u32* ring_slot(u64 ref) noexcept { return &ring_[home(ref)]; }

 private:
  u64 home(u64 ref) const noexcept { return ref >> kShift & mask_; }

  std::vector<u32> ring_;
  u64 mask_;
  u64 group_ = std::min(u64{8}, u64(ring_.size()));  // slots of one 32-byte block
  FlatRefIndex spill_;
};
using RingRefIndex = BasicRingRefIndex<0, 24>;
using ShardRefIndex = BasicRingRefIndex<2, 22>;  // one per partition, so 4 times smaller

// Price -> level index for both sides of one symbol, 0 = absent.
template <class L>
concept PriceLadder = requires(L& l, const L& cl, Side s, u32 px, u32 n) {
  l.reserve(n);
  { l.find_or_insert(s, px, n) } -> std::same_as<u32>;  // n = the level to insert if there is none
  l.erase(s, px);
  { cl.find(s, px) } -> std::same_as<u32>;
  { cl.best(s) } -> std::same_as<u32>;
  cl.for_each(s, [](u32) {});  // best to worst
  { cl.audit(s) } -> std::same_as<bool>;
};

// One side, sorted worst to best, so scans start at the busy end.
class SortedSide {
 public:
  struct Entry {
    u32 key, lvl;
  };
  void reserve(u32 levels) { v_.reserve(levels); }
  void clear() noexcept { v_.clear(); }
  u32 find_or_insert(u32 key, u32 fresh) noexcept {
    const auto i = scan(key);
    if (i != v_.begin() && i[-1].key == key) [[likely]] return i[-1].lvl;
    return insert_at(i, key, fresh);
  }
  void erase(u32 key) noexcept { v_.erase(scan(key) - 1); }
  u32 find(u32 key) const noexcept {
    const auto i = scan(key);
    return i != v_.begin() && i[-1].key == key ? i[-1].lvl : 0;
  }
  const std::vector<Entry>& entries() const noexcept { return v_; }
  bool audit() const noexcept {
    return std::ranges::adjacent_find(v_, std::ranges::less_equal{}, &Entry::key) == v_.end();
  }

  // Merges in n entries that next() yields best to worst. Works in place from the best end.
  template <class Next>
  void merge(std::size_t n, Next&& next) noexcept {
    std::size_t from = v_.size(), to = from + n;
    if (to > v_.capacity()) [[unlikely]] out_of_capacity("price ladder");
    v_.resize(to);
    while (n--) {
      const Entry e = next();
      while (from && v_[from - 1].key < e.key) v_[--to] = v_[--from];
      v_[--to] = e;
    }
  }
  template <class Take>
  void extract(Take&& take) noexcept { std::erase_if(v_, take); }

 private:
  using Iter = std::vector<Entry>::const_iterator;
  [[gnu::noinline]] u32 insert_at(Iter i, u32 key, u32 lvl) noexcept {
    if (v_.size() == v_.capacity()) [[unlikely]] out_of_capacity("price ladder");
    v_.insert(i, {key, lvl});
    return lvl;
  }
  // One past the last entry whose key is >= key (keys are strictly descending).
  Iter scan(u32 key) const noexcept {
    const Entry* const base = v_.data();
    std::size_t n = v_.size();
    for (int k = 0; k < 4; ++k) {
      if (n == 0 || base[n - 1].key >= key) return v_.begin() + std::ptrdiff_t(n);
      --n;
    }
    std::size_t lo = 0, len = n;
    while (len > 1) {
      const std::size_t half = len >> 1;
      lo += base[lo + half - 1].key >= key ? half : 0;
      len -= half;
    }
    if (len && base[lo].key >= key) ++lo;
    return v_.begin() + std::ptrdiff_t(lo);
  }
  std::vector<Entry> v_;
};

// v1, v2, v2b.
class SortedLadder {
 public:
  void reserve(u32 levels_per_side) {
    for (SortedSide& x : sides_) x.reserve(levels_per_side);
  }
  void clear() noexcept {
    for (SortedSide& x : sides_) x.clear();
  }
  u32 find_or_insert(Side s, u32 px, u32 fresh) noexcept { return sides_[u8(s)].find_or_insert(key_of(s, px), fresh); }
  void erase(Side s, u32 px) noexcept { sides_[u8(s)].erase(key_of(s, px)); }
  u32 find(Side s, u32 px) const noexcept { return sides_[u8(s)].find(key_of(s, px)); }
  u32 best(Side s) const noexcept {
    const auto& v = sides_[u8(s)].entries();
    return v.empty() ? 0 : v.back().lvl;
  }
  template <class F>
  void for_each(Side s, F&& f) const {
    const auto& v = sides_[u8(s)].entries();
    for (std::size_t i = v.size(); i--;) f(v[i].lvl);
  }
  bool audit(Side s) const noexcept { return sides_[u8(s)].audit(); }

 private:
  std::array<SortedSide, 2> sides_;
};

// v3. Each side has a window of W whole-cent ticks, indexed by price, and a
// sorted overflow for every other price. best() reads both, so where the window
// sits changes speed and never results (SPEC §5.4).
template <u32 W>
  requires(std::has_single_bit(W) && W >= 64 && W <= 4096)
class DenseLadder {
 public:
  void reserve(u32 levels_per_side) {
    for (Half& h : halves_) h.overflow.reserve(levels_per_side);
  }
  void clear() noexcept {
    for (Half& h : halves_) {
      h.overflow.clear();
      h.anchor = h.recenters = 0;
      h.summary = 0;
      h.bits = {};
      h.slot = {};
    }
  }
  // Does not branch on whether the level exists. Returns 0 if px is outside the window.
  [[gnu::always_inline]] u32 find_or_insert_window(Side s, u32 px, u32 fresh) noexcept {
    Half& h = halves_[u8(s)];
    const u32 r = h.slot_of(s, px);
    if (r >= W) [[unlikely]] return 0;
    const u32 old = h.slot[r], lvl = old ? old : fresh;
    h.set(r, lvl);
    return lvl;
  }
  // Does not branch on whether the level exists.
  [[gnu::always_inline]] u32 find_or_insert(Side s, u32 px, u32 fresh) noexcept {
    Half& h = halves_[u8(s)];
    const u32 r = h.slot_of(s, px);
    if (r >= W) [[unlikely]] return overflow_find_or_insert(h, s, px, fresh);
    const u32 old = h.slot[r], lvl = old ? old : fresh;
    h.set(r, lvl);
    return lvl;
  }
  [[gnu::always_inline]] bool erase_window(Side s, u32 px) noexcept {
    Half& h = halves_[u8(s)];
    const u32 r = h.slot_of(s, px);
    if (r >= W) [[unlikely]] return false;
    h.clear(r);
    return true;
  }
  [[gnu::always_inline]] bool erase(Side s, u32 px) noexcept {
    Half& h = halves_[u8(s)];
    const u32 r = h.slot_of(s, px);
    if (r < W) [[likely]] {
      h.clear(r);
      return true;
    }
    return overflow_erase(h, s, px);
  }
  u32 find(Side s, u32 px) const noexcept {
    const Half& h = halves_[u8(s)];
    const u32 r = h.slot_of(s, px);
    return r < W ? h.slot[r] : h.overflow.find(key_of(s, px));
  }
  u32 best(Side s) const noexcept {
    const Half& h = halves_[u8(s)];
    const u32 r = h.next(0);
    if (h.overflow_leads(s, r)) return h.overflow.entries().back().lvl;
    return r < W ? h.slot[r] : 0;
  }
  template <class F>
  void for_each(Side s, F&& f) const {
    const Half& h = halves_[u8(s)];
    const auto& v = h.overflow.entries();
    std::size_t i = v.size();
    for (u32 r = h.next(0);; r = h.next(r + 1)) {
      while (i && (r == W || v[i - 1].key < h.key_at(s, r))) f(v[--i].lvl);
      if (r == W) return;
      f(h.slot[r]);
    }
  }
  bool audit(Side s) const noexcept {
    const Half& h = halves_[u8(s)];
    bool ok = h.overflow.audit();
    for (u32 r = 0; r < W; ++r) ok &= (h.bits[r / 64] >> (r % 64) & 1) == (h.slot[r] != 0);
    for (u32 w = 0; w < 64; ++w) ok &= (h.summary >> w & 1) == (w < W / 64 && h.bits[w] != 0);
    for (const auto& e : h.overflow.entries()) ok &= h.slot_of(s, key_of(s, e.key)) >= W;
    return ok;
  }
  // The start of each side: the anchor, the summary and the first words.
  void prefetch() const noexcept {
    for (const Half& h : halves_) __builtin_prefetch(&h, 1);
  }
  u64 recenters() const noexcept { return u64(halves_[0].recenters) + halves_[1].recenters; }

 private:
  static constexpr u32 kTick = 100;                // one cent in Price(4)
  static constexpr u32 kInv25 = 0xC28F5C29u;       // 25 * kInv25 == 1 (mod 2^32)
  static constexpr u32 kMaxTick = ~u32{0} / kTick;

  struct Half {
    u32 anchor = 0;  // tick key of slot 0
    u32 recenters = 0;
    u64 summary = 0;  // bit w is set when bits[w] != 0
    std::array<u64, W / 64> bits{};
    std::array<u32, W> slot{};  // level index, 0 = empty
    SortedSide overflow;

    // Exact whole-cent tick via mod-2^32 inverse of 25; > kMaxTick means sub-penny.
    u32 slot_of(Side s, u32 px) const noexcept {
      const u32 tick = std::rotr(px, 2) * kInv25;
      return tick <= kMaxTick ? key_of(s, tick) - anchor : W;
    }
    u32 key_at(Side s, u32 r) const noexcept { return key_of(s, key_of(s, anchor + r) * kTick); }
    // The first occupied slot at or after r, or W.
    u32 next(u32 r) const noexcept {
      if (r == W) return W;
      u32 w = r / 64;
      u64 word = bits[w] & ~u64{0} << (r % 64);
      if (!word) {
        const u64 later = summary & ~u64{1} << w;
        if (!later) return W;
        w = u32(std::countr_zero(later));
        word = bits[w];
      }
      return w * 64 + u32(std::countr_zero(word));
    }
    void set(u32 r, u32 lvl) noexcept {
      slot[r] = lvl;
      bits[r / 64] |= u64{1} << (r % 64);
      summary |= u64{1} << (r / 64);
    }
    void clear(u32 r) noexcept {
      slot[r] = 0;
      const u64 w = bits[r / 64] &= ~(u64{1} << (r % 64));
      summary &= ~(u64{w == 0} << (r / 64));
    }
    // True if the best overflow price beats slot r, the window's best (W = empty window).
    bool overflow_leads(Side s, u32 r) const noexcept {
      const auto& v = overflow.entries();
      return !v.empty() && (r == W || v.back().key < key_at(s, r));
    }

    // Moves the window so that the overflow's best lands at slot W/8, leaving room
    // for the price to improve. Moves (key, level index) pairs in place; levels stay put.
    [[gnu::noinline]] void recenter(Side s) noexcept {
      ++recenters;
      const u32 best_px = key_of(s, overflow.entries().back().key);
      std::size_t n = 0;
      for (const u64 word : bits) n += std::size_t(std::popcount(word));
      overflow.merge(n, [&, r = next(0)] mutable {
        const SortedSide::Entry e{key_at(s, r), std::exchange(slot[r], 0u)};
        r = next(r + 1);
        return e;
      });
      bits = {};
      summary = 0;
      anchor = key_of(s, best_px / kTick) - W / 8;
      overflow.extract([&](const SortedSide::Entry& e) {
        const u32 r = slot_of(s, key_of(s, e.key));
        if (r < W) set(r, e.lvl);
        return r < W;
      });
    }
  };

  [[gnu::noinline, gnu::cold]] static bool overflow_erase(Half& h, Side s, u32 px) noexcept {
    h.overflow.erase(key_of(s, px));
    return true;
  }

  [[gnu::noinline]] static u32 overflow_find_or_insert(Half& h, Side s, u32 px, u32 fresh) noexcept {
    if (h.summary == 0 && h.overflow.entries().empty()) {
      const u32 tick = std::rotr(px, 2) * kInv25;
      if (tick <= kMaxTick) {
        ++h.recenters;
        h.anchor = key_of(s, tick) - W / 8;
        h.set(W / 8, fresh);
        return fresh;
      }
    }
    const u32 lvl = h.overflow.find_or_insert(key_of(s, px), fresh);
    // The side's best left the window. A sub-penny best cannot be a slot, so it stays.
    if (h.overflow_leads(s, h.next(0)) && key_of(s, h.overflow.entries().back().key) % kTick == 0) h.recenter(s);
    return lvl;
  }

  std::array<Half, 2> halves_;
};

struct Caps {
  u32 orders, levels, locates, levels_per_side;
};

// Peaks over both days (docs/stats, a7.*) are 1,924,078 orders, 784,060 levels,
// locate 8,906 and 4,227 levels on one side. Each capacity adds at least 10%.
inline constexpr Caps kDayCaps{2'400'000, 1'000'000, 10'000, 6'000};

// Which locates a book holds, and where their ladders are. A book must only be given or asked
// about its own locates: it does not check, and in v5 the router sends no others.
struct AllLocates {
  static constexpr u32 count(u32 locates) noexcept { return locates; }
  static constexpr u32 index(u16 locate) noexcept { return locate; }
  static constexpr u16 locate(u32 index) noexcept { return u16(index); }
};

// Pooled book shared by all rungs. A handler returns false on malformed input;
// the book is then poisoned (memory-safe, state unspecified) and the caller must stop (SPEC §5.3).
template <RefIndex Refs, PriceLadder Ladder, Sink S = NullSink, class Locates = AllLocates>
class FastBook {
 public:
  FastBook(const Caps& c, Refs refs, S sink = {}, Locates mine = {})
      : orders_(c.orders),
        levels_(c.levels),
        refs_(std::move(refs)),
        mine_(mine),
        ladders_(mine.count(c.locates)),
        ladders_size_(u32(ladders_.size())),
        sink_(std::move(sink)) {
    for (Ladder& l : ladders_) l.reserve(c.levels_per_side);
  }
  explicit FastBook(const Caps& c, S sink = {}) requires std::constructible_from<Refs, u32>
      : FastBook(c, Refs(c.orders), std::move(sink)) {}
  // Move only. A copied ladder would lose its reserved capacity.
  FastBook(FastBook&&) = default;

  [[nodiscard]] bool add(u16 loc, u64 ref, Side s, u32 qty, u32 px) noexcept {
    const u32 at = mine_.index(loc);
    if ((at >= ladders_size_) | (qty == 0)) [[unlikely]] return false;
    if constexpr (kFastRing && kFastLadder) {
      if (!orders_.free_head()) [[unlikely]] return add_slow(loc, ref, s, qty, px);
      const u32 i = orders_.pop_free();
      return place_fast(i, loc, ref, s, qty, px, ladders_[at]);
    } else {
      return place(orders_.alloc("order"), loc, ref, s, qty, px);
    }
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
    if constexpr (kFastRing && kFastLadder) {
      const u32 i = refs_.take_home(ref, orders_.data());
      if (!i) [[unlikely]] return del_slow(loc, ref);
      if (!owns(i, loc, 1)) [[unlikely]] return false;
      const Order o = orders_[i];
      orders_.free(i);
      return remove_order(o, loc);
    } else {
      const u32 i = refs_.take(ref, orders_.data());
      if (!owns(i, loc, 1)) [[unlikely]] return false;
      const Order o = orders_[i];
      orders_.free(i);
      return remove_order(o, loc);
    }
  }

  // Keeps the pool slot.
  [[nodiscard]] bool replace(u16 loc, u64 old_ref, u64 new_ref, u32 qty, u32 px) noexcept {
    if constexpr (kFastRing && kFastLadder) {
      const u32 i = refs_.take_home(old_ref, orders_.data());
      if (!i) [[unlikely]] return replace_slow(loc, old_ref, new_ref, qty, px);
      if (!owns(i, loc, 1) | (qty == 0) | (new_ref == old_ref)) [[unlikely]] return false;
      const Order o = orders_[i];
      Ladder& lad = ladder(loc);
      sink_.on_delta({o.ref, o.price, o.qty, 0, o.loc, o.side});
      unlink_order(o);
      if ((o.prev | o.next) == 0) {
        levels_.free(o.lvl);
        if (!lad.erase_window(o.side, o.price)) [[unlikely]]
          return replace_after_ov_erase(i, loc, new_ref, o.side, qty, px, o.price);
      }
      return place_fast(i, loc, new_ref, o.side, qty, px, lad);
    } else {
      const u32 i = refs_.take(old_ref, orders_.data());
      if (!owns(i, loc, 1) | (qty == 0) | (new_ref == old_ref)) [[unlikely]] return false;
      const Order o = orders_[i];
      remove_order(o);
      return place(i, loc, new_ref, o.side, qty, px);
    }
  }

  Top top(u16 loc, Side s) const noexcept {
    if (mine_.index(loc) >= ladders_size_) return {};
    const Level& L = levels_[ladder(loc).best(s)];
    return {L.price, L.qty};
  }
  LevelView level(u16 loc, Side s, u32 px) const noexcept {
    if (mine_.index(loc) >= ladders_size_) return {};
    const Level& L = levels_[ladder(loc).find(s, px)];
    return {L.qty, orders_[L.head].ref, orders_[L.tail].ref};
  }
  Links links(u64 ref) const noexcept {
    const u32 i = refs_.find(ref, orders_.data());
    if (!i) return {};
    const Order& o = orders_[i];
    return {orders_[o.prev].ref, orders_[o.next].ref, levels_[o.lvl].price, o.loc, o.side, true};
  }

  template <class F>
  void walk(F&& f) const {
    for (u32 at = 0; at < ladders_.size(); ++at)
      for (const Side s : {Side::Bid, Side::Ask})
        ladders_[at].for_each(s, [&](u32 lvl) {
          const Level& L = levels_[lvl];
          for (u32 i = L.head; i; i = orders_[i].next)
            f(OrderRow{mine_.locate(at), s, L.price, orders_[i].ref, orders_[i].qty});
        });
  }

  // Structural walk (SPEC §6.3).
  bool consistent() const {
    bool ok = true;
    std::size_t n_orders = 0;
    std::vector<bool> live_orders(orders_.size()), live_levels(levels_.size());
    for (u32 at = 0; at < ladders_.size(); ++at)
      for (const Side s : {Side::Bid, Side::Ask}) {
        if (!ladders_[at].audit(s)) return false;  // first, because for_each trusts the ladder
        u32 prev_lvl = 0;
        ladders_[at].for_each(s, [&](u32 lvl) {
          if (!(ok = ok && lvl && lvl < levels_.size())) return;
          const Level& L = levels_[lvl];
          ok = L.head && ladders_[at].find(s, L.price) == lvl &&
               (prev_lvl ? key_of(s, levels_[prev_lvl].price) < key_of(s, L.price) : ladders_[at].best(s) == lvl);
          prev_lvl = lvl;
          live_levels[lvl] = true;
          u64 qty = 0;
          u32 prev = 0;
          for (u32 i = L.head; ok && i; prev = i, i = orders_[i].next) {
            const Order& o = orders_[i];
            ok = o.prev == prev && o.lvl == lvl && o.loc == mine_.locate(at) && o.side == s && o.qty &&
                 (!prev || orders_[prev].ref < o.ref) && refs_.find(o.ref, orders_.data()) == i;
            qty += o.qty;
            live_orders[i] = true;
            ++n_orders;
          }
          ok = ok && L.tail == prev && L.qty == qty;
        });
        if (!prev_lvl) ok = ok && ladders_[at].best(s) == 0;
      }
    // place() relies on this.
    for (u32 lvl = 1; lvl < levels_.size(); ++lvl) ok = ok && (live_levels[lvl] || (levels_[lvl].tail | levels_[lvl].qty) == 0);
    return ok && refs_.count() == n_orders && orders_.partitioned(std::move(live_orders)) &&
           levels_.partitioned(std::move(live_levels));
  }

  // Back to a new book. The memory stays resident, and the sink is untouched.
  void clear() noexcept {
    orders_.clear();
    levels_.clear();
    refs_.clear();
    for (Ladder& l : ladders_) l.clear();
  }

  // Hints for v4, for any ref, live or not. The second reads what the first loaded.
  void prefetch_index(u64 ref) const noexcept requires requires(const Refs& r) { r.ring_slot(ref); } {
    __builtin_prefetch(refs_.ring_slot(ref), 1);
  }
  void prefetch_order(u64 ref) const noexcept requires requires(const Refs& r) { r.ring_slot(ref); } {
    __builtin_prefetch(&orders_[*refs_.ring_slot(ref)], 1);
  }

  // Any locate. One that is out of range gives no hint.
  void prefetch_ladder(u16 loc) const noexcept {
    if constexpr (requires(const Ladder& l) { l.prefetch(); }) {
      const u32 at = mine_.index(loc);
      if (at < ladders_size_) [[likely]] ladders_[at].prefetch();
    }
  }

  u64 recenters() const noexcept requires requires(const Ladder& l) { l.recenters(); } {
    u64 n = 0;
    for (const Ladder& l : ladders_) n += l.recenters();
    return n;
  }

  S& sink() noexcept { return sink_; }
  const S& sink() const noexcept { return sink_; }

 private:
  static constexpr bool kFastRing =
      requires(Refs& r, u64 ref, const Order* pool) { r.take_home(ref, pool); };
  static constexpr bool kFastLadder =
      requires(Ladder& l, Side s, u32 px, u32 fresh) { l.find_or_insert_window(s, px, fresh); l.erase_window(s, px); };

  Ladder& ladder(u16 loc) noexcept { return ladders_[mine_.index(loc)]; }
  const Ladder& ladder(u16 loc) const noexcept { return ladders_[mine_.index(loc)]; }

  // Slot 0 has qty 0, so an absent order fails the share check.
  bool owns(u32 i, u16 loc, u32 n) const noexcept {
    const Order& o = orders_[i];
    return (o.loc == loc) & (n - 1u < o.qty);
  }

  // Leaf fast path for add and replace: every cold path is a tail call, so the hot path spills no
  // callee-saved registers.
  [[gnu::always_inline]] bool place_fast(u32 i, u16 loc, u64 ref, Side s, u32 qty, u32 px, Ladder& lad) noexcept
      requires(kFastRing && kFastLadder) {
    const u32 fresh = levels_.free_head();
    if (!fresh) [[unlikely]] return place_slow(i, loc, ref, s, qty, px);
    const u32 lvl = lad.find_or_insert_window(s, px, fresh);
    if (!lvl) [[unlikely]] return place_slow(i, loc, ref, s, qty, px);
    levels_.pop_free_if(fresh, lvl == fresh);
    Level& L = levels_[lvl];
    if (L.qty + qty < qty) [[unlikely]] return false;
    L.price = px;
    L.qty += qty;
    const u32 prev = L.tail;
    if (orders_[prev].ref > ref) [[unlikely]] return place_non_tail(i, loc, ref, s, qty, px, lvl);
    orders_[i] = {ref, qty, lvl, prev, 0, px, loc, s};
    u32* const before[]{&L.head, &orders_[prev].next};
    *before[prev != 0] = i;
    L.tail = i;
    u32* const slot = refs_.ring_slot(ref);
    if (*slot) [[unlikely]] return finish_insert_slow(i, loc, ref, s, qty, px);
    *slot = i;
    sink_.on_delta({ref, px, 0, qty, loc, s});
    return true;
  }

  [[gnu::noinline, gnu::cold]] bool add_slow(u16 loc, u64 ref, Side s, u32 qty, u32 px) noexcept {
    return place(orders_.alloc("order"), loc, ref, s, qty, px);
  }
  [[gnu::noinline, gnu::cold]] bool place_slow(u32 i, u16 loc, u64 ref, Side s, u32 qty, u32 px) noexcept {
    return place(i, loc, ref, s, qty, px);
  }
  [[gnu::noinline, gnu::cold]] bool place_non_tail(u32 i, u16 loc, u64 ref, Side s, u32 qty, u32 px, u32 lvl) noexcept {
    Level& L = levels_[lvl];
    u32 prev = L.tail;
    while (prev && orders_[prev].ref > ref) prev = orders_[prev].prev;
    const u32 next = prev ? orders_[prev].next : L.head;
    orders_[i] = {ref, qty, lvl, prev, next, px, loc, s};
    (prev ? orders_[prev].next : L.head) = i;
    (next ? orders_[next].prev : L.tail) = i;
    if (!refs_.insert(ref, i, orders_.data())) return false;
    sink_.on_delta({ref, px, 0, qty, loc, s});
    return true;
  }
  [[gnu::noinline, gnu::cold]] bool finish_insert_slow(u32 i, u16 loc, u64 ref, Side s, u32 qty,
                                                        u32 px) noexcept requires(kFastRing) {
    if (!refs_.insert_slow(ref, i, orders_.data())) return false;
    sink_.on_delta({ref, px, 0, qty, loc, s});
    return true;
  }
  [[gnu::noinline, gnu::cold]] bool del_slow(u16 loc, u64 ref) noexcept requires(kFastRing) {
    const u32 i = refs_.take_slow(ref, orders_.data());
    if (!owns(i, loc, 1)) return false;
    const Order o = orders_[i];
    orders_.free(i);
    remove_order(o);
    return true;
  }
  [[gnu::noinline, gnu::cold]] bool replace_slow(u16 loc, u64 old_ref, u64 new_ref, u32 qty, u32 px) noexcept
      requires(kFastRing) {
    const u32 i = refs_.take_slow(old_ref, orders_.data());
    if (!owns(i, loc, 1) | (qty == 0) | (new_ref == old_ref)) return false;
    const Order o = orders_[i];
    remove_order(o);
    return place(i, loc, new_ref, o.side, qty, px);
  }
  [[gnu::noinline, gnu::cold]] bool replace_after_ov_erase(u32 i, u16 loc, u64 new_ref, Side s, u32 qty, u32 px,
                                                           u32 old_px) noexcept {
    ladder(loc).erase(s, old_px);
    return place(i, loc, new_ref, s, qty, px);
  }

  // Inserts slot i at its ascending-ref position (SPEC §5.2), usually the tail. A free level has no
  // tail and no quantity, so a new level takes the same path as an old one, without a branch.
  [[gnu::always_inline]] bool place(u32 i, u16 loc, u64 ref, Side s, u32 qty, u32 px) noexcept {
    const u32 fresh = levels_.peek();
    const u32 lvl = ladder(loc).find_or_insert(s, px, fresh);
    levels_.alloc_if(lvl == fresh, "level");
    Level& L = levels_[lvl];
    if (L.qty + qty < qty) [[unlikely]] return false;
    L.price = px;
    L.qty += qty;
    u32 prev = L.tail;
    if (orders_[prev].ref <= ref) [[likely]] {
      orders_[i] = {ref, qty, lvl, prev, 0, px, loc, s};
      u32* const before[]{&L.head, &orders_[prev].next};
      *before[prev != 0] = i;
      L.tail = i;
    } else {
      while (prev && orders_[prev].ref > ref) prev = orders_[prev].prev;
      const u32 next = prev ? orders_[prev].next : L.head;
      orders_[i] = {ref, qty, lvl, prev, next, px, loc, s};
      (prev ? orders_[prev].next : L.head) = i;
      (next ? orders_[next].prev : L.tail) = i;
    }
    if (!refs_.insert(ref, i, orders_.data())) [[unlikely]] return false;
    sink_.on_delta({ref, px, 0, qty, loc, s});
    return true;
  }

  [[gnu::always_inline]] void unlink_order(const Order& o) noexcept {
    // Picks an address instead of branching, which is 4% faster in v4 (SPEC §7).
    Level& L = levels_[o.lvl];
    u32* const before[]{&L.head, &orders_[o.prev].next};
    u32* const after[]{&L.tail, &orders_[o.next].prev};
    *before[o.prev != 0] = o.next;
    *after[o.next != 0] = o.prev;
    L.qty -= o.qty;
  }

  // o is a copy, because its slot may already be free.
  [[gnu::always_inline]] bool remove_order(const Order& o, u16 loc) noexcept {
    sink_.on_delta({o.ref, o.price, o.qty, 0, o.loc, o.side});
    unlink_order(o);
    if ((o.prev | o.next) == 0) {
      levels_.free(o.lvl);
      if constexpr (kFastLadder) return ladder(loc).erase(o.side, o.price);
      else ladder(loc).erase(o.side, o.price);
    }
    return true;
  }
  [[gnu::always_inline]] void remove_order(const Order& o) noexcept { (void)remove_order(o, o.loc); }

  [[gnu::always_inline]] bool reduce(u16 loc, u64 ref, u32 n, auto&& before) noexcept {
    u32* slot = nullptr;
    u32 i = 0;
    if constexpr (kFastRing) {
      slot = refs_.ring_slot(ref);
      const u32 cand = *slot;
      if (cand && orders_[cand].ref == ref) [[likely]] i = cand;
      else {
        slot = nullptr;
        i = refs_.find_slow(ref, orders_.data());
      }
    } else {
      i = refs_.find(ref, orders_.data());
    }
    if (!owns(i, loc, n)) [[unlikely]] return false;
    Order& o = orders_[i];
    before(o);
    if (n == o.qty) {
      const Order copy = o;
      if constexpr (kFastRing) {
        if (slot) [[likely]] *slot = 0;
        else (void)refs_.take_slow(ref, orders_.data());
      } else {
        (void)refs_.take(ref, orders_.data());
      }
      orders_.free(i);
      remove_order(copy);
      return true;
    }
    Level& L = levels_[o.lvl];
    sink_.on_delta({o.ref, o.price, o.qty, o.qty - n, o.loc, o.side});
    o.qty -= n;
    L.qty -= n;
    return true;
  }

  Pool<Order, &Order::next> orders_;
  Pool<Level, &Level::head> levels_;
  Refs refs_;
  [[no_unique_address]] Locates mine_;
  std::vector<Ladder> ladders_;
  u32 ladders_size_;
  [[no_unique_address]] S sink_;
};

template <Sink S = NullSink>
using V1Book = FastBook<StdRefIndex, SortedLadder, S>;
template <Sink S = NullSink>
using V2Book = FastBook<FlatRefIndex, SortedLadder, S>;
template <Sink S = NullSink>
using V2bBook = FastBook<RingRefIndex, SortedLadder, S>;
template <Sink S = NullSink, u32 W = 1024>
using V3Book = FastBook<RingRefIndex, DenseLadder<W>, S>;

}  // namespace collimate
