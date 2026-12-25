#pragma once
// Replaces operator new and delete to count allocations. Include it in exactly one
// source file of an unsanitized program. It does not see malloc or mmap calls.
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>

namespace collimate {

inline std::atomic<std::size_t> allocations = 0;  // of every thread

inline void* counted(void* p) {
  allocations.fetch_add(1, std::memory_order_relaxed);
  if (!p) throw std::bad_alloc();
  return p;
}

}  // namespace collimate

// noinline: GCC 14 otherwise reports the malloc and free pairs as mismatched.
[[gnu::noinline]] void* operator new(std::size_t n) { return collimate::counted(std::malloc(n ? n : 1)); }
[[gnu::noinline]] void* operator new(std::size_t n, std::align_val_t a) {
  const auto align = std::size_t(a);
  return collimate::counted(std::aligned_alloc(align, ((n ? n : 1) + align - 1) / align * align));
}
[[gnu::noinline]] void operator delete(void* p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
