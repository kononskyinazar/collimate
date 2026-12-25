#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "collimate/book.hpp"
#include "collimate/event.hpp"
#include "collimate/sinks.hpp"
#include "collimate/types.hpp"

namespace collimate {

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

// An order-sensitive hash, to compare two streams of updates.
class StreamHash {
 public:
  bool on(const Event& e) noexcept {
    for (const u64 x : {e.ref, e.aux, u64(e.qty) << 32 | e.px, u64(e.loc) << 16 | u64(u8(e.tag)) << 8 | e.flag})
      h_ = (std::rotl(h_, 23) ^ x) * 0x9E3779B97F4A7C15ull;
    return true;
  }
  u64 value() const noexcept { return h_; }

 private:
  u64 h_ = 0;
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

    const bool adds = e.tag == 'A' || e.tag == 'U';
    const u64 added = e.tag == 'U' ? e.aux : e.ref;
    const Links now = adds ? v0_.links(added) : Links{};
    // Every order whose links this update can change. Dead ones read as zeros.
    const std::array<u64, 6> refs{e.ref, added, old.prev_ref, old.next_ref, now.prev_ref, now.next_ref};
    const Links& at = old.live ? old : now;
    const std::array<u32, 2> prices{at.price, adds ? e.px : at.price};

    const bool same = every_book([&](auto& b) -> const char* {
      b.sink().next_message();
      if (!apply(b, e)) return "rejected an update that v0 accepted";
      if (b.sink().fills != v0_.sink().fills) return "fill";
      if (b.sink().deltas != v0_.sink().deltas) return "delta";
      for (const Side s : {Side::Bid, Side::Ask})
        if (b.top(e.loc, s) != v0_.top(e.loc, s)) return "top of book";
      for (const u32 px : prices)
        if (b.level(e.loc, at.side, px) != v0_.level(e.loc, at.side, px)) return "level";
      for (const u64 ref : refs)
        if (b.links(ref) != v0_.links(ref)) return "queue links";
      return nullptr;
    });
    // Links report "no neighbour" as reference 0, so a live order 0 needs a full walk.
    return same && (!v0_.live(0) || walk());
  }

  // Compares every queue of every book, and each book's own structure (SPEC §6.3).
  bool walk() {
    rows_.clear();
    v0_.walk([&](const OrderRow& r) { rows_.push_back(r); });
    const u64 digest = walk_digest(v0_);
    return every_book([&](auto& b) -> const char* {
      if (!b.consistent()) return "walk: structure";  // first, because a cycle would trap b.walk
      std::size_t i = 0;
      bool same = true;
      b.walk([&](const OrderRow& r) { same = same && i < rows_.size() && rows_[i++] == r; });
      if (!same || i != rows_.size()) return "walk: queue rows";
      return b.sink().digest.value() == digest ? nullptr : "walk: digest";
    });
  }

  const std::optional<Mismatch>& mismatch() const noexcept { return mismatch_; }
  const V0Book<AuditSink>& v0() const noexcept { return v0_; }
  template <std::size_t I>
  const auto& book() const noexcept { return std::get<I>(books_); }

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
