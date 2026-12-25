#pragma once
#include <array>
#include <cstddef>
#include <random>
#include <unordered_set>
#include <vector>

#include "collimate/fast_book.hpp"
#include "collimate/verify.hpp"

namespace fixture {

using namespace collimate;

inline constexpr u16 kTraceLocates = 3;

// Every level holds one of at most 200 live orders, plus the one a replace is adding.
inline constexpr Caps kTraceCaps{256, 256, kTraceLocates, 256};

// Valid adversarial trace: a few symbols, crowded prices near the touch, far prices
// that move a 64-tick window, sub-penny and extreme prices, ring and low-32-bit ref
// collisions, older references, references that wrap below 0, same-price replaces, and pool-slot reuse.
inline std::vector<Event> make_trace(u64 seed, std::size_t n, u16 locates = kTraceLocates) {
  std::mt19937_64 rng(seed);
  // Not std::uniform_int_distribution, whose results differ between libraries.
  auto pick = [&](u64 lo, u64 hi) { return lo + rng() % (hi - lo + 1); };
  auto price = [&] {
    if (pick(0, 199) == 0) return std::array{0u, 100u, 4'294'967'200u, ~0u}[pick(0, 3)];
    const u64 tick = 1'000 + pick(1, 6) + (pick(0, 9) == 0 ? 40 * pick(0, 20) : 0);
    return u32(tick * 100 + (pick(0, 9) == 0));
  };
  struct Live {
    u64 ref;
    u16 loc;
    u32 qty, px;
  };
  std::vector<Live> live;
  std::unordered_set<u64> used;
  u64 next = 0;
  auto fresh = [&] {
    for (;;) {
      u64 ref = next += pick(1, 3);
      if (const u64 kind = pick(0, 9); kind == 0) ref -= pick(1, 900);
      else if (kind == 1 && !live.empty()) {
        const u64 base = live[pick(0, live.size() - 1)].ref;
        ref = base + (u64(1) << pick(6, 33));
      }
      if (used.insert(ref).second) return ref;
    }
  };

  std::vector<Event> out;
  while (out.size() < n) {
    const u64 roll = pick(0, 99);
    if (live.empty() || (roll < 42 && live.size() < 200)) {
      const Live o{fresh(), u16(pick(0, locates - 1)), u32(pick(1, 500)), price()};
      out.push_back({o.ref, 0, o.qty, o.px, o.loc, 'A', u8(pick(0, 1))});
      live.push_back(o);
      continue;
    }
    const std::size_t at = pick(0, 3) == 0 ? live.size() - 1 : pick(0, live.size() - 1);
    Live& o = live[at];
    if (roll < 60) {
      const Live moved{fresh(), o.loc, u32(pick(1, 500)), pick(0, 1) ? o.px : price()};
      out.push_back({o.ref, moved.ref, moved.qty, moved.px, o.loc, 'U', 0});
      live[at] = moved;
      continue;
    }
    if (roll < 75) {
      out.push_back({o.ref, 0, 0, 0, o.loc, 'D', 0});
      o.qty = 0;
    } else {
      const u32 shares = pick(0, 1) ? o.qty : u32(pick(1, o.qty));
      const char tag = roll < 85 ? 'E' : roll < 90 ? 'C' : 'X';
      out.push_back({o.ref, tag == 'X' ? 0 : out.size(), shares, tag == 'C' ? price() : 0, o.loc, tag,
                     u8(tag == 'C' && pick(0, 1))});
      o.qty -= shares;
    }
    if (o.qty == 0) {
      live[at] = live.back();
      live.pop_back();
    }
  }
  return out;
}

// The events as ITCH frames, with a short non-book message after every seventh one and a long one,
// full of nonzero bytes, after every eleventh.
inline std::vector<std::byte> encode(const std::vector<Event>& events) {
  std::vector<std::byte> out;
  auto put = [&](u64 x, int bytes) {
    while (bytes--) out.push_back(std::byte(x >> (8 * bytes)));
  };
  auto header = [&](u16 length, char tag, u16 loc) {
    put(length, 2), put(u8(tag), 1), put(loc, 2), put(0, 8);
  };
  std::size_t n = 0;
  for (const Event& e : events) {
    switch (e.tag) {
      case 'A': header(36, 'A', e.loc), put(e.ref, 8), put(e.flag ? 'S' : 'B', 1), put(e.qty, 4), put(0, 8), put(e.px, 4); break;
      case 'E': header(31, 'E', e.loc), put(e.ref, 8), put(e.qty, 4), put(e.aux, 8); break;
      case 'C': header(36, 'C', e.loc), put(e.ref, 8), put(e.qty, 4), put(e.aux, 8), put(e.flag ? 'Y' : 'N', 1), put(e.px, 4); break;
      case 'X': header(23, 'X', e.loc), put(e.ref, 8), put(e.qty, 4); break;
      case 'D': header(19, 'D', e.loc), put(e.ref, 8); break;
      case 'U': header(35, 'U', e.loc), put(e.ref, 8), put(e.aux, 8), put(e.qty, 4), put(e.px, 4); break;
      default: break;
    }
    if (++n % 7 == 0) header(12, 'S', 0), put('O', 1);
    if (n % 11 == 0) {
      header(50, 'I', e.loc);
      for (int i = 0; i < 39; ++i) put(1 + (n + u64(i)) % 255, 1);
    }
  }
  return out;
}

}  // namespace fixture
