#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "collimate/wire.hpp"

namespace collimate {

// A whole file, mapped read-only. Exits with status 2 if it cannot be mapped.
class Mapping {
 public:
  explicit Mapping(const char* path) {
    const int fd = ::open(path, O_RDONLY);
    struct stat sb{};
    if (fd < 0 || ::fstat(fd, &sb) != 0) fail(path);
    n_ = static_cast<std::size_t>(sb.st_size);
    if (n_ != 0) {
      void* p = ::mmap(nullptr, n_, PROT_READ, MAP_SHARED, fd, 0);
      if (p == MAP_FAILED) fail(path);
      p_ = static_cast<const std::byte*>(p);
    }
    ::close(fd);
  }
  ~Mapping() {
    if (p_) ::munmap(const_cast<std::byte*>(p_), n_);
  }
  Mapping(const Mapping&) = delete;
  Mapping& operator=(const Mapping&) = delete;
  wire::Bytes bytes() const noexcept { return {p_, n_}; }
  // For one pass from start to end. The kernel then reads further ahead.
  void sequential() const noexcept {
    if (p_) (void)::madvise(const_cast<std::byte*>(p_), n_, MADV_SEQUENTIAL);
  }

 private:
  [[noreturn]] static void fail(const char* path) {
    std::fprintf(stderr, "%s: %s\n", path, std::strerror(errno));
    std::exit(2);
  }
  const std::byte* p_ = nullptr;
  std::size_t n_ = 0;
};

// Whole frames within `limit` bytes. Bytes past the limit are never read; a
// decode error inside it keeps the whole input, so the replay reaches it and fails.
inline wire::Bytes prefix(wire::Bytes b, u64 limit) {
  if (limit >= b.size()) return b;
  const wire::Bytes cut = b.first(static_cast<std::size_t>(limit));
  const wire::Result r = wire::scan(cut, [](const auto&) { return true; });
  if (r) return cut;
  return r.error().fault == wire::Fault::truncated ? cut.first(static_cast<std::size_t>(r.error().offset)) : b;
}

}  // namespace collimate
