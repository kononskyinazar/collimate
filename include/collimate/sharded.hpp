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
#include <memory>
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

// One producer, one consumer. An empty chunk ends the stream.
class ChunkRing {
 public:
  static constexpr std::size_t kCopy = 64;  // the router copies this much for any frame
  static constexpr std::size_t kChunk = 16 * 1024;
  struct alignas(128) Chunk {
    std::size_t size;
    std::array<std::byte, kChunk> data;
  };

  // The next chunk to fill, or nullptr once stop is set.
  Chunk* back(const std::atomic<bool>& stop) noexcept {
    const u64 at = tail_.load(std::memory_order_relaxed);
    return wait(stop, [&] { return at - head_.load(std::memory_order_acquire) < kChunks; }) ? &chunks_[at % kChunks]
                                                                                            : nullptr;
  }
  void push() noexcept { tail_.store(tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }
  // The oldest full chunk, or nullptr once stop is set.
  const Chunk* front(const std::atomic<bool>& stop) const noexcept {
    const u64 at = head_.load(std::memory_order_relaxed);
    return wait(stop, [&] { return tail_.load(std::memory_order_acquire) != at; }) ? &chunks_[at % kChunks] : nullptr;
  }
  void pop() noexcept { head_.store(head_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }
  // Only while neither side is running.
  void clear() noexcept { head_ = tail_ = 0; }

 private:
  static constexpr u64 kChunks = 64;
  static bool wait(const std::atomic<bool>& stop, auto&& ready) noexcept {
    for (u32 spins = 0; !ready(); ++spins) {
      if (stop.load(std::memory_order_relaxed)) return false;
      if (spins > 10'000) std::this_thread::yield();  // more threads than cores
    }
    return true;
  }

  std::vector<Chunk> chunks_{kChunks};
  alignas(128) std::atomic<u64> head_ = 0;
  alignas(128) std::atomic<u64> tail_ = 0;
};

struct NoObserver {
  void on_message(const auto&) noexcept {}
};

// Caps for one of S shards: its share of the day plus half again for uneven symbols.
// Locates stay global, so the ladders are the one part that S multiplies.
constexpr Caps shard_caps(const Caps& day, u32 shards) noexcept {
  auto share = [&](u32 n) { return std::min(n, u32(u64(n) * 3 / (2 * shards))); };
  return {share(day.orders), share(day.levels), day.locates, day.levels_per_side};
}

template <class Book, class Observer = NoObserver>
class Sharded {
 public:
  static constexpr u32 kMaxShards = 16;

  // make() returns one empty book. The threads live as long as this object.
  Sharded(u32 shards, auto&& make) {
    if (shards == 0 || shards > kMaxShards) out_of_capacity("shard");
    for (u32 s = 0; s < shards; ++s) shards_.push_back(std::make_unique<Shard>(make()));
    for (auto& s : shards_) s->thread = std::thread([this, &s = *s] { work(s); });
  }
  ~Sharded() {
    quit_ = true;
    start();
    for (auto& s : shards_) s->thread.join();
  }
  Sharded(const Sharded&) = delete;
  Sharded& operator=(const Sharded&) = delete;

  // Applies whole frames to the books, which keep their state between runs. Returns the
  // frame count once every worker is done, or nullopt if a frame is malformed or a book
  // rejected an update. After that, only clear() is allowed. v4 on the same bytes names the frame.
  std::optional<u64> run(wire::Bytes bytes) noexcept {
    stop_ = false;
    running_ = u32(shards_.size());
    for (auto& s : shards_) {
      s->ring.clear();
      s->frames = 0;
    }
    start();
    if (!route(bytes)) stop_ = true;
    while (running_.load(std::memory_order_acquire) != 0) std::this_thread::yield();
    if (stop_) return std::nullopt;
    u64 frames = 0;
    for (auto& s : shards_) frames += s->frames;
    return frames;
  }

  // Between runs.
  u32 size() const noexcept { return u32(shards_.size()); }
  Book& book(u32 s) noexcept { return shards_[s]->book; }
  Observer& observer(u32 s) noexcept { return shards_[s]->observer; }
  u64 frames(u32 s) const noexcept { return shards_[s]->frames; }  // in the latest run
  void clear() noexcept {
    for (auto& s : shards_) s->book.clear();
  }

 private:
  struct Shard {
    explicit Shard(Book b) : book(std::move(b)) {}
    ChunkRing ring;
    alignas(128) Book book;
    [[no_unique_address]] Observer observer;
    u64 frames = 0;
    std::thread thread;
  };

  void start() noexcept {
    generation_.fetch_add(1, std::memory_order_release);
    generation_.notify_all();
  }

  // Checks only what routing needs: a whole frame that has a locate and fits the copy.
  // The worker's scan checks the rest, so every frame gets every check once.
  bool route(wire::Bytes bytes) noexcept {
    std::array<ChunkRing::Chunk*, kMaxShards> open{};
    const u32 shards = size();
    for (u32 s = 0; s < shards; ++s) {
      if (!(open[s] = shards_[s]->ring.back(stop_))) return false;
      open[s]->size = 0;
    }
    auto next_chunk = [&](u32 s) {
      shards_[s]->ring.push();
      open[s] = shards_[s]->ring.back(stop_);
      if (open[s]) open[s]->size = 0;
      return open[s] != nullptr;
    };
    const std::byte* at = bytes.data();
    const std::byte* const end = at + bytes.size();
    while (at != end) {
      const auto left = std::size_t(end - at);
      if (left < 5) [[unlikely]] return false;
      const std::size_t size = 2u + wire::detail::load_be<u16>(at);
      if (size < 5 || size > ChunkRing::kCopy || size > left) [[unlikely]] return false;
      const u32 s = shard_of(wire::detail::load_be<u16>(at + 3), shards);
      if (open[s]->size + ChunkRing::kCopy > ChunkRing::kChunk && !next_chunk(s)) [[unlikely]] return false;
      std::byte* const to = &open[s]->data[open[s]->size];
      if (left >= ChunkRing::kCopy) [[likely]] std::memcpy(to, at, ChunkRing::kCopy);
      else std::memcpy(to, at, size);
      open[s]->size += size;
      at += size;
    }
    for (u32 s = 0; s < shards; ++s) {
      if (open[s]->size != 0 && !next_chunk(s)) return false;
      shards_[s]->ring.push();  // the empty chunk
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
    while (const ChunkRing::Chunk* c = s.ring.front(stop_)) {
      if (c->size == 0) return true;
      const wire::Bytes bytes{c->data.data(), c->size};
      const wire::Result r = scan_ahead(bytes, s.book, step);
      if (!r) return false;
      s.frames += *r;
      s.ring.pop();
    }
    return false;
  }

  std::vector<std::unique_ptr<Shard>> shards_;
  alignas(128) std::atomic<bool> stop_ = false;
  alignas(128) std::atomic<u32> running_ = 0;
  std::atomic<u64> generation_ = 0;
  std::atomic<bool> quit_ = false;
};

}  // namespace collimate
