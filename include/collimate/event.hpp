#pragma once
#include "collimate/types.hpp"

namespace collimate {

// One book update, host-endian (SPEC §5.1). tag is the ITCH type, with F as A.
struct Event {
  u64 ref;
  u64 aux;  // E, C: match number. U: new reference
  u32 qty;
  u32 px;
  u16 loc;
  char tag;
  u8 flag;  // A: side. C: printable
};
static_assert(sizeof(Event) == 32);

template <class B>
bool apply(B& b, const Event& e) {
  switch (e.tag) {
    case 'A': return b.add(e.loc, e.ref, Side(e.flag), e.qty, e.px);
    case 'E': return b.exec(e.loc, e.ref, e.qty, e.aux);
    case 'C': return b.exec_px(e.loc, e.ref, e.qty, e.aux, e.px, e.flag != 0);
    case 'X': return b.cancel(e.loc, e.ref, e.qty);
    case 'D': return b.del(e.loc, e.ref);
    case 'U': return b.replace(e.loc, e.ref, e.aux, e.qty, e.px);
    default: return false;
  }
}

// A wire::Book that hands each update to f(const Event&) -> bool.
template <class F>
struct EventBook {
  F f;
  bool add(u16 loc, u64 ref, Side s, u32 qty, u32 px) { return f(Event{ref, 0, qty, px, loc, 'A', u8(s)}); }
  bool exec(u16 loc, u64 ref, u32 n, u64 match) { return f(Event{ref, match, n, 0, loc, 'E', 0}); }
  bool exec_px(u16 loc, u64 ref, u32 n, u64 match, u32 px, bool printable) {
    return f(Event{ref, match, n, px, loc, 'C', u8(printable)});
  }
  bool cancel(u16 loc, u64 ref, u32 n) { return f(Event{ref, 0, n, 0, loc, 'X', 0}); }
  bool del(u16 loc, u64 ref) { return f(Event{ref, 0, 0, 0, loc, 'D', 0}); }
  bool replace(u16 loc, u64 ref, u64 new_ref, u32 qty, u32 px) { return f(Event{ref, new_ref, qty, px, loc, 'U', 0}); }
};

}  // namespace collimate
