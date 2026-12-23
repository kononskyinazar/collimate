# External cross-check tools: W1 capability test

Scope: SPEC §6.8, W1 slice. This page records what two third-party ITCH tools can and cannot produce at pinned commits, and what claims W3 can make from each.

## Verdict

| Tool | Role | Verdict |
|---|---|---|
| `bbalouki/itch` | Independent decoder | Usable for field-level decode equality (M). Has no book, so it supports no L, R, or Z claim. |
| `groovg/itch-book` | Independent book | Usable for L, Z, and per-order quantities via a small C++ adapter. Ranks within a level by arrival order rather than ascending ref (SPEC §5.2, A1), so R rank is a different model. The adapter tracks MPID separately, so the R `mpid` column is not independent evidence. |

Both repositories exist under the named owners.

## Pins

| | `bbalouki/itch` | `groovg/itch-book` |
|---|---|---|
| Commit | `78b5f90bf5517a502793d693fb757a9f9f5e07c5` (2026-07-27) | `b502b002abf650760b79c010b3ae3a8f82896ae8` (2026-09-22) |
| Tree SHA | `77349f33f6a9f0426166dbaecb281b6a5ae04423` | `db6eebb5e767caf8a1768d8515a28f264f1643cc` |
| Release tag | `v1.6.4` (package `itchfeed`) | none (`v0.2.1` is 6 commits behind HEAD) |
| License | MIT | MIT |
| Language | Pure Python 3.9+ (`ITCH_NO_CPP=1` skips optional `itchcpp`) | Header-only C++23 core + Python package |
| Dependency | none | `groovg/fixed-decimal` at `a25e15801e32977df9abbea6a1819eecc9befaa9`, SHA-256 `aedd636c8ba9874f7fdeda5b7e7d08f4a6a38c9cb0cc330153865bfe7202d5fa` (MIT), fetched via CMake `FetchContent` |
| Repo metadata | created 2025-04-26, 15 stars | created 2026-07-07, 4 stars, single author |

Pin trees rather than tarballs, and vendor the `fixed-decimal` tarball in W3 so offline builds work.

Environment: Apple M5, macOS (Darwin 25.6.0), Homebrew clang 23.1.8, CMake 4.5.2, Ninja 1.13.2, Python 3.14.7.

## Capability matrix

| Capability | `bbalouki/itch` | `groovg/itch-book` |
|---|---|---|
| Builds on macOS | Pure Python (`ITCH_NO_CPP=1`). 100/100 upstream pytest pass | Clean Release build with `-Wall -Wextra -Werror`. 5/5 upstream CTest pass |
| Full day (12302019, 8.25 GB) | 268,744,780 frames in 467 s (printing 263M M lines to a hash pipe) | 268,744,780 messages in 19.7 s via `itch-replay --book` (01302019: 368,366,634 in 28.1 s) |
| Types decoded | All 23 (`SAFECXDUBHRYPQINLVWKJhO`) | 17 decoded (`S R H Y h J A F E C X D U P Q B I`); `L V W K N O` skipped to `on_other` |
| Fields (M) | Exact integer prices on the pure-Python path (`decode()` converts to float; avoid it) | Exact `Fixed<4,...,int64>::raw()` for the 17 decoded types |
| Level totals (L) | No | Yes: `Level{key, shares, head, tail, orders}` via `book->side(buy)` |
| Order rows (R) | No | Ref and quantity match; rank is arrival order (`Level::head` via `Order::next`); MPID is absent |
| Counts (Z) | No | Yes: `side().size()` and sum of `Level::orders` |
| Cut control | Frame ordinal by counting yielded messages; stops after `S`/`C` | Stateless `parse()` over a byte span; adapter cuts at any frame or timestamp |
| Timestamps | 48-bit integer nanoseconds (`message.timestamp`) | `hdr.timestamp` (`u48`, nanoseconds), unused by book |
| Framing strictness | Rejects nonzero high length byte and unknown tags; drops incomplete tail | Trusts length prefix; skips and counts unknown or bad-length frames; `len == 0` stops |

## Commands run and outcomes

All clones and outputs stayed under `.ext/` (gitignored). No upstream build script ran with elevated rights; Python imported `bbalouki/itch` directly via `sys.path`.

```sh
git clone https://github.com/bbalouki/itch.git .ext/bbalouki-itch          # 78b5f90, v1.6.4
git clone https://github.com/groovg/itch-book.git .ext/groovg-itch-book    # b502b00
cmake -S .ext/groovg-itch-book -B .ext/build-itchbook -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++
cmake --build .ext/build-itchbook                                          # 18/18 targets
ctest --test-dir .ext/build-itchbook                                       # 5/5 passed
python3 -m venv .ext/venv && .ext/venv/bin/pip install pytest
(cd .ext/bbalouki-itch && ITCH_NO_CPP=1 ../venv/bin/python -m pytest -q tests)  # 100 passed
```

Prefix sample: first 6,111,472 frames of 12302019 (200,000,045 bytes, SHA-256 `4620e56f2a0f9b0f942955157809b0df5d17dda47d441276724a008ecae3119e`).

### `itch-book` on real days

```text
$ itch-replay 12302019.NASDAQ_ITCH50 --book
adds 118631456   executes 5822741   cancels 2787676   deletes 114360997   replaces 21639067
missing 0   dup refs 0   rejected 0   clamped 0
books 8907 (0 crossed at close)   live 0 orders
messages 268744780   elapsed 19.669 s   13.7 M msg/s
```

On 01302019 it processed 368,366,634 messages in 28.1 s with all fault counters at 0 and 0 crossed books at close. Because its repair paths (evicting duplicate refs, clamping over-sized executes, rejecting zero-share adds) never triggered on either day, they cannot hide a collimate bug on these files.

### Decoder agreement (`bbalouki` vs `itch-book`)

Both spike adapters print one `M` line per book-affecting message (`A F E C X D U`) with frame ordinal, tag, locate, tracking number, timestamp, and payload fields, then compare SHA-256 hashes of the streams:

| Input | M lines | `bbalouki` SHA-256 | `itch-book` SHA-256 |
|---|---|---|---|
| 12302019, all 268,744,780 frames | 263,241,937 | `bde5ebebe9e6055988eeceb30f4491b01b7bf92b6171f3db9f212378b45f902b` | `bde5ebebe9e6055988eeceb30f4491b01b7bf92b6171f3db9f212378b45f902b` |
| 01302019, first 6,000,000 frames | not counted | `27984a417d25dc0ef4d354341252084e3b3566515a6c20074e3b2665b9cda846` | `27984a417d25dc0ef4d354341252084e3b3566515a6c20074e3b2665b9cda846` |

Per-tag counts from `bbalouki` on 12302019: `A 117145568, C 99917, D 114360997, E 5722824, F 1485888, H 8966, I 4024315, J 34, K 3, L 215161, P 1218602, Q 17836, R 8906, S 6, U 21639067, V 1, X 2787676, Y 9013`. Types `B W N h O` do not appear on 12302019.

### Snapshots from `itch-book`

`docs/external-tools-spike/itchbook_dump.cpp` uses only the public C++ API:

```sh
clang++ -std=c++23 -O2 -Wall -Wextra -I .ext/groovg-itch-book/include \
  -I .ext/build-itchbook/_deps/fixed_decimal-src/cpp/include \
  docs/external-tools-spike/itchbook_dump.cpp -o .ext/itchbook_dump
.ext/itchbook_dump data/12302019.NASDAQ_ITCH50 t34200000000000,t36000000000000,999999999 AAPL,SPY,QQQ,TSLA
.ext/itchbook_dump data/12302019.NASDAQ_ITCH50 t34200000000000,t36000000000000 '*'
```

- AAPL (13), QQQ (6556), SPY (7451), TSLA (7992) at 09:30 (frame 6,696,719) and 10:00 (frame 39,513,963): 37.3 s wall; 12,120 L, 46,293 R, and 8 Z rows.
- All 8,906 directory symbols at 09:30 and 10:00: 4.7 s wall, 120 MB TSV; 255,863 and 714,068 L rows, 414,434 and 1,663,112 R rows.
- `check_snapshot.awk` verified 969,931 levels and 17,812 symbol-cuts with 0 mismatches; at 10:00 the R row sum (1,663,112) matched `live_orders()`.

### Miniature scenario and rank model

`make_mini.py` tests 12 frames on locate 1 (adds, `F` with MPID `GSCO`, partial `X`, non-printable `C`, `E`, `U`, deletes). Partial reductions keep position, non-printable `C` reduces resting shares, and `U` moves to the tail.

`make_rank.py` writes two bid adds at one price: ref 20, then older ref 10. `itchbook_dump` emits rank 0 = ref 20 and rank 1 = ref 10, while collimate puts ref 10 first because NASDAQ priority is ascending ref (SPEC §5.2, A1). The two orders diverge on every non-tail insert (310,513 on 01302019 and 360,450 on 12302019 in `docs/stats/`), while level totals, order counts, and `(ref, qty)` sets still match.

## Claim limits for §6.8

1. **`groovg/itch-book` covers L, Z, and per-order quantities, not queue rank.** Compare R rows as a set per level. Queue order is verified by collimate's own walk and A1 against NASDAQ executions (SPEC §6.3, §6.4).
2. **R `mpid_hex` is unsupported.** The adapter side table implements our own `F`/`U` carry-over rule, so it is not independent evidence.
3. **`bbalouki/itch` covers decode equality (M) only.**
4. **Gaps in both tools:** locate ownership (A6, `itch-book` ignores message locate on updates), malformed-frame rejection contracts, halt/auction/crossed-book classification (§6.5), and non-printable `C` fills (`OnTrade` emits `E` and printable `C` only).
5. **Coverage and caveats:** 01302019 decoder agreement checked only the first 6,000,000 frames; timestamp monotonicity for `t<ns>` cuts is not proven here; both tools are young single-author repos, so their agreement on 263M messages is the main evidence.

## Adapter work for W3

- Extend `itchbook_dump.cpp` with all 17 decoded `M` layouts (`offset`, `len`, `-` for absent fields), `F` fill rows, and locate-to-symbol mapping.
- Extend `bbalouki_dump.py` to all 23 tags, compute byte offsets by summing `2 + message_size`, and add synthetic fixtures for `B W N h O`.
- Add a streaming sorted TSV comparator in collimate that stops on the first mismatch and reports unsupported columns as gaps.
- Vendor the `fixed-decimal` tarball with SHA-256 verification and store per-cut digests rather than 120 MB snapshots.

## Reproduce

```sh
python3 docs/external-tools-spike/make_mini.py .ext/mini.itch
.ext/itchbook_dump .ext/mini.itch 4,8,9,12 AAPL 100
python3 docs/external-tools-spike/make_rank.py .ext/rank.itch
.ext/itchbook_dump .ext/rank.itch 3 AAPL
ITCH_NO_CPP=1 python3 docs/external-tools-spike/bbalouki_dump.py .ext/bbalouki-itch .ext/mini.itch 100
awk -f docs/external-tools-spike/check_snapshot.awk snapshot.tsv
```

Spike files are evidence for this page and are not linked into collimate.
