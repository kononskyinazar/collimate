#include <limits>

#include "book_fixture.hpp"

using namespace fixture;

static constexpr u32 kMax = std::numeric_limits<u32>::max();

// Two live orders on locate 1 of a 4-locate book.
static Book seeded() {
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

static const Case kCases[] = {
    {"A locate out of range", [](Book& b) { return b.add(4, 300, Side::Bid, 5, 49'900); }, &Violations::bad_locate},
    {"A zero qty", [](Book& b) { return b.add(1, 300, Side::Bid, 0, 49'900); }, &Violations::zero_qty},
    {"A duplicate live ref", [](Book& b) { return b.add(2, 100, Side::Ask, 5, 1); }, &Violations::duplicate_ref},
    {"A level total overflow", [](Book& b) { return b.add(1, 300, Side::Bid, kMax - 9, 50'000); }, &Violations::level_overflow},
    {"E locate out of range", [](Book& b) { return b.exec(9, 100, 1, 7); }, &Violations::bad_locate},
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
    {"D locate out of range", [](Book& b) { return b.del(0xFFFF, 100); }, &Violations::bad_locate},
    {"D unknown ref", [](Book& b) { return b.del(1, 999); }, &Violations::unknown_ref},
    {"D wrong locate", [](Book& b) { return b.del(3, 100); }, &Violations::wrong_locate},
    {"U locate out of range", [](Book& b) { return b.replace(4, 100, 200, 5, 50'000); }, &Violations::bad_locate},
    {"U unknown old ref", [](Book& b) { return b.replace(1, 999, 200, 5, 50'000); }, &Violations::unknown_ref},
    {"U wrong locate", [](Book& b) { return b.replace(2, 100, 200, 5, 50'000); }, &Violations::wrong_locate},
    {"U zero qty", [](Book& b) { return b.replace(1, 100, 200, 0, 50'000); }, &Violations::zero_qty},
    {"U new ref live", [](Book& b) { return b.replace(1, 100, 101, 5, 50'000); }, &Violations::duplicate_ref},
    {"U new ref is the old ref", [](Book& b) { return b.replace(1, 100, 100, 5, 50'000); }, &Violations::duplicate_ref},
    {"U level total overflow, same price", [](Book& b) { return b.replace(1, 101, 201, 11, 50'100); },
     &Violations::level_overflow, [](Book& b) { return b.add(1, 200, Side::Ask, kMax - 10, 50'100); }},
    {"U level total overflow, new price", [](Book& b) { return b.replace(1, 100, 201, 11, 49'000); },
     &Violations::level_overflow, [](Book& b) { return b.add(1, 200, Side::Bid, kMax - 10, 49'000); }},
};

static void every_rejection_is_counted_and_leaves_the_book_unchanged() {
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
    if (b.violations().*c.counter != 1 || b.violations().total() != 1) std::fprintf(stderr, "miscounted: %s\n", c.name);
    CHECK_EQ(b.violations().*c.counter, u64{1});
    CHECK_EQ(b.violations().total(), u64{1});
    settled(b);
    CHECK(rows(b) == before_rows);
    CHECK_EQ(b.sink().digest.value(), before_digest);
    CHECK(b.shares() == before_flow);
    CHECK_EQ(b.sink().deltas.size(), before_deltas);
    CHECK(b.sink().fills.empty());
  }
}

static void level_total_boundary_is_u32_max() {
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

static void book_keeps_working_after_a_rejection() {
  Book b = seeded();
  CHECK(!b.exec(1, 100, 11, 7));
  CHECK(!b.del(1, 999));
  CHECK(b.exec(1, 100, 10, 8));
  CHECK(b.replace(1, 101, 102, 3, 50'200));
  CHECK(b.top(1, Side::Ask) == (Top{50'200, 3}));
  CHECK(b.top(1, Side::Bid) == Top{});
  CHECK((b.violations() == Violations{.unknown_ref = 1, .bad_shares = 1}));
  settled(b);
}

static void queries_on_absent_state_read_as_zero() {
  Book b = seeded();
  CHECK(b.top(4, Side::Bid) == Top{});
  CHECK(b.top(0xFFFF, Side::Ask) == Top{});
  CHECK(b.level(4, Side::Bid, 50'000) == LevelView{});
  CHECK(b.level(1, Side::Bid, 1) == LevelView{});
  CHECK(b.links(999) == Links{});
  CHECK(!b.live(999));
  std::size_t visited = 0;
  b.walk(0xFFFF, Side::Bid, [&](const OrderRow&) { ++visited; });
  CHECK_EQ(visited, std::size_t{0});
}

int main() {
  every_rejection_is_counted_and_leaves_the_book_unchanged();
  level_total_boundary_is_u32_max();
  book_keeps_working_after_a_rejection();
  queries_on_absent_state_read_as_zero();
}
