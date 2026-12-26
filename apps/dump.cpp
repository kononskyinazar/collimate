// dump: decoded messages or book snapshots as text, for scripts/crosscheck.py.
//   dump messages FILE TAGS LIMIT     one row per message with a tag in TAGS, first LIMIT frames
//   dump book FILE CUTS SYMBOLS       v3 before the first message at or after each cut
// CUTS are ascending nanoseconds since midnight. SYMBOLS are names, or * for all. Both are comma lists.
// The adapters in scripts/crosscheck/ print the same rows from other programs.
#include <algorithm>
#include <charconv>
#include <concepts>
#include <cstdio>
#include <cstdlib>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "collimate/fast_book.hpp"
#include "collimate/mapping.hpp"
#include "collimate/wire.hpp"

using namespace collimate;

namespace {

// Tab-separated rows in one buffer. printf is too slow for a day of messages.
class Rows {
 public:
  ~Rows() { flush(); }
  template <class... T>
  void row(const T&... fields) {
    if (buf_.size() > kFlushAt) flush();
    (put(fields), ...);
    buf_.back() = '\n';
  }

 private:
  static constexpr std::size_t kFlushAt = 1 << 20;
  void put(char c) { buf_ += c, buf_ += '\t'; }
  void put(std::string_view s) { buf_ += s, buf_ += '\t'; }
  void put(std::unsigned_integral auto x) {
    char digits[20];
    buf_.append(digits, std::to_chars(digits, digits + sizeof digits, x).ptr) += '\t';
  }
  void flush() {
    if (std::fwrite(buf_.data(), 1, buf_.size(), stdout) != buf_.size()) std::exit(1);
    buf_.clear();
  }
  std::string buf_;
};

using namespace wire;
constexpr char letter(Side s) { return s == Side::Bid ? 'B' : 'S'; }

// Every field after the header, in wire order.
auto fields(const SystemEvent& m) { return std::tuple(m.event_code()); }
auto fields(const StockDirectory& m) {
  return std::tuple(m.stock(), m.market_category(), m.financial_status(), m.round_lot_size(), m.round_lots_only(),
                    m.issue_classification(), m.issue_subtype(), m.authenticity(), m.short_sale_threshold(),
                    m.ipo_flag(), m.luld_tier(), m.etp_flag(), m.etp_leverage_factor(), m.inverse_indicator());
}
auto fields(const TradingAction& m) { return std::tuple(m.stock(), m.trading_state(), m.reserved(), m.reason()); }
auto fields(const RegSho& m) { return std::tuple(m.stock(), m.action()); }
auto fields(const ParticipantPosition& m) {
  return std::tuple(m.mpid(), m.stock(), m.primary_market_maker(), m.market_maker_mode(), m.participant_state());
}
auto fields(const MwcbDecline& m) { return std::tuple(m.level1(), m.level2(), m.level3()); }
auto fields(const MwcbStatus& m) { return std::tuple(m.breached_level()); }
auto fields(const IpoQuotingPeriod& m) {
  return std::tuple(m.stock(), m.release_time(), m.release_qualifier(), m.price());
}
auto fields(const LuldCollar& m) {
  return std::tuple(m.stock(), m.reference_price(), m.upper_price(), m.lower_price(), m.extension());
}
auto fields(const OperationalHalt& m) { return std::tuple(m.stock(), m.market_code(), m.halt_action()); }
auto fields(const AddOrder& m) { return std::tuple(m.ref(), letter(m.side()), m.shares(), m.stock(), m.price()); }
auto fields(const AddOrderMpid& m) {
  return std::tuple(m.ref(), letter(m.side()), m.shares(), m.stock(), m.price(), m.attribution());
}
auto fields(const OrderExecuted& m) { return std::tuple(m.ref(), m.shares(), m.match()); }
auto fields(const OrderExecutedPrice& m) {
  return std::tuple(m.ref(), m.shares(), m.match(), m.printable() ? 'Y' : 'N', m.price());
}
auto fields(const OrderCancel& m) { return std::tuple(m.ref(), m.shares()); }
auto fields(const OrderDelete& m) { return std::tuple(m.ref()); }
auto fields(const OrderReplace& m) { return std::tuple(m.ref(), m.new_ref(), m.shares(), m.price()); }
auto fields(const Trade& m) {
  return std::tuple(m.ref(), letter(m.side()), m.shares(), m.stock(), m.price(), m.match());
}
auto fields(const CrossTrade& m) {
  return std::tuple(m.shares(), m.stock(), m.price(), m.match(), m.cross_type());
}
auto fields(const BrokenTrade& m) { return std::tuple(m.match()); }
auto fields(const Noii& m) {
  return std::tuple(m.paired_shares(), m.imbalance_shares(), m.imbalance_direction(), m.stock(), m.far_price(),
                    m.near_price(), m.reference_price(), m.cross_type(), m.price_variation());
}
auto fields(const RetailInterest& m) { return std::tuple(m.stock(), m.interest_flag()); }
auto fields(const DirectListing& m) {
  return std::tuple(m.stock(), m.open_eligibility(), m.min_price(), m.max_price(), m.near_price(), m.near_time(),
                    m.lower_collar(), m.upper_collar());
}

// scan() reports a consumer that has seen enough as a rejection.
int finish(const Result& r, bool stopped) {
  if (r || stopped) return 0;
  std::fprintf(stderr, "dump: stopped at frame %llu\n", static_cast<unsigned long long>(r.error().frame));
  return 1;
}

int dump_messages(Bytes bytes, std::string_view tags, u64 limit) {
  Rows out;
  u64 frame = 0;
  const Result r = scan(bytes, [&]<class M>(const M& m) {
    if (frame == limit) return false;
    if (tags.contains(M::tag))
      std::apply([&](const auto&... f) { out.row(frame, M::tag, m.locate(), m.tracking(), m.timestamp(), f...); },
                 fields(m));
    ++frame;
    return true;
  });
  return finish(r, frame == limit);
}

std::vector<std::string_view> split(std::string_view list) {
  std::vector<std::string_view> out;
  for (const auto part : std::views::split(list, ',')) out.emplace_back(part.begin(), part.end());
  return out;
}

int dump_book(Bytes bytes, const std::vector<u64>& cuts, const std::vector<std::string_view>& symbols) {
  Rows out;
  if (symbols.empty() || cuts.empty()) return 2;
  auto missing = symbols;
  if (symbols[0] == "*") missing.clear();
  V3Book<> book(kDayCaps);
  std::vector<char> wanted(kDayCaps.locates, symbols[0] == "*");
  u64 frame = 0;
  std::size_t cut = 0;

  // T: the cut, also for an empty book. L: price level. R: its orders, by ascending reference. Z: levels and orders of one symbol.
  auto snapshot = [&](u64 time) {
    out.row('T', frame, time);
    std::vector<OrderRow> level;
    u64 levels = 0, orders = 0;
    auto end_level = [&] {
      if (level.empty()) return;
      const OrderRow& o = level[0];
      u64 qty = 0;
      for (const OrderRow& x : level) qty += x.qty;
      if (qty != book.level(o.locate, o.side, o.price).qty) std::abort();
      out.row('L', frame, o.locate, letter(o.side), o.price, qty, level.size());
      for (const OrderRow& x : level) out.row('R', frame, x.locate, letter(x.side), x.price, x.ref, x.qty);
      ++levels;
      orders += level.size();
      level.clear();
    };
    auto end_symbol = [&](u16 loc) {
      end_level();
      if (levels) out.row('Z', frame, loc, levels, orders);
      levels = orders = 0;
    };
    u16 at = 0;
    book.walk([&](const OrderRow& o) {
      if (o.locate != at) end_symbol(std::exchange(at, o.locate));
      if (!wanted[o.locate]) return;
      if (!level.empty() && (level[0].side != o.side || level[0].price != o.price)) end_level();
      level.push_back(o);
    });
    end_symbol(at);
  };

  auto rest = [&]<class M>(const M& m) {
    if constexpr (std::same_as<M, StockDirectory>) {
      std::string_view name = m.stock();
      name = name.substr(0, name.find(' '));
      if (m.locate() < wanted.size() && std::ranges::find(symbols, name) != symbols.end()) {
        wanted[m.locate()] = true;
        std::erase(missing, name);
      }
    }
    return true;
  };
  auto apply = book_consumer(book, rest);
  const Result r = scan(bytes, [&](const auto& m) {
    for (; cut < cuts.size() && m.timestamp() >= cuts[cut]; ++cut) snapshot(cuts[cut]);
    if (cut == cuts.size()) return false;
    ++frame;
    return apply(m);
  });
  const bool stopped = cut == cuts.size();
  if (finish(r, stopped)) return 1;
  if (!stopped) return std::fputs("dump: EOF before requested cut\n", stderr), 1;
  if (!missing.empty()) return std::fputs("dump: requested symbol missing from directory\n", stderr), 1;
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string_view mode = argc == 5 ? argv[1] : "";
  if (mode != "messages" && mode != "book") {
    std::fputs("usage: dump messages FILE TAGS LIMIT | dump book FILE CUTS SYMBOLS\n", stderr);
    return 2;
  }
  const Mapping map(argv[2]);
  map.sequential();
  if (mode == "messages") return dump_messages(map.bytes(), argv[3], std::strtoull(argv[4], nullptr, 10));
  std::vector<u64> cuts;
  for (const std::string_view c : split(argv[3])) cuts.push_back(std::strtoull(std::string(c).c_str(), nullptr, 10));
  return dump_book(map.bytes(), cuts, split(argv[4]));
}
