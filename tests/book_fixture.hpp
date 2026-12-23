#pragma once
#include <vector>

#include "check.hpp"
#include "collimate/book.hpp"

namespace fixture {

using namespace collimate;

struct Recorder {
  DigestSink digest;
  std::vector<Delta> deltas;
  std::vector<Fill> fills;
  void on_delta(const Delta& d) {
    digest.on_delta(d);
    deltas.push_back(d);
  }
  void on_fill(const Fill& f) { fills.push_back(f); }
};

using Book = V0Book<Recorder>;

// Holds after every message, accepted or rejected.
template <class B>
void settled(const B& b, u64 incremental_digest) {
  CHECK(b.consistent());
  CHECK(b.reconciles());
  CHECK_EQ(walk_digest(b), incremental_digest);
}
inline void settled(const Book& b) { settled(b, b.sink().digest.value()); }

inline std::vector<u64> queue_at(const Book& b, u16 loc, Side s, u32 px) {
  std::vector<u64> refs;
  b.walk(loc, s, [&](const OrderRow& r) {
    if (r.price == px) refs.push_back(r.ref);
  });
  return refs;
}

template <class B>
std::vector<OrderRow> rows(const B& b) {
  std::vector<OrderRow> v;
  b.walk([&](const OrderRow& r) { v.push_back(r); });
  return v;
}

}  // namespace fixture
