#pragma once
// v5: one router and W workers over P partitions. Each partition runs an unmodified v4 book
// on the symbols that hash to it (SPEC §5.6). Any free worker claims an idle partition that
// has chunks, preferring its home partitions for L2 affinity.
#if defined(__APPLE__)
#include <pthread.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <deque>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "collimate/fast_book.hpp"
#include "collimate/lookahead.hpp"
#include "collimate/types.hpp"
#include "collimate/wire.hpp"

namespace collimate {

// macOS has no pinning. This asks for the performance cores (SPEC §3).
inline void ask_for_fast_core() noexcept {
#if defined(__APPLE__)
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

inline void spin_pause() noexcept {
#if defined(__aarch64__)
  asm volatile("yield" ::: "memory");
#elif defined(__x86_64__)
  asm volatile("pause" ::: "memory");
#endif
}

// Fixed, and blind to which symbols are busy.
constexpr u32 shard_of(u16 locate, u32 shards) noexcept { return u32(u16(locate * 0x9E37u)) * shards >> 16; }

// Caps for one of P partitions: its share of the day plus headroom for uneven symbols.
constexpr Caps shard_caps(const Caps& day, u32 shards) noexcept {
  const u64 mult = shards <= 8 ? 3 : shards <= 24 ? 15 : 24;
  const u64 div = shards <= 8 ? 2 : 8;
  auto share = [&](u32 n) { return u32(std::min<u64>(n, std::max<u64>(4096, u64(n) * mult / (div * shards)))); };
  return {share(day.orders), share(day.levels), day.locates, day.levels_per_side};
}

// Default partition count for W workers: 2x workers so fast cores claim extra partitions
// while keeping home affinity and bounded ring memory.
constexpr u32 default_partitions(u32 workers) noexcept {
  return workers <= 1 ? 1u : std::min(64u, workers * 2u);
}

// Per-partition PriceLadder proxy: allocates Inner ladders only for locates assigned to this
// partition, keeping all partitions' ladders together at 1x locate memory instead of P*x.
template <class Inner>
class PartitionLadder {
 public:
  struct Scope {
    std::vector<Inner>* pool;
    u32 part, parts;
    u16 next = 0;
    Scope(std::vector<Inner>& storage, u32 p, u32 n) noexcept : pool(&storage), part(p), parts(n) { current() = this; }
    ~Scope() { current() = nullptr; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    static Scope*& current() noexcept {
      static thread_local Scope* s = nullptr;
      return s;
    }
  };

  void reserve(u32 levels_per_side) {
    Scope* sc = Scope::current();
    if (!sc) out_of_capacity("ladder scope");
    const u16 loc = sc->next++;
    if (shard_of(loc, sc->parts) == sc->part) {
      ptr_ = &sc->pool->emplace_back();
      ptr_->reserve(levels_per_side);
    }
  }
  template <class Make>
  u32 find_or_create(Side s, u32 px, Make&& make) noexcept {
    return ptr_->find_or_create(s, px, std::forward<Make>(make));
  }
  void erase(Side s, u32 px) noexcept { ptr_->erase(s, px); }
  u32 find(Side s, u32 px) const noexcept { return ptr_ ? ptr_->find(s, px) : 0; }
  u32 best(Side s) const noexcept { return ptr_ ? ptr_->best(s) : 0; }
  template <class F>
  void for_each(Side s, F&& f) const {
    if (ptr_) ptr_->for_each(s, std::forward<F>(f));
  }
  bool audit(Side s) const noexcept { return ptr_ ? ptr_->audit(s) : true; }
  void clear() noexcept {
    if (ptr_) ptr_->clear();
  }
  u64 recenters() const noexcept requires requires(const Inner& x) { x.recenters(); } {
    return ptr_ ? ptr_->recenters() : 0;
  }

 private:
  Inner* ptr_ = nullptr;
};

// Owns contiguous per-partition Inner ladder storage for PartitionLadder<Inner>.
// Must outlive the Sharded instance that references it.
template <class Inner>
class LadderPool {
 public:
  LadderPool(u32 locates, u32 parts) : pools_(parts) {
    std::vector<u32> counts(parts);
    for (u32 loc = 0; loc < locates; ++loc) ++counts[shard_of(u16(loc), parts)];
    for (u32 p = 0; p < parts; ++p) pools_[p].reserve(counts[p]);
  }
  LadderPool(const LadderPool&) = delete;
  LadderPool& operator=(const LadderPool&) = delete;
  typename PartitionLadder<Inner>::Scope scope(u32 p) noexcept { return {pools_[p], p, u32(pools_.size())}; }

 private:
  std::vector<std::vector<Inner>> pools_;
};

template <Sink S = NullSink, u32 W = 1024>
using ShardedV3Book = FastBook<RingRefIndex, PartitionLadder<DenseLadder<W>>, S>;

struct NoObserver {
  void on_message(const auto&) noexcept {}
};

template <class Book, class Observer = NoObserver>
class Sharded {
 public:
  static constexpr u32 kMaxShards = 16;
  static constexpr u32 kMaxPartitions = 64;

  // make() (or make(u32 partition)) returns one empty book. The threads live as long as this object.
  Sharded(u32 workers, u32 partitions, auto&& make) : workers_(workers), part_of_(65536) {
    if (workers == 0 || workers > kMaxShards || partitions == 0 || partitions > kMaxPartitions)
      out_of_capacity("shard");
    for (u32 raw = 0; raw < part_of_.size(); ++raw) {
      const auto bytes = std::bit_cast<std::array<std::byte, 2>>(u16(raw));
      part_of_[raw] = u8(shard_of(wire::detail::load_be<u16>(bytes.data()), partitions));
    }
    for (u32 p = 0; p < partitions; ++p) {
      if constexpr (std::invocable<decltype(make), u32>) shards_.emplace_back(make(p));
      else shards_.emplace_back(make());
    }
    for (u32 w = 0; w < workers; ++w) threads_.emplace_back([this, w] { work(w); });
  }
  Sharded(u32 shards, auto&& make) : Sharded(shards, shards, std::forward<decltype(make)>(make)) {}
  ~Sharded() {
    quit_ = true;
    wake();
    for (std::thread& t : threads_) t.join();
  }
  Sharded(const Sharded&) = delete;
  Sharded& operator=(const Sharded&) = delete;

  // Applies whole frames to the books, which keep their state between runs. Returns the
  // frame count once every worker finishes, or nullopt if a frame is malformed or a book
  // rejects an update. After a failure, call clear() before the next run. v4 on the same bytes names the frame.
  std::optional<u64> run(wire::Bytes bytes) noexcept {
    stop_ = false;
    running_ = workers_;
    parts_left_.store(size(), std::memory_order_relaxed);
    avail_mask_.store(0, std::memory_order_relaxed);
    for (Shard& s : shards_) {
      s.head = s.tail = 0;
      s.active.store(0, std::memory_order_relaxed);
      s.frames = 0;
    }
    wake();
    if (!route(bytes)) stop_.store(true, std::memory_order_release);
    while (running_.load(std::memory_order_acquire) != 0) std::this_thread::yield();
    if (stop_.load(std::memory_order_acquire)) return std::nullopt;
    u64 frames = 0;
    for (const Shard& s : shards_) frames += s.frames;
    return frames;
  }

  // Between runs.
  u32 size() const noexcept { return u32(shards_.size()); }
  u32 workers() const noexcept { return workers_; }
  Book& book(u32 s) noexcept { return shards_[s].book; }
  Observer& observer(u32 s) noexcept { return shards_[s].observer; }
  u64 frames(u32 s) const noexcept { return shards_[s].frames; }  // in the latest run
  void clear() noexcept {
    for (Shard& s : shards_) {
      s.book.clear();
      s.book.sink() = {};
    }
  }

 private:
  static constexpr std::size_t kCopy = 64;  // the router copies this much for any frame
  static constexpr std::size_t kChunk = 64 * 1024;
  static constexpr u64 kChunks = 64;

  // Data comes first so that the router's copies start aligned.
  // One producer (router), one consumer at a time (current owner). An empty chunk ends the partition.
  struct alignas(128) Chunk {
    std::array<std::byte, kChunk> data;
    std::size_t size;
  };
  struct Shard {
    explicit Shard(Book b) : book(std::move(b)) {}
    std::vector<Chunk> chunks{kChunks};
    alignas(128) std::atomic<u64> head = 0;
    alignas(128) std::atomic<u64> tail = 0;
    alignas(128) std::atomic<u8> active = 0;  // 0 = idle & empty, 1 = in avail_mask_ or owned by a worker
    alignas(128) Book book;
    [[no_unique_address]] Observer observer;
    u64 frames = 0;
  };

  void wake() noexcept {
    generation_.fetch_add(1, std::memory_order_release);
    generation_.notify_all();
  }
  bool wait(auto&& ready) const noexcept {
    for (u32 spins = 0; !ready(); ++spins) {
      if (stop_.load(std::memory_order_relaxed)) return false;
      if (spins > 10'000) std::this_thread::yield();  // more threads than cores
    }
    return true;
  }

  // Dekker-paired with worker release: publishes partition s into avail_mask_ iff it was idle.
  void publish_ready(u32 s) noexcept {
    if (shards_[s].active.load(std::memory_order_seq_cst) == 0) {
      if (shards_[s].active.exchange(1, std::memory_order_acq_rel) == 0) {
        avail_mask_.fetch_or(u64{1} << s, std::memory_order_release);
      }
    }
  }

  // Checks only what routing needs: a whole frame that has a locate and fits the copy.
  // The worker's scan checks the rest, so every frame gets every check once.
  bool route(wire::Bytes bytes) noexcept {
    struct Cursor {
      std::byte* to;
      std::byte* last;  // a frame may start here or before
      Chunk* chunk;
      u64 tail;
    };
    std::array<Cursor, kMaxPartitions> open;
    auto start = [&](u32 p) {
      Cursor& c = open[p];
      c.chunk = &shards_[p].chunks[c.tail % kChunks];
      c.to = c.chunk->data.data();
      c.last = c.to + kChunk - kCopy;
    };
    auto publish = [&](u32 p) {
      Cursor& c = open[p];
      c.chunk->size = std::size_t(c.to - c.chunk->data.data());
      shards_[p].tail.store(++c.tail, std::memory_order_seq_cst);
      publish_ready(p);
    };
    auto next_chunk = [&](u32 p) {
      publish(p);
      const Shard& sh = shards_[p];
      if (!wait([&] { return open[p].tail - sh.head.load(std::memory_order_acquire) < kChunks; })) return false;
      start(p);
      return true;
    };
    for (u32 p = 0; p < size(); ++p) {
      open[p].tail = 0;
      start(p);
    }
    // kRoom: the input has kCopy readable bytes at this frame, so the copy can have a fixed size.
    auto frame = [&]<bool kRoom>(const std::byte* at, std::size_t left) -> std::size_t {
      const std::size_t size = 2u + std::to_integer<std::size_t>(at[1]);
      if ((at[0] != std::byte{0}) | (size < 5) | (size > (kRoom ? kCopy : std::min(kCopy, left)))) [[unlikely]] return 0;
      u16 raw;
      std::memcpy(&raw, at + 3, sizeof raw);
      const u32 p = part_of_[raw];
      if (open[p].to > open[p].last && !next_chunk(p)) [[unlikely]] return 0;
      std::byte* const to = open[p].to;
      if constexpr (kRoom) {
        std::memcpy(to, at, 40);  // 95% of frames end here
        if (size > 40) [[unlikely]] std::memcpy(to + 40, at + 40, kCopy - 40);
      } else {
        std::memcpy(to, at, size);
      }
      open[p].to = to + size;
      return size;
    };
    const std::byte* at = bytes.data();
    std::size_t left = bytes.size();
    while (left != 0) {
      if (left < 5) [[unlikely]] return false;
      const std::size_t size = left >= kCopy ? frame.template operator()<true>(at, left) : frame.template operator()<false>(at, left);
      if (size == 0) [[unlikely]] return false;
      at += size;
      left -= size;
    }
    for (u32 p = 0; p < size(); ++p) {
      if (open[p].to != open[p].chunk->data.data() && !next_chunk(p)) return false;
      publish(p);  // the empty chunk
    }
    return true;
  }

  void work(u32 wid) noexcept {
    ask_for_fast_core();
    for (u64 seen = 0;; ++seen) {
      generation_.wait(seen, std::memory_order_acquire);
      if (quit_) return;
      if (!run_worker(wid)) stop_.store(true, std::memory_order_release);
      running_.fetch_sub(1, std::memory_order_release);
    }
  }

  bool run_worker(u32 wid) noexcept {
    const u32 parts = size();
    u64 home_mask = 0;
    for (u32 p = wid; p < parts; p += workers_) home_mask |= u64{1} << p;
    u32 rot = wid % parts;
    u32 idle = 0;

    while (parts_left_.load(std::memory_order_acquire) != 0 && !stop_.load(std::memory_order_acquire)) {
      const u64 m = avail_mask_.load(std::memory_order_acquire);
      if (!m) {
        if (++idle > 1000) std::this_thread::yield();
        else spin_pause();
        continue;
      }
      const u64 cand = (m & home_mask) ? (m & home_mask) : m;
      const u64 r = std::rotr(cand, int(rot & 63));
      const u32 p = (u32(std::countr_zero(r)) + rot) & 63;
      const u64 bit = u64{1} << p;
      if ((avail_mask_.fetch_and(~bit, std::memory_order_acquire) & bit) == 0) {
        rot = (p + 1) % parts;
        continue;
      }
      idle = 0;
      rot = (p + 1) % parts;
      if (!drain(shards_[p])) return false;
    }
    return true;
  }

  // Runs with exclusive ownership of s until no queued chunks remain (or EOF chunk seen).
  bool drain(Shard& s) noexcept {
    auto rest = [](const auto&) { return true; };
    auto consume = wire::book_consumer(s.book, rest);
    auto step = [&](const auto& m) { return s.observer.on_message(m), consume(m); };
    u64 at = s.head.load(std::memory_order_relaxed);
    for (;;) {
      const u64 avail = s.tail.load(std::memory_order_acquire);
      while (at < avail) {
        const Chunk& c = s.chunks[at % kChunks];
        if (c.size == 0) {
          s.head.store(at + 1, std::memory_order_release);
          parts_left_.fetch_sub(1, std::memory_order_acq_rel);
          return true;
        }
        const wire::Bytes bytes{c.data.data(), c.size};
        const wire::Result r = scan_ahead(bytes, s.book, step);
        if (!r) return false;
        s.frames += *r;
        ++at;
        s.head.store(at, std::memory_order_release);
      }
      if (s.tail.load(std::memory_order_acquire) != at) continue;
      // Dekker release: pairs with router's tail.store(seq_cst) + active.load(seq_cst).
      s.active.store(0, std::memory_order_seq_cst);
      if (s.tail.load(std::memory_order_seq_cst) != at) {
        if (s.active.exchange(1, std::memory_order_acq_rel) == 0) continue;
      }
      return true;
    }
  }

  u32 workers_;
  std::vector<u8> part_of_;  // partition by the two locate bytes as loaded
  std::deque<Shard> shards_;
  std::vector<std::thread> threads_;
  alignas(128) std::atomic<u64> avail_mask_ = 0;
  alignas(128) std::atomic<u32> parts_left_ = 0;
  alignas(128) std::atomic<bool> stop_ = false;
  alignas(128) std::atomic<u32> running_ = 0;
  std::atomic<u64> generation_ = 0;
  bool quit_ = false;
};

}  // namespace collimate
