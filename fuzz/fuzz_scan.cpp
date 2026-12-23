#include <collimate/wire.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

using namespace collimate;
using namespace collimate::wire;

namespace {

struct Sum {
  u64 h = 0;
  void add(u64 v) { h = (h ^ v) * 0x100000001b3ULL; }
  void add(Side s) { add(u64(s)); }
  void add(bool b) { add(u64(b)); }
  void add(char c) { add(u64(u8(c))); }
  void add(std::string_view s) {
    for (char c : s) add(c);
  }
  template <class... T>
  void all(T... v) {
    (add(v), ...);
  }
};

template <class M>
void header(Sum& s, const M& m) {
  s.all(u64(M::tag), u64(m.locate()), u64(m.tracking()), m.timestamp());
}

// Every accessor of every view, so a read outside the frame trips ASan.
void touch(Sum& s, const SystemEvent& m) { s.all(m.event_code()); }
void touch(Sum& s, const StockDirectory& m) {
  s.all(m.stock(), m.market_category(), m.financial_status(), u64(m.round_lot_size()), m.round_lots_only(),
        m.issue_classification(), m.issue_subtype(), m.authenticity(), m.short_sale_threshold(), m.ipo_flag(),
        m.luld_tier(), m.etp_flag(), u64(m.etp_leverage_factor()), m.inverse_indicator());
}
void touch(Sum& s, const TradingAction& m) { s.all(m.stock(), m.trading_state(), m.reserved(), m.reason()); }
void touch(Sum& s, const RegSho& m) { s.all(m.stock(), m.action()); }
void touch(Sum& s, const ParticipantPosition& m) {
  s.all(m.mpid(), m.stock(), m.primary_market_maker(), m.market_maker_mode(), m.participant_state());
}
void touch(Sum& s, const MwcbDecline& m) { s.all(m.level1(), m.level2(), m.level3()); }
void touch(Sum& s, const MwcbStatus& m) { s.all(m.breached_level()); }
void touch(Sum& s, const IpoQuotingPeriod& m) {
  s.all(m.stock(), u64(m.release_time()), m.release_qualifier(), u64(m.price()));
}
void touch(Sum& s, const LuldCollar& m) {
  s.all(m.stock(), u64(m.reference_price()), u64(m.upper_price()), u64(m.lower_price()), u64(m.extension()));
}
void touch(Sum& s, const OperationalHalt& m) { s.all(m.stock(), m.market_code(), m.halt_action()); }
void touch(Sum& s, const AddOrder& m) { s.all(m.ref(), m.side(), u64(m.shares()), m.stock(), u64(m.price())); }
void touch(Sum& s, const AddOrderMpid& m) {
  s.all(m.ref(), m.side(), u64(m.shares()), m.stock(), u64(m.price()), m.attribution());
}
void touch(Sum& s, const OrderExecuted& m) { s.all(m.ref(), u64(m.shares()), m.match()); }
void touch(Sum& s, const OrderExecutedPrice& m) {
  s.all(m.ref(), u64(m.shares()), m.match(), m.printable(), u64(m.price()));
}
void touch(Sum& s, const OrderCancel& m) { s.all(m.ref(), u64(m.shares())); }
void touch(Sum& s, const OrderDelete& m) { s.all(m.ref()); }
void touch(Sum& s, const OrderReplace& m) { s.all(m.ref(), m.new_ref(), u64(m.shares()), u64(m.price())); }
void touch(Sum& s, const Trade& m) {
  s.all(m.ref(), m.side(), u64(m.shares()), m.stock(), u64(m.price()), m.match());
}
void touch(Sum& s, const CrossTrade& m) { s.all(m.shares(), m.stock(), u64(m.price()), m.match(), m.cross_type()); }
void touch(Sum& s, const BrokenTrade& m) { s.all(m.match()); }
void touch(Sum& s, const Noii& m) {
  s.all(m.paired_shares(), m.imbalance_shares(), m.imbalance_direction(), m.stock(), u64(m.far_price()),
        u64(m.near_price()), u64(m.reference_price()), m.cross_type(), m.price_variation());
}
void touch(Sum& s, const RetailInterest& m) { s.all(m.stock(), m.interest_flag()); }
void touch(Sum& s, const DirectListing& m) {
  s.all(m.stock(), m.open_eligibility(), u64(m.min_price()), u64(m.max_price()), u64(m.near_price()), m.near_time(),
        u64(m.lower_collar()), u64(m.upper_collar()));
}

struct Outcome {
  Result result;
  u64 sum;
};

Outcome run(Bytes b) {
  Sum s;
  Result r = scan(b, [&](const auto& m) {
    header(s, m);
    touch(s, m);
    return true;
  });
  return {r, s.h};
}

// Byte-at-a-time restatement of the framing rules, sharing only the registry
// table with scan(), so a wrong branch order in the switch shows as a diff.
Result reference(const u8* d, std::size_t size) {
  u64 frame = 0;
  for (std::size_t off = 0; off < size; ++frame) {
    auto err = [&](Fault f) {
      Error e{f, frame, off, {}, {}};
      if (size - off >= 2) e.length = u16(d[off] << 8 | d[off + 1]);
      if (size - off >= 3 && e.length != 0) e.tag = d[off + 2];
      return Result(std::unexpect, e);
    };
    if (size - off < 2) return err(Fault::truncated);
    const std::size_t n = std::size_t(d[off] << 8 | d[off + 1]);
    if (n == 0) return err(Fault::zero_length);
    if (size - off - 2 < n) return err(Fault::truncated);
    const u8* m = d + off + 2;
    const Spec* spec = nullptr;
    for (const Spec& s : specs)
      if (u8(s.tag) == m[0]) spec = &s;
    if (!spec) return err(Fault::unknown_tag);
    if (spec->length != n) return err(Fault::bad_length);
    if ((m[0] == 'A' || m[0] == 'F' || m[0] == 'P') && m[19] != 'B' && m[19] != 'S') return err(Fault::bad_side);
    if (m[0] == 'C' && m[31] != 'Y' && m[31] != 'N') return err(Fault::bad_printable);
    off += 2 + n;
  }
  return frame;
}

volatile u64 g_sink;

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const Outcome exact = run(Bytes(reinterpret_cast<const std::byte*>(data), size));

  // The same bytes at a shifted, unaligned start must decode identically.
  std::vector<std::byte> copy(size + 8);
  const std::size_t shift = 1 + size % 7;
  if (size) std::memcpy(copy.data() + shift, data, size);
  const Outcome shifted = run(Bytes(copy.data() + shift, size));
  if (exact.result != shifted.result || exact.sum != shifted.sum) __builtin_trap();

  if (exact.result != reference(data, size)) __builtin_trap();
  g_sink = exact.sum;
  return 0;
}
