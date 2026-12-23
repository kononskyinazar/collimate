#include <type_traits>
#include <utility>

#include "book_fixture.hpp"

using namespace fixture;
using V = std::vector<u64>;

static constexpr u16 L = 2;

static void add_with_newest_ref_appends_at_tail() {
  Book b(4);
  CHECK(b.add(L, 10, Side::Bid, 100, 5000));
  CHECK(b.add(L, 11, Side::Bid, 200, 5000));
  CHECK(b.add(L, 12, Side::Bid, 300, 5000));
  settled(b);
  CHECK(queue_at(b, L, Side::Bid, 5000) == (V{10, 11, 12}));
  CHECK(b.level(L, Side::Bid, 5000) == (LevelView{600, 10, 12}));
  CHECK(b.links(10) == (Links{0, 11, 5000, L, Side::Bid, true}));
  CHECK(b.links(11) == (Links{10, 12, 5000, L, Side::Bid, true}));
  CHECK(b.links(12) == (Links{11, 0, 5000, L, Side::Bid, true}));
  CHECK(b.sink().deltas.back() == (Delta{12, 5000, 0, 300, L, Side::Bid}));
  CHECK(b.sink().fills.empty());
  CHECK_EQ(b.live_orders(), std::size_t{3});
}

static void top_is_best_price_per_side_and_locate() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 10, 4900));
  CHECK(b.add(L, 2, Side::Bid, 20, 5000));
  CHECK(b.add(L, 3, Side::Bid, 30, 5000));
  CHECK(b.add(L, 4, Side::Ask, 40, 5200));
  CHECK(b.add(L, 5, Side::Ask, 50, 5100));
  CHECK(b.add(3, 6, Side::Ask, 60, 9999));
  settled(b);
  CHECK(b.top(L, Side::Bid) == (Top{5000, 50}));
  CHECK(b.top(L, Side::Ask) == (Top{5100, 50}));
  CHECK(b.top(3, Side::Ask) == (Top{9999, 60}));
  CHECK(b.top(3, Side::Bid) == (Top{0, 0}));
  CHECK(b.top(0, Side::Bid) == (Top{0, 0}));
  std::vector<OrderRow> bids;
  b.walk(L, Side::Bid, [&](const OrderRow& r) { bids.push_back(r); });
  CHECK(bids == (std::vector<OrderRow>{{L, Side::Bid, 5000, 2, 20}, {L, Side::Bid, 5000, 3, 30}, {L, Side::Bid, 4900, 1, 10}}));
}

static void crossed_book_is_accepted() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 10, 10100));
  CHECK(b.add(L, 2, Side::Ask, 20, 10000));
  CHECK(b.add(L, 3, Side::Ask, 30, 10100));
  settled(b);
  CHECK(b.top(L, Side::Bid) == (Top{10100, 10}));
  CHECK(b.top(L, Side::Ask) == (Top{10000, 20}));
  CHECK(b.level(L, Side::Bid, 10100) == (LevelView{10, 1, 1}));
  CHECK(b.level(L, Side::Ask, 10100) == (LevelView{30, 3, 3}));
}

static void exec_partial_fills_at_resting_price_and_keeps_position() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Ask, 100, 7000));
  CHECK(b.add(L, 2, Side::Ask, 100, 7000));
  CHECK(b.exec(L, 1, 40, 900));
  settled(b);
  CHECK(b.sink().fills.back() == (Fill{1, 900, 40, 7000, L, Side::Ask, true}));
  CHECK(b.sink().deltas.back() == (Delta{1, 7000, 100, 60, L, Side::Ask}));
  CHECK(queue_at(b, L, Side::Ask, 7000) == (V{1, 2}));
  CHECK(b.level(L, Side::Ask, 7000) == (LevelView{160, 1, 2}));
  CHECK_EQ(b.shares().executed, u64{40});
}

static void exec_total_removes_and_relinks() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Ask, 100, 7000));
  CHECK(b.add(L, 2, Side::Ask, 100, 7000));
  CHECK(b.add(L, 3, Side::Ask, 100, 7000));
  CHECK(b.exec(L, 2, 100, 901));
  settled(b);
  CHECK(!b.live(2));
  CHECK(b.links(2) == Links{});
  CHECK(b.links(1) == (Links{0, 3, 7000, L, Side::Ask, true}));
  CHECK(b.links(3) == (Links{1, 0, 7000, L, Side::Ask, true}));
  CHECK(b.sink().deltas.back() == (Delta{2, 7000, 100, 0, L, Side::Ask}));
  CHECK(b.exec(L, 1, 100, 902));
  CHECK(b.level(L, Side::Ask, 7000) == (LevelView{100, 3, 3}));
  settled(b);
}

static void exec_px_fills_at_message_price_and_keeps_position() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 100, 6000));
  CHECK(b.add(L, 2, Side::Bid, 100, 6000));
  CHECK(b.add(L, 3, Side::Bid, 100, 6000));
  CHECK(b.exec_px(L, 2, 30, 77, 6123, false));
  settled(b);
  CHECK(b.sink().fills.back() == (Fill{2, 77, 30, 6123, L, Side::Bid, false}));
  CHECK(b.sink().deltas.back() == (Delta{2, 6000, 100, 70, L, Side::Bid}));
  CHECK(b.exec_px(L, 2, 10, 78, 5999, true));
  CHECK(b.sink().fills.back() == (Fill{2, 78, 10, 5999, L, Side::Bid, true}));
  CHECK(queue_at(b, L, Side::Bid, 6000) == (V{1, 2, 3}));
  CHECK(b.links(2) == (Links{1, 3, 6000, L, Side::Bid, true}));
  CHECK(b.level(L, Side::Bid, 6000) == (LevelView{260, 1, 3}));
  CHECK(b.level(L, Side::Bid, 6123) == LevelView{});
  CHECK_EQ(b.shares().executed_px, u64{40});
  CHECK(b.exec_px(L, 2, 60, 79, 1, true));
  CHECK(!b.live(2));
  settled(b);
}

static void cancel_reduces_and_to_zero_removes() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Ask, 50, 8000));
  CHECK(b.add(L, 2, Side::Ask, 50, 8000));
  CHECK(b.cancel(L, 1, 20));
  settled(b);
  CHECK(b.sink().deltas.back() == (Delta{1, 8000, 50, 30, L, Side::Ask}));
  CHECK(queue_at(b, L, Side::Ask, 8000) == (V{1, 2}));
  CHECK(b.sink().fills.empty());
  CHECK(b.cancel(L, 1, 30));
  settled(b);
  CHECK(!b.live(1));
  CHECK(b.level(L, Side::Ask, 8000) == (LevelView{50, 2, 2}));
  CHECK_EQ(b.shares().cancelled, u64{50});
}

static void delete_removes_middle_and_relinks() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 5, 3000));
  CHECK(b.add(L, 2, Side::Bid, 6, 3000));
  CHECK(b.add(L, 3, Side::Bid, 7, 3000));
  CHECK(b.exec(L, 2, 2, 1));
  CHECK(b.del(L, 2));
  settled(b);
  CHECK(b.sink().deltas.back() == (Delta{2, 3000, 4, 0, L, Side::Bid}));
  CHECK(b.links(1) == (Links{0, 3, 3000, L, Side::Bid, true}));
  CHECK(b.links(3) == (Links{1, 0, 3000, L, Side::Bid, true}));
  CHECK_EQ(b.shares().deleted, u64{4});
}

static void empty_level_is_collected_and_top_falls_through() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 10, 5000));
  CHECK(b.add(L, 2, Side::Bid, 20, 4900));
  CHECK(b.del(L, 1));
  settled(b);
  CHECK(b.level(L, Side::Bid, 5000) == LevelView{});
  CHECK(b.top(L, Side::Bid) == (Top{4900, 20}));
  CHECK(queue_at(b, L, Side::Bid, 5000).empty());
  CHECK(b.exec(L, 2, 20, 3));
  settled(b);
  CHECK(b.top(L, Side::Bid) == Top{});
  CHECK(rows(b).empty());
  CHECK(b.add(L, 3, Side::Bid, 1, 5000));
  CHECK(b.level(L, Side::Bid, 5000) == (LevelView{1, 3, 3}));
}

static void replace_same_price_with_newest_ref_goes_to_tail() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Ask, 100, 9000));
  CHECK(b.add(L, 2, Side::Ask, 200, 9000));
  CHECK(b.replace(L, 1, 50, 300, 9000));
  settled(b);
  CHECK(!b.live(1));
  CHECK(queue_at(b, L, Side::Ask, 9000) == (V{2, 50}));
  CHECK(b.level(L, Side::Ask, 9000) == (LevelView{500, 2, 50}));
  CHECK(b.links(50) == (Links{2, 0, 9000, L, Side::Ask, true}));
  const auto& d = b.sink().deltas;
  CHECK(d[d.size() - 2] == (Delta{1, 9000, 100, 0, L, Side::Ask}));
  CHECK(d[d.size() - 1] == (Delta{50, 9000, 0, 300, L, Side::Ask}));
  CHECK_EQ(b.shares().replaced, u64{100});
  CHECK(b.sink().fills.empty());
}

static void replace_sole_order_at_same_price_keeps_the_level() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 100, 9000));
  CHECK(b.replace(L, 1, 2, 40, 9000));
  settled(b);
  CHECK(b.level(L, Side::Bid, 9000) == (LevelView{40, 2, 2}));
  CHECK(b.top(L, Side::Bid) == (Top{9000, 40}));
}

static void replace_to_new_price_inherits_side_and_locate() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Ask, 100, 9000));
  CHECK(b.add(L, 2, Side::Ask, 100, 9100));
  CHECK(b.add(L, 3, Side::Bid, 100, 8000));
  CHECK(b.replace(L, 1, 60, 70, 9100));
  settled(b);
  CHECK(b.level(L, Side::Ask, 9000) == LevelView{});
  CHECK(queue_at(b, L, Side::Ask, 9100) == (V{2, 60}));
  CHECK(b.top(L, Side::Ask) == (Top{9100, 170}));
  CHECK(b.replace(L, 60, 61, 5, 7000));
  settled(b);
  CHECK(b.links(61) == (Links{0, 0, 7000, L, Side::Ask, true}));
  CHECK(b.top(L, Side::Ask) == (Top{7000, 5}));
  CHECK(b.top(L, Side::Bid) == (Top{8000, 100}));
}

// Priority is the ref, so the same ref goes back to the same place.
static void replace_onto_same_ref_is_remove_then_add() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 100, 5000));
  CHECK(b.add(L, 2, Side::Bid, 100, 5000));
  CHECK(b.replace(L, 1, 1, 30, 5000));
  settled(b);
  CHECK(queue_at(b, L, Side::Bid, 5000) == (V{1, 2}));
  CHECK(b.level(L, Side::Bid, 5000) == (LevelView{130, 1, 2}));
  CHECK_EQ(b.shares().replaced, u64{100});
}

static void add_with_older_ref_lands_mid_queue() {
  Book b(4);
  CHECK(b.add(L, 10, Side::Ask, 100, 5000));
  CHECK(b.add(L, 20, Side::Ask, 100, 5000));
  CHECK(b.add(L, 30, Side::Ask, 100, 5000));
  CHECK(b.add(L, 15, Side::Ask, 7, 5000));
  settled(b);
  CHECK(queue_at(b, L, Side::Ask, 5000) == (V{10, 15, 20, 30}));
  CHECK(b.level(L, Side::Ask, 5000) == (LevelView{307, 10, 30}));
  CHECK(b.links(15) == (Links{10, 20, 5000, L, Side::Ask, true}));
  CHECK(b.links(10) == (Links{0, 15, 5000, L, Side::Ask, true}));
  CHECK(b.links(20) == (Links{15, 30, 5000, L, Side::Ask, true}));
  CHECK(b.sink().deltas.back() == (Delta{15, 5000, 0, 7, L, Side::Ask}));
  CHECK(b.add(L, 25, Side::Ask, 1, 5000));
  CHECK(queue_at(b, L, Side::Ask, 5000) == (V{10, 15, 20, 25, 30}));
  settled(b);
}

static void add_with_oldest_ref_lands_at_head() {
  Book b(4);
  CHECK(b.add(L, 10, Side::Bid, 100, 5000));
  CHECK(b.add(L, 20, Side::Bid, 100, 5000));
  CHECK(b.add(L, 5, Side::Bid, 50, 5000));
  settled(b);
  CHECK(queue_at(b, L, Side::Bid, 5000) == (V{5, 10, 20}));
  CHECK(b.level(L, Side::Bid, 5000) == (LevelView{250, 5, 20}));
  CHECK(b.links(5) == (Links{0, 10, 5000, L, Side::Bid, true}));
  CHECK(b.top(L, Side::Bid) == (Top{5000, 250}));
  CHECK(b.add(L, 4, Side::Bid, 1, 4900));
  CHECK(b.level(L, Side::Bid, 4900) == (LevelView{1, 4, 4}));
  settled(b);
}

static void replace_to_ref_older_than_tail_lands_by_ref() {
  Book b(4);
  CHECK(b.add(L, 10, Side::Ask, 100, 9000));
  CHECK(b.add(L, 30, Side::Ask, 100, 9000));
  CHECK(b.add(L, 40, Side::Ask, 100, 9100));
  CHECK(b.replace(L, 40, 20, 60, 9000));
  settled(b);
  CHECK(b.level(L, Side::Ask, 9100) == LevelView{});
  CHECK(queue_at(b, L, Side::Ask, 9000) == (V{10, 20, 30}));
  CHECK(b.links(20) == (Links{10, 30, 9000, L, Side::Ask, true}));
  CHECK(b.replace(L, 30, 5, 1, 9000));
  settled(b);
  CHECK(queue_at(b, L, Side::Ask, 9000) == (V{5, 10, 20}));
  CHECK(b.level(L, Side::Ask, 9000) == (LevelView{161, 5, 20}));
  CHECK_EQ(b.shares().replaced, u64{200});
}

static void exec_at_head_follows_ref_priority() {
  Book b(4);
  b.set_continuous_trading(true);
  CHECK(b.add(L, 10, Side::Bid, 100, 5000));
  CHECK(b.add(L, 20, Side::Bid, 100, 5000));
  CHECK(b.add(L, 5, Side::Bid, 100, 5000));
  CHECK(b.exec(L, 10, 1, 1));
  CHECK(b.exec_model() == (ExecModel{1, 0}));
  CHECK(b.exec(L, 5, 100, 2));
  CHECK(b.exec_model() == (ExecModel{2, 1}));
  CHECK(b.add(L, 15, Side::Bid, 100, 5000));
  CHECK(b.exec(L, 10, 99, 3));
  CHECK(b.exec_model() == (ExecModel{3, 2}));
  CHECK(b.exec(L, 15, 100, 4));
  CHECK(b.exec_model() == (ExecModel{4, 3}));
  settled(b);
}

static void dead_ref_may_be_added_again() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 100, 5000));
  CHECK(b.del(L, 1));
  CHECK(b.add(L, 1, Side::Ask, 7, 5100));
  settled(b);
  CHECK(b.links(1) == (Links{0, 0, 5100, L, Side::Ask, true}));
  CHECK_EQ(b.violations().total(), u64{0});
}

static void nothing_moves_forward() {
  Book b(4);
  for (u64 r = 1; r <= 4; ++r) CHECK(b.add(L, r, Side::Ask, 100, 4000));
  CHECK(b.exec(L, 1, 10, 1));
  CHECK(b.exec_px(L, 2, 10, 2, 4100, true));
  CHECK(b.cancel(L, 3, 10));
  CHECK(queue_at(b, L, Side::Ask, 4000) == (V{1, 2, 3, 4}));
  CHECK(b.replace(L, 1, 5, 100, 4000));
  CHECK(queue_at(b, L, Side::Ask, 4000) == (V{2, 3, 4, 5}));
  CHECK(b.replace(L, 4, 6, 1, 4000));
  CHECK(queue_at(b, L, Side::Ask, 4000) == (V{2, 3, 5, 6}));
  settled(b);
}

static void exec_at_head_counts_only_continuous_e_on_the_head() {
  Book b(4);
  for (u64 r = 1; r <= 3; ++r) CHECK(b.add(L, r, Side::Bid, 100, 5000));
  CHECK(b.exec(L, 1, 10, 1));
  CHECK(b.exec_model() == ExecModel{});

  b.set_continuous_trading(true);
  CHECK(b.exec(L, 1, 10, 2));
  CHECK(b.exec_model() == (ExecModel{1, 1}));
  CHECK(b.exec(L, 2, 10, 3));
  CHECK(b.exec_model() == (ExecModel{2, 1}));
  CHECK(b.exec_px(L, 1, 10, 4, 5000, true));
  CHECK(b.exec_model() == (ExecModel{2, 1}));
  CHECK(!b.exec(L, 1, 1000, 5));
  CHECK(b.exec_model() == (ExecModel{2, 1}));
  CHECK(b.exec(L, 1, 70, 6));
  CHECK(b.exec_model() == (ExecModel{3, 2}));
  CHECK(b.exec(L, 2, 1, 7));
  CHECK(b.exec_model() == (ExecModel{4, 3}));

  b.set_continuous_trading(false);
  CHECK(b.exec(L, 2, 1, 8));
  CHECK(b.exec_model() == (ExecModel{4, 3}));
  settled(b);
}

static void reconciliation_tracks_every_flow() {
  Book b(4);
  CHECK(b.add(L, 1, Side::Bid, 100, 5000));
  CHECK(b.add(L, 2, Side::Ask, 100, 5100));
  CHECK(b.add(L, 3, Side::Ask, 100, 5100));
  CHECK(b.exec(L, 1, 10, 1));
  CHECK(b.exec_px(L, 1, 20, 2, 4999, true));
  CHECK(b.cancel(L, 1, 30));
  CHECK(b.del(L, 1));
  CHECK(b.replace(L, 2, 4, 55, 5200));
  CHECK(b.shares() == (ShareFlow{355, 10, 20, 30, 40, 100}));
  CHECK_EQ(b.live_shares(), u64{155});
  settled(b);
}

static_assert(!std::is_copy_constructible_v<Book> && !std::is_copy_assignable_v<Book>);
static_assert(std::is_move_constructible_v<Book> && std::is_move_assignable_v<Book>);

static void moved_book_keeps_its_orders_reachable() {
  Book a(4);
  CHECK(a.add(L, 1, Side::Bid, 100, 5000));
  CHECK(a.add(L, 2, Side::Bid, 100, 5000));
  Book b(std::move(a));
  CHECK(b.exec(L, 1, 100, 7));
  Book c(1);
  c = std::move(b);
  CHECK(c.replace(L, 2, 3, 50, 5100));
  settled(c);
  CHECK(c.top(L, Side::Bid) == (Top{5100, 50}));
  CHECK_EQ(c.live_orders(), std::size_t{1});
}

int main() {
  add_with_newest_ref_appends_at_tail();
  top_is_best_price_per_side_and_locate();
  crossed_book_is_accepted();
  exec_partial_fills_at_resting_price_and_keeps_position();
  exec_total_removes_and_relinks();
  exec_px_fills_at_message_price_and_keeps_position();
  cancel_reduces_and_to_zero_removes();
  delete_removes_middle_and_relinks();
  empty_level_is_collected_and_top_falls_through();
  replace_same_price_with_newest_ref_goes_to_tail();
  replace_sole_order_at_same_price_keeps_the_level();
  replace_to_new_price_inherits_side_and_locate();
  replace_onto_same_ref_is_remove_then_add();
  add_with_older_ref_lands_mid_queue();
  add_with_oldest_ref_lands_at_head();
  replace_to_ref_older_than_tail_lands_by_ref();
  exec_at_head_follows_ref_priority();
  dead_ref_may_be_added_again();
  nothing_moves_forward();
  exec_at_head_counts_only_continuous_e_on_the_head();
  reconciliation_tracks_every_flow();
  moved_book_keeps_its_orders_reachable();
}
