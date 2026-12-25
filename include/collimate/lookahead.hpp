#pragma once
// v4: v3's handlers, applied to groups of frames that are read ahead of the updates (SPEC §5.5).
// Reading ahead lets each update's memory be prefetched. A group takes one jump on the types of all
// its messages instead of one per message, and the type is close to random, so most jumps miss.
#include <algorithm>
#include <array>
#include <cstddef>
#include <tuple>
#include <type_traits>
#include <utility>

#include "collimate/types.hpp"
#include "collimate/wire.hpp"

namespace collimate {

inline constexpr std::size_t kDistance = 20, kMaxDistance = 31;

namespace detail {

inline constexpr std::size_t kGroup = 4;  // frames
// Kinds 1 to 3, which a group calls directly. Kind 0 is every other tag.
using Kinds = std::tuple<wire::AddOrder, wire::OrderDelete, wire::OrderReplace>;
inline constexpr std::size_t kKinds = 1 + std::tuple_size_v<Kinds>;
inline constexpr auto kKindOf = []<class... M>(std::type_identity<std::tuple<M...>>) {
  std::array<u8, 256> kind{};
  u8 k = 0;
  ((kind[u8(M::tag)] = ++k), ...);
  return kind;
}(std::type_identity<Kinds>{});

template <std::size_t Kind, class C>
bool step_kind(const std::byte* f, C& consume) {
  if constexpr (Kind == 0) return wire::step(f, consume);
  else return wire::step_as<std::tuple_element_t<Kind - 1, Kinds>>(f, consume);
}
// Code has one base-kKinds digit per frame, the first frame's highest.
// Returns the number of frames applied before the first that failed.
template <std::size_t Code, class C>
std::size_t apply_group(const std::byte* const* f, C& consume) {
  return [&]<std::size_t... I>(std::index_sequence<I...>) {
    constexpr auto kinds = [] {
      std::array<std::size_t, kGroup> k{};
      for (std::size_t i = kGroup, rest = Code; i--; rest /= kKinds) k[i] = rest % kKinds;
      return k;
    }();
    std::size_t done = 0;
    (void)((step_kind<kinds[I]>(f[I], consume) && ++done) && ...);
    return done;
  }(std::make_index_sequence<kGroup>{});
}
inline constexpr std::size_t kCodes = [] {
  std::size_t n = 1;
  for (std::size_t i = 0; i < kGroup; ++i) n *= kKinds;
  return n;
}();
template <class C>
inline constexpr auto kApplyGroup = []<std::size_t... Code>(std::index_sequence<Code...>) {
  return std::array{&apply_group<Code, C>...};
}(std::make_index_sequence<kCodes>{});

template <bool kDefaultDistance, class Book, wire::Consumer C>
wire::Result scan_ahead_impl(wire::Bytes bytes, const Book& book, C& consume, std::size_t distance) {
  constexpr std::size_t kGroups = 32;
  constexpr std::size_t kBuf = kGroups * kGroup;
  static_assert(2 * kMaxDistance + 2 * kGroup <= kBuf);
  std::array<const std::byte*, kBuf> frames;
  std::array<u32, kGroups> codes;
  const std::size_t dist = kDefaultDistance ? kDistance : std::min(distance, kMaxDistance);
  std::size_t head = 0, tail = 0;  // groups applied, groups read
  const std::byte* cur = bytes.data();
  const std::byte* const end = cur + bytes.size();

  // These frames are not validated yet. The mask keeps every frame of the group inside the input
  // whatever the lengths say, and a length it changes fails its frame's check later.
  auto read = [&] {
    if (end - cur < std::ptrdiff_t(kGroup * 65)) [[unlikely]] return false;
    const std::size_t base = (tail % kGroups) * kGroup;
    u32 code = 0;
    for (std::size_t i = 0; i < kGroup; ++i) {
      frames[base + i] = cur;
      code = code * u32(kKinds) + kKindOf[std::to_integer<u8>(cur[2])];
      cur += 2 + std::to_integer<std::size_t>(cur[1] & std::byte{63});
    }
    codes[tail++ % kGroups] = code;
    return true;
  };
  // A frame that is not an update gives a useless hint, which costs less than a branch on its type.
  auto ref = [](const std::byte* f) { return wire::detail::load_be<u64>(f + 2 + 11); };
  auto locate = [](const std::byte* f) { return wire::detail::load_be<u16>(f + 2 + 1); };
  bool more = true;
  while (more && tail * kGroup < 2 * dist) more = read();
  while ((more = more && read()) || head != tail) {
    const std::size_t first = head * kGroup;
    if (more) {
      if constexpr (kDefaultDistance && kDistance % kGroup == 0) {
        const std::byte* const* const far_g = &frames[((head + 2 * kDistance / kGroup) % kGroups) * kGroup];
        const std::byte* const* const mid_g = &frames[((head + kDistance / kGroup) % kGroups) * kGroup];
        for (std::size_t k = 0; k < kGroup; ++k) {
          const std::byte* const far = far_g[k];
          book.prefetch_index(ref(far));
          book.prefetch_ladder(locate(far));
          book.prefetch_order(ref(mid_g[k]));
        }
      } else {
        for (std::size_t i = first; i < first + kGroup; ++i) {
          const std::byte* const far = frames[(i + 2 * dist) & (kBuf - 1)];
          book.prefetch_index(ref(far));
          book.prefetch_ladder(locate(far));
          book.prefetch_order(ref(frames[(i + dist) & (kBuf - 1)]));
        }
      }
    }
    const std::byte* const* const group = &frames[(head % kGroups) * kGroup];
    const std::size_t n = kApplyGroup<std::remove_reference_t<C>>[codes[head % kGroups]](group, consume);
    if (n != kGroup) [[unlikely]] {
      // Framing errors fail in scan_from before calling reject; valid frames were already rejected by consume.
      auto reject = [](const auto&) { return false; };
      return wire::scan_from(bytes, group[n], first + n, reject);
    }
    ++head;
  }
  return wire::scan_from(bytes, cur, head * kGroup, consume);
}

}  // namespace detail

// wire::scan with hints for the book: each update's index slot and ladder 2 * distance
// frames ahead and its order distance frames ahead. Frames are applied one by one in file order, and anything that is
// not a whole valid frame goes to wire::scan_from, so results and errors are wire::scan's.
template <class Book, wire::Consumer C>
wire::Result scan_ahead(wire::Bytes bytes, const Book& book, C&& consume, std::size_t distance = kDistance) {
  if (distance == kDistance) [[likely]]
    return detail::scan_ahead_impl<true>(bytes, book, consume, kDistance);
  return detail::scan_ahead_impl<false>(bytes, book, consume, distance);
}

}  // namespace collimate
