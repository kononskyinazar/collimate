// Golden frames for all 23 ITCH 5.0 messages, restated by hand from rev. Apr 28 2023.
#include "check.hpp"

#include <collimate/wire.hpp>

#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace collimate;
using namespace collimate::wire;

namespace {

using Buf = std::vector<std::byte>;
using SV = std::string_view;

struct Frame {
  Buf b;
  Frame(char tag, u16 len) : b(2u + len) {
    num(-2, len);
    b[2] = std::byte(tag);
    // Nonzero tracking and top timestamp byte expose mask/offset bugs.
    num(1, u16(0x1100 | tag)).num(3, u16(0x2200 | tag)).num(5, u16(0xF0E1)).num(7, u32(0xD2C3B400u | u32(tag)));
  }
  template <class T>
  Frame& num(int off, T v) {
    for (unsigned i = 0; i < sizeof(T); ++i)
      b[std::size_t(off + 2) + i] = std::byte(u8(v >> (8 * (sizeof(T) - 1 - i))));
    return *this;
  }
  Frame& ch(int off, char c) { return b[std::size_t(off + 2)] = std::byte(c), *this; }
  Frame& tx(int off, SV s) {
    for (std::size_t i = 0; i < s.size(); ++i) b[std::size_t(off + 2) + i] = std::byte(s[i]);
    return *this;
  }
};

std::vector<Frame> golden() {
  using F = Frame;
  return {
      F('S', 12).ch(11, 'O'),
      F('R', 39).tx(11, "AAPL    ").ch(19, 'Q').ch(20, 'N').num(21, u32(0x01020304)).ch(25, 'Y').ch(26, 'C')
          .tx(27, "Z1").ch(29, 'P').ch(30, 'N').ch(31, ' ').ch(32, '1').ch(33, 'Y').num(34, u32(0x05060708))
          .ch(38, 'N'),
      F('H', 25).tx(11, "MSFT    ").ch(19, 'T').ch(20, ' ').tx(21, "IPO1"),
      F('Y', 20).tx(11, "SPY     ").ch(19, '1'),
      F('L', 26).tx(11, "GSCO").tx(15, "QQQ     ").ch(23, 'Y').ch(24, 'N').ch(25, 'A'),
      F('V', 35).num(11, u64(0x0102030405060708)).num(19, u64(0x1112131415161718)).num(27, u64(0x2122232425262728)),
      F('W', 12).ch(11, '2'),
      F('K', 28).tx(11, "NEWCO   ").num(19, u32(34200)).ch(23, 'A').num(24, u32(0x00BC614E)),
      F('J', 35).tx(11, "TSLA    ").num(19, u32(0x31323334)).num(23, u32(0x41424344)).num(27, u32(0x51525354))
          .num(31, u32(0x61626364)),
      F('h', 21).tx(11, "IBM     ").ch(19, 'Q').ch(20, 'H'),
      F('A', 36).num(11, u64(0xA1A2A3A4A5A6A7A8)).ch(19, 'S').num(20, u32(0xB1B2B3B4)).tx(24, "AMD     ")
          .num(32, u32(0xC1C2C3C4)),
      F('F', 40).num(11, u64(0xD1D2D3D4D5D6D7D8)).ch(19, 'B').num(20, u32(0xE1E2E3E4)).tx(24, "INTC    ")
          .num(32, u32(0x71727374)).tx(36, "NITE"),
      F('E', 31).num(11, u64(0x0A0B0C0D0E0F1011)).num(19, u32(0x12131415)).num(23, u64(0x161718191A1B1C1D)),
      F('C', 36).num(11, u64(0x2A2B2C2D2E2F3031)).num(19, u32(0x32333435)).num(23, u64(0x363738393A3B3C3D))
          .ch(31, 'N').num(32, u32(0x3E3F4041)),
      F('X', 23).num(11, u64(0x4A4B4C4D4E4F5051)).num(19, u32(0x52535455)),
      F('D', 19).num(11, u64(0x5A5B5C5D5E5F6061)),
      F('U', 35).num(11, u64(0x6A6B6C6D6E6F7071)).num(19, u64(0x7273747576777879)).num(27, u32(0x7A7B7C7D))
          .num(31, u32(0x7E7F8081)),
      F('P', 44).num(11, u64(0x8A8B8C8D8E8F9091)).ch(19, 'B').num(20, u32(0x92939495)).tx(24, "NVDA    ")
          .num(32, u32(0x96979899)).num(36, u64(0x9A9B9C9D9E9FA0A1)),
      F('Q', 40).num(11, u64(0xAAABACADAEAFB0B1)).tx(19, "ZVZZT   ").num(27, u32(0xB2B3B4B5))
          .num(31, u64(0xB6B7B8B9BABBBCBD)).ch(39, 'O'),
      F('B', 19).num(11, u64(0xCACBCCCDCECFD0D1)),
      F('I', 50).num(11, u64(0xDADBDCDDDEDFE0E1)).num(19, u64(0xE2E3E4E5E6E7E8E9)).ch(27, 'S').tx(28, "GOOG    ")
          .num(36, u32(0xEAEBECED)).num(40, u32(0xEEEFF0F1)).num(44, u32(0xF2F3F4F5)).ch(48, 'C').ch(49, 'L'),
      F('N', 20).tx(11, "XOM     ").ch(19, 'A'),
      F('O', 48).tx(11, "DLCR    ").ch(19, 'Y').num(20, u32(0x01020304)).num(24, u32(0x11121314))
          .num(28, u32(0x21222324)).num(32, u64(0x3132333435363738)).num(40, u32(0x41424344))
          .num(44, u32(0x51525354)),
  };
}

void check(const SystemEvent& m) { CHECK_EQ(m.event_code(), 'O'); }
void check(const StockDirectory& m) {
  CHECK(std::tuple(m.stock(), m.market_category(), m.financial_status(), m.round_lot_size(), m.round_lots_only(),
                   m.issue_classification(), m.issue_subtype(), m.authenticity(), m.short_sale_threshold(), m.ipo_flag(),
                   m.luld_tier(), m.etp_flag(), m.etp_leverage_factor(), m.inverse_indicator()) ==
        std::tuple(SV("AAPL    "), 'Q', 'N', 0x01020304u, 'Y', 'C', SV("Z1"), 'P', 'N', ' ', '1', 'Y', 0x05060708u, 'N'));
}
void check(const TradingAction& m) {
  CHECK(std::tuple(m.stock(), m.trading_state(), m.reserved(), m.reason()) == std::tuple(SV("MSFT    "), 'T', ' ', SV("IPO1")));
}
void check(const RegSho& m) { CHECK(std::tuple(m.stock(), m.action()) == std::tuple(SV("SPY     "), '1')); }
void check(const ParticipantPosition& m) {
  CHECK(std::tuple(m.mpid(), m.stock(), m.primary_market_maker(), m.market_maker_mode(), m.participant_state()) ==
        std::tuple(SV("GSCO"), SV("QQQ     "), 'Y', 'N', 'A'));
}
void check(const MwcbDecline& m) {
  CHECK(std::tuple(m.level1(), m.level2(), m.level3()) ==
        std::tuple(0x0102030405060708ULL, 0x1112131415161718ULL, 0x2122232425262728ULL));
}
void check(const MwcbStatus& m) { CHECK_EQ(m.breached_level(), '2'); }
void check(const IpoQuotingPeriod& m) {
  CHECK(std::tuple(m.stock(), m.release_time(), m.release_qualifier(), m.price()) ==
        std::tuple(SV("NEWCO   "), 34200u, 'A', 0x00BC614Eu));
}
void check(const LuldCollar& m) {
  CHECK(std::tuple(m.stock(), m.reference_price(), m.upper_price(), m.lower_price(), m.extension()) ==
        std::tuple(SV("TSLA    "), 0x31323334u, 0x41424344u, 0x51525354u, 0x61626364u));
}
void check(const OperationalHalt& m) {
  CHECK(std::tuple(m.stock(), m.market_code(), m.halt_action()) == std::tuple(SV("IBM     "), 'Q', 'H'));
}
void check(const AddOrder& m) {
  CHECK(std::tuple(m.ref(), m.side(), m.shares(), m.stock(), m.price()) ==
        std::tuple(0xA1A2A3A4A5A6A7A8ULL, Side::Ask, 0xB1B2B3B4u, SV("AMD     "), 0xC1C2C3C4u));
}
void check(const AddOrderMpid& m) {
  CHECK(std::tuple(m.ref(), m.side(), m.shares(), m.stock(), m.price(), m.attribution()) ==
        std::tuple(0xD1D2D3D4D5D6D7D8ULL, Side::Bid, 0xE1E2E3E4u, SV("INTC    "), 0x71727374u, SV("NITE")));
}
void check(const OrderExecuted& m) {
  CHECK(std::tuple(m.ref(), m.shares(), m.match()) ==
        std::tuple(0x0A0B0C0D0E0F1011ULL, 0x12131415u, 0x161718191A1B1C1DULL));
}
void check(const OrderExecutedPrice& m) {
  CHECK(std::tuple(m.ref(), m.shares(), m.match(), m.printable(), m.price()) ==
        std::tuple(0x2A2B2C2D2E2F3031ULL, 0x32333435u, 0x363738393A3B3C3DULL, false, 0x3E3F4041u));
}
void check(const OrderCancel& m) {
  CHECK(std::tuple(m.ref(), m.shares()) == std::tuple(0x4A4B4C4D4E4F5051ULL, 0x52535455u));
}
void check(const OrderDelete& m) { CHECK_EQ(m.ref(), 0x5A5B5C5D5E5F6061ULL); }
void check(const OrderReplace& m) {
  CHECK(std::tuple(m.ref(), m.new_ref(), m.shares(), m.price()) ==
        std::tuple(0x6A6B6C6D6E6F7071ULL, 0x7273747576777879ULL, 0x7A7B7C7Du, 0x7E7F8081u));
}
void check(const Trade& m) {
  CHECK(std::tuple(m.ref(), m.side(), m.shares(), m.stock(), m.price(), m.match()) ==
        std::tuple(0x8A8B8C8D8E8F9091ULL, Side::Bid, 0x92939495u, SV("NVDA    "), 0x96979899u, 0x9A9B9C9D9E9FA0A1ULL));
}
void check(const CrossTrade& m) {
  CHECK(std::tuple(m.shares(), m.stock(), m.price(), m.match(), m.cross_type()) ==
        std::tuple(0xAAABACADAEAFB0B1ULL, SV("ZVZZT   "), 0xB2B3B4B5u, 0xB6B7B8B9BABBBCBDULL, 'O'));
}
void check(const BrokenTrade& m) { CHECK_EQ(m.match(), 0xCACBCCCDCECFD0D1ULL); }
void check(const Noii& m) {
  CHECK(std::tuple(m.paired_shares(), m.imbalance_shares(), m.imbalance_direction(), m.stock(), m.far_price(),
                   m.near_price(), m.reference_price(), m.cross_type(), m.price_variation()) ==
        std::tuple(0xDADBDCDDDEDFE0E1ULL, 0xE2E3E4E5E6E7E8E9ULL, 'S', SV("GOOG    "), 0xEAEBECEDu, 0xEEEFF0F1u,
                   0xF2F3F4F5u, 'C', 'L'));
}
void check(const RetailInterest& m) { CHECK(std::tuple(m.stock(), m.interest_flag()) == std::tuple(SV("XOM     "), 'A')); }
void check(const DirectListing& m) {
  CHECK(std::tuple(m.stock(), m.open_eligibility(), m.min_price(), m.max_price(), m.near_price(), m.near_time(),
                   m.lower_collar(), m.upper_collar()) ==
        std::tuple(SV("DLCR    "), 'Y', 0x01020304u, 0x11121314u, 0x21222324u, 0x3132333435363738ULL, 0x41424344u,
                   0x51525354u));
}

Buf after_lead(const Buf& tail) {
  static const Buf lead = golden()[0].b;  // 14-byte S frame -> tail is frame 1 at offset 14
  Buf out = lead;
  out.insert(out.end(), tail.begin(), tail.end());
  return out;
}

Buf all_golden(const std::vector<Frame>& frames) {
  Buf stream;
  for (const Frame& f : frames) stream.insert(stream.end(), f.b.begin(), f.b.end());
  return stream;
}

const auto accept_all = [](auto&) { return true; };

void check_err(const Result& r, Error want) { CHECK(!r && r.error() == want); }

struct RecordingBook {
  std::vector<std::string> calls;
  char fail_on = 0;
  bool log(std::string s) { return calls.push_back(std::move(s)), calls.back()[0] != fail_on; }
  bool add(u16 loc, u64 ref, Side s, u32 qty, u32 px) {
    return log(std::format("add {:#x} {:#x} {} {:#x} {:#x}", loc, ref, u8(s), qty, px));
  }
  bool exec(u16 loc, u64 ref, u32 n, u64 match) {
    return log(std::format("exec {:#x} {:#x} {:#x} {:#x}", loc, ref, n, match));
  }
  bool exec_px(u16 loc, u64 ref, u32 n, u64 match, u32 px, bool printable) {
    return log(std::format("exec_px {:#x} {:#x} {:#x} {:#x} {:#x} {}", loc, ref, n, match, px, printable));
  }
  bool cancel(u16 loc, u64 ref, u32 n) { return log(std::format("cancel {:#x} {:#x} {:#x}", loc, ref, n)); }
  bool del(u16 loc, u64 ref) { return log(std::format("del {:#x} {:#x}", loc, ref)); }
  bool replace(u16 loc, u64 old_ref, u64 new_ref, u32 qty, u32 px) {
    return log(std::format("replace {:#x} {:#x} {:#x} {:#x} {:#x}", loc, old_ref, new_ref, qty, px));
  }
};
static_assert(Book<RecordingBook>);

void typed_byte_is_rejected(const std::vector<Frame>& frames, char tag, int at, Fault fault, SV valid) {
  const auto it = std::ranges::find_if(frames, [&](const Frame& f) { return char(f.b[2]) == tag; });
  CHECK(it != frames.end());
  for (unsigned v = 0; v < 256; ++v) {
    Frame f = *it;
    f.ch(at, char(v));
    bool matched = false;
    const Result r = scan(Bytes(after_lead(f.b)), [&]<class M>(const M& m) {
      if constexpr (M::side_at != 0)
        if (M::tag == tag) matched = (m.side() == (v == 'S' ? Side::Ask : Side::Bid));
      if constexpr (M::printable_at != 0)
        if (M::tag == tag) matched = (m.printable() == (v == 'Y'));
      return true;
    });
    if (valid.find(char(v)) != SV::npos) {
      CHECK(r.has_value() && matched);
    } else {
      check_err(r, {fault, 1, 14, u16(f.b.size() - 2), u8(tag)});
    }
  }
}

}  // namespace

int main() {
  const auto frames = golden();
  const Buf stream = all_golden(frames);
  CHECK_EQ(frames.size(), specs.size());

  // Registry matches the 23 golden frames in spec order.
  std::string tags;
  for (const Spec& s : specs) {
    CHECK(tags.find(s.tag) == std::string::npos);
    tags += s.tag;
  }
  CHECK(tags == "SRHYLVWKJhAFECXDUPQBINO");
  for (std::size_t i = 0; i < frames.size(); ++i)
    CHECK(specs[i].tag == char(frames[i].b[2]) && specs[i].length == frames[i].b.size() - 2);

  // Every field of every type decodes identically to the hand-built golden values.
  std::string seen;
  const Result all = scan(Bytes(stream), [&]<class M>(const M& m) {
    constexpr auto t = u8(M::tag);
    CHECK(std::tuple(m.locate(), m.tracking(), m.timestamp()) ==
          std::tuple(u16(0x1100 | t), u16(0x2200 | t), 0xF0E1'D2C3'B400ULL | t));
    check(m);
    seen += M::tag;
    return true;
  });
  CHECK(all.has_value() && *all == frames.size() && seen == tags);

  // Empty input and zero-length frame.
  CHECK(scan(Bytes{}, accept_all) == Result{0u});
  check_err(scan(Bytes(after_lead({std::byte{0}, std::byte{0}})), accept_all), {Fault::zero_length, 1, 14, 0, {}});
  check_err(scan(Bytes(after_lead({std::byte{0}, std::byte{0}, std::byte{'A'}})), accept_all), {Fault::zero_length, 1, 14, 0, {}});

  // Truncation at every byte of every frame.
  for (const Frame& f : frames) {
    const u16 len = u16(f.b.size() - 2);
    for (std::size_t k = 1; k < f.b.size(); ++k) {
      Error want{Fault::truncated, 1, 14, {}, {}};
      if (k >= 2) want.length = len;
      if (k >= 3) want.tag = u8(f.b[2]);
      check_err(scan(Bytes(after_lead(Buf(f.b.begin(), f.b.begin() + std::ptrdiff_t(k)))), accept_all), want);
    }
  }

  // Every wrong length 1..64 (including +/-1) of every known tag.
  for (const Spec& s : specs) {
    for (u16 len = 1; len <= 64; ++len) {
      if (len == s.length) continue;
      Buf b(2u + len);
      b[0] = std::byte(len >> 8);
      b[1] = std::byte(len & 0xff);
      b[2] = std::byte(s.tag);
      check_err(scan(Bytes(after_lead(b)), accept_all), {Fault::bad_length, 1, 14, len, u8(s.tag)});
    }
  }

  // All 233 unknown tags.
  int unknown = 0;
  for (unsigned t = 0; t < 256; ++t) {
    if (std::ranges::any_of(specs, [&](const Spec& s) { return u8(s.tag) == t; })) continue;
    ++unknown;
    const Buf b{std::byte{0}, std::byte{5}, std::byte(t), {}, {}, {}, {}};
    check_err(scan(Bytes(after_lead(b)), accept_all), {Fault::unknown_tag, 1, 14, 5, u8(t)});
  }
  CHECK_EQ(unknown, 256 - 23);

  // Side and printable bytes across all 256 values.
  typed_byte_is_rejected(frames, 'A', 19, Fault::bad_side, "BS");
  typed_byte_is_rejected(frames, 'F', 19, Fault::bad_side, "BS");
  typed_byte_is_rejected(frames, 'P', 19, Fault::bad_side, "BS");
  typed_byte_is_rejected(frames, 'C', 31, Fault::bad_printable, "YN");

  // Consumer rejection reports the offending frame.
  u64 off_e = 0, ord_e = 0;
  for (const Frame& f : frames) {
    if (char(f.b[2]) == 'E') break;
    off_e += f.b.size();
    ++ord_e;
  }
  int calls = 0;
  check_err(scan(Bytes(stream), [&]<class M>(const M&) { return ++calls, M::tag != 'E'; }),
            {Fault::rejected, ord_e, off_e, 31, u8('E')});
  CHECK_EQ(calls, int(ord_e) + 1);

  // Book projection and rejection propagation.
  RecordingBook book;
  std::string audited;
  auto audit = [&]<class M>(const M&) { return audited += M::tag, true; };
  CHECK(scan(Bytes(stream), book_consumer(book, audit)).has_value());
  CHECK(audited == "SRHYLVWKJhPQBINO");
  const std::vector<std::string> want = {
      "add 0x1141 0xa1a2a3a4a5a6a7a8 1 0xb1b2b3b4 0xc1c2c3c4",
      "add 0x1146 0xd1d2d3d4d5d6d7d8 0 0xe1e2e3e4 0x71727374",
      "exec 0x1145 0xa0b0c0d0e0f1011 0x12131415 0x161718191a1b1c1d",
      "exec_px 0x1143 0x2a2b2c2d2e2f3031 0x32333435 0x363738393a3b3c3d 0x3e3f4041 false",
      "cancel 0x1158 0x4a4b4c4d4e4f5051 0x52535455",
      "del 0x1144 0x5a5b5c5d5e5f6061",
      "replace 0x1155 0x6a6b6c6d6e6f7071 0x7273747576777879 0x7a7b7c7d 0x7e7f8081",
  };
  CHECK(book.calls == want);

  RecordingBook failing;
  failing.fail_on = 'c';
  const Result stopped = scan(Bytes(stream), book_consumer(failing, audit));
  CHECK(!stopped && stopped.error().fault == Fault::rejected && stopped.error().tag == u8('X'));
  CHECK_EQ(failing.calls.size(), 5u);
}
