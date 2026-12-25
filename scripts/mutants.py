#!/usr/bin/env python3
"""Plant one bug at a time in the headers and check that the named test catches it (SPEC §6.7).

usage: mutants.py [--cxx COMPILER] [NAME-FILTER ...]

Each row names the test and the text its failure output must contain, or "hang". For book mutations in
diff_test, a reason without "walk" comes from the per-update comparison.
"""
import argparse
import concurrent.futures as cf
import os
import pathlib
import re
import signal
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
BOOK, TICK, WIRE, VERIFY, AHEAD, MEASURE, SHARDED = "fast_book.hpp", "tick_book.hpp", "wire.hpp", "verify.hpp", "lookahead.hpp", "measure.hpp", "sharded.hpp"
DIFF, LADDER, INDEX, FAST, TICKS, ALLOC, LOOK, TRIAL, SHARDS = "diff_test", "ladder_test", "ref_index_test", "fast_book_test", "tick_book_test", "alloc_test", "lookahead_test", "measure_test", "sharded_test"

REPLACED = "    return place(i, loc, new_ref, o.side, qty, px);\n"
MOVE_TO_HEAD = """    if (!place(i, loc, new_ref, o.side, qty, px)) return false;
    if (Order& n = orders_[i]; n.prev) {
      Level& L = levels_[n.lvl];
      orders_[n.prev].next = n.next;
      (n.next ? orders_[n.next].prev : L.tail) = n.prev;
      n.prev = 0;
      n.next = L.head;
      orders_[L.head].prev = i;
      L.head = i;
    }
    return true;
"""

# name, file, old text, new text, test, expected output
MUTANTS = [
    # queue
    ("replace keeps the queue head", BOOK, REPLACED, MOVE_TO_HEAD, DIFF, "level"),
    ("insert in arrival order", BOOK, "if (orders_[prev].ref <= ref) [[likely]] {", "if (true) {", DIFF, "level"),
    ("append skips prev.next", BOOK, "*before[prev != 0] = i;", "if (!prev) L.head = i;", DIFF, "queue links"),
    ("new level has no head", BOOK, "*before[prev != 0] = i;", "if (prev) orders_[prev].next = i;", DIFF, "level"),
    ("unlink skips prev.next", BOOK, "*before[o.prev != 0] = o.next;", "if (!o.prev) L.head = o.next;", DIFF, "queue links"),
    ("unlink skips next.prev", BOOK, "*after[o.next != 0] = o.prev;", "if (!o.next) L.tail = o.prev;", DIFF, "level"),
    ("unlink writes prev.prev", BOOK, "*before[o.prev != 0] = o.next;", "(o.prev ? orders_[o.prev].prev : L.head) = o.next;", DIFF, "queue links"),
    ("insert skips next.prev", BOOK, "(next ? orders_[next].prev : L.tail) = i;", "if (!next) L.tail = i;", DIFF, "queue links"),
    # quantities, prices, fills
    ("unlink keeps the level quantity", BOOK, "    L.qty -= o.qty;\n    if ((o.prev | o.next) == 0) {", "    if ((o.prev | o.next) == 0) {\n      L.qty = 0;", DIFF, "level"),
    ("free level keeps its quantity", BOOK, "    L.qty -= o.qty;\n", "    if (o.prev | o.next) L.qty -= o.qty;\n", DIFF, "walk: structure"),
    ("level keeps an old price", BOOK, "    L.price = px;\n", "    if (!L.price) L.price = px;\n", DIFF, "top of book"),
    ("reduce keeps the level quantity", BOOK, "    L.qty -= n;\n", "", DIFF, "top of book"),
    ("C moves the resting price", BOOK, "sink_.on_fill({ref, match, n, px, loc, o.side, printable});", "sink_.on_fill({ref, match, n, px, loc, o.side, printable}); levels_[o.lvl].price = px;", DIFF, "top of book"),
    ("C fills at the resting price", BOOK, "sink_.on_fill({ref, match, n, px, loc, o.side, printable});", "sink_.on_fill({ref, match, n, o.price, loc, o.side, printable});", DIFF, "fill"),
    ("share check is off by one", BOOK, "(n - 1u < o.qty)", "(n <= o.qty)", FAST, "!apply(book, e)"),
    ("level total overflows silently", BOOK, "if (L.qty + qty < qty) [[unlikely]] return false;", "", FAST, "!apply(book, e)"),
    ("ownership check dropped", BOOK, "return (o.loc == loc) & ", "return (loc == loc) & ", FAST, "!apply(book, e)"),
    # pools
    ("delete leaks the order slot", BOOK, "    orders_.free(i);\n    remove_order(o);\n", "    remove_order(o);\n", DIFF, "walk: structure"),
    ("full fill leaks the order slot", BOOK, "      orders_.free(i);\n      remove_order(copy);\n", "      remove_order(copy);\n", DIFF, "walk: structure"),
    ("empty level leaks", BOOK, "      levels_.free(o.lvl);\n", "", DIFF, "walk: structure"),
    ("empty level stays in the ladder", BOOK, "      ladder(o.loc).erase(o.side, o.price);\n", "", DIFF, "top of book"),
    ("pool overruns its capacity", BOOK, "    else if (used) out_of_capacity(what);\n", "", FAST, "aborts"),
    ("full pool aborts when it is not needed", BOOK, "else if (used) out_of_capacity(what);", "else out_of_capacity(what);", FAST, "aborts"),
    ("peeked level is always taken", BOOK, "free_ = used ? next : head;", "free_ = next;", DIFF, "walk: structure"),
    # reference index
    ("backward shift is off by one", BOOK, "& mask_) < ((j - hole) & mask_)) continue;", "& mask_) <= ((j - hole) & mask_)) continue;", INDEX, "CHECK"),
    ("backward shift never happens", BOOK, "      t_[hole] = t_[j];\n      hole = j;\n", "", INDEX, "CHECK"),
    ("only 32 reference bits compared", BOOK, "t_[i].tag == u32(ref) && pool[t_[i].idx].ref == ref", "t_[i].tag == u32(ref)", INDEX, "CHECK"),
    ("ring drops the evicted order", BOOK, "else if (!spill_.insert(pool[old].ref, old, pool)) return false;", "", INDEX, "CHECK"),
    ("ring forgets the order it moved", BOOK, "if (k < group_) ring_[h ^ k] = old;", "if (k < group_) (void)old;", INDEX, "CHECK"),
    ("ring moves an order over another", BOOK, "while (k < group_ && ring_[h ^ k]) ++k;", "", INDEX, "CHECK"),
    ("ring finds only home and spill", BOOK, "      if (const u32 i = ring_[h ^ k]; i && pool[i].ref == ref) return i;\n", "      if (k == 0) return 0;\n", INDEX, "CHECK"),
    ("ring takes a neighbour's order", BOOK, "slot && pool[slot].ref == ref) return std::exchange", "slot) return std::exchange", INDEX, "CHECK"),
    ("compact index is full too late", BOOK, "cap_(compact ? max_live : (mask_ >> 1) + 1)", "cap_(mask_ + 1)", FAST, "aborts"),
    # sorted side
    ("sorted scan is off by one", BOOK, "base[n - 1].key >= key)", "base[n - 1].key > key)", LADDER, "CHECK"),
    ("search by halves is off by one", BOOK, "base[lo + half - 1].key >= key", "base[lo].key >= key", LADDER, "CHECK"),
    ("sorted side overruns its capacity", BOOK, "if (v_.size() == v_.capacity()) [[unlikely]] out_of_capacity(\"price ladder\");", "", FAST, "aborts"),
    ("merge overruns its capacity", BOOK, "if (to > v_.capacity()) [[unlikely]] out_of_capacity(\"price ladder\");", "", FAST, "aborts"),
    ("merge allocates", BOOK, "    v_.resize(to);", "    std::vector<Entry> grown;\n    grown.reserve(v_.capacity());\n    grown = v_;\n    grown.resize(to);\n    v_.swap(grown);", ALLOC, "CHECK"),
    # dense ladder
    ("clear keeps the slot", BOOK, "      slot[r] = 0;\n", "", DIFF, "walk: structure"),
    ("clear keeps the bit", BOOK, "const u64 w = bits[r / 64] &= ~(u64{1} << (r % 64));", "const u64 w = bits[r / 64] & ~(u64{1} << (r % 64));", DIFF, "walk: structure"),
    ("clear keeps the summary bit", BOOK, "      summary &= ~(u64{w == 0} << (r / 64));\n", "      (void)w;\n", LADDER, "CHECK"),
    ("set forgets the summary bit", BOOK, "      summary |= u64{1} << (r / 64);\n", "", LADDER, "CHECK"),
    ("next skips the rest of its word", BOOK, "u64 word = bits[w] & ~u64{0} << (r % 64);", "u64 word = r % 64 ? 0 : bits[w];", LADDER, "CHECK"),
    ("sub-penny price in a cent slot", BOOK, "      const u32 tick = std::rotr(px, 2) * kInv25;\n", "      const u32 tick = px / kTick;\n", DIFF, "top of book"),
    ("best ignores the overflow", BOOK, "if (h.overflow_leads(s, r)) return h.overflow.entries().back().lvl;", "", DIFF, "top of book"),
    ("recenter forgets the old window", BOOK, "      overflow.merge(n, ", "      n = 0;\n      overflow.merge(n, ", DIFF, "walk: structure"),
    ("recenter keeps old slots", BOOK, "std::exchange(slot[r], 0u)", "slot[r]", DIFF, "walk: structure"),
    ("recenter keeps old bits", BOOK, "      bits = {};\n", "", DIFF, "top of book"),
    ("moved levels stay in the overflow", BOOK, "        return r < W;\n      });", "        return false;\n      });", LADDER, "ladder.audit(s)"),
    ("sub-penny best moves the window", BOOK, " && key_of(s, h.overflow.entries().back().key) % kTick == 0", "", LADDER, "recenters"),
    # lookahead and reuse
    ("group frame misses the length prefix", AHEAD, "cur += 2 + ", "cur += ", LOOK, "CHECK"),
    ("group applies frames in reverse", AHEAD, "i = kGroup, rest = Code; i--; rest /= kKinds) k[i]", "i = 0, rest = Code; i < kGroup; ++i, rest /= kKinds) k[i]", LOOK, "CHECK"),
    ("group skips the length check", WIRE, "load_be<u16>(f) != M::length || ", "", LOOK, "CHECK"),
    ("group skips the side check", WIRE, "|| !side_ok<M>(p) ||", "||", LOOK, "CHECK"),
    ("rejected frame is applied twice", AHEAD, "group[n], first + n, reject);", "group[n], first + n, consume);", LOOK, "CHECK"),
    ("fault names the wrong frame", AHEAD, "scan_from(bytes, group[n], first + n,", "scan_from(bytes, group[n], first,", LOOK, "CHECK"),
    ("last groups are dropped", AHEAD, "(more = more && read()) || head != tail", "(more = more && read())", LOOK, "CHECK"),
    ("hint reads the wrong reference bytes", AHEAD, "load_be<u64>(f + 2 + 11)", "load_be<u64>(f + 2 + 10)", LOOK, "CHECK"),
    ("index hint comes late", AHEAD, "frames[(i + 2 * distance) % kBuf]", "frames[(i + 2 * distance - (distance > 0)) % kBuf]", LOOK, "CHECK"),
    ("order hint comes too early", AHEAD, "frames[(i + distance) % kBuf]", "frames[(i + distance + (distance > 0)) % kBuf]", LOOK, "CHECK"),
    ("cleared pool keeps its free list", BOOK, "    std::ranges::fill(v_, T{});\n    link_all();\n", "    std::ranges::fill(v_, T{});\n", LOOK, "CHECK"),
    ("cleared ring keeps its orders", BOOK, "    std::ranges::fill(ring_, 0u);\n", "", LOOK, "CHECK"),
    ("cleared spill keeps its orders", BOOK, "    spill_.clear();\n", "", LOOK, "CHECK"),
    ("cleared window keeps its place", BOOK, "      h.anchor = h.recenters = 0;", "      h.recenters = 0;", LOOK, "recenters"),
    # v5's book
    ("window covers one tick more", TICK, "return key - anchor < W;", "return key - anchor <= W;", TICKS, "CHECK"),
    ("level at the edge stays in a moved window", TICK, "anchor + r - to < W;)", "anchor + r - to <= W;)", TICKS, "CHECK"),
    ("level that left keeps its bit", TICK, "      drop_if(true, key);\n", "", TICKS, "CHECK"),
    ("level that came in gets no bit", TICK, "      queue(key) = e.q;\n      use(key);", "      queue(key) = e.q;", TICKS, "CHECK"),
    ("level that left keeps its queue", TICK, "std::exchange(queue(key), Queue{})", "queue(key)", TICKS, "CHECK"),
    ("empty tick keeps its bit", TICK, "h.drop_if((o.prev | o.next) == 0, o.lvl);", "", TICKS, "CHECK"),
    ("tick is dropped with orders left", TICK, "h.drop_if((o.prev | o.next) == 0, o.lvl);", "h.drop_if(o.next == 0, o.lvl);", TICKS, "CHECK"),
    ("empty overflow level stays", TICK, "if ((o.prev | o.next) == 0) h.far.erase(key);", "", TICKS, "CHECK"),
    ("sub-penny best moves v5's window", TICK, "|| tick_key(s, key_of(s, far.best().key)) == kNoTick) return q;", ") return q;", TICKS, "CHECK"),
    ("overflow queue is stale after a move", TICK, "if (!covers(key)) return far.at(key_of(s, px));", "if (!covers(key)) return q;", TICKS, "CHECK"),
    ("overflow level keeps its quantity", TICK, " : h.far.at(key_of(o.side, o.price))).qty -= n;", " : h.queue(o.lvl)).qty -= n;", TICKS, "CHECK"),
    ("late reference goes to the tail", TICK, "if (orders_[prev].ref > ref) [[unlikely]] return place_slow(i, loc, ref, s, qty, px);\n", "", TICKS, "CHECK"),
    ("cleared window keeps its bits", TICK, "      h.used = {};\n", "", TICKS, "CHECK"),
    ("cleared window keeps its anchor", TICK, "      h.anchor = Half::kNoWindow;\n", "", TICKS, "CHECK"),
    ("tick total overflows silently", TICK, "    if (q.qty + qty < qty) [[unlikely]] return false;\n", "", TICKS, "CHECK"),
    ("next stops before the wrapped word", TICK, "while (r < W) {", "while (r < W - 64) {", TICKS, "CHECK"),
    # benchmark trials
    ("trial may be incomplete", MEASURE, ': !complete             ? "incomplete"', "", TRIAL, "incomplete"),
    ("trial may read from disk", MEASURE, ': used.read_from_disk() ? "read from disk"', "", TRIAL, "read from disk"),
    ("trial may allocate", MEASURE, ': forbidden_allocations ? "allocated"', "", TRIAL, "allocated"),
    ("trial may be wrong", MEASURE, ': !correct              ? "wrong result"', "", TRIAL, "wrong result"),
    # v5
    ("router drops the last chunk", SHARDED, "if (open[p].to != open[p].chunk->data.data()) finish(p);", "(void)p;", SHARDS, "!once.mismatch"),
    ("router reads the wrong field", SHARDED, "std::memcpy(&raw, at + 3, sizeof raw);", "std::memcpy(&raw, at + 5, sizeof raw);", SHARDS, "!r.mismatch"),
    ("router copies stale bytes", SHARDED, "        std::memcpy(to, at, 48);\n", "", SHARDS, "CHECK"),
    ("router cuts long frames", SHARDED, "if (size > 48) [[unlikely]] std::memcpy(to + 48, at + 48, kCopy - 48);", "", SHARDS, "CHECK"),
    ("router loses the fourth frame's place", SHARDED, "at = d0 + d + 8;", "at = d0 + d + 8 + (d == 36);", SHARDS, "CHECK"),
    ("router helps and keeps the partition", SHARDED, "    ready_.fetch_or(u64{1} << p, std::memory_order_release);\n    return true;\n", "    return true;\n", SHARDS, "hang"),
    ("router gives back a partition with no chunk", SHARDED, "fetch_sub(1, std::memory_order_acq_rel) == 1) return true;", "fetch_sub(1, std::memory_order_acq_rel) == 1 && most != 1) return true;", SHARDS, "CHECK"),
    ("router helps with a partition it did not claim", SHARDED, "if (ready == 0 || !(ready_.fetch_and(~bit, std::memory_order_acquire) & bit)) return;", "if (ready == 0) return;", SHARDS, "CHECK"),
    ("router changes a control frame", SHARDED, "      open[p].to = to + size;", "      if (to[2] == std::byte{'S'}) to[6] ^= std::byte{1};\n      open[p].to = to + size;", SHARDS, "!r.mismatch"),
    ("worker decodes half of a chunk twice", SHARDED, "const wire::Result r = scan_ahead(wire::Bytes{c.data.data(), c.size}, s.book, step);", "const wire::Bytes all{c.data.data(), c.size}; wire::Result r = 0; for (int i = 0; i < 2 && r; ++i) if (const auto half = scan_ahead(all.first(all.size() / 2), s.book, step)) r = *r + *half; else r = half;", SHARDS, "!once.mismatch"),
    ("worker keeps the last run's count", SHARDED, "      s.frames = 0;\n", "", SHARDS, "!r.mismatch"),
    ("worker gives up with a chunk left", SHARDED, "fetch_sub(1, std::memory_order_acq_rel) == 1)", "fetch_sub(1, std::memory_order_acq_rel) <= 2)", SHARDS, "CHECK"),
    ("two workers own a partition", SHARDED, "if (shards_[p].queued.fetch_add(1, std::memory_order_acq_rel) == 0)", "if (shards_[p].queued.fetch_add(1, std::memory_order_acq_rel) < 2)", SHARDS, "CHECK"),
    ("chunk is free before it is read", SHARDED, "      const Chunk& c = chunks_[chunk];\n", "      const Chunk& c = chunks_[chunk];\n      free_[chunk / 64].fetch_or(u64{1} << (chunk % 64), std::memory_order_release);\n", SHARDS, "CHECK"),
    ("worker keeps the last run's queue", SHARDED, "      s.head = 0;\n", "", SHARDS, "CHECK"),
    ("shards share a ladder index", SHARDED, "return u16(index * parts_ + part_);", "return u16(index * parts_);", SHARDS, "CHECK"),
    # the checker
    ("step ignores fills", VERIFY, 'if (b.sink().fills != v0_.sink().fills) return "fill";', "", DIFF, "probe: fill"),
    ("step ignores deltas", VERIFY, 'if (b.sink().deltas != v0_.sink().deltas) return "delta";', "", DIFF, "probe: delta"),
    ("step ignores the top", VERIFY, 'if (b.top(e.loc, s) != v0_.top(e.loc, s)) return "top of book";', "(void)s;", DIFF, "probe: top of book"),
    ("step ignores levels", VERIFY, 'if (b.level(e.loc, at.side, px) != v0_.level(e.loc, at.side, px)) return "level";', "(void)px;", DIFF, "probe: level"),
    ("step ignores links", VERIFY, 'if (b.links(ref) != v0_.links(ref)) return "queue links";', "(void)ref;", DIFF, "probe: queue links"),
    ("step skips the walk for order 0", VERIFY, "return same && (!v0_.live(0) || walk());", "return same;", DIFF, "zero.step"),
    ("walk skips the structure", VERIFY, 'if (!b.consistent()) return "walk: structure";', "", DIFF, "probe: walk: structure"),
    ("walk accepts missing rows", VERIFY, "if (!same || i != rows_.size())", "if (!same)", DIFF, "probe: walk: queue rows"),
    ("walk skips the digest", VERIFY, 'return b.sink().digest.value() == digest ? nullptr : "walk: digest";', "(void)digest; return nullptr;", DIFF, "probe: walk: digest"),
]


def run_test(cxx, work, test, header=None, text=None, limit=120):
    """Returns (built, exit code, output) of one test, with one header replaced."""
    work.mkdir()
    include = work / "include" / "collimate"
    shutil.copytree(ROOT / "include" / "collimate", include)
    if header:
        (include / header).write_text(text)
    exe = work / test
    build = subprocess.run(
        [*cxx, "-std=c++23", "-O1", "-w", f"-I{include.parent}", str(ROOT / "tests" / f"{test}.cpp"), "-o", str(exe)],
        capture_output=True, text=True)
    if build.returncode:
        return False, build.returncode, build.stderr
    try:
        ran = subprocess.run([str(exe)], capture_output=True, text=True, errors="replace", timeout=limit)
    except subprocess.TimeoutExpired:
        return True, None, "timeout"
    return True, ran.returncode, ran.stdout + ran.stderr


def main():
    args = argparse.ArgumentParser()
    args.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args.add_argument("filters", nargs="*")
    args = args.parse_args()
    cxx = args.cxx.split()
    chosen = [m for m in MUTANTS if not args.filters or any(f in m[0] for f in args.filters)]
    if not chosen:
        sys.exit("no mutant matches")

    failures = 0
    with tempfile.TemporaryDirectory(prefix="collimate-mutants-") as tmp, \
            cf.ThreadPoolExecutor(max(1, (os.cpu_count() or 2) // 2)) as pool:
        tmp = pathlib.Path(tmp)
        tests = sorted({m[4] for m in chosen})
        for test, (built, code, out) in zip(tests, pool.map(lambda t: run_test(cxx, tmp / t, t), tests)):
            if not built or code != 0:
                sys.exit(f"{test} fails without a planted bug:\n{out[-2000:]}")

        def check(job):
            i, (_, header, old, new, test, want) = job
            source = (ROOT / "include" / "collimate" / header).read_text()
            if source.count(old) != 1:
                return f"STALE: the old text occurs {source.count(old)} times"
            built, code, out = run_test(cxx, tmp / f"m{i}", test, header, source.replace(old, new), 30 if want == "hang" else 120)
            first = (out.strip().splitlines() or [""])[0][:150]
            if not built:
                return f"DOES NOT BUILD: {out[:600]}"
            if code == 0:
                return "MISSED"
            if want == "hang":
                return None if code is None else f"WRONG REASON: exit {code}, wanted a hang"
            lines = out.splitlines()
            if want.startswith("probe: "):
                matched = want in lines
            elif test == DIFF and want != "zero.step":
                matched = any(re.fullmatch(r"seed \d+, book \d+: " + re.escape(want), line) for line in lines)
            else:
                matched = any(re.search(r":\d+: CHECK(?:_EQ)? failed: ", line) and
                              (want == "CHECK" or want in line.split(" failed: ", 1)[1]) for line in lines)
            return None if code == -signal.SIGABRT and matched else f"WRONG REASON: exit {code}, wanted {want!r}, got {first!r}"

        for (name, *_, test, want), problem in zip(chosen, pool.map(check, enumerate(chosen))):
            failures += problem is not None
            print(f"{'FAIL' if problem else 'ok  '} {name} [{test}: {want}]{' ' + problem if problem else ''}", flush=True)
    print(f"{len(chosen) - failures} of {len(chosen)} planted bugs caught")
    sys.exit(failures != 0)


if __name__ == "__main__":
    main()
