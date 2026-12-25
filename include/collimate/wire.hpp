#pragma once
// NASDAQ TotalView-ITCH 5.0 decoder (rev. Apr 28 2023).
// Each frame is a BE16 payload length (including the tag byte) followed by
// payload bytes. Field offsets below start at the tag byte.
#include <collimate/types.hpp>

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

namespace collimate::wire {

using Bytes = std::span<const std::byte>;

namespace detail {
template <class T>
T load_be(const std::byte* p) noexcept {
  T x;
  std::memcpy(&x, p, sizeof x);
  if constexpr (std::endian::native == std::endian::little) x = std::byteswap(x);
  return x;
}
struct Access;
}  // namespace detail

class Header {
 public:
  u16 locate() const noexcept { return detail::load_be<u16>(p_ + 1); }
  u16 tracking() const noexcept { return detail::load_be<u16>(p_ + 3); }
  // Loads bytes 3..10 and masks off tracking so reads stay inside the 11-byte
  // header even on 12-byte S and W frames.
  u64 timestamp() const noexcept { return detail::load_be<u64>(p_ + 3) & 0xffff'ffff'ffffULL; }

 protected:
  explicit Header(const std::byte* p) noexcept : p_(p) {}
  const std::byte* p_;
};

// Views exist only for bytes scan() has framed and validated.
template <char Tag, u16 Len>
class Message : public Header {
 public:
  static constexpr char tag = Tag;
  static constexpr u16 length = Len;
  static constexpr unsigned side_at = 0;
  static constexpr unsigned printable_at = 0;
  Bytes payload() const noexcept { return {p_, length}; }

 protected:
  template <class T, unsigned I>
  T num() const noexcept {
    static_assert(I + sizeof(T) <= Len);
    return detail::load_be<T>(p_ + I);
  }
  template <unsigned I>
  char alpha() const noexcept {
    static_assert(I < Len);
    return static_cast<char>(p_[I]);
  }
  template <unsigned I, unsigned N>
  std::string_view text() const noexcept {
    static_assert(I + N <= Len);
    return {reinterpret_cast<const char*>(p_ + I), N};
  }

 private:
  explicit Message(const std::byte* p) noexcept : Header(p) {}
  friend struct detail::Access;
};

#define COLLIMATE_WIRE_SIDE(I)                \
  static constexpr unsigned side_at = I;      \
  Side side() const noexcept { return alpha<I>() == 'S' ? Side::Ask : Side::Bid; }
#define COLLIMATE_WIRE_PRINTABLE(I)           \
  static constexpr unsigned printable_at = I; \
  bool printable() const noexcept { return alpha<I>() == 'Y'; }

struct SystemEvent : Message<'S', 12> {
  using Message::Message;
  char event_code() const noexcept { return alpha<11>(); }
};
struct StockDirectory : Message<'R', 39> {
  using Message::Message;
  std::string_view stock() const noexcept { return text<11, 8>(); }
  char market_category() const noexcept { return alpha<19>(); }
  char financial_status() const noexcept { return alpha<20>(); }
  u32 round_lot_size() const noexcept { return num<u32, 21>(); }
  char round_lots_only() const noexcept { return alpha<25>(); }
  char issue_classification() const noexcept { return alpha<26>(); }
  std::string_view issue_subtype() const noexcept { return text<27, 2>(); }
  char authenticity() const noexcept { return alpha<29>(); }
  char short_sale_threshold() const noexcept { return alpha<30>(); }
  char ipo_flag() const noexcept { return alpha<31>(); }
  char luld_tier() const noexcept { return alpha<32>(); }
  char etp_flag() const noexcept { return alpha<33>(); }
  u32 etp_leverage_factor() const noexcept { return num<u32, 34>(); }
  char inverse_indicator() const noexcept { return alpha<38>(); }
};
struct TradingAction : Message<'H', 25> {
  using Message::Message;
  std::string_view stock() const noexcept { return text<11, 8>(); }
  char trading_state() const noexcept { return alpha<19>(); }
  char reserved() const noexcept { return alpha<20>(); }
  std::string_view reason() const noexcept { return text<21, 4>(); }
};
struct RegSho : Message<'Y', 20> {
  using Message::Message;
  std::string_view stock() const noexcept { return text<11, 8>(); }
  char action() const noexcept { return alpha<19>(); }
};
struct ParticipantPosition : Message<'L', 26> {
  using Message::Message;
  std::string_view mpid() const noexcept { return text<11, 4>(); }
  std::string_view stock() const noexcept { return text<15, 8>(); }
  char primary_market_maker() const noexcept { return alpha<23>(); }
  char market_maker_mode() const noexcept { return alpha<24>(); }
  char participant_state() const noexcept { return alpha<25>(); }
};
struct MwcbDecline : Message<'V', 35> {
  using Message::Message;
  u64 level1() const noexcept { return num<u64, 11>(); }
  u64 level2() const noexcept { return num<u64, 19>(); }
  u64 level3() const noexcept { return num<u64, 27>(); }
};
struct MwcbStatus : Message<'W', 12> {
  using Message::Message;
  char breached_level() const noexcept { return alpha<11>(); }
};
struct IpoQuotingPeriod : Message<'K', 28> {
  using Message::Message;
  std::string_view stock() const noexcept { return text<11, 8>(); }
  u32 release_time() const noexcept { return num<u32, 19>(); }
  char release_qualifier() const noexcept { return alpha<23>(); }
  u32 price() const noexcept { return num<u32, 24>(); }
};
struct LuldCollar : Message<'J', 35> {
  using Message::Message;
  std::string_view stock() const noexcept { return text<11, 8>(); }
  u32 reference_price() const noexcept { return num<u32, 19>(); }
  u32 upper_price() const noexcept { return num<u32, 23>(); }
  u32 lower_price() const noexcept { return num<u32, 27>(); }
  u32 extension() const noexcept { return num<u32, 31>(); }
};
struct OperationalHalt : Message<'h', 21> {
  using Message::Message;
  std::string_view stock() const noexcept { return text<11, 8>(); }
  char market_code() const noexcept { return alpha<19>(); }
  char halt_action() const noexcept { return alpha<20>(); }
};
struct AddOrder : Message<'A', 36> {
  using Message::Message;
  u64 ref() const noexcept { return num<u64, 11>(); }
  COLLIMATE_WIRE_SIDE(19)
  u32 shares() const noexcept { return num<u32, 20>(); }
  std::string_view stock() const noexcept { return text<24, 8>(); }
  u32 price() const noexcept { return num<u32, 32>(); }
};
struct AddOrderMpid : Message<'F', 40> {
  using Message::Message;
  u64 ref() const noexcept { return num<u64, 11>(); }
  COLLIMATE_WIRE_SIDE(19)
  u32 shares() const noexcept { return num<u32, 20>(); }
  std::string_view stock() const noexcept { return text<24, 8>(); }
  u32 price() const noexcept { return num<u32, 32>(); }
  std::string_view attribution() const noexcept { return text<36, 4>(); }
};
struct OrderExecuted : Message<'E', 31> {
  using Message::Message;
  u64 ref() const noexcept { return num<u64, 11>(); }
  u32 shares() const noexcept { return num<u32, 19>(); }
  u64 match() const noexcept { return num<u64, 23>(); }
};
struct OrderExecutedPrice : Message<'C', 36> {
  using Message::Message;
  u64 ref() const noexcept { return num<u64, 11>(); }
  u32 shares() const noexcept { return num<u32, 19>(); }
  u64 match() const noexcept { return num<u64, 23>(); }
  COLLIMATE_WIRE_PRINTABLE(31)
  u32 price() const noexcept { return num<u32, 32>(); }
};
struct OrderCancel : Message<'X', 23> {
  using Message::Message;
  u64 ref() const noexcept { return num<u64, 11>(); }
  u32 shares() const noexcept { return num<u32, 19>(); }
};
struct OrderDelete : Message<'D', 19> {
  using Message::Message;
  u64 ref() const noexcept { return num<u64, 11>(); }
};
struct OrderReplace : Message<'U', 35> {
  using Message::Message;
  u64 ref() const noexcept { return num<u64, 11>(); }
  u64 new_ref() const noexcept { return num<u64, 19>(); }
  u32 shares() const noexcept { return num<u32, 27>(); }
  u32 price() const noexcept { return num<u32, 31>(); }
};
struct Trade : Message<'P', 44> {
  using Message::Message;
  u64 ref() const noexcept { return num<u64, 11>(); }
  COLLIMATE_WIRE_SIDE(19)
  u32 shares() const noexcept { return num<u32, 20>(); }
  std::string_view stock() const noexcept { return text<24, 8>(); }
  u32 price() const noexcept { return num<u32, 32>(); }
  u64 match() const noexcept { return num<u64, 36>(); }
};
struct CrossTrade : Message<'Q', 40> {
  using Message::Message;
  u64 shares() const noexcept { return num<u64, 11>(); }
  std::string_view stock() const noexcept { return text<19, 8>(); }
  u32 price() const noexcept { return num<u32, 27>(); }
  u64 match() const noexcept { return num<u64, 31>(); }
  char cross_type() const noexcept { return alpha<39>(); }
};
struct BrokenTrade : Message<'B', 19> {
  using Message::Message;
  u64 match() const noexcept { return num<u64, 11>(); }
};
struct Noii : Message<'I', 50> {
  using Message::Message;
  u64 paired_shares() const noexcept { return num<u64, 11>(); }
  u64 imbalance_shares() const noexcept { return num<u64, 19>(); }
  char imbalance_direction() const noexcept { return alpha<27>(); }
  std::string_view stock() const noexcept { return text<28, 8>(); }
  u32 far_price() const noexcept { return num<u32, 36>(); }
  u32 near_price() const noexcept { return num<u32, 40>(); }
  u32 reference_price() const noexcept { return num<u32, 44>(); }
  char cross_type() const noexcept { return alpha<48>(); }
  char price_variation() const noexcept { return alpha<49>(); }
};
struct RetailInterest : Message<'N', 20> {
  using Message::Message;
  std::string_view stock() const noexcept { return text<11, 8>(); }
  char interest_flag() const noexcept { return alpha<19>(); }
};
struct DirectListing : Message<'O', 48> {
  using Message::Message;
  std::string_view stock() const noexcept { return text<11, 8>(); }
  char open_eligibility() const noexcept { return alpha<19>(); }
  u32 min_price() const noexcept { return num<u32, 20>(); }
  u32 max_price() const noexcept { return num<u32, 24>(); }
  u32 near_price() const noexcept { return num<u32, 28>(); }
  u64 near_time() const noexcept { return num<u64, 32>(); }
  u32 lower_collar() const noexcept { return num<u32, 40>(); }
  u32 upper_collar() const noexcept { return num<u32, 44>(); }
};

#undef COLLIMATE_WIRE_PRINTABLE
#undef COLLIMATE_WIRE_SIDE

#define COLLIMATE_WIRE_MESSAGES(X)                                                       \
  X(SystemEvent) X(StockDirectory) X(TradingAction) X(RegSho) X(ParticipantPosition)     \
  X(MwcbDecline) X(MwcbStatus) X(IpoQuotingPeriod) X(LuldCollar) X(OperationalHalt)      \
  X(AddOrder) X(AddOrderMpid) X(OrderExecuted) X(OrderExecutedPrice) X(OrderCancel)      \
  X(OrderDelete) X(OrderReplace) X(Trade) X(CrossTrade) X(BrokenTrade) X(Noii)           \
  X(RetailInterest) X(DirectListing)

struct Spec {
  char tag;
  u16 length;
  std::string_view name;
};
inline constexpr std::array specs = {
#define COLLIMATE_WIRE_SPEC(M) Spec{M::tag, M::length, #M},
    COLLIMATE_WIRE_MESSAGES(COLLIMATE_WIRE_SPEC)
#undef COLLIMATE_WIRE_SPEC
};

template <class C>
concept Consumer = requires(C& c) {
#define COLLIMATE_WIRE_CHECK(M) { c(*static_cast<const M*>(nullptr)) } -> std::same_as<bool>;
  COLLIMATE_WIRE_MESSAGES(COLLIMATE_WIRE_CHECK)
#undef COLLIMATE_WIRE_CHECK
};

enum class Fault : u8 { truncated, zero_length, unknown_tag, bad_length, bad_side, bad_printable, rejected };

struct Error {
  Fault fault;
  u64 frame;
  u64 offset;
  std::optional<u16> length;
  std::optional<u8> tag;
  bool operator==(const Error&) const = default;
};

using Result = std::expected<u64, Error>;

namespace detail {
struct Access {
  template <class M>
  static M make(const std::byte* p) noexcept { return M(p); }
};

[[gnu::cold, gnu::noinline]] inline Result fail(Bytes b, const std::byte* cur, u64 frame, Fault f) noexcept {
  const auto off = static_cast<std::size_t>(cur - b.data());
  Error e{f, frame, off, {}, {}};
  const std::size_t left = b.size() - off;
  if (left >= 2) e.length = load_be<u16>(b.data() + off);
  if (left >= 3 && e.length > 0) e.tag = std::to_integer<u8>(b[off + 2]);
  return std::unexpected(e);
}

template <class M>
bool side_ok(const std::byte* p) noexcept {
  if constexpr (M::side_at == 0) return true;
  else {
    const int side = std::to_integer<int>(p[M::side_at]);
    return (side - 'B') * (side - 'S') == 0;
  }
}
template <class M>
bool printable_ok(const std::byte* p) noexcept {
  if constexpr (M::printable_at == 0) return true;
  else return p[M::printable_at] == std::byte{'Y'} || p[M::printable_at] == std::byte{'N'};
}
}  // namespace detail

// Scans from cur, where frame number `frame` starts, to the end of bytes.
template <Consumer C>
Result scan_from(Bytes bytes, const std::byte* cur, u64 frame, C&& consume) {
  const std::byte* const end = bytes.data() + bytes.size();
  while (cur != end) {
    const std::size_t left = static_cast<std::size_t>(end - cur);
    if (left < 2) [[unlikely]] return detail::fail(bytes, cur, frame, Fault::truncated);
    const std::size_t n = detail::load_be<u16>(cur);
    if (n - 1 >= left - 2) [[unlikely]] return detail::fail(bytes, cur, frame, n == 0 ? Fault::zero_length : Fault::truncated);
    const std::byte* const p = cur + 2;
    switch (static_cast<char>(*p)) {
#define COLLIMATE_WIRE_CASE(M)                                                                       \
  case M::tag: {                                                                                     \
    if (n != M::length) [[unlikely]] return detail::fail(bytes, cur, frame, Fault::bad_length);      \
    if (!detail::side_ok<M>(p)) [[unlikely]] return detail::fail(bytes, cur, frame, Fault::bad_side);\
    if (!detail::printable_ok<M>(p)) [[unlikely]]                                                    \
      return detail::fail(bytes, cur, frame, Fault::bad_printable);                                  \
    const M view = detail::Access::make<M>(p);                                                       \
    if (!consume(view)) [[unlikely]] return detail::fail(bytes, cur, frame, Fault::rejected);        \
    cur += 2 + M::length;                                                                            \
    break;                                                                                           \
  }
      COLLIMATE_WIRE_MESSAGES(COLLIMATE_WIRE_CASE)
#undef COLLIMATE_WIRE_CASE
      default:
        return detail::fail(bytes, cur, frame, Fault::unknown_tag);
    }
    ++frame;
  }
  return frame;
}

template <Consumer C>
Result scan(Bytes bytes, C&& consume) {
  return scan_from(bytes, bytes.data(), 0, consume);
}

// For a caller that has found where a frame starts (at f, with all of it readable) and dispatches
// on the tag itself. Returns false on a framing error or consumer rejection; scan_from on the same
// frame with a rejecting consumer names the fault without calling consume again.
template <class M, class C>
[[gnu::noinline]] bool step_as(const std::byte* f, C& consume) {
  const std::byte* const p = f + 2;
  if (detail::load_be<u16>(f) != M::length || !detail::side_ok<M>(p) || !detail::printable_ok<M>(p)) [[unlikely]]
    return false;
  const M view = detail::Access::make<M>(p);  // an lvalue, as in scan_from
  return consume(view);
}

template <class C>
[[gnu::noinline]] bool step(const std::byte* f, C& consume) {
  const std::byte* const p = f + 2;
  switch (static_cast<char>(*p)) {
#define COLLIMATE_WIRE_CASE(M)                                                             \
  case M::tag: {                                                                           \
    if (detail::load_be<u16>(f) != M::length || !detail::side_ok<M>(p) ||                  \
        !detail::printable_ok<M>(p)) [[unlikely]]                                          \
      return false;                                                                        \
    const M view = detail::Access::make<M>(p);                                             \
    return consume(view);                                                                  \
  }
    COLLIMATE_WIRE_MESSAGES(COLLIMATE_WIRE_CASE)
#undef COLLIMATE_WIRE_CASE
    default: return false;
  }
}

template <class B>
concept Book = requires(B& b, u16 loc, u64 ref, Side s, u32 n, u32 px, u64 match, bool printable) {
  { b.add(loc, ref, s, n, px) } -> std::same_as<bool>;
  { b.exec(loc, ref, n, match) } -> std::same_as<bool>;
  { b.exec_px(loc, ref, n, match, px, printable) } -> std::same_as<bool>;
  { b.cancel(loc, ref, n) } -> std::same_as<bool>;
  { b.del(loc, ref) } -> std::same_as<bool>;
  { b.replace(loc, ref, ref, n, px) } -> std::same_as<bool>;
};

template <class M>
concept BookMessage = std::same_as<M, AddOrder> || std::same_as<M, AddOrderMpid> || std::same_as<M, OrderExecuted> ||
                      std::same_as<M, OrderExecutedPrice> || std::same_as<M, OrderCancel> ||
                      std::same_as<M, OrderDelete> || std::same_as<M, OrderReplace>;

template <Book B, BookMessage M>
bool project(B& b, const M& m) {
  if constexpr (std::same_as<M, AddOrder> || std::same_as<M, AddOrderMpid>)
    return b.add(m.locate(), m.ref(), m.side(), m.shares(), m.price());
  else if constexpr (std::same_as<M, OrderExecuted>)
    return b.exec(m.locate(), m.ref(), m.shares(), m.match());
  else if constexpr (std::same_as<M, OrderExecutedPrice>)
    return b.exec_px(m.locate(), m.ref(), m.shares(), m.match(), m.price(), m.printable());
  else if constexpr (std::same_as<M, OrderCancel>)
    return b.cancel(m.locate(), m.ref(), m.shares());
  else if constexpr (std::same_as<M, OrderDelete>)
    return b.del(m.locate(), m.ref());
  else
    return b.replace(m.locate(), m.ref(), m.new_ref(), m.shares(), m.price());
}

template <Book B, class Audit>
auto book_consumer(B& book, Audit& audit) {
  return [&book, &audit]<class M>(const M& m) -> bool {
    if constexpr (BookMessage<M>) return project(book, m);
    else return audit(m);
  };
}

}  // namespace collimate::wire
