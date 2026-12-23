#include "check.hpp"
#include "collimate/sinks.hpp"

using namespace collimate;

int main() {
  for (u64 ref = 0; ref < 1000; ++ref) {
    const u64 g = DigestSink::G(ref, 1'000'000, 7, Side::Bid);
    CHECK(g & 1u);
    CHECK(g != DigestSink::G(ref + 1, 1'000'000, 7, Side::Bid));
    CHECK(g != DigestSink::G(ref, 1'000'100, 7, Side::Bid));
    CHECK(g != DigestSink::G(ref, 1'000'000, 8, Side::Bid));
    CHECK(g != DigestSink::G(ref, 1'000'000, 7, Side::Ask));
  }

  DigestSink d;
  d.on_fill({1, 2, 3, 4, 5, Side::Bid, true});
  CHECK_EQ(d.value(), u64{0});
  d.on_delta({42, 500, 0, 100, 3, Side::Ask});
  CHECK(d.value() != 0);
  d.on_delta({42, 500, 100, 60, 3, Side::Ask});
  d.on_delta({42, 500, 60, 0, 3, Side::Ask});
  CHECK_EQ(d.value(), u64{0});

  d.on_delta({1, 100, 0, 5, 0, Side::Bid});
  d.on_delta({2, 200, 0, 0xFFFF'FFFFu, 1, Side::Ask});
  d.on_delta({1, 100, 5, 3, 0, Side::Bid});
  const u64 want = 3 * DigestSink::G(1, 100, 0, Side::Bid) + u64{0xFFFF'FFFFu} * DigestSink::G(2, 200, 1, Side::Ask);
  CHECK_EQ(d.value(), want);
}
