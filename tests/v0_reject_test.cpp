#include "book_fixture.hpp"

using namespace fixture;

namespace {

constexpr u32 kMax = ~u32(0);

Book seeded() {
  Book b(4);
  CHECK(b.add(1, 100, Side::Bid, 10, 50'000));
  CHECK(b.add(1, 101, Side::Ask, 10, 50'100));
  return b;
}

struct Case {
  const char* name;
  bool (*run)(Book&);
  u64 Violations::*counter;
  bool (*setup)(Book&) = [](Book&) { return true; };
};

const Case kCases[] = {
    {"A bad locate", [](Book& b) { return b.add(4, 300, Side::Bid, 5, 49'900); }, &Violations::bad_locate},
    {"A zero qty", [](Book& b) { return b.add(1, 300, Side::Bid, 0, 49'900); }, &Violations::zero_qty},
    {"A dup ref", [](Book& b) { return b.add(2, 100, Side::Ask, 5, 1); }, &Violations::duplicate_ref},
    {"A overflow", [](Book& b) { return b.add(1, 300, Side::Bid, kMax - 9, 50'000); }, &Violations::level_overflow},
    {"E bad locate", [](Book& b) { return b.exec(9, 100, 1, 7); }, &Violations::bad_locate},
    {"E unknown ref", [](Book& b) { return b.exec(1, 999, 1, 7); }, &Violations::unknown_ref},
    {"E wrong locate", [](Book& b) { return b.exec(2, 100, 1, 7); }, &Violations::wrong_locate},
    {"E zero shares", [](Book& b) { return b.exec(1, 100, 0, 7); }, &Violations::bad_shares},
    {"E over-exec", [](Book& b) { return b.exec(1, 100, 11, 7); }, &Violations::bad_shares},
    {"C unknown ref", [](Book& b) { return b.exec_px(1, 999, 1, 7, 1, true); }, &Violations::unknown_ref},
    {"C wrong locate", [](Book& b) { return b.exec_px(3, 101, 1, 7, 1, true); }, &Violations::wrong_locate},
    {"C zero shares", [](Book& b) { return b.exec_px(1, 100, 0, 7, 1, false); }, &Violations::bad_shares},
    {"C over-exec", [](Book& b) { return b.exec_px(1, 100, 11, 7, 1, true); }, &Violations::bad_shares},
    {"X unknown ref", [](Book& b) { return b.cancel(1, 999, 1); }, &Violations::unknown_ref},
    {"X wrong locate", [](Book& b) { return b.cancel(0, 101, 1); }, &Violations::wrong_locate},
    {"X zero shares", [](Book& b) { return b.cancel(1, 101, 0); }, &Violations::bad_shares},
    {"X over-cancel", [](Book& b) { return b.cancel(1, 101, 11); }, &Violations::bad_shares},
    {"X max shares", [](Book& b) { return b.cancel(1, 101, kMax); }, &Violations::bad_shares},
    {"D bad locate", [](Book& b) { return b.del(0xFFFF, 100); }, &Violations::bad_locate},
    {"D unknown ref", [](Book& b) { return b.del(1, 999); }, &Violations::unknown_ref},
    {"D wrong locate", [](Book& b) { return b.del(3, 100); }, &Violations::wrong_locate},
    {"U bad locate", [](Book& b) { return b.replace(4, 100, 200, 5, 50'000); }, &Violations::bad_locate},
    {"U unknown ref", [](Book& b) { return b.replace(1, 999, 200, 5, 50'000); }, &Violations::unknown_ref},
    {"U wrong locate", [](Book& b) { return b.replace(2, 100, 200, 5, 50'000); }, &Violations::wrong_locate},
    {"U zero qty", [](Book& b) { return b.replace(1, 100, 200, 0, 50'000); }, &Violations::zero_qty},
    {"U new ref live", [](Book& b) { return b.replace(1, 100, 101, 5, 50'000); }, &Violations::duplicate_ref},
    {"U new == old", [](Book& b) { return b.replace(1, 100, 100, 5, 50'000); }, &Violations::duplicate_ref},
    {"U overflow same px", [](Book& b) { return b.replace(1, 101, 201, 11, 50'100); }, &Violations::level_overflow,
     [](Book& b) { return b.add(1, 200, Side::Ask, kMax - 10, 50'100); }},
    {"U overflow new px", [](Book& b) { return b.replace(1, 100, 201, 11, 49'000); }, &Violations::level_overflow,
     [](Book& b) { return b.add(1, 200, Side::Bid, kMax - 10, 49'000); }},
};

}  // namespace

int main() {
  for (const Case& c : kCases) {
    Book b = seeded();
    CHECK(c.setup(b));
    const auto before_rows = rows(b);
    const u64 before_digest = b.sink().digest.value();
    const ShareFlow before_flow = b.shares();
    const std::size_t before_deltas = b.sink().deltas.size();
    const bool accepted = c.run(b);
    if (accepted) std::fprintf(stderr, "accepted: %s\n", c.name);
    CHECK(!accepted);
    if (b.violations().*c.counter != 1 || b.violations().total() != 1)
      std::fprintf(stderr, "miscounted: %s\n", c.name);
    CHECK_EQ(b.violations().*c.counter, u64{1});
    CHECK_EQ(b.violations().total(), u64{1});
    settled(b);
    CHECK(rows(b) == before_rows);
    CHECK_EQ(b.sink().digest.value(), before_digest);
    CHECK(b.shares() == before_flow);
    CHECK_EQ(b.sink().deltas.size(), before_deltas);
    CHECK(b.sink().fills.empty());
  }

  // Level total boundary is u32 max, including same-price U.
  {
    Book b(1);
    CHECK(b.add(0, 1, Side::Bid, kMax - 1, 100));
    CHECK(b.add(0, 2, Side::Bid, 1, 100));
    CHECK(b.level(0, Side::Bid, 100) == (LevelView{kMax, 1, 2}));
    CHECK(!b.add(0, 3, Side::Bid, 1, 100));
    CHECK(b.add(0, 3, Side::Ask, kMax, 100));
    CHECK(b.replace(0, 1, 4, kMax - 1, 100));
    CHECK(b.replace(0, 2, 5, 1, 100));
    CHECK(b.level(0, Side::Bid, 100) == (LevelView{kMax, 4, 5}));
    CHECK_EQ(b.violations().level_overflow, u64{1});
    settled(b);
  }

  // Book keeps working after rejections, and absent queries read as zero.
  {
    Book b = seeded();
    CHECK(b.top(4, Side::Bid) == Top{} && b.top(0xFFFF, Side::Ask) == Top{});
    CHECK(b.level(4, Side::Bid, 50'000) == LevelView{} && b.level(1, Side::Bid, 1) == LevelView{});
    CHECK(b.links(999) == Links{} && !b.live(999));
    std::size_t visited = 0;
    b.walk(0xFFFF, Side::Bid, [&](const OrderRow&) { ++visited; });
    CHECK_EQ(visited, std::size_t{0});

    CHECK(!b.exec(1, 100, 11, 7) && !b.del(1, 999));
    CHECK(b.exec(1, 100, 10, 8) && b.replace(1, 101, 102, 3, 50'200));
    CHECK(b.top(1, Side::Ask) == (Top{50'200, 3}) && b.top(1, Side::Bid) == Top{});
    CHECK((b.violations() == Violations{.unknown_ref = 1, .bad_shares = 1}));
    settled(b);
  }
}
