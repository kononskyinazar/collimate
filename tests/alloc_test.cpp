// v2, v2b and v3 do not allocate while they replay (SPEC §6.9).
#include <cstdlib>
#include <new>

#include "check.hpp"
#include "collimate/fast_book.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

std::size_t allocations = 0;

void* counted(void* p) {
  ++allocations;
  if (!p) throw std::bad_alloc();
  return p;
}

}  // namespace

// noinline: GCC 14 otherwise reports the malloc and free pairs as mismatched.
[[gnu::noinline]] void* operator new(std::size_t n) { return counted(std::malloc(n ? n : 1)); }
[[gnu::noinline]] void* operator new(std::size_t n, std::align_val_t a) {
  const auto align = std::size_t(a);
  return counted(std::aligned_alloc(align, ((n ? n : 1) + align - 1) / align * align));
}
[[gnu::noinline]] void operator delete(void* p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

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
  CHECK_EQ(replay(V3Book<NullSink, 64>(kTraceCaps, RingRefIndex(kTraceCaps.orders, 6)), trace), 0u);
}
