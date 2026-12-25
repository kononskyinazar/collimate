#pragma once
// v4: v3's loop, plus a cursor that reads the raw frames ahead of it and prefetches
// the memory those updates will need (SPEC §5.5).
#include <array>
#include <cstddef>

#include "collimate/types.hpp"
#include "collimate/wire.hpp"

namespace collimate {

// Loads each update's index slot 2 * distance frames ahead, and its order distance
// frames ahead. Only hints come from here, so results are v3's by construction.
template <class Book>
class Lookahead {
  static constexpr std::size_t kSlots = 64;
  static constexpr std::size_t kRefAt = 2 + 11;  // in every update frame

 public:
  static constexpr std::size_t kMaxDistance = (kSlots - 1) / 2;

  Lookahead(wire::Bytes bytes, const Book& book, std::size_t distance) noexcept
      : bytes_(bytes), book_(book), distance_(distance) {
    while (frames_ < 2 * distance) read();
  }
  // Call once for every frame, before the book sees it.
  void advance() noexcept {
    read();
    book_.prefetch_index(refs_[(frames_ - 1) % kSlots]);
    book_.prefetch_order(refs_[(frames_ - 1 - distance_) % kSlots]);
  }

 private:
  // These bytes are not validated yet, so nothing may rely on them. A frame that is not
  // an update gives a useless hint, which costs less than a branch on its type.
  void read() noexcept {
    u64 ref = 0;
    if (at_ + kRefAt + sizeof ref <= bytes_.size()) [[likely]] {
      ref = wire::detail::load_be<u64>(&bytes_[at_ + kRefAt]);
      at_ += 2u + wire::detail::load_be<u16>(&bytes_[at_]);
    }
    refs_[frames_++ % kSlots] = ref;
  }

  wire::Bytes bytes_;
  const Book& book_;
  std::size_t distance_;
  std::size_t at_ = 0, frames_ = 0;
  std::array<u64, kSlots> refs_{};
};

inline constexpr std::size_t kDistance = 8;

template <class Book, wire::Consumer C>
wire::Result scan_ahead(wire::Bytes bytes, const Book& book, C&& consume, std::size_t distance = kDistance) {
  Lookahead ahead(bytes, book, distance);
  return wire::scan(bytes, [&](const auto& m) {
    ahead.advance();
    return consume(m);
  });
}

}  // namespace collimate
