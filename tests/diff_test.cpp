// Every fast book against v0 on generated traces, with a full walk after every
// update. Then planted bugs, which the same comparison must find and shrink.
// usage: diff_test [updates] [seeds]
#include <cstdlib>
#include <string_view>

#include "check.hpp"
#include "collimate/fast_book.hpp"
#include "trace.hpp"

using namespace fixture;

namespace {

constexpr int kRingBits = 6;

// Forgets an order when a newer one takes its ring slot.
struct LeakyRing {
  std::array<u32, 64> ring{};
  u32 find(u64 ref, const Order* pool) const {
    const u32 i = ring[ref % 64];
    return i && pool[i].ref == ref ? i : 0;
  }
  bool insert(u64 ref, u32 i, const Order*) { return ring[ref % 64] = i, true; }
  u32 take(u64 ref, const Order* pool) {
    const u32 i = find(ref, pool);
    if (i) ring[ref % 64] = 0;
    return i;
  }
  std::size_t count() const { return 0; }
};

// Leaves emptied levels in place.
struct StickyLadder : SortedLadder {
  void erase(Side, u32) {}
};

// One lie each, so each Lockstep check must report its own.
struct Honest : V2Book<AuditSink> {
  using Base = V2Book<AuditSink>;
  using Base::Base;
};
struct BadFill : Honest {
  using Honest::Honest;
  bool exec_px(u16 loc, u64 ref, u32 n, u64 match, u32 px, bool printable) {
    return Base::exec_px(loc, ref, n, match, px, !printable);
  }
};
struct BadDelta : Honest {
  using Honest::Honest;
  bool exec_px(u16 loc, u64 ref, u32 n, u64 match, u32 px, bool printable) {
    const bool ok = Base::exec_px(loc, ref, n, match, px, printable);
    ++sink().deltas.back().old_qty;
    return ok;
  }
};
struct BadDigest : Honest {
  using Honest::Honest;
  bool exec_px(u16 loc, u64 ref, u32 n, u64 match, u32 px, bool printable) {
    sink().digest.on_delta({ref, px, 0, 1, loc, Side::Bid});
    return Base::exec_px(loc, ref, n, match, px, printable);
  }
};
struct BadTop : Honest {
  using Honest::Honest;
  Top top(u16, Side) const { return {}; }
};
struct BadLevel : Honest {
  using Honest::Honest;
  LevelView level(u16, Side, u32) const { return {}; }
};
struct BadLinksOfRefZero : Honest {
  using Honest::Honest;
  Links links(u64 ref) const { return ref ? Base::links(ref) : Links{}; }
};
struct BadStructure : Honest {
  using Honest::Honest;
  bool consistent() const { return false; }
};
struct BadRows : Honest {
  using Honest::Honest;
  void walk(auto&&) const {}
};

// One observation at a time, on a replace that changes both price and neighbours.
struct BadReplace : Honest {
  enum Fault { Old, New, Removed, Next, Ask, Reject, Row } fault;
  bool changed = false;
  BadReplace(Fault f) : Honest(kTraceCaps), fault(f) {}
  bool replace(u16 loc, u64 ref, u64 fresh, u32 qty, u32 px) {
    changed = Base::replace(loc, ref, fresh, qty, px);
    return changed && fault != Reject;
  }
  LevelView level(u16 loc, Side side, u32 px) const {
    if (changed && ((fault == Old && px == 500) || (fault == New && px == 600))) return {};
    return Base::level(loc, side, px);
  }
  Links links(u64 ref) const {
    auto x = Base::links(ref);
    if (changed && ((fault == Removed && ref == 10) || (fault == Next && ref == 20))) x.live = !x.live;
    return x;
  }
  Top top(u16 loc, Side side) const {
    if (changed && fault == Ask && side == Side::Ask) return {};
    return Base::top(loc, side);
  }
  void walk(auto&& f) const {
    Base::walk([&](OrderRow r) {
      if (changed && fault == Row) ++r.qty;
      f(r);
    });
  }
};

void replace_reports(BadReplace::Fault fault, std::string_view what) {
  Lockstep run(kTraceLocates, Honest(kTraceCaps), BadReplace(fault));
  CHECK(run.step({10, 0, 5, 500, 1, 'A', u8(Side::Ask)}));
  CHECK(run.step({20, 0, 5, 500, 1, 'A', u8(Side::Ask)}));
  CHECK(run.step({10, 30, 5, 600, 1, 'U', 0}) == (fault == BadReplace::Row));
  if (fault == BadReplace::Row) CHECK(!run.walk());
  CHECK(run.mismatch() && run.mismatch()->book == 1 && run.mismatch()->what == what);
}

template <class Book>
void reports(std::string_view what) {
  Lockstep run(kTraceLocates, Book(kTraceCaps));
  const bool same = run.step({10, 0, 50, 500, 1, 'A', u8(Side::Bid)}) && run.step({10, 1, 10, 500, 1, 'C', 1}) &&
                    run.step({0, 0, 5, 600, 1, 'A', u8(Side::Bid)}) && run.walk();
  if (same != what.empty() || (!same && run.mismatch()->what != what))
    std::fprintf(stderr, "probe: %.*s\n", int(what.size()), what.data());
  CHECK(same == what.empty());
  CHECK(same || run.mismatch()->what == what);
}

template <class Make>
void finds_and_shrinks(const char* name, std::size_t at_most, Make&& make) {
  auto fails = [&](const std::vector<Event>& events) {
    Lockstep run(kTraceLocates, make());
    for (const Event& e : events) {
      run.step(e);  // an update that v0 rejects reaches no book, so it is skipped
      if (run.mismatch()) return true;
    }
    return false;
  };
  const auto trace = make_trace(7, 5'000);
  CHECK(fails(trace));
  const auto small = shrink(trace, fails);
  std::printf("%s: shrunk %zu updates to %zu\n", name, trace.size(), small.size());
  CHECK(fails(small) && small.size() <= at_most);
}

}  // namespace

int main(int argc, char** argv) {
  const std::size_t updates = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 20'000;
  const u64 seeds = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 3;
  for (u64 seed = 1; seed <= seeds; ++seed) {
    Lockstep run(kTraceLocates, V1Book<AuditSink>(kTraceCaps), V2Book<AuditSink>(kTraceCaps),
                 V2bBook<AuditSink>(kTraceCaps, RingRefIndex(kTraceCaps.orders, kRingBits)),
                 V3Book<AuditSink, 64>(kTraceCaps, RingRefIndex(kTraceCaps.orders, kRingBits)));
    for (const Event& e : make_trace(seed, updates)) {
      const bool same = run.step(e) && run.walk();
      if (const auto& m = run.mismatch()) std::fprintf(stderr, "seed %llu, book %zu: %s\n", (unsigned long long)seed, m->book, m->what);
      CHECK(same);
    }
    CHECK(run.v0().violations().total() == 0 && run.v0().reconciles());
  }

  reports<Honest>("");
  reports<BadFill>("fill");
  reports<BadDelta>("delta");
  reports<BadTop>("top of book");
  reports<BadLevel>("level");
  reports<BadLinksOfRefZero>("queue links");
  reports<BadStructure>("walk: structure");
  reports<BadRows>("walk: queue rows");
  reports<BadDigest>("walk: digest");
  replace_reports(BadReplace::Old, "level");
  replace_reports(BadReplace::New, "level");
  replace_reports(BadReplace::Removed, "queue links");
  replace_reports(BadReplace::Next, "queue links");
  replace_reports(BadReplace::Ask, "top of book");
  replace_reports(BadReplace::Reject, "rejected an update that v0 accepted");
  replace_reports(BadReplace::Row, "walk: queue rows");
  // A live order 0 makes step() walk.
  Lockstep zero(kTraceLocates, BadStructure(kTraceCaps));
  CHECK(zero.step({1, 0, 5, 500, 1, 'A', 0}) && !zero.step({0, 0, 5, 500, 1, 'A', 0}) && zero.mismatch());

  finds_and_shrinks("leaky ring", 4, [] { return FastBook<LeakyRing, SortedLadder, AuditSink>(kTraceCaps, {}); });
  finds_and_shrinks("sticky ladder", 2, [] {
    return FastBook<FlatRefIndex, StickyLadder, AuditSink>({256, 60'000, kTraceLocates, 60'000});
  });
}
