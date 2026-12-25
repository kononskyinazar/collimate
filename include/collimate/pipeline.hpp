#pragma once
// v4: runs a book a few updates behind the decoder, so that the memory each
// update needs is already on its way when it runs (SPEC §5.5).
#include <array>
#include <cstddef>

#include "collimate/event.hpp"
#include "collimate/types.hpp"
#include "collimate/wire.hpp"

namespace collimate {

// Updates run strictly in order, 3 * D behind push(). In between, each gets one
// prefetch stage every D updates. D = 0 runs every stage and the update at once.
template <unsigned D, class Target>
class Pipeline {
  static constexpr std::size_t kSlots = 64;
  static_assert(3 * D < kSlots);

 public:
  explicit Pipeline(Target& target) noexcept : target_(target) {}

  // False once an update is rejected. Later updates never run.
  [[nodiscard]] bool push(const Event& e) noexcept {
    ring_[in_ % kSlots] = e;
    // The first updates have no predecessors. Their stages see zeroed events, which are harmless.
    target_.prefetch_index(at(0));
    target_.prefetch_node(at(D));
    target_.prefetch_neighbours(at(2 * D));
    ++in_;
    return in_ - out_ <= 3 * D || run_one();
  }
  // Runs what is left.
  [[nodiscard]] bool flush() noexcept {
    while (ok_ && out_ != in_) run_one();
    return ok_;
  }
  u64 completed() const noexcept { return out_; }

  // For wire::scan. Other messages are skipped.
  auto consumer() noexcept {
    return [book = EventBook{[this](const Event& e) { return push(e); }}]<class M>(const M& m) mutable {
      if constexpr (wire::BookMessage<M>) return wire::project(book, m);
      else return true;
    };
  }

 private:
  const Event& at(std::size_t behind) const noexcept { return ring_[(in_ - behind) % kSlots]; }
  bool run_one() noexcept {
    ok_ = ok_ && apply(target_, ring_[out_ % kSlots]);
    out_ += ok_;
    return ok_;
  }

  alignas(128) std::array<Event, kSlots> ring_{};
  u64 in_ = 0, out_ = 0;
  bool ok_ = true;
  Target& target_;
};

// The same result as a scan that applies each update at once, errors included.
template <unsigned D, class Target>
wire::Result scan_pipelined(wire::Bytes bytes, Target& target) {
  Pipeline<D, Target> pipe(target);
  const wire::Result r = wire::scan(bytes, pipe.consumer());
  if (pipe.flush()) return r;
  // The scan had already passed the rejected update. Find its frame.
  u64 before = pipe.completed();
  return wire::scan(bytes, [&]<class M>(const M&) { return !wire::BookMessage<M> || before-- != 0; });
}

}  // namespace collimate
