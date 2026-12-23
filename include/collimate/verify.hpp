#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "collimate/book.hpp"
#include "collimate/sinks.hpp"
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
  u32 pad = 0;
  bool operator==(const Event&) const = default;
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
template <class F>
EventBook(F) -> EventBook<F>;

// The digest of all updates, and the deltas and fills of the latest one.
struct AuditSink {
  DigestSink digest;
  std::vector<Delta> deltas;
  std::vector<Fill> fills;
  void on_delta(const Delta& d) {
    digest.on_delta(d);
    deltas.push_back(d);
  }
  void on_fill(const Fill& f) { fills.push_back(f); }
  void next_message() noexcept {
    deltas.clear();
    fills.clear();
  }
};

struct Mismatch {
  std::size_t book;  // position in Lockstep's book list
  const char* what;
};

// Runs v0 and other books on the same updates (SPEC §6.2) and compares them
// after every one. v0 goes first. An update it rejects does not reach the
// other books, and an update it accepts must be accepted by all of them.
template <class... Books>
class Lockstep {
 public:
  explicit Lockstep(std::size_t locates, Books... books) : v0_(locates), books_(std::move(books)...) {}

  // False when v0 rejects e or a book differs. mismatch() tells which.
  bool step(const Event& e) {
    const Links old = e.tag == 'A' ? Links{} : v0_.links(e.ref);
    v0_.sink().next_message();
    if (!apply(v0_, e)) return false;

    const u64 added = e.tag == 'A' ? e.ref : e.tag == 'U' ? e.aux : 0;
    const Links now = added ? v0_.links(added) : Links{};
    // Every order whose links this update can change. Dead ones read as zeros.
    const std::array<u64, 6> refs{e.ref, e.tag == 'U' ? e.aux : 0, old.prev_ref, old.next_ref, now.prev_ref,
                                  now.next_ref};
    std::array<Links, 6> links{
        e.tag == 'A' ? now : (e.tag == 'D' || e.tag == 'U') ? Links{} : v0_.links(e.ref), now};
    for (std::size_t i = 2; i < refs.size(); ++i)
      if (refs[i]) links[i] = v0_.links(refs[i]);
    const Links& at = old.live ? old : now;
    const u32 px = e.tag == 'U' ? e.px : at.price;
    const LevelView lvl0 = v0_.level(e.loc, at.side, at.price);
    const LevelView lvl1 = px != at.price ? v0_.level(e.loc, at.side, px) : lvl0;
    const std::array<Top, 2> tops{v0_.top(e.loc, Side::Bid), v0_.top(e.loc, Side::Ask)};

    return every_book([&](auto& b) -> const char* {
      b.sink().next_message();
      if (!apply(b, e)) return "rejected an update that v0 accepted";
      const AuditSink &want = v0_.sink(), &got = b.sink();
      if (got.fills != want.fills) return "fill";
      if (got.deltas != want.deltas) return "delta";
      if (got.digest.value() != want.digest.value()) return "digest";
      if (b.top(e.loc, Side::Bid) != tops[0] || b.top(e.loc, Side::Ask) != tops[1]) return "top of book";
      if (b.level(e.loc, at.side, at.price) != lvl0 || (px != at.price && b.level(e.loc, at.side, px) != lvl1))
        return "level";
      for (std::size_t i = 0; i < refs.size(); ++i)
        if (refs[i] && b.links(refs[i]) != links[i]) return "queue links";
      return nullptr;
    });
  }

  // Compares every queue of every book, and each book's own structure (SPEC §6.3).
  bool walk() {
    rows_.clear();
    u64 digest = 0;
    v0_.walk([&](const OrderRow& r) {
      rows_.push_back(r);
      digest += u64(r.qty) * DigestSink::G(r.ref, r.price, r.locate, r.side);
    });
    return every_book([&](auto& b) -> const char* {
      std::size_t i = 0;
      bool same = true;
      b.walk([&](const OrderRow& r) { same = same && i < rows_.size() && rows_[i++] == r; });
      if (!same || i != rows_.size()) return "walk: queue rows";
      if (b.sink().digest.value() != digest) return "walk: digest";
      return b.consistent() ? nullptr : "walk: structure";
    });
  }

  const std::optional<Mismatch>& mismatch() const noexcept { return mismatch_; }
  const V0Book<AuditSink>& v0() const noexcept { return v0_; }

 private:
  template <class F>
  bool every_book(F&& check) {
    std::apply(
        [&](auto&... b) {
          std::size_t i = 0;
          auto run = [&](auto& book) {
            if (const char* what = check(book)) mismatch_ = {i, what};
            ++i;
            return !mismatch_;
          };
          (void)(run(b) && ...);
        },
        books_);
    return !mismatch_;
  }

  V0Book<AuditSink> v0_;
  std::tuple<Books...> books_;
  std::vector<OrderRow> rows_;
  std::optional<Mismatch> mismatch_;
};

// Shrinks a failing trace (ddmin). fails(events) must be true for the input and
// stays true for the result, from which no single event can be removed.
template <class Fails>
std::vector<Event> shrink(std::vector<Event> events, Fails&& fails) {
  for (std::size_t chunk = std::max<std::size_t>(events.size() / 2, 1);;) {
    bool removed = false;
    for (std::size_t at = 0; at < events.size();) {
      std::vector<Event> fewer = events;
      fewer.erase(fewer.begin() + std::ptrdiff_t(at),
                  fewer.begin() + std::ptrdiff_t(std::min(at + chunk, events.size())));
      if (fails(fewer)) {
        events = std::move(fewer);
        removed = true;
      } else {
        at += chunk;
      }
    }
    if (chunk > 1) chunk /= 2;
    else if (!removed) return events;
  }
}

}  // namespace collimate
