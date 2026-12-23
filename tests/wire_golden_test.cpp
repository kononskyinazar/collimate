// Golden frames for all 23 ITCH 5.0 messages. Offsets and lengths are restated
// here by hand from the spec PDF (rev. Apr 28 2023), independently of wire.hpp.
#include "check.hpp"

#include <collimate/wire.hpp>

#include <bit>
#include <string>
#include <string_view>
#include <vector>

using namespace collimate;
using namespace collimate::wire;

namespace {

using Buf = std::vector<std::byte>;

struct Frame {
  Buf b;
  Frame(char tag, u16 len) : b(2u + len) {
    num(-2, len);
    b[2] = std::byte(tag);
    // Header fields differ per tag; the timestamp's top byte and the tracking
    // number are nonzero so a wrong mask or offset shows.
    num(1, u16(0x1100 | tag));
    num(3, u16(0x2200 | tag));
    num(5, u16(0xF0E1));
    num(7, u32(0xD2C3B400u | u32(tag)));
  }
  template <class T>
  Frame& num(int off, T v) {
    for (unsigned i = 0; i < sizeof(T); ++i)
      b[std::size_t(off + 2) + i] = std::byte(u8(v >> (8 * (sizeof(T) - 1 - i))));
    return *this;
  }
  Frame& ch(int off, char c) {
    b[std::size_t(off + 2)] = std::byte(c);
    return *this;
  }
  Frame& tx(int off, std::string_view s) {
    for (std::size_t i = 0; i < s.size(); ++i) b[std::size_t(off + 2) + i] = std::byte(s[i]);
    return *this;
  }
};

template <class M>
void check_header(const M& m) {
  constexpr auto t = u8(M::tag);
  CHECK_EQ(m.locate(), u16(0x1100 | t));
  CHECK_EQ(m.tracking(), u16(0x2200 | t));
  CHECK_EQ(m.timestamp(), 0xF0E1'D2C3'B400ULL | t);
}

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
      F('O', 48).tx(11, "DLCR    ").ch(19, 'Y').num(20, u32(0x01010101)).num(24, u32(0x02020202))
          .num(28, u32(0x03030303)).num(32, u64(0x0404040404040404)).num(40, u32(0x05050505))
          .num(44, u32(0x06060606)),
  };
}

void check(const SystemEvent& m) { CHECK_EQ(m.event_code(), 'O'); }
void check(const StockDirectory& m) {
  CHECK(m.stock() == "AAPL    ");
  CHECK_EQ(m.market_category(), 'Q');
  CHECK_EQ(m.financial_status(), 'N');
  CHECK_EQ(m.round_lot_size(), 0x01020304u);
  CHECK_EQ(m.round_lots_only(), 'Y');
  CHECK_EQ(m.issue_classification(), 'C');
  CHECK(m.issue_subtype() == "Z1");
  CHECK_EQ(m.authenticity(), 'P');
  CHECK_EQ(m.short_sale_threshold(), 'N');
  CHECK_EQ(m.ipo_flag(), ' ');
  CHECK_EQ(m.luld_tier(), '1');
  CHECK_EQ(m.etp_flag(), 'Y');
  CHECK_EQ(m.etp_leverage_factor(), 0x05060708u);
  CHECK_EQ(m.inverse_indicator(), 'N');
}
void check(const TradingAction& m) {
  CHECK(m.stock() == "MSFT    ");
  CHECK_EQ(m.trading_state(), 'T');
  CHECK_EQ(m.reserved(), ' ');
  CHECK(m.reason() == "IPO1");
}
void check(const RegSho& m) {
  CHECK(m.stock() == "SPY     ");
  CHECK_EQ(m.action(), '1');
}
void check(const ParticipantPosition& m) {
  CHECK(m.mpid() == "GSCO");
  CHECK(m.stock() == "QQQ     ");
  CHECK_EQ(m.primary_market_maker(), 'Y');
  CHECK_EQ(m.market_maker_mode(), 'N');
  CHECK_EQ(m.participant_state(), 'A');
}
void check(const MwcbDecline& m) {
  CHECK_EQ(m.level1(), 0x0102030405060708ULL);
  CHECK_EQ(m.level2(), 0x1112131415161718ULL);
  CHECK_EQ(m.level3(), 0x2122232425262728ULL);
}
void check(const MwcbStatus& m) { CHECK_EQ(m.breached_level(), '2'); }
void check(const IpoQuotingPeriod& m) {
  CHECK(m.stock() == "NEWCO   ");
  CHECK_EQ(m.release_time(), 34200u);
  CHECK_EQ(m.release_qualifier(), 'A');
  CHECK_EQ(m.price(), 0x00BC614Eu);
}
void check(const LuldCollar& m) {
  CHECK(m.stock() == "TSLA    ");
  CHECK_EQ(m.reference_price(), 0x31323334u);
  CHECK_EQ(m.upper_price(), 0x41424344u);
  CHECK_EQ(m.lower_price(), 0x51525354u);
  CHECK_EQ(m.extension(), 0x61626364u);
}
void check(const OperationalHalt& m) {
  CHECK(m.stock() == "IBM     ");
  CHECK_EQ(m.market_code(), 'Q');
  CHECK_EQ(m.halt_action(), 'H');
}
void check(const AddOrder& m) {
  CHECK_EQ(m.ref(), 0xA1A2A3A4A5A6A7A8ULL);
  CHECK(m.side() == Side::Ask);
  CHECK_EQ(m.shares(), 0xB1B2B3B4u);
  CHECK(m.stock() == "AMD     ");
  CHECK_EQ(m.price(), 0xC1C2C3C4u);
}
void check(const AddOrderMpid& m) {
  CHECK_EQ(m.ref(), 0xD1D2D3D4D5D6D7D8ULL);
  CHECK(m.side() == Side::Bid);
  CHECK_EQ(m.shares(), 0xE1E2E3E4u);
  CHECK(m.stock() == "INTC    ");
  CHECK_EQ(m.price(), 0x71727374u);
  CHECK(m.attribution() == "NITE");
}
void check(const OrderExecuted& m) {
  CHECK_EQ(m.ref(), 0x0A0B0C0D0E0F1011ULL);
  CHECK_EQ(m.shares(), 0x12131415u);
  CHECK_EQ(m.match(), 0x161718191A1B1C1DULL);
}
void check(const OrderExecutedPrice& m) {
  CHECK_EQ(m.ref(), 0x2A2B2C2D2E2F3031ULL);
  CHECK_EQ(m.shares(), 0x32333435u);
  CHECK_EQ(m.match(), 0x363738393A3B3C3DULL);
  CHECK(!m.printable());
  CHECK_EQ(m.price(), 0x3E3F4041u);
}
void check(const OrderCancel& m) {
  CHECK_EQ(m.ref(), 0x4A4B4C4D4E4F5051ULL);
  CHECK_EQ(m.shares(), 0x52535455u);
}
void check(const OrderDelete& m) { CHECK_EQ(m.ref(), 0x5A5B5C5D5E5F6061ULL); }
void check(const OrderReplace& m) {
  CHECK_EQ(m.ref(), 0x6A6B6C6D6E6F7071ULL);
  CHECK_EQ(m.new_ref(), 0x7273747576777879ULL);
  CHECK_EQ(m.shares(), 0x7A7B7C7Du);
  CHECK_EQ(m.price(), 0x7E7F8081u);
}
void check(const Trade& m) {
  CHECK_EQ(m.ref(), 0x8A8B8C8D8E8F9091ULL);
  CHECK(m.side() == Side::Bid);
  CHECK_EQ(m.shares(), 0x92939495u);
  CHECK(m.stock() == "NVDA    ");
  CHECK_EQ(m.price(), 0x96979899u);
  CHECK_EQ(m.match(), 0x9A9B9C9D9E9FA0A1ULL);
}
void check(const CrossTrade& m) {
  CHECK_EQ(m.shares(), 0xAAABACADAEAFB0B1ULL);
  CHECK(m.stock() == "ZVZZT   ");
  CHECK_EQ(m.price(), 0xB2B3B4B5u);
  CHECK_EQ(m.match(), 0xB6B7B8B9BABBBCBDULL);
  CHECK_EQ(m.cross_type(), 'O');
}
void check(const BrokenTrade& m) { CHECK_EQ(m.match(), 0xCACBCCCDCECFD0D1ULL); }
void check(const Noii& m) {
  CHECK_EQ(m.paired_shares(), 0xDADBDCDDDEDFE0E1ULL);
  CHECK_EQ(m.imbalance_shares(), 0xE2E3E4E5E6E7E8E9ULL);
  CHECK_EQ(m.imbalance_direction(), 'S');
  CHECK(m.stock() == "GOOG    ");
  CHECK_EQ(m.far_price(), 0xEAEBECEDu);
  CHECK_EQ(m.near_price(), 0xEEEFF0F1u);
  CHECK_EQ(m.reference_price(), 0xF2F3F4F5u);
  CHECK_EQ(m.cross_type(), 'C');
  CHECK_EQ(m.price_variation(), 'L');
}
void check(const RetailInterest& m) {
  CHECK(m.stock() == "XOM     ");
  CHECK_EQ(m.interest_flag(), 'A');
}
void check(const DirectListing& m) {
  CHECK(m.stock() == "DLCR    ");
  CHECK_EQ(m.open_eligibility(), 'Y');
  CHECK_EQ(m.min_price(), 0x01010101u);
  CHECK_EQ(m.max_price(), 0x02020202u);
  CHECK_EQ(m.near_price(), 0x03030303u);
  CHECK_EQ(m.near_time(), 0x0404040404040404ULL);
  CHECK_EQ(m.lower_collar(), 0x05050505u);
  CHECK_EQ(m.upper_collar(), 0x06060606u);
}

Buf join(std::initializer_list<const Buf*> parts) {
  Buf out;
  for (const Buf* p : parts) out.insert(out.end(), p->begin(), p->end());
  return out;
}

const auto accept_all = [](const auto&) { return true; };

Result scan_all(const Buf& b) { return scan(Bytes(b), accept_all); }

void check_error(const Result& r, Error want) {
  CHECK(!r.has_value());
  const Error& e = r.error();
  CHECK_EQ(u8(e.fault), u8(want.fault));
  CHECK_EQ(e.frame, want.frame);
  CHECK_EQ(e.offset, want.offset);
  CHECK(e.length == want.length);
  CHECK(e.tag == want.tag);
}

bool registered(u8 tag) {
  for (const Spec& s : specs)
    if (u8(s.tag) == tag) return true;
  return false;
}

void every_field_of_every_type() {
  const auto frames = golden();
  CHECK_EQ(frames.size(), specs.size());
  Buf stream;
  for (const Frame& f : frames) stream.insert(stream.end(), f.b.begin(), f.b.end());

  std::string seen;
  const Result r = scan(Bytes(stream), [&]<class M>(const M& m) {
    check_header(m);
    check(m);
    seen += M::tag;
    return true;
  });
  CHECK(r.has_value());
  CHECK_EQ(*r, frames.size());
  CHECK(seen == "SRHYLVWKJhAFECXDUPQBINO");
}

void registry_is_the_23_spec_types() {
  std::string tags;
  for (const Spec& s : specs) {
    CHECK(tags.find(s.tag) == std::string::npos);
    tags += s.tag;
  }
  CHECK(tags == "SRHYLVWKJhAFECXDUPQBINO");
  for (const Frame& f : golden()) {
    bool found = false;
    for (const Spec& s : specs) found = found || (s.tag == char(f.b[2]) && s.length == f.b.size() - 2);
    CHECK(found);
  }
}

void empty_input_is_zero_frames() {
  const Buf none;
  const Result r = scan_all(none);
  CHECK(r.has_value());
  CHECK_EQ(*r, 0u);
}

// Every failing frame below follows one valid 14-byte S frame, so it is
// frame 1 at offset 14.
const Buf& lead() {
  static const Buf b = golden()[0].b;
  return b;
}

void zero_length() {
  const Buf z{std::byte{0}, std::byte{0}};
  check_error(scan_all(join({&lead(), &z})), {Fault::zero_length, 1, 14, 0, {}});
}

void truncation_at_every_byte() {
  for (const Frame& f : golden()) {
    const u16 len = u16(f.b.size() - 2);
    for (std::size_t k = 1; k < f.b.size(); ++k) {
      const Buf cut(f.b.begin(), f.b.begin() + std::ptrdiff_t(k));
      Error want{Fault::truncated, 1, 14, {}, {}};
      if (k >= 2) want.length = len;
      if (k >= 3) want.tag = u8(f.b[2]);
      check_error(scan_all(join({&lead(), &cut})), want);
    }
  }
}

void plus_minus_one_length() {
  for (const Frame& f : golden()) {
    const u16 len = u16(f.b.size() - 2);
    const u8 tag = u8(f.b[2]);
    Frame longer = f;
    longer.num(-2, u16(len + 1));
    longer.b.push_back(std::byte{0});
    check_error(scan_all(join({&lead(), &longer.b})), {Fault::bad_length, 1, 14, u16(len + 1), tag});
    Frame shorter = f;
    shorter.num(-2, u16(len - 1));
    shorter.b.pop_back();
    check_error(scan_all(join({&lead(), &shorter.b})), {Fault::bad_length, 1, 14, u16(len - 1), tag});
  }
}

void every_other_length_of_a_known_tag() {
  for (const Spec& s : specs) {
    for (u16 len = 1; len <= 64; ++len) {
      if (len == s.length) continue;
      Buf b(2u + len);
      b[0] = std::byte(len >> 8);
      b[1] = std::byte(len & 0xff);
      b[2] = std::byte(s.tag);
      check_error(scan_all(join({&lead(), &b})), {Fault::bad_length, 1, 14, len, u8(s.tag)});
    }
  }
}

void unknown_tags() {
  int unknown = 0;
  for (unsigned t = 0; t < 256; ++t) {
    if (registered(u8(t))) continue;
    ++unknown;
    const Buf b{std::byte{0}, std::byte{5}, std::byte(t), std::byte{}, std::byte{}, std::byte{}, std::byte{}};
    check_error(scan_all(join({&lead(), &b})), {Fault::unknown_tag, 1, 14, 5, u8(t)});
  }
  CHECK_EQ(unknown, 256 - 23);
}

void typed_byte_is_rejected(char tag, int at, Fault fault, std::string_view valid) {
  for (const Frame& golden_frame : golden()) {
    if (char(golden_frame.b[2]) != tag) continue;
    for (unsigned v = 0; v < 256; ++v) {
      Frame f = golden_frame;
      f.ch(at, char(v));
      const Result r = scan_all(join({&lead(), &f.b}));
      if (valid.find(char(v)) != std::string_view::npos) {
        CHECK(r.has_value());
      } else {
        check_error(r, {fault, 1, 14, u16(f.b.size() - 2), u8(tag)});
      }
    }
    return;
  }
  CHECK(false);
}

void bad_side_and_printable_bytes() {
  typed_byte_is_rejected('A', 19, Fault::bad_side, "BS");
  typed_byte_is_rejected('F', 19, Fault::bad_side, "BS");
  typed_byte_is_rejected('P', 19, Fault::bad_side, "BS");
  typed_byte_is_rejected('C', 31, Fault::bad_printable, "YN");
}

void consumer_rejection_reports_its_frame() {
  const auto frames = golden();
  Buf stream;
  for (const Frame& f : frames) stream.insert(stream.end(), f.b.begin(), f.b.end());
  u64 offset_of_e = 0;
  u64 ordinal_of_e = 0;
  for (const Frame& f : frames) {
    if (char(f.b[2]) == 'E') break;
    offset_of_e += f.b.size();
    ++ordinal_of_e;
  }
  int calls = 0;
  const Result r = scan(Bytes(stream), [&]<class M>(const M&) {
    ++calls;
    return M::tag != 'E';
  });
  check_error(r, {Fault::rejected, ordinal_of_e, offset_of_e, 31, u8('E')});
  CHECK_EQ(calls, int(ordinal_of_e) + 1);
}

struct Call {
  std::string op;
  u16 loc;
  u64 a, b;
  u32 n, px;
  Side side;
  bool printable;
  bool operator==(const Call&) const = default;
};

struct RecordingBook {
  std::vector<Call> calls;
  char fail_on = 0;
  bool log(Call c) {
    calls.push_back(c);
    return c.op[0] != fail_on;
  }
  bool add(u16 loc, u64 ref, Side s, u32 qty, u32 px) { return log({"add", loc, ref, 0, qty, px, s, false}); }
  bool exec(u16 loc, u64 ref, u32 n, u64 match) { return log({"exec", loc, ref, match, n, 0, Side::Bid, false}); }
  bool exec_px(u16 loc, u64 ref, u32 n, u64 match, u32 px, bool printable) {
    return log({"exec_px", loc, ref, match, n, px, Side::Bid, printable});
  }
  bool cancel(u16 loc, u64 ref, u32 n) { return log({"cancel", loc, ref, 0, n, 0, Side::Bid, false}); }
  bool del(u16 loc, u64 ref) { return log({"del", loc, ref, 0, 0, 0, Side::Bid, false}); }
  bool replace(u16 loc, u64 old_ref, u64 new_ref, u32 qty, u32 px) {
    return log({"replace", loc, old_ref, new_ref, qty, px, Side::Bid, false});
  }
};
static_assert(Book<RecordingBook>);

void book_projection() {
  Buf stream;
  for (const Frame& f : golden()) stream.insert(stream.end(), f.b.begin(), f.b.end());
  RecordingBook book;
  std::string audited;
  auto audit = [&]<class M>(const M&) {
    audited += M::tag;
    return true;
  };
  const Result r = scan(Bytes(stream), book_consumer(book, audit));
  CHECK(r.has_value());
  CHECK(audited == "SRHYLVWKJhPQBINO");
  const auto loc = [](char t) { return u16(0x1100 | u8(t)); };
  const std::vector<Call> want{
      {"add", loc('A'), 0xA1A2A3A4A5A6A7A8ULL, 0, 0xB1B2B3B4u, 0xC1C2C3C4u, Side::Ask, false},
      {"add", loc('F'), 0xD1D2D3D4D5D6D7D8ULL, 0, 0xE1E2E3E4u, 0x71727374u, Side::Bid, false},
      {"exec", loc('E'), 0x0A0B0C0D0E0F1011ULL, 0x161718191A1B1C1DULL, 0x12131415u, 0, Side::Bid, false},
      {"exec_px", loc('C'), 0x2A2B2C2D2E2F3031ULL, 0x363738393A3B3C3DULL, 0x32333435u, 0x3E3F4041u, Side::Bid,
       false},
      {"cancel", loc('X'), 0x4A4B4C4D4E4F5051ULL, 0, 0x52535455u, 0, Side::Bid, false},
      {"del", loc('D'), 0x5A5B5C5D5E5F6061ULL, 0, 0, 0, Side::Bid, false},
      {"replace", loc('U'), 0x6A6B6C6D6E6F7071ULL, 0x7273747576777879ULL, 0x7A7B7C7Du, 0x7E7F8081u, Side::Bid,
       false},
  };
  CHECK(book.calls == want);

  RecordingBook failing;
  failing.fail_on = 'c';  // cancel
  const Result stopped = scan(Bytes(stream), book_consumer(failing, audit));
  CHECK(!stopped.has_value());
  CHECK_EQ(u8(stopped.error().fault), u8(Fault::rejected));
  CHECK(stopped.error().tag == u8('X'));
  CHECK_EQ(failing.calls.size(), 5u);
}

void printable_yes() {
  for (Frame f : golden()) {
    if (char(f.b[2]) != 'C') continue;
    f.ch(31, 'Y');
    bool seen = false;
    const Result r = scan(Bytes(f.b), [&]<class M>(const M& m) {
      if constexpr (std::same_as<M, OrderExecutedPrice>) seen = m.printable();
      return true;
    });
    CHECK(r.has_value());
    CHECK(seen);
  }
}

}  // namespace

int main() {
  every_field_of_every_type();
  registry_is_the_23_spec_types();
  empty_input_is_zero_frames();
  zero_length();
  truncation_at_every_byte();
  plus_minus_one_length();
  every_other_length_of_a_known_tag();
  unknown_tags();
  bad_side_and_printable_bytes();
  consumer_rejection_reports_its_frame();
  book_projection();
  printable_yes();
}
