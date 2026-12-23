#include <type_traits>
#include <utility>

#include "book_fixture.hpp"

using namespace fixture;
using V = std::vector<u64>;

namespace {

constexpr u16 L = 2;
constexpr Side B = Side::Bid, A = Side::Ask;

Book seed(Side s, u32 px, std::initializer_list<std::pair<u64, u32>> orders) {
  Book b(4);
  for (auto [ref, qty] : orders) CHECK(b.add(L, ref, s, qty, px));
  return b;
}

void add_priority_and_top() {
  // Tail append, mid-queue insert, head insert, and links.
  {
    Book b = seed(B, 5000, {{10, 100}, {20, 200}, {30, 300}});
    settled(b);
    CHECK(queue_at(b, L, B, 5000) == (V{10, 20, 30}));
    CHECK(b.level(L, B, 5000) == (LevelView{600, 10, 30}));
    CHECK(b.links(10) == (Links{0, 20, 5000, L, B, true}));
    CHECK(b.links(20) == (Links{10, 30, 5000, L, B, true}));
    CHECK(b.links(30) == (Links{20, 0, 5000, L, B, true}));
    CHECK(b.sink().deltas.back() == (Delta{30, 5000, 0, 300, L, B}) && b.sink().fills.empty());
    CHECK_EQ(b.live_orders(), std::size_t{3});

    CHECK(b.add(L, 15, B, 7, 5000) && b.add(L, 25, B, 1, 5000) && b.add(L, 5, B, 50, 5000));
    settled(b);
    CHECK(queue_at(b, L, B, 5000) == (V{5, 10, 15, 20, 25, 30}));
    CHECK(b.level(L, B, 5000) == (LevelView{658, 5, 30}));
    CHECK(b.links(5) == (Links{0, 10, 5000, L, B, true}));
    CHECK(b.links(15) == (Links{10, 20, 5000, L, B, true}));
    CHECK(b.sink().deltas.back() == (Delta{5, 5000, 0, 50, L, B}));
    CHECK(b.top(L, B) == (Top{5000, 658}));
  }

  // Best price per side/locate, bid walk order, and crossed books.
  {
    Book b(4);
    CHECK(b.add(L, 1, B, 10, 4900) && b.add(L, 2, B, 20, 5000) && b.add(L, 3, B, 30, 5000));
    CHECK(b.add(L, 4, A, 40, 5200) && b.add(L, 5, A, 50, 5100) && b.add(3, 6, A, 60, 9999));
    settled(b);
    CHECK(b.top(L, B) == (Top{5000, 50}) && b.top(L, A) == (Top{5100, 50}));
    CHECK(b.top(3, A) == (Top{9999, 60}) && b.top(3, B) == Top{} && b.top(0, B) == Top{});
    std::vector<OrderRow> bids;
    b.walk(L, B, [&](const OrderRow& r) { bids.push_back(r); });
    CHECK(bids == (std::vector<OrderRow>{{L, B, 5000, 2, 20}, {L, B, 5000, 3, 30}, {L, B, 4900, 1, 10}}));

    CHECK(b.add(L, 7, B, 10, 10100) && b.add(L, 8, A, 20, 5000) && b.add(L, 9, A, 30, 10100));
    settled(b);
    CHECK(b.top(L, B) == (Top{10100, 10}) && b.top(L, A) == (Top{5000, 20}));
    CHECK(b.level(L, B, 10100) == (LevelView{10, 7, 7}) && b.level(L, A, 10100) == (LevelView{30, 9, 9}));
  }

  // Dead ref can be reused.
  {
    Book b = seed(B, 5000, {{1, 100}});
    CHECK(b.del(L, 1) && b.add(L, 1, A, 7, 5100));
    settled(b);
    CHECK(b.links(1) == (Links{0, 0, 5100, L, A, true}) && b.violations().total() == 0);
  }
}

void exec_and_exec_px() {
  // Partial E fills at resting price, keeps position; total E removes and relinks.
  {
    Book b = seed(A, 7000, {{1, 100}, {2, 100}, {3, 100}});
    CHECK(b.exec(L, 1, 40, 900));
    settled(b);
    CHECK(b.sink().fills.back() == (Fill{1, 900, 40, 7000, L, A, true}));
    CHECK(b.sink().deltas.back() == (Delta{1, 7000, 100, 60, L, A}));
    CHECK(queue_at(b, L, A, 7000) == (V{1, 2, 3}));
    CHECK(b.level(L, A, 7000) == (LevelView{260, 1, 3}));
    CHECK_EQ(b.shares().executed, u64{40});

    CHECK(b.exec(L, 2, 100, 901));
    settled(b);
    CHECK(!b.live(2) && b.links(2) == Links{});
    CHECK(b.links(1) == (Links{0, 3, 7000, L, A, true}) && b.links(3) == (Links{1, 0, 7000, L, A, true}));
    CHECK(b.sink().deltas.back() == (Delta{2, 7000, 100, 0, L, A}));
    CHECK(b.exec(L, 1, 60, 902));
    CHECK(b.level(L, A, 7000) == (LevelView{100, 3, 3}));
    settled(b);
  }

  // C fills at message price with printable flag, keeps resting price and position.
  {
    Book b = seed(B, 6000, {{1, 100}, {2, 100}, {3, 100}});
    CHECK(b.exec_px(L, 2, 30, 77, 6123, false));
    settled(b);
    CHECK(b.sink().fills.back() == (Fill{2, 77, 30, 6123, L, B, false}));
    CHECK(b.sink().deltas.back() == (Delta{2, 6000, 100, 70, L, B}));
    CHECK(b.exec_px(L, 2, 10, 78, 5999, true));
    CHECK(b.sink().fills.back() == (Fill{2, 78, 10, 5999, L, B, true}));
    CHECK(queue_at(b, L, B, 6000) == (V{1, 2, 3}) && b.links(2) == (Links{1, 3, 6000, L, B, true}));
    CHECK(b.level(L, B, 6000) == (LevelView{260, 1, 3}) && b.level(L, B, 6123) == LevelView{});
    CHECK_EQ(b.shares().executed_px, u64{40});
    CHECK(b.exec_px(L, 2, 60, 79, 1, true) && !b.live(2));
    settled(b);
  }
}

void cancel_delete_and_gc() {
  // Partial and full cancel.
  {
    Book b = seed(A, 8000, {{1, 50}, {2, 50}});
    CHECK(b.cancel(L, 1, 20));
    settled(b);
    CHECK(b.sink().deltas.back() == (Delta{1, 8000, 50, 30, L, A}) && b.sink().fills.empty());
    CHECK(queue_at(b, L, A, 8000) == (V{1, 2}));
    CHECK(b.cancel(L, 1, 30));
    settled(b);
    CHECK(!b.live(1) && b.level(L, A, 8000) == (LevelView{50, 2, 2}) && b.shares().cancelled == 50);
  }

  // Delete middle after partial exec; empty level GC and top fallthrough.
  {
    Book b = seed(B, 3000, {{1, 5}, {2, 6}, {3, 7}});
    CHECK(b.exec(L, 2, 2, 1) && b.del(L, 2));
    settled(b);
    CHECK(b.sink().deltas.back() == (Delta{2, 3000, 4, 0, L, B}) && b.shares().deleted == 4);
    CHECK(b.links(1) == (Links{0, 3, 3000, L, B, true}) && b.links(3) == (Links{1, 0, 3000, L, B, true}));

    Book g(4);
    CHECK(g.add(L, 1, B, 10, 5000) && g.add(L, 2, B, 20, 4900) && g.del(L, 1));
    settled(g);
    CHECK(g.level(L, B, 5000) == LevelView{} && queue_at(g, L, B, 5000).empty());
    CHECK(g.top(L, B) == (Top{4900, 20}));
    CHECK(g.exec(L, 2, 20, 3));
    settled(g);
    CHECK(g.top(L, B) == Top{} && rows(g).empty());
    CHECK(g.add(L, 3, B, 1, 5000) && g.level(L, B, 5000) == (LevelView{1, 3, 3}));
  }
}

void replace_semantics() {
  // Same-price U moves to tail, emits two deltas, no fills; sole order keeps level.
  {
    Book b = seed(A, 9000, {{1, 100}, {2, 200}});
    CHECK(b.replace(L, 1, 50, 300, 9000));
    settled(b);
    CHECK(!b.live(1) && queue_at(b, L, A, 9000) == (V{2, 50}) && b.level(L, A, 9000) == (LevelView{500, 2, 50}));
    CHECK(b.links(50) == (Links{2, 0, 9000, L, A, true}) && b.shares().replaced == 100 && b.sink().fills.empty());
    const auto& d = b.sink().deltas;
    CHECK(d[d.size() - 2] == (Delta{1, 9000, 100, 0, L, A}) && d[d.size() - 1] == (Delta{50, 9000, 0, 300, L, A}));

    Book sole = seed(B, 9000, {{1, 100}});
    CHECK(sole.replace(L, 1, 2, 40, 9000));
    settled(sole);
    CHECK(sole.level(L, B, 9000) == (LevelView{40, 2, 2}) && sole.top(L, B) == (Top{9000, 40}));
  }

  // New-price U inherits side/locate and GCs old level; older new_ref inserts by ref.
  {
    Book b(4);
    CHECK(b.add(L, 10, A, 100, 9000) && b.add(L, 30, A, 100, 9100) && b.add(L, 3, B, 100, 8000));
    CHECK(b.replace(L, 10, 60, 70, 9100));
    settled(b);
    CHECK(b.level(L, A, 9000) == LevelView{} && queue_at(b, L, A, 9100) == (V{30, 60}) && b.top(L, A) == (Top{9100, 170}));
    CHECK(b.replace(L, 60, 20, 60, 9100));
    settled(b);
    CHECK(queue_at(b, L, A, 9100) == (V{20, 30}) && b.links(20) == (Links{0, 30, 9100, L, A, true}));
    CHECK(b.replace(L, 30, 25, 1, 9100));
    settled(b);
    CHECK(queue_at(b, L, A, 9100) == (V{20, 25}) && b.level(L, A, 9100) == (LevelView{61, 20, 25}));
    CHECK(b.replace(L, 25, 61, 5, 7000));
    settled(b);
    CHECK(b.links(61) == (Links{0, 0, 7000, L, A, true}) && b.top(L, A) == (Top{7000, 5}) && b.top(L, B) == (Top{8000, 100}));
  }

  // Nothing moves forward in a queue on E/C/X/U.
  {
    Book b = seed(A, 4000, {{1, 100}, {2, 100}, {3, 100}, {4, 100}});
    CHECK(b.exec(L, 1, 10, 1) && b.exec_px(L, 2, 10, 2, 4100, true) && b.cancel(L, 3, 10));
    CHECK(queue_at(b, L, A, 4000) == (V{1, 2, 3, 4}));
    CHECK(b.replace(L, 1, 5, 100, 4000) && queue_at(b, L, A, 4000) == (V{2, 3, 4, 5}));
    CHECK(b.replace(L, 4, 6, 1, 4000) && queue_at(b, L, A, 4000) == (V{2, 3, 5, 6}));
    settled(b);
  }
}

void exec_model_flows_and_move() {
  // Continuous-trading gate and ref-priority head tracking.
  {
    Book b = seed(B, 5000, {{10, 100}, {20, 100}, {5, 100}});
    CHECK(b.exec(L, 5, 10, 1) && b.exec_model() == ExecModel{});
    b.set_continuous_trading(true);
    CHECK(b.exec(L, 10, 1, 2) && b.exec_model() == (ExecModel{1, 0}));
    CHECK(b.exec_px(L, 5, 10, 3, 5000, true) && b.exec_model() == (ExecModel{1, 0}));
    CHECK(!b.exec(L, 5, 1000, 4) && b.exec_model() == (ExecModel{1, 0}));
    CHECK(b.exec(L, 5, 80, 5) && b.exec_model() == (ExecModel{2, 1}));
    CHECK(b.add(L, 15, B, 100, 5000) && b.exec(L, 10, 99, 6) && b.exec_model() == (ExecModel{3, 2}));
    CHECK(b.exec(L, 15, 100, 7) && b.exec_model() == (ExecModel{4, 3}));
    b.set_continuous_trading(false);
    CHECK(b.exec(L, 20, 1, 8) && b.exec_model() == (ExecModel{4, 3}));
    settled(b);
  }

  // ShareFlow reconciliation across all ops.
  {
    Book b(4);
    CHECK(b.add(L, 1, B, 100, 5000) && b.add(L, 2, A, 100, 5100) && b.add(L, 3, A, 100, 5100));
    CHECK(b.exec(L, 1, 10, 1) && b.exec_px(L, 1, 20, 2, 4999, true) && b.cancel(L, 1, 30) && b.del(L, 1));
    CHECK(b.replace(L, 2, 4, 55, 5200));
    CHECK(b.shares() == (ShareFlow{355, 10, 20, 30, 40, 100}) && b.live_shares() == 155);
    settled(b);
  }

  // Move preserves list-iterator validity.
  static_assert(!std::is_copy_constructible_v<Book> && !std::is_copy_assignable_v<Book>);
  static_assert(std::is_move_constructible_v<Book> && std::is_move_assignable_v<Book>);
  {
    Book a = seed(B, 5000, {{1, 100}, {2, 100}});
    Book b(std::move(a));
    CHECK(b.exec(L, 1, 100, 7));
    Book c(1);
    c = std::move(b);
    CHECK(c.replace(L, 2, 3, 50, 5100));
    settled(c);
    CHECK(c.top(L, B) == (Top{5100, 50}) && c.live_orders() == 1);
  }
}

}  // namespace

int main() {
  add_priority_and_top();
  exec_and_exec_px();
  cancel_delete_and_gc();
  replace_semantics();
  exec_model_flows_and_move();
}
