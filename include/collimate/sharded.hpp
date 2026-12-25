#pragma once
// v5: one router and W workers over P partitions. Each partition runs v4's loop on a book of its own
// with its share of the symbols (SPEC §5.6). Any free worker claims any partition that has chunks.
#if defined(__APPLE__)
#include <pthread.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <deque>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "collimate/fast_book.hpp"
#include "collimate/lookahead.hpp"
#include "collimate/tick_book.hpp"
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
constexpr u32 shard_of(u16 locate, u32 shards) noexcept { return locate % shards; }

// The locates of one partition, packed, so that the P books together have one ladder per locate.
class ShardLocates {
 public:
  constexpr ShardLocates(u32 part, u32 parts) noexcept : part_(part), parts_(parts), inverse_((u64{1} << 32) / parts + 1) {}
  constexpr u32 count(u32 locates) const noexcept { return (locates + parts_ - 1 - part_) / parts_; }
  constexpr u32 index(u16 locate) const noexcept { return u32(locate * inverse_ >> 32); }  // locate / parts_
  constexpr u16 locate(u32 index) const noexcept { return u16(index * parts_ + part_); }

 private:
  u32 part_, parts_;
  u64 inverse_;
};

// Caps for one of P partitions: its share of the day plus headroom for uneven symbols.
constexpr Caps shard_caps(const Caps& day, u32 shards) noexcept {
  const u64 mult = shards <= 12 ? 3 : shards <= 24 ? 15 : 24;
  const u64 div = shards <= 12 ? 2 : 8;
  auto share = [&](u32 n) { return u32(std::min<u64>(n, std::max<u64>(4096, u64(n) * mult / (div * shards)))); };
  return {share(day.orders), share(day.levels), day.locates, day.levels_per_side};
}

// More partitions than workers, so that fast cores take more of them and the router finds one to
// help with. Each one adds a reference ring.
constexpr u32 default_partitions(u32 workers) noexcept {
  return workers <= 1 ? 1u : std::min(64u, workers * (workers <= 4 ? 3u : 2u));
}

template <Sink S = NullSink, u32 W = 1024>
using ShardBook = TickBook<S, W, ShardLocates>;

// The empty book of partition p.
template <Sink S = NullSink>
ShardBook<S> shard_book(const Caps& day, u32 p, u32 parts) {
  const Caps caps = shard_caps(day, parts);
  return {caps, ShardRefIndex(caps.orders, parts <= 9 ? 23 : 22), {}, {p, parts}};
}

struct NoObserver {
  void on_message(const auto&) noexcept {}
};

template <class Book, class Observer = NoObserver, std::size_t kChunk = 128 * 1024>
class Sharded {
 public:
  static constexpr u32 kMaxShards = 16;
  static constexpr u32 kMaxPartitions = 64;

  // make(p) returns the empty book of partition p. The threads live as long as this object.
  Sharded(u32 workers, u32 partitions, auto&& make) : workers_(workers), part_of_(65536) {
    if (workers == 0 || workers > kMaxShards || partitions == 0 || partitions > kMaxPartitions)
      out_of_capacity("shard");
    for (u32 raw = 0; raw < part_of_.size(); ++raw) {
      const auto bytes = std::bit_cast<std::array<std::byte, 2>>(u16(raw));
      part_of_[raw] = u8(shard_of(wire::detail::load_be<u16>(bytes.data()), partitions));
    }
    for (u32 p = 0; p < partitions; ++p) shards_.emplace_back(make(p));
    for (u32 w = 0; w < workers; ++w) threads_.emplace_back([this, w] { work(w); });
  }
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
    routed_ = false;
    ready_ = 0;
    for (std::atomic<u64>& f : free_) f = ~u64{0};
    for (Shard& s : shards_) {
      s.queued = 0;
      s.head = 0;
      s.frames = 0;
    }
    wake();
    if (route(bytes)) {
      routed_.store(true, std::memory_order_release);
      if (!run_worker(0)) stop_.store(true, std::memory_order_release);
    } else {
      stop_.store(true, std::memory_order_release);
    }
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
  static constexpr u32 kHelp = 4;  // chunks the router applies before it looks for a free one again
  static constexpr u32 kPool = 512;  // chunks shared by all partitions, each of which has one open
  static_assert(kPool > kMaxPartitions && kPool % 64 == 0);

  // Data comes first so that the router's copies start aligned.
  struct alignas(128) Chunk {
    std::array<std::byte, kChunk> data;
    std::size_t size;
  };
  struct Shard {
    explicit Shard(Book b) : book(std::move(b)) {}
    std::array<u16, kPool> queue{};  // a ring of chunk numbers, with room for all of them
    alignas(128) std::atomic<u64> queued = 0;  // chunks that are published and not yet applied
    alignas(128) u64 head = 0;                 // the owner's next chunk
    Book book;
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

  // Claiming. A partition with queued != 0 is either in ready_ or owned by one worker, never both.
  // - Only the router raises queued. If it was 0, the partition had no owner, so the router puts it in ready_.
  // - A worker owns the partition whose bit its fetch_and cleared, so no two workers get the same one.
  // - Only the owner lowers queued, after it applied a chunk. If that leaves 0, its ownership ended with
  //   that same step, and it must not touch the partition again. If not, there is another chunk to apply.
  // - The router, as an owner, may also set the bit again while chunks remain. That ends its ownership.
  // Both changes to queued are single atomic steps, so a chunk is never left without an owner.
  // Each one is acq_rel: the next owner sees the chunk and the book as the last one left them.
  // - routed_ is set after the last bit. A worker that sees routed_ and then an empty ready_ can
  //   leave, because every chunk that remains belongs to an owner, who applies it before leaving.
  // - After an error stop_ ends every worker loop and every wait of the router, and run() resets all of this state.
  void publish(u32 p) noexcept {
    if (shards_[p].queued.fetch_add(1, std::memory_order_acq_rel) == 0)
      ready_.fetch_or(u64{1} << p, std::memory_order_release);
  }

  // Router only. Applies a few chunks of one partition, as a worker would.
  void help() noexcept {
    const u64 ready = ready_.load(std::memory_order_acquire), bit = ready & -ready;
    if (ready == 0 || !(ready_.fetch_and(~bit, std::memory_order_acquire) & bit)) return;
    if (!drain(u32(std::countr_zero(bit)), kHelp)) stop_.store(true, std::memory_order_release);
  }

  // Router only. The lowest free chunk, which is likely still in a cache. If there is none, the
  // workers are behind, so the router helps them. Returns kPool after an error.
  u32 take_chunk() noexcept {
    u32 chunk = kPool;
    wait([&] {
      for (u32 w = 0; w < free_.size() && chunk == kPool; ++w)
        if (const u64 f = free_[w].load(std::memory_order_acquire)) {
          chunk = w * 64 + u32(std::countr_zero(f));
          free_[w].fetch_and(~(f & -f), std::memory_order_relaxed);
        }
      if (chunk == kPool) help();
      return chunk != kPool;
    });
    return chunk;
  }

  // The router bounds the copy by the low length byte. The worker checks the
  // full length against the tag, which also rejects a nonzero high byte.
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
      const u32 chunk = take_chunk();
      if (chunk == kPool) return false;
      shards_[p].queue[c.tail % kPool] = u16(chunk);
      c.chunk = &chunks_[chunk];
      c.to = c.chunk->data.data();
      c.last = c.to + kChunk - kCopy;
      return true;
    };
    auto finish = [&](u32 p) {
      Cursor& c = open[p];
      c.chunk->size = std::size_t(c.to - c.chunk->data.data());
      ++c.tail;
      publish(p);
    };
    auto next_chunk = [&] [[gnu::noinline]] (u32 p) {
      finish(p);
      return start(p);
    };
    for (u32 p = 0; p < size(); ++p) {
      open[p].tail = 0;
      if (!start(p)) return false;
    }
    const u8* const part_of = part_of_.data();
    // kRoom: the input has kCopy readable bytes at this frame, so the copy can have a fixed size.
    auto frame = [&]<bool kRoom>(const std::byte* at, std::size_t size) {
      if (size - 5 > kCopy - 5) [[unlikely]] return false;
      u16 raw;
      std::memcpy(&raw, at + 3, sizeof raw);
      const u32 p = part_of[raw];
      if (open[p].to > open[p].last && !next_chunk(p)) [[unlikely]] return false;
      std::byte* const to = open[p].to;
      if constexpr (kRoom) {
        std::memcpy(to, at, 48);
        if (size > 48) [[unlikely]] std::memcpy(to + 48, at + 48, kCopy - 48);
      } else {
        std::memcpy(to, at, size);
      }
      open[p].to = to + size;
      return true;
    };
    const std::byte* at = bytes.data();
    const std::byte* const end = at + bytes.size();
    // Read four lengths before any stores. The offsets account for the two-byte
    // headers, so each dependent step only adds the payload length. Even 0xff
    // in each low byte cannot take the reads past the end.
    while (end - at >= 4 * 257) {
      const auto a = std::to_integer<std::size_t>(at[1]);
      const auto* b0 = at + a;
      const auto b = std::to_integer<std::size_t>(b0[3]);
      const auto* c0 = b0 + b;
      const auto c = std::to_integer<std::size_t>(c0[5]);
      const auto* d0 = c0 + c;
      const auto d = std::to_integer<std::size_t>(d0[7]);
      if (!frame.template operator()<true>(at, a + 2) || !frame.template operator()<true>(b0 + 2, b + 2) ||
          !frame.template operator()<true>(c0 + 4, c + 2) || !frame.template operator()<true>(d0 + 6, d + 2))
        return false;
      at = d0 + d + 8;
    }
    while (at != end) {
      const auto left = std::size_t(end - at);
      if (left < 5) return false;
      const auto size = 2 + std::to_integer<std::size_t>(at[1]);
      if (size > left || !frame.template operator()<false>(at, size)) return false;
      at += size;
    }
    for (u32 p = 0; p < size(); ++p)
      if (open[p].to != open[p].chunk->data.data()) finish(p);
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

  // False if a book rejected an update.
  bool run_worker(u32 wid) noexcept {
    u32 from = wid;  // the next partition to look at, round robin
    for (u32 idle = 0; !stop_.load(std::memory_order_acquire);) {
      const bool routed = routed_.load(std::memory_order_acquire);  // before ready_
      const u64 ready = ready_.load(std::memory_order_acquire);
      if (!ready) {
        if (routed) return true;
        if (++idle > 1000) std::this_thread::yield();
        else spin_pause();
        continue;
      }
      const u32 p = (from + u32(std::countr_zero(std::rotr(ready, int(from))))) % 64;
      from = (p + 1) % 64;
      const u64 bit = u64{1} << p;
      if (!(ready_.fetch_and(~bit, std::memory_order_acquire) & bit)) continue;  // another worker has it
      idle = 0;
      if (!drain(p)) return false;
    }
    return true;
  }

  // Needs ownership of p. Gives it up when no chunk is queued or after `most` chunks. In the second
  // case the partition goes back to ready_. Leaves early after an error, and returns false if the
  // book rejected an update.
  bool drain(u32 p, u32 most = ~u32{0}) noexcept {
    Shard& s = shards_[p];
    auto rest = [](const auto&) { return true; };
    auto consume = wire::book_consumer(s.book, rest);
    auto step = [&](const auto& m) { return s.observer.on_message(m), consume(m); };
    do {
      const u32 chunk = s.queue[s.head++ % kPool];
      const Chunk& c = chunks_[chunk];
      const wire::Result r = scan_ahead(wire::Bytes{c.data.data(), c.size}, s.book, step);
      if (!r) return false;
      s.frames += *r;
      free_[chunk / 64].fetch_or(u64{1} << (chunk % 64), std::memory_order_release);
      if (s.queued.fetch_sub(1, std::memory_order_acq_rel) == 1) return true;
    } while (--most != 0 && !stop_.load(std::memory_order_relaxed));
    ready_.fetch_or(u64{1} << p, std::memory_order_release);
    return true;
  }

  u32 workers_;
  std::vector<u8> part_of_;  // partition by the two locate bytes as loaded
  std::vector<Chunk> chunks_{kPool};
  std::deque<Shard> shards_;
  std::vector<std::thread> threads_;
  alignas(128) std::atomic<u64> ready_ = 0;  // bit p: partition p has chunks and no owner
  alignas(128) std::array<std::atomic<u64>, kPool / 64> free_{};  // bit c % 64 of word c / 64: chunk c is free
  alignas(128) std::atomic<bool> stop_ = false;
  std::atomic<bool> routed_ = false;
  alignas(128) std::atomic<u32> running_ = 0;
  std::atomic<u64> generation_ = 0;
  bool quit_ = false;
};

}  // namespace collimate
