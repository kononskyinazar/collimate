#pragma once
// Checks v5 against v0 (SPEC §5.6): the frames every worker got, then all books at common cuts.
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <expected>
#include <vector>

#include "collimate/book.hpp"
#include "collimate/event.hpp"
#include "collimate/sharded.hpp"
#include "collimate/sinks.hpp"
#include "collimate/wire.hpp"

namespace collimate {

// Filters the file for one shard and compares it with what that worker consumed.
struct FrameCheck {
  wire::Bytes file;  // v0 has accepted these frames, so their lengths are good
  u32 shard = 0, shards = 1;
  std::size_t at = 0;
  bool same = true;

  void on_chunk(wire::Bytes got) noexcept {
    while (same && !got.empty()) {
      const wire::Bytes want = next();
      same = !want.empty() && want.size() <= got.size() && std::memcmp(want.data(), got.data(), want.size()) == 0;
      if (same) got = got.subspan(want.size());
    }
  }
  // True if the worker got all of its frames and nothing else.
  bool finished() noexcept { return same && next().empty(); }

 private:
  wire::Bytes next() noexcept {
    while (at < file.size()) {
      const wire::Bytes frame = file.subspan(at, 2u + wire::detail::load_be<u16>(&file[at]));
      at += frame.size();
      if (shard_of(wire::detail::load_be<u16>(&frame[3]), shards) == shard) return frame;
    }
    return {};
  }
};

struct ShardedReport {
  wire::Result frames = 0;  // v0's result
  const char* mismatch = nullptr;
  u64 cuts = 0, digest = 0, live_orders = 0;
  std::vector<u64> shard_frames;
};

// Replays bytes in pieces of `every` frames. v0 reads each piece first. After each piece
// all workers are done, so the books are at the same point of the day.
template <class Book>
ShardedReport verify_sharded(wire::Bytes bytes, std::size_t locates, Sharded<Book, FrameCheck>& v5, u64 every) {
  V0Book<> v0(locates);
  ShardedReport report;
  report.shard_frames.resize(v5.size());
  auto rest = [](const auto&) { return true; };
  auto consume = wire::book_consumer(v0, rest);
  std::vector<OrderRow> rows;

  auto compare = [&]() -> const char* {
    rows.clear();
    v0.walk([&](const OrderRow& r) { rows.push_back(r); });
    report.digest = walk_digest(v0);
    report.live_orders = rows.size();
    u64 digest = 0;
    for (u32 s = 0; s < v5.size(); ++s) {
      if (!v5.observer(s).finished()) return "frames of a shard";
      const Book& book = v5.book(s);
      if (!book.consistent()) return "structure";
      auto want = rows.begin();
      auto skip = [&] { want = std::find_if(want, rows.end(), [&](const OrderRow& r) { return shard_of(r.locate, v5.size()) == s; }); };
      bool same = true;
      book.walk([&](const OrderRow& r) {
        skip();
        same = same && want != rows.end() && *want++ == r;
      });
      skip();
      if (!same || want != rows.end()) return "queue rows";
      digest += book.sink().value();
    }
    return digest == report.digest ? nullptr : "digest";
  };

  std::size_t from = 0;
  do {
    std::size_t to = from;
    for (u64 n = 0; n < every && to + 2 <= bytes.size(); ++n) to += 2u + wire::detail::load_be<u16>(&bytes[to]);
    if (to > bytes.size() || bytes.size() - to < 2) to = bytes.size();  // v0 reports a cut frame
    const wire::Bytes piece = bytes.subspan(from, to - from);
    const wire::Result want = wire::scan(piece, consume);
    if (!want) {
      wire::Error e = want.error();
      e.frame += *report.frames;
      e.offset += from;
      report.frames = std::unexpected(e);
      return report;
    }
    report.frames = *report.frames + *want;
    for (u32 s = 0; s < v5.size(); ++s) v5.observer(s) = {piece, s, v5.size()};
    const auto got = v5.run(piece);
    report.mismatch = !got ? "rejected a piece that v0 accepted" : *got != *want ? "frame count" : compare();
    if (report.mismatch) return report;
    for (u32 s = 0; s < v5.size(); ++s) report.shard_frames[s] += v5.frames(s);
    ++report.cuts;
    from = to;
  } while (from < bytes.size());
  return report;
}

}  // namespace collimate
