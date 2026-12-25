#pragma once
// v5: one router and S workers. Each worker runs an unmodified v4 book on the symbols
// that hash to it (SPEC §5.6). A reference reused in another shard goes unseen; v0 checks for that.
#if defined(__APPLE__)
#include <pthread.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <deque>
#include <optional>
#include <thread>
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

// Fixed, and blind to which symbols are busy.
constexpr u32 shard_of(u16 locate, u32 shards) noexcept { return u32(u16(locate * 0x9E37u)) * shards >> 16; }

// Caps for one of S shards: its share of the day plus half again for uneven symbols.
// Locates stay global, so the ladders are the one part that S multiplies.
constexpr Caps shard_caps(const Caps& day, u32 shards) noexcept {
  auto share = [&](u32 n) { return u32(std::min<u64>(n, u64(n) * 3 / (2 * shards))); };
  return {share(day.orders), share(day.levels), day.locates, day.levels_per_side};
}

struct NoObserver {
  void on_message(const auto&) noexcept {}
};

template <class Book, class Observer = NoObserver>
class Sharded {
 public:
  static constexpr u32 kMaxShards = 16;

  // make() returns one empty book. The threads live as long as this object.
  Sharded(u32 shards, auto&& make) {
    if (shards == 0 || shards > kMaxShards) out_of_capacity("shard");
    for (u32 s = 0; s < shards; ++s) shards_.emplace_back(make());
    for (Shard& s : shards_) s.thread = std::thread([this, &s] { work(s); });
  }
  ~Sharded() {
    quit_ = true;
    wake();
    for (Shard& s : shards_) s.thread.join();
  }
  Sharded(const Sharded&) = delete;
  Sharded& operator=(const Sharded&) = delete;

  // Applies whole frames to the books, which keep their state between runs. Returns the
  // frame count once every worker finishes, or nullopt if a frame is malformed or a book
  // rejects an update. After a failure, call clear() before the next run. v4 on the same bytes names the frame.
  std::optional<u64> run(wire::Bytes bytes) noexcept {
    stop_ = false;
    running_ = size();
    for (Shard& s : shards_) {
      s.head = s.tail = 0;
      s.frames = 0;
    }
    wake();
    if (!route(bytes)) stop_ = true;
    while (running_.load(std::memory_order_acquire) != 0) std::this_thread::yield();
    if (stop_) return std::nullopt;
    u64 frames = 0;
    for (const Shard& s : shards_) frames += s.frames;
    return frames;
  }

  // Between runs.
  u32 size() const noexcept { return u32(shards_.size()); }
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
  static constexpr std::size_t kChunk = 16 * 1024;
  static constexpr u64 kChunks = 64;

  // One producer, one consumer. An empty chunk ends the stream.
  struct alignas(128) Chunk {
    std::size_t size;
    std::array<std::byte, kChunk> data;
  };
  struct Shard {
    explicit Shard(Book b) : book(std::move(b)) {}
    std::vector<Chunk> chunks{kChunks};
    alignas(128) std::atomic<u64> head = 0;
    alignas(128) std::atomic<u64> tail = 0;
    alignas(128) Book book;
    [[no_unique_address]] Observer observer;
    u64 frames = 0;
    std::thread thread;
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

  // Checks only what routing needs: a whole frame that has a locate and fits the copy.
  // The worker's scan checks the rest, so every frame gets every check once.
  bool route(wire::Bytes bytes) noexcept {
    std::array<Chunk*, kMaxShards> open{};
    std::array<u64, kMaxShards> tail{};
    const u32 shards = size();
    for (u32 s = 0; s < shards; ++s) {
      open[s] = &shards_[s].chunks[0];
      open[s]->size = 0;
    }
    auto next_chunk = [&](u32 s) {
      Shard& sh = shards_[s];
      const u64 next = ++tail[s];
      sh.tail.store(next, std::memory_order_release);
      if (!wait([&] { return next - sh.head.load(std::memory_order_acquire) < kChunks; })) return false;
      open[s] = &sh.chunks[next % kChunks];
      open[s]->size = 0;
      return true;
    };
    const std::byte* at = bytes.data();
    const std::byte* const end = at + bytes.size();
    while (at != end) {
      const auto left = std::size_t(end - at);
      if (left < 5) [[unlikely]] return false;
      const std::size_t size = 2u + wire::detail::load_be<u16>(at);
      if (size < 5 || size > kCopy || size > left) [[unlikely]] return false;
      const u32 s = shard_of(wire::detail::load_be<u16>(at + 3), shards);
      if (open[s]->size + kCopy > kChunk && !next_chunk(s)) [[unlikely]] return false;
      std::byte* const to = &open[s]->data[open[s]->size];
      if (left >= kCopy) [[likely]] std::memcpy(to, at, kCopy);
      else std::memcpy(to, at, size);
      open[s]->size += size;
      at += size;
    }
    for (u32 s = 0; s < shards; ++s) {
      if (open[s]->size != 0 && !next_chunk(s)) return false;
      shards_[s].tail.store(++tail[s], std::memory_order_release);  // the empty chunk
    }
    return true;
  }

  void work(Shard& s) noexcept {
    ask_for_fast_core();
    for (u64 seen = 0;; ++seen) {
      generation_.wait(seen, std::memory_order_acquire);
      if (quit_) return;
      if (!drain(s)) stop_ = true;
      running_.fetch_sub(1, std::memory_order_release);
    }
  }
  bool drain(Shard& s) noexcept {
    auto rest = [](const auto&) { return true; };
    auto consume = wire::book_consumer(s.book, rest);
    auto step = [&](const auto& m) { return s.observer.on_message(m), consume(m); };
    for (u64 at = 0;; ++at) {
      if (!wait([&] { return s.tail.load(std::memory_order_acquire) != at; })) return false;
      const Chunk& c = s.chunks[at % kChunks];
      if (c.size == 0) return true;
      const wire::Bytes bytes{c.data.data(), c.size};
      const wire::Result r = scan_ahead(bytes, s.book, step);
      if (!r) return false;
      s.frames += *r;
      s.head.store(at + 1, std::memory_order_release);
    }
  }

  std::deque<Shard> shards_;
  alignas(128) std::atomic<bool> stop_ = false;
  alignas(128) std::atomic<u32> running_ = 0;
  std::atomic<u64> generation_ = 0;
  bool quit_ = false;
};

}  // namespace collimate
