#!/usr/bin/env python3
"""Compare collimate with two other ITCH programs, byte for byte (SPEC §6.8).

usage: crosscheck.py [--full] FILE

Clones the pinned tools into .ext/ on first use and needs build/release/dump.
--full compares every message and all 23 types over the whole file. Without it
the message checks stop after 6,000,000 frames.
"""
import argparse
import pathlib
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = pathlib.Path(__file__).resolve().parent.parent
EXT = ROOT / ".ext"
HERE = ROOT / "scripts" / "crosscheck"
DUMP = ROOT / "build" / "release" / "dump"
ITCHBOOK = EXT / "itchbook_dump"
PINS = {
    "bbalouki-itch": ("https://github.com/bbalouki/itch.git", "78b5f90bf5517a502793d693fb757a9f9f5e07c5"),
    "groovg-itch-book": ("https://github.com/groovg/itch-book.git", "b502b002abf650760b79c010b3ae3a8f82896ae8"),
}
BOOK_TAGS = "AFECXDU"
ALL_TAGS = "SRHYLVWKJhAFECXDUPQBINO"


def run(*cmd):
    subprocess.run([str(c) for c in cmd], check=True)


def set_up():
    for name, (url, commit) in PINS.items():
        repo = EXT / name
        if not repo.exists():
            run("git", "clone", "-q", url, repo)
            run("git", "-C", repo, "checkout", "-q", commit)
        head = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"], capture_output=True, text=True, check=True)
        if head.stdout.strip() != commit:
            sys.exit(f"{repo} is not at the pinned commit")
    source = HERE / "itchbook_dump.cpp"
    if not ITCHBOOK.exists() or ITCHBOOK.stat().st_mtime < source.stat().st_mtime:
        # Configuring fetches fixed-decimal and checks its SHA-256.
        repo, build = EXT / "groovg-itch-book", EXT / "build-itchbook"
        run("cmake", "-S", repo, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-Wno-dev", "--log-level=WARNING")
        run("c++", "-std=c++23", "-O2", "-Wall", "-Wextra", f"-I{repo}/include",
            f"-I{build}/_deps/fixed_decimal-src/cpp/include", source, "-o", ITCHBOOK)


def same(name, ours, theirs):
    """Runs two commands and compares their output while they run."""
    a, b = (subprocess.Popen([str(c) for c in cmd], stdout=subprocess.PIPE, bufsize=1 << 22) for cmd in (ours, theirs))
    nl = b"\n"
    rows = 0
    while True:
        x, y = a.stdout.read(1 << 22), b.stdout.read(1 << 22)
        if x != y:
            for p in (a, b):
                p.kill()
                p.wait()
            at = next((i for i, (p, q) in enumerate(zip(x, y)) if p != q), min(len(x), len(y)))
            start = x.rfind(b"\n", 0, at) + 1
            print(f"FAIL {name}: first difference after {rows + x.count(nl, 0, at)} equal rows\n"
                  f"  collimate {x[start:].split(nl)[0]!r}\n  other     {y[start:].split(nl)[0]!r}", flush=True)
            return False
        if not x:
            break
        rows += x.count(b"\n")
    codes = a.wait(), b.wait()
    ok = codes == (0, 0) and rows > 0
    print(f"{'ok  ' if ok else 'FAIL'} {name}: {rows:,} equal rows, exit codes {a.returncode} and {b.returncode}", flush=True)
    return ok


def every(minutes, start, stop):
    return ",".join(str(m * 60 * 10**9) for m in range(start, stop + 1, minutes))


def main():
    args = argparse.ArgumentParser()
    args.add_argument("--full", action="store_true")
    args.add_argument("file", type=pathlib.Path)
    args = args.parse_args()
    set_up()
    limit = 10**12 if args.full else 6_000_000

    # Five types do not occur on the two real days, so generated frames cover them.
    seeds = ROOT / "build" / "crosscheck-seeds"
    run(sys.executable, ROOT / "scripts" / "fuzz_seeds.py", seeds)
    python = [sys.executable, HERE / "bbalouki_dump.py", EXT / "bbalouki-itch"]
    day = [
        ("4 symbols, every 5 minutes, 04:00 to 20:00", every(5, 240, 1200), "AAPL,SPY,QQQ,TSLA"),
        ("all symbols, every 5 minutes, 09:30 to 10:00", every(5, 570, 600), "*"),
    ]
    checks = [
        ("bbalouki/itch, one generated frame of each type",
         [DUMP, "messages", seeds / "all-types", ALL_TAGS, 23], [*python, seeds / "all-types", ALL_TAGS, 23]),
        ("bbalouki/itch, all types",
         [DUMP, "messages", args.file, ALL_TAGS, limit], [*python, args.file, ALL_TAGS, limit]),
        (f"groovg/itch-book, types {BOOK_TAGS}",
         [DUMP, "messages", args.file, BOOK_TAGS, limit], [ITCHBOOK, "messages", args.file, BOOK_TAGS, limit]),
    ]
    for name, cuts, symbols in day:
        checks.append((f"groovg/itch-book, book of {name}",
                       [DUMP, "book", args.file, cuts, symbols], [ITCHBOOK, "book", args.file, cuts, symbols]))
    # Two at a time. Each check runs two programs, and each book needs about 1 GB.
    with ThreadPoolExecutor(2) as pool:
        ok = list(pool.map(lambda check: same(*check), checks))
    sys.exit(not all(ok))


if __name__ == "__main__":
    main()
