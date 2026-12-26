// export: one trading day of each symbol as a file of fixed-size records, for programs in other languages.
//   export FILE DIR SYMBOLS     writes DIR/SYMBOL.day for each name in the comma list
// docs/export-format.md defines the format. Files appear only after the whole input was read and every
// file was written without an error.
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstdio>
#include <filesystem>
#include <list>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "collimate/mapping.hpp"
#include "collimate/wire.hpp"

using namespace collimate;
using namespace wire;

namespace {

static_assert(std::endian::native == std::endian::little, "the format is little-endian");

struct Record {
  u64 time = 0;   // nanoseconds since midnight
  u64 frame = 0;  // position of the message in the raw file, from 0
  u64 ref = 0;
  u64 aux = 0;  // U: new reference. E, C, P, Q, B: match number
  u64 qty = 0;
  u32 price = 0;  // 1/10000 dollar
  char tag;
  char flag = 0;  // A, P: side. C: printable. Q: cross type. H: trading state. S: event code
  u16 zero = 0;
};
static_assert(sizeof(Record) == 48);

struct Header {
  std::array<char, 8> magic{'H', 'S', 'H', 'A', 'D', 'O', 'W', '1'};
  std::array<char, 8> symbol;  // padded with spaces
  u64 records = 0;
  u16 locate = 0;
  u16 record_size = sizeof(Record);
  u32 zero = 0;
};
static_assert(sizeof(Header) == 32);

constexpr char letter(Side s) { return s == Side::Bid ? 'B' : 'S'; }

Record record(const AddOrder& m) {
  return {.ref = m.ref(), .qty = m.shares(), .price = m.price(), .tag = 'A', .flag = letter(m.side())};
}
Record record(const AddOrderMpid& m) {
  return {.ref = m.ref(), .qty = m.shares(), .price = m.price(), .tag = 'A', .flag = letter(m.side())};
}
Record record(const OrderExecuted& m) {
  return {.ref = m.ref(), .aux = m.match(), .qty = m.shares(), .tag = 'E'};
}
Record record(const OrderExecutedPrice& m) {
  return {.ref = m.ref(), .aux = m.match(), .qty = m.shares(), .price = m.price(), .tag = 'C',
          .flag = m.printable() ? 'Y' : 'N'};
}
Record record(const OrderCancel& m) { return {.ref = m.ref(), .qty = m.shares(), .tag = 'X'}; }
Record record(const OrderDelete& m) { return {.ref = m.ref(), .tag = 'D'}; }
Record record(const OrderReplace& m) {
  return {.ref = m.ref(), .aux = m.new_ref(), .qty = m.shares(), .price = m.price(), .tag = 'U'};
}
Record record(const Trade& m) {
  return {.aux = m.match(), .qty = m.shares(), .price = m.price(), .tag = 'P', .flag = letter(m.side())};
}
Record record(const CrossTrade& m) {
  return {.aux = m.match(), .qty = m.shares(), .price = m.price(), .tag = 'Q', .flag = m.cross_type()};
}
Record record(const BrokenTrade& m) { return {.aux = m.match(), .tag = 'B'}; }
Record record(const TradingAction& m) { return {.tag = 'H', .flag = m.trading_state()}; }
Record record(const SystemEvent& m) { return {.tag = 'S', .flag = m.event_code()}; }

struct Close {
  void operator()(std::FILE* f) const { std::fclose(f); }
};

// One symbol's file. Until publish() its name is SYMBOL.day.PID.tmp, so two runs never share one.
class Day {
 public:
  Day(const std::filesystem::path& dir, std::string_view symbol)
      : symbol_(symbol), path_(dir / (symbol_ + ".day")),
        tmp_(path_.string() + "." + std::to_string(::getpid()) + ".tmp") {
    header_.symbol.fill(' ');
    symbol.copy(header_.symbol.data(), header_.symbol.size());
    file_.reset(std::fopen(tmp_.c_str(), "wbx"));
    ours_ = file_ != nullptr;
    ok_ = file_ && std::fwrite(&header_, sizeof header_, 1, file_.get()) == 1;
  }
  Day(const Day&) = delete;
  Day& operator=(const Day&) = delete;
  ~Day() {
    if (!ours_) return;
    file_.reset();
    std::error_code ignored;
    std::filesystem::remove(tmp_, ignored);
  }

  const std::string& symbol() const { return symbol_; }
  std::string_view stock() const { return {header_.symbol.data(), header_.symbol.size()}; }
  bool ok() const { return ok_; }
  u16 locate() const { return header_.locate; }
  void set_locate(u16 locate) { header_.locate = locate; }

  bool write(const Record& r) {
    ++header_.records;
    return std::fwrite(&r, sizeof r, 1, file_.get()) == 1;
  }

  bool finish() {
    std::FILE* const f = file_.release();
    const bool written = std::fseek(f, 0, SEEK_SET) == 0 && std::fwrite(&header_, sizeof header_, 1, f) == 1;
    return std::fclose(f) == 0 && written;
  }
  bool publish() {
    std::error_code error;
    std::filesystem::rename(tmp_, path_, error);
    if (!error) ours_ = false;
    return !error;
  }

 private:
  std::string symbol_;
  std::filesystem::path path_, tmp_;
  std::unique_ptr<std::FILE, Close> file_;
  Header header_;
  bool ok_ = false;
  bool ours_ = false;  // tmp_ is this run's file
};

int fail(std::string_view what, std::string_view name = "") {
  std::fprintf(stderr, "export: %.*s%.*s\n", int(what.size()), what.data(), int(name.size()), name.data());
  return 1;
}

int run(Bytes bytes, const std::filesystem::path& dir, std::string_view symbols) {
  std::list<Day> days;
  for (const auto part : std::views::split(symbols, ',')) {
    const std::string_view name(part.begin(), part.end());
    // TINY.day and tiny.day can be the same file, and "TINY " is TINY in the raw file. Neither occurs.
    const bool odd = std::ranges::any_of(
        name, [](char c) { return c < '!' || c > '~' || c == '/' || (c >= 'a' && c <= 'z'); });
    if (name.empty() || name.size() > 8 || odd) return fail("bad symbol: ", name);
    for (const Day& d : days)
      if (d.symbol() == name) return fail("symbol given twice: ", name);
    if (!days.emplace_back(dir, name).ok()) return fail("cannot write the file of ", name);
  }
  if (days.empty()) return fail("no symbols");

  std::vector<std::string> stocks(1 << 16);  // by locate, 8 characters
  std::vector<Day*> by_locate(1 << 16);
  std::string_view why = "bad input";
  u64 frame = 0;
  auto reject = [&](std::string_view reason) { return why = reason, false; };

  auto put = [&](Day& day, const auto& m, u64 at) {
    Record r = record(m);
    r.time = m.timestamp();
    r.frame = at;
    // Consumers may hold these in 63-bit signed integers.
    if ((r.ref | r.aux | r.qty) >> 62 != 0) return reject("a number does not fit in 62 bits");
    return day.write(r) || reject("write failed");
  };
  const Result r = scan(bytes, [&]<class M>(const M& m) {
    const u64 at = frame++;
    if constexpr (std::same_as<M, StockDirectory>) {
      std::string& owner = stocks[m.locate()];
      if (m.locate() == 0 || m.stock().starts_with(' '))
        return reject("a directory entry without a symbol or locate code");
      if (!owner.empty() && owner != m.stock()) return reject("a locate code has two symbols");
      owner = m.stock();
      for (Day& d : days) {
        if (d.stock() != m.stock()) continue;
        if (d.locate() != 0 && d.locate() != m.locate()) return reject("a symbol has two locate codes");
        d.set_locate(m.locate());
        by_locate[m.locate()] = &d;
      }
    } else if constexpr (std::same_as<M, SystemEvent>) {
      for (Day& d : days)  // it concerns every symbol
        if (!put(d, m, at)) return false;
    } else if constexpr (requires { record(m); }) {
      const std::string& stock = stocks[m.locate()];
      if (stock.empty()) return reject("a message before the directory entry of its symbol");
      if constexpr (requires { m.stock(); })
        if (m.stock() != stock) return reject("a message with the locate code of another symbol");
      if (Day* const day = by_locate[m.locate()]) return put(*day, m, at);
    }
    return true;
  });
  if (!r) {
    std::fprintf(stderr, "export: %.*s at frame %llu\n", int(why.size()), why.data(),
                 static_cast<unsigned long long>(r.error().frame));
    return 1;
  }
  for (const Day& d : days)
    if (d.locate() == 0) return fail("symbol missing from directory: ", d.symbol());
  for (Day& d : days)
    if (!d.finish()) return fail("cannot write the file of ", d.symbol());
  for (Day& d : days)
    if (!d.publish()) return fail("cannot rename the file of ", d.symbol());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 4) {
    std::fputs("usage: export FILE DIR SYMBOLS\n", stderr);
    return 2;
  }
  const Mapping map(argv[1]);
  map.sequential();
  return run(map.bytes(), argv[2], argv[3]);
}
