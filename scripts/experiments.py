#!/usr/bin/env python3
"""Time variants that did not ship against the code that did (SPEC §7, "What did not work").

usage: experiments.py [--rounds N] [--trials N] [--list] [NAME-FILTER ...]

Each variant patches a copy of the headers and bench. All builds finish before the first run.
Runs go one at a time, and each round runs the shipped code next to its variants. bench checks
every trial against v0, so a variant with a wrong book fails instead of getting a time. Two
rows check less. The L2 book has no queues to walk, so only its running digest is checked.
The router limit has no book, so only its frame count is checked.
"""
import argparse
import collections
import concurrent.futures as cf
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
FILE = ROOT / "data" / "01302019.NASDAQ_ITCH50"
TRAIN = ROOT / "data" / "12302019.NASDAQ_ITCH50"  # PGO never trains on the day it is timed on
WINDOW = 1_199_999_970
FLAGS = ["-std=c++23", "-O3", "-DNDEBUG", "-w"]
BOOK, WIRE, SHARD, AHEAD, BENCH = "fast_book.hpp", "wire.hpp", "sharded.hpp", "lookahead.hpp", "bench.cpp"

UNLINK_PREV = "*before[o.prev != 0] = o.next;"
UNLINK_NEXT = "*after[o.next != 0] = o.prev;"
PLACE = """    u32 prev = L.tail;
    while (prev && orders_[prev].ref > ref) [[unlikely]] prev = orders_[prev].prev;
    const u32 next = prev ? orders_[prev].next : L.head;
    orders_[i] = {ref, qty, lvl, prev, next, loc, s};
    (prev ? orders_[prev].next : L.head) = i;
    (next ? orders_[next].prev : L.tail) = i;
"""
SWITCH = "    switch (static_cast<char>(*p)) {\n#define"
SCAN = """    auto i = v_.end();
    while (i != v_.begin() && i[-1].key < key) --i;
    return i;"""
SCAN_NEON = """    const Entry* const first = v_.data();
    const Entry* e = first + v_.size();
    const uint32x4_t want = vdupq_n_u32(key);
    while (e - first >= 4) {
      const uint32x4x2_t four = vld2q_u32(&e[-4].key);
      const u64 less = vget_lane_u64(vreinterpret_u64_u16(vmovn_u32(vcltq_u32(four.val[0], want))), 0);
      if (~less) return v_.begin() + (e - first - std::countl_one(less) / 16);
      e -= 4;
    }
    while (e != first && e[-1].key < key) --e;
    return v_.begin() + (e - first);"""


def scan_by(n):
    """Counts n entries at a time. The keys are sorted, so the count is the length of the run."""
    return f"""    auto i = v_.end();
    while (i - v_.begin() >= {n}) {{
      u32 less = 0;
      for (int k = 1; k <= {n}; ++k) less += i[-k].key < key;
      i -= less;
      if (less != {n}) return i;
    }}
    while (i != v_.begin() && i[-1].key < key) --i;
    return i;"""


def window(w):
    return [(BOOK, "template <Sink S = NullSink, u32 W = 1024>", f"template <Sink S = NullSink, u32 W = {w}>")]


def ring_bits(k):
    return [(BENCH, "return V3Book<S>(caps); }", f"return V3Book<S>(caps, RingRefIndex(caps.orders, {k})); }}")]


def tests_first(*messages):
    """One comparison per message type, in this order, before the switch."""
    source = (ROOT / "include" / "collimate" / WIRE).read_text()
    case = source[source.index("#define COLLIMATE_WIRE_CASE(M)"):source.index("      COLLIMATE_WIRE_MESSAGES(COLLIMATE_WIRE_CASE)")]
    chain = "".join(f"    if (static_cast<char>(*p) == {m}::tag) {{\n      switch (0) {{\n        default: COLLIMATE_WIRE_FIRST({m})\n      }}\n      ++frame;\n      continue;\n    }}\n" for m in messages)
    first = case.replace("COLLIMATE_WIRE_CASE", "COLLIMATE_WIRE_FIRST").replace("case M::tag: {", "{")
    return [(WIRE, SWITCH, first + "\n" + chain + SWITCH)]


V4, V4_DIGEST, V2B, V5 = ["b3", "--book=v4"], ["b3", "--book=v4", "--digest"], ["b3", "--book=v2b"], ["b4"]
Variant = collections.namedtuple("Variant", "name base edits flags", defaults=[(), ()])
NO_BOOK = "const wire::Result r = scan_ahead(bytes, s.book, step);"
VARIANTS = [
    Variant("W=64", V4, window(64)),
    Variant("W=256", V4, window(256)),
    Variant("W=512", V4, window(512)),
    Variant("W=2048", V4, window(2048)),
    Variant("W=4096", V4, window(4096)),
    Variant("unlink that branches", V4, [
        (BOOK, UNLINK_PREV, "(o.prev ? orders_[o.prev].next : L.head) = o.next;"),
        (BOOK, UNLINK_NEXT, "(o.next ? orders_[o.next].prev : L.tail) = o.prev;")]),
    # An L2 book: no queue to walk, so the digest comes from the sink.
    Variant("no queue links (L2 only)", V4_DIGEST, [
        (BOOK, PLACE, "    orders_[i] = {ref, qty, lvl, 0, 0, loc, s};\n"),
        (BOOK, UNLINK_PREV, ""), (BOOK, UNLINK_NEXT, ""),
        (BOOK, "if (levels_[lvl].head) return;", "if (levels_[lvl].qty) return;"),
        (BENCH, "bool ok = live == want.live_orders && walk_digest(book) == want.digest;", "bool ok = true;")]),
    Variant("test A, D, U before the switch", V4, tests_first("AddOrder", "OrderDelete", "OrderReplace")),
    Variant("test D, A before the switch", V4, tests_first("OrderDelete", "AddOrder")),
    Variant("NEON scan of sorted levels, v2b", V2B, [
        (BOOK, SCAN, SCAN_NEON), (BOOK, "#include <algorithm>\n", "#include <arm_neon.h>\n#include <algorithm>\n")]),
    Variant("portable scan by 4, v4", V4, [(BOOK, SCAN, scan_by(4))]),
    Variant("NEON scan of the overflow, v4", V4, [
        (BOOK, SCAN, SCAN_NEON), (BOOK, "#include <algorithm>\n", "#include <arm_neon.h>\n#include <algorithm>\n")]),
    Variant("ThinLTO", V4, (), ("-flto=thin",)),
    Variant("PGO and ThinLTO", V4, (), ("-flto=thin", "PGO")),
    Variant("v5, 4 KB chunks", V5, [(SHARD, "kChunk = 16 * 1024", "kChunk = 4 * 1024")]),
    Variant("v5, 64 KB chunks", V5, [(SHARD, "kChunk = 16 * 1024", "kChunk = 64 * 1024")]),
    Variant("v5, 8 chunks per ring", V5, [(SHARD, "kChunks = 64", "kChunks = 8")]),
    Variant("v5, 256 chunks per ring", V5, [(SHARD, "kChunks = 64", "kChunks = 256")]),
    Variant("v5, 2^18 reference slots", V5, ring_bits(18)),
    Variant("v5, 2^20 reference slots", V5, ring_bits(20)),
    Variant("v5, FlatRefIndex, no hints", V5, [
        (BENCH, "Sharded<V3Book<S>> v5(n, [&] { return V3Book<S>(", "using Flat = FastBook<FlatRefIndex, DenseLadder<1024>, S>; Sharded<Flat> v5(n, [&] { return Flat("),
        (SHARD, NO_BOOK, "const wire::Result r = wire::scan(bytes, step);")]),
    # Limits, not candidates: they skip the book, so bench does not check one.
    Variant("limit: v5 router, workers discard", V5, [
        (SHARD, NO_BOOK, "u64 n = 0; for (std::size_t at = 0; at < bytes.size(); ++n) at += 2u + wire::detail::load_be<u16>(&bytes[at]); const wire::Result r = n;"),
        (BENCH, "return live == want.live_orders && digest == want.digest;", "return true;")]),
]


def build(tmp, i, edits, flags, profile=None):
    src = tmp / f"src{i}"
    if not src.exists():
        shutil.copytree(ROOT / "include", src / "include")
        shutil.copy(ROOT / "bench" / BENCH, src / BENCH)
        for name, old, new in edits:
            path = src / BENCH if name == BENCH else src / "include" / "collimate" / name
            text = path.read_text()
            if text.count(old) != 1:
                sys.exit(f"stale edit in {name}: the old text occurs {text.count(old)} times: {old[:60]!r}")
            path.write_text(text.replace(old, new))
    exe = tmp / f"bench{i}{'-train' if profile == 'generate' else ''}"
    pgo = {None: [], "generate": ["-fprofile-instr-generate"]}.get(profile, [f"-fprofile-instr-use={profile}"])
    r = subprocess.run(["c++", *FLAGS, *flags, *pgo, f"-I{src / 'include'}", str(src / BENCH), "-o", str(exe)],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"variant {i} does not build:\n{r.stderr[:3000]}")
    return exe


def build_pgo(tmp, i, edits, flags):
    exe = build(tmp, i, edits, flags, "generate")
    end = 0
    with open(TRAIN, "rb") as f:
        data = f.read(600_000_000)
    while end + 2 <= len(data) and (after := end + 2 + struct.unpack_from(">H", data, end)[0]) <= len(data):
        end = after
    ref, raw, merged = tmp / "train.tsv", tmp / "train.profraw", tmp / "train.profdata"
    env = {"LLVM_PROFILE_FILE": "/dev/null"}
    ref.write_text(subprocess.run([exe, "reference", str(end), TRAIN], env=env, check=True, capture_output=True, text=True).stdout)
    subprocess.run([exe, *V4, f"--bytes={end}", "--trials=1", f"--reference={ref}", TRAIN],
                   env={"LLVM_PROFILE_FILE": str(raw)}, check=True, capture_output=True)
    subprocess.run(["xcrun", "llvm-profdata", "merge", "-o", merged, raw], check=True)
    return build(tmp, i, edits, flags, merged)


def time_one(exe, mode, trials):
    r = subprocess.run([exe, *mode, f"--bytes={WINDOW}", f"--trials={trials}", f"--reference={ROOT / 'bench' / 'reference.tsv'}", FILE],
                       capture_output=True, text=True)
    for line in r.stdout.splitlines():
        if r.returncode == 0 and line.startswith("summary\tmedian"):
            return float(line.split("\t")[2])
    sys.exit(f"{mode} failed:\n{r.stdout[-800:]}{r.stderr[-800:]}")


def main():
    args = argparse.ArgumentParser()
    args.add_argument("--rounds", type=int, default=3)
    args.add_argument("--trials", type=int, default=3)
    args.add_argument("--list", action="store_true")
    args.add_argument("filters", nargs="*")
    args = args.parse_args()
    chosen = [v for v in VARIANTS if not args.filters or any(f in v.name for f in args.filters)]
    if args.list or not chosen:
        sys.exit("\n".join(v.name for v in VARIANTS))
    with tempfile.TemporaryDirectory(prefix="collimate-exp-") as tmp:
        tmp = pathlib.Path(tmp)
        jobs = [Variant("shipped", None), *chosen]
        with cf.ThreadPoolExecutor(4) as pool:
            exes = list(pool.map(lambda j: (build_pgo if "PGO" in j[1].flags else build)(
                tmp, j[0], j[1].edits, [f for f in j[1].flags if f != "PGO"]), enumerate(jobs)))
        times = collections.defaultdict(list)
        for i in range(args.rounds):
            for mode in dict.fromkeys(tuple(v.base) for v in chosen):
                runs = [(mode, exes[0]), *((v.name, exe) for v, exe in zip(chosen, exes[1:]) if tuple(v.base) == mode)]
                for name, exe in runs[::-1] if i % 2 else runs:  # so that drift favours neither side
                    times[name].append(time_one(exe, mode, args.trials))
    show = lambda t: f"{sorted(t)[len(t) // 2]:.2f}\t{min(t):.2f}\t{max(t):.2f}"
    print("variant\tns_per_frame\tmin\tmax\tshipped\tmin\tmax")
    for v in chosen:
        print(f"{v.name}\t{show(times[v.name])}\t{show(times[tuple(v.base)])}")


if __name__ == "__main__":
    main()
