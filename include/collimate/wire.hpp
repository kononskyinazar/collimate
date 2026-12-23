#pragma once
// NASDAQ TotalView-ITCH 5.0 decoder (spec rev. Apr 28 2023). A stream is a
// concatenation of frames: BE16 length (counts the type byte, not itself),
// then that many message bytes. Offsets below start at the type byte.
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
#include <type_traits>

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
  // Loads bytes 3..10 and masks off tracking, so the read never leaves the
  // 11-byte header even on the 12-byte S and W messages.
  u64 timestamp() const noexcept { return detail::load_be<u64>(p_ + 3) & 0xffff'ffff'ffffULL; }

 protected:
  explicit Header(const std::byte* p) noexcept : p_(p) {}
  const std::byte* p_;
};

// Views exist only for bytes scan() has framed and validated, so only scan
// can construct one.
template <char Tag, u16 Len>
class Message : public Header {
 public:
  static constexpr char tag = Tag;
  static constexpr u16 length = Len;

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

// Typed bytes: scan() rejects any other value at `side_at` / `printable_at`.
#define COLLIMATE_WIRE_SIDE(I)                  \
  static constexpr unsigned side_at = I;        \
  Side side() const noexcept { return alpha<I>() == 'S' ? Side::Ask : Side::Bid; }
#define COLLIMATE_WIRE_PRINTABLE(I)             \
  static constexpr unsigned printable_at = I;   \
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
struct MwcbDecline : Message<'V', 35> {  // Price(8) levels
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
  u32 release_time() const noexcept { return num<u32, 19>(); }  // seconds past midnight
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

// The registry: every message type, once. It generates the dispatch switch,
// the Consumer concept and `specs`.
#define COLLIMATE_WIRE_MESSAGES(X)                                                         \
  X(SystemEvent) X(StockDirectory) X(TradingAction) X(RegSho) X(ParticipantPosition)       \
  X(MwcbDecline) X(MwcbStatus) X(IpoQuotingPeriod) X(LuldCollar) X(OperationalHalt)        \
  X(AddOrder) X(AddOrderMpid) X(OrderExecuted) X(OrderExecutedPrice) X(OrderCancel)        \
  X(OrderDelete) X(OrderReplace) X(Trade) X(CrossTrade) X(BrokenTrade) X(Noii)             \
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

// A consumer is any callable taking each of the 23 views as `const M&` and
// returning bool (a generic lambda or an overload set); false stops the scan
// with Fault::rejected. book_consumer() builds one from a Book.
template <class C, class M>
concept Handles = std::invocable<C&, const M&> && std::same_as<std::invoke_result_t<C&, const M&>, bool>;
template <class C>
concept Consumer =
#define COLLIMATE_WIRE_HANDLES(M) Handles<C, M>&&
    COLLIMATE_WIRE_MESSAGES(COLLIMATE_WIRE_HANDLES) true;
#undef COLLIMATE_WIRE_HANDLES

enum class Fault : u8 { truncated, zero_length, unknown_tag, bad_length, bad_side, bad_printable, rejected };

struct Error {
  Fault fault;
  u64 frame;                  // zero-based ordinal of the offending frame
  u64 offset;                 // byte offset of its length prefix
  std::optional<u16> length;  // declared length, if both prefix bytes exist
  std::optional<u8> tag;      // type byte, if the frame has one
  friend bool operator==(const Error&, const Error&) = default;
};

// Frames consumed on success.
using Result = std::expected<u64, Error>;

namespace detail {
struct Access {
  template <class M>
  static M make(const std::byte* p) noexcept {
    return M(p);
  }
};

[[gnu::cold, gnu::noinline]] inline Error describe(Bytes b, std::size_t off, u64 frame, Fault f) noexcept {
  Error e{f, frame, off, {}, {}};
  const std::size_t left = b.size() - off;
  if (left >= 2) e.length = load_be<u16>(b.data() + off);
  if (left >= 3 && e.length > 0) e.tag = std::to_integer<u8>(b[off + 2]);
  return e;
}

template <class M>
bool typed_bytes_ok(const std::byte* p, Fault& f) noexcept {
  if constexpr (requires { M::side_at; }) {
    const auto c = static_cast<char>(p[M::side_at]);
    if (c != 'B' && c != 'S') return f = Fault::bad_side, false;
  }
  if constexpr (requires { M::printable_at; }) {
    const auto c = static_cast<char>(p[M::printable_at]);
    if (c != 'Y' && c != 'N') return f = Fault::bad_printable, false;
  }
  return true;
}
}  // namespace detail

template <class C>
  requires Consumer<C>
Result scan(Bytes bytes, C&& consume) {
  const std::byte* const base = bytes.data();
  const std::size_t size = bytes.size();
  std::size_t off = 0;
  u64 frame = 0;
  Fault f{};
  auto fail = [&](Fault why) { return Result(std::unexpect, detail::describe(bytes, off, frame, why)); };
  while (off != size) {
    const std::size_t left = size - off;
    if (left < 2) [[unlikely]] return fail(Fault::truncated);
    const std::size_t n = detail::load_be<u16>(base + off);
    if (n == 0) [[unlikely]] return fail(Fault::zero_length);
    if (n > left - 2) [[unlikely]] return fail(Fault::truncated);
    const std::byte* const p = base + off + 2;
    switch (static_cast<char>(*p)) {
#define COLLIMATE_WIRE_CASE(M)                                                        \
  case M::tag:                                                                        \
    if (n != M::length) [[unlikely]] return fail(Fault::bad_length);                  \
    if (!detail::typed_bytes_ok<M>(p, f)) [[unlikely]] return fail(f);                \
    if (!consume(detail::Access::make<M>(p))) [[unlikely]] return fail(Fault::rejected); \
    break;
      COLLIMATE_WIRE_MESSAGES(COLLIMATE_WIRE_CASE)
#undef COLLIMATE_WIRE_CASE
      default:
        return fail(Fault::unknown_tag);
    }
    off += 2 + n;
    ++frame;
  }
  return frame;
}

// The handler contract every book rung implements; false = semantic failure.
template <class B>
concept Book = requires(B& b, u16 loc, u64 ref, Side s, u32 n, u32 px, u64 match, bool printable) {
  { b.add(loc, ref, s, n, px) } -> std::same_as<bool>;
  { b.exec(loc, ref, n, match) } -> std::same_as<bool>;
  { b.exec_px(loc, ref, n, match, px, printable) } -> std::same_as<bool>;
  { b.cancel(loc, ref, n) } -> std::same_as<bool>;
  { b.del(loc, ref) } -> std::same_as<bool>;
  { b.replace(loc, ref, ref, n, px) } -> std::same_as<bool>;
};

template <Book B>
bool project(B& b, const AddOrder& m) {
  return b.add(m.locate(), m.ref(), m.side(), m.shares(), m.price());
}
template <Book B>
bool project(B& b, const AddOrderMpid& m) {
  return b.add(m.locate(), m.ref(), m.side(), m.shares(), m.price());
}
template <Book B>
bool project(B& b, const OrderExecuted& m) {
  return b.exec(m.locate(), m.ref(), m.shares(), m.match());
}
template <Book B>
bool project(B& b, const OrderExecutedPrice& m) {
  return b.exec_px(m.locate(), m.ref(), m.shares(), m.match(), m.price(), m.printable());
}
template <Book B>
bool project(B& b, const OrderCancel& m) {
  return b.cancel(m.locate(), m.ref(), m.shares());
}
template <Book B>
bool project(B& b, const OrderDelete& m) {
  return b.del(m.locate(), m.ref());
}
template <Book B>
bool project(B& b, const OrderReplace& m) {
  return b.replace(m.locate(), m.ref(), m.new_ref(), m.shares(), m.price());
}

template <class M>
concept BookMessage = std::same_as<M, AddOrder> || std::same_as<M, AddOrderMpid> || std::same_as<M, OrderExecuted> ||
                      std::same_as<M, OrderExecutedPrice> || std::same_as<M, OrderCancel> ||
                      std::same_as<M, OrderDelete> || std::same_as<M, OrderReplace>;

// A, F, E, C, X, D, U drive the book's handlers; every other message goes to
// `audit` (a callable taking the remaining views and returning bool).
template <Book B, class Audit>
auto book_consumer(B& book, Audit& audit) {
  return [&book, &audit]<class M>(const M& m) -> bool {
    if constexpr (BookMessage<M>)
      return project(book, m);
    else
      return audit(m);
  };
}

}  // namespace collimate::wire
