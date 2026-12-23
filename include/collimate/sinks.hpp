#pragma once
#include "collimate/types.hpp"

namespace collimate {

// One remaining-quantity transition of one order. Every field comes from book
// state (resting level price, book-computed quantity), never from the message.
struct Delta {
  u64 ref;
  u32 price;
  u32 old_qty;  // 0: the order was just added
  u32 new_qty;  // 0: the order is gone
  u16 locate;
  Side side;
  friend bool operator==(const Delta&, const Delta&) = default;
};

// Emitted on E and C, before the Delta of the same message.
struct Fill {
  u64 ref;
  u64 match;
  u32 shares;
  u32 price;  // E: resting price; C: message price
  u16 locate;
  Side side;
  bool printable;  // E: always true
  friend bool operator==(const Fill&, const Fill&) = default;
};

template <class S>
concept Sink = requires(S& s, const Delta& d, const Fill& f) {
  s.on_delta(d);
  s.on_fill(f);
};

struct NullSink {
  void on_delta(const Delta&) noexcept {}
  void on_fill(const Fill&) noexcept {}
};

// D = Σ qty·G(ref, price, locate, side) mod 2^64 (SPEC §6.1).
class DigestSink {
 public:
  // Odd G is invertible mod 2^64, so one wrong quantity at a fixed identity
  // always changes D.
  static constexpr u64 G(u64 ref, u32 price, u16 locate, Side side) noexcept {
    u64 x = ref ^ ((u64(price) << 32 | u64(locate) << 1 | u64(side)) * 0x9E3779B97F4A7C15ull);
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return (x ^ (x >> 31)) | 1u;
  }

  void on_delta(const Delta& d) noexcept {
    d_ += (u64(d.new_qty) - u64(d.old_qty)) * G(d.ref, d.price, d.locate, d.side);
  }
  void on_fill(const Fill&) noexcept {}

  u64 value() const noexcept { return d_; }

 private:
  u64 d_ = 0;
};

static_assert(Sink<NullSink> && Sink<DigestSink>);

}  // namespace collimate
