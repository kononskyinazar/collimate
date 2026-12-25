// v2, v2b, v3 and v4 do not allocate while they replay (SPEC §6.9).
#include "check.hpp"
#include "collimate/alloc_count.hpp"
#include "collimate/fast_book.hpp"
#include "collimate/pipeline.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

template <class Work>
std::size_t count_allocations(Work&& work) {
  const std::size_t before = allocations;
  work();
  return allocations - before;
}

template <class Book>
std::size_t replay(Book book, const std::vector<Event>& trace) {
  return count_allocations([&] {
    for (const Event& e : trace) CHECK(apply(book, e));
  });
}

}  // namespace

int main() {
  const auto trace = make_trace(11, 50'000);
  // Controls. Plain and over-aligned allocations are both counted.
  CHECK(replay(V1Book<>(kTraceCaps), trace) > 0);
  // A direct call, because the compiler may remove a new-expression.
  constexpr std::align_val_t align{alignof(Order)};
  CHECK_EQ(count_allocations([&] { ::operator delete(::operator new(sizeof(Order), align), align); }), 1u);

  CHECK_EQ(replay(V2Book<>(kTraceCaps), trace), 0u);
  CHECK_EQ(replay(V2bBook<>(kTraceCaps, RingRefIndex(kTraceCaps.orders, 6)), trace), 0u);
  V3Book<NullSink, 64> v3(kTraceCaps, RingRefIndex(kTraceCaps.orders, 6));
  CHECK_EQ(count_allocations([&] {
    Pipeline<4, decltype(v3)> v4(v3);
    for (const Event& e : trace) CHECK(v4.push(e));
    CHECK(v4.flush());
    v3.clear();
    for (const Event& e : trace) CHECK(apply(v3, e));
  }), 0u);
}
