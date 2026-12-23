#include "check.hpp"
#include "collimate/sinks.hpp"

using namespace collimate;

static void g_is_odd_and_sensitive_to_every_field() {
  for (u64 ref = 0; ref < 1000; ++ref) {
    const u64 g = DigestSink::G(ref, 1'000'000, 7, Side::Bid);
    CHECK(g & 1u);
    CHECK(g != DigestSink::G(ref + 1, 1'000'000, 7, Side::Bid));
    CHECK(g != DigestSink::G(ref, 1'000'100, 7, Side::Bid));
    CHECK(g != DigestSink::G(ref, 1'000'000, 8, Side::Bid));
    CHECK(g != DigestSink::G(ref, 1'000'000, 7, Side::Ask));
  }
}

static void add_then_remove_returns_to_zero() {
  DigestSink d;
  d.on_delta({42, 500, 0, 100, 3, Side::Ask});
  CHECK(d.value() != 0);
  d.on_delta({42, 500, 100, 60, 3, Side::Ask});
  d.on_delta({42, 500, 60, 0, 3, Side::Ask});
  CHECK_EQ(d.value(), u64{0});
}

static void value_is_qty_weighted_sum() {
  DigestSink d;
  d.on_delta({1, 100, 0, 5, 0, Side::Bid});
  d.on_delta({2, 200, 0, 0xFFFF'FFFFu, 1, Side::Ask});
  d.on_delta({1, 100, 5, 3, 0, Side::Bid});
  const u64 want = 3 * DigestSink::G(1, 100, 0, Side::Bid) + u64{0xFFFF'FFFFu} * DigestSink::G(2, 200, 1, Side::Ask);
  CHECK_EQ(d.value(), want);
}

static void single_wrong_qty_always_detected() {
  for (u32 err = 1; err < 2000; ++err) {
    DigestSink good, bad;
    for (u64 ref = 1; ref <= 50; ++ref) {
      const Delta dl{ref, u32(ref * 100), 0, u32(ref), u16(ref % 4), ref % 2 ? Side::Bid : Side::Ask};
      good.on_delta(dl);
      bad.on_delta(ref == 17 ? Delta{dl.ref, dl.price, 0, dl.new_qty + err, dl.locate, dl.side} : dl);
    }
    CHECK(good.value() != bad.value());
  }
}

static void fills_do_not_move_the_digest() {
  DigestSink d;
  d.on_fill({1, 2, 3, 4, 5, Side::Bid, true});
  CHECK_EQ(d.value(), u64{0});
}

int main() {
  g_is_odd_and_sensitive_to_every_field();
  add_then_remove_returns_to_zero();
  value_is_qty_weighted_sum();
  single_wrong_qty_always_detected();
  fills_do_not_move_the_digest();
}
