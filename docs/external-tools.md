# External cross-check tools: W1 capability test

Scope: SPEC §6.8, W1 slice. This page records what two third-party ITCH tools can and cannot do at pinned commits, what we ran to find out, and the claim each tool can support. W3 runs the actual cross-check. Nothing here compares collimate output, because collimate has no decoder or book yet.

## Verdict

| Tool | Role | Verdict |
|---|---|---|
| `bbalouki/itch` | Independent decoder | Usable. Decoder only, no book. Claim limit: field-level decode equality (M). It cannot support any L, R or Z claim. |
| `groovg/itch-book` | Independent book | Usable for L, Z and per-order quantities. L, R and Z come out of its public C++ API through a small adapter. Its within-level rank is arrival order, not collimate's ascending-ref priority (SPEC §5.2, A1), so R rank is a different model and not an oracle. The MPID column of R is adapter-derived, so it is a gap as independent evidence. |

Both repositories exist under the named owners. No substitution was made.

## Pins

| | `bbalouki/itch` | `groovg/itch-book` |
|---|---|---|
| Pinned commit | `78b5f90bf5517a502793d693fb757a9f9f5e07c5` | `b502b002abf650760b79c010b3ae3a8f82896ae8` |
| Commit date | 2026-07-27T10:32:41+01:00 | 2026-09-22T00:08:36+03:00 |
| Tree SHA | `77349f33f6a9f0426166dbaecb281b6a5ae04423` | `db6eebb5e767caf8a1768d8515a28f264f1643cc` |
| Release tag | `v1.6.4` (same commit, package `itchfeed`) | none. `v0.2.1` is `5a20efd60889b17dd99b2c071f3a99b4f0973ddc`, but 6 later commits change `order_store.hpp`, `wire.hpp` and the Python package, so we pin the branch head we tested |
| License | MIT | MIT |
| Language | Pure Python 3.9+, no dependencies (optional separate C++ backend `itchcpp`, not used) | Header-only C++23 core plus a Python package |
| Third-party dependency | none | `groovg/fixed-decimal` tarball at `a25e15801e32977df9abbea6a1819eecc9befaa9`, SHA-256 `aedd636c8ba9874f7fdeda5b7e7d08f4a6a38c9cb0cc330153865bfe7202d5fa`, fetched by CMake `FetchContent` with `URL_HASH`. License MIT |
| Repo age and size | created 2025-04-26, 15 stars | created 2026-07-07, 4 stars, single author |

Pin the trees, not tarballs. W3 should vendor the `fixed-decimal` tarball so the build needs no network.

Environment: Apple M5, macOS (Darwin 25.6.0), Homebrew clang 23.1.8, CMake 4.5.2, Ninja 1.13.2, Python 3.14.7.

## Capability matrix

| Capability | `bbalouki/itch` | `groovg/itch-book` |
|---|---|---|
| Builds on this Mac | Yes, nothing to build. `ITCH_NO_CPP=1` forces the pure-Python path. 100 upstream tests pass | Yes. Clean Release build with `-Wall -Wextra -Werror` under Homebrew clang. 5 of 5 upstream CTest cases pass |
| Runs on real day file (12302019, 8.25 GB raw) | Yes. 268,744,780 frames in 467 s wall, including printing 263M lines to a hash pipe | Yes. 268,744,780 messages in 19.7 s with `itch-replay --book`. Also runs 01302019 (368,366,634 messages, 28.1 s) |
| Decodes all 23 types | Yes, registry covers all 23 (`SAFECXDUBHRYPQINLVWKJhO`) | 17 decoded (S R H Y h J A F E C X D U P Q B I). L V W K N O are skipped by length and reported through `on_other` |
| Message fields M | Yes, every field as an attribute. Prices are exact raw integers in the pure-Python path. `decode()` converts to float, so do not use it | Yes for the 17 decoded types. Prices are `Fixed<4,...,int64>` with an exact `raw()` |
| L (level totals) | No. No book | Yes. `Level{key, shares, head, tail, orders}` through `book->side(buy)` |
| R (per-order rows, FIFO rank) | No | Yes, in arrival order. Walk `Level::head` through `Order::next` with `orders().find(ref)`. Gives ref, leaves, rank. Every add goes to the tail, so rank is arrival order, not ascending ref (see Rank model) |
| R mpid column | No | No. MPID is decoded on `F` but not stored. The adapter keeps a side table |
| Z (level count, live count) | No | Yes. Level count is `side().size()`. Live count is the sum of `Level::orders` |
| Frame cut control | Counting yielded messages gives the frame ordinal. No byte offset is exposed. Parser stops after an `S`/`C` end-of-messages event | `parse()` is stateless over a byte span, so the adapter parses one frame at a time and snapshots at any ordinal or timestamp |
| Timestamps | `message.timestamp`, 48-bit nanoseconds as an int | `hdr.timestamp`, `u48`, nanoseconds. Unused by the book |
| Framing strictness | Requires a zero high length byte and a one-byte length. Fine for all ITCH 5.0 types (max 50 B). An unknown type raises `ValueError` and aborts the run. An incomplete tail is dropped silently | Length prefix is authoritative. Unknown and length-mismatched frames are skipped and counted. `len == 0` ends the session |

## Commands run and outcomes

All paths are under `.ext/` (untracked, listed in `.gitignore`).

```
git clone https://github.com/bbalouki/itch.git bbalouki-itch            # HEAD 78b5f90, tag v1.6.4
git clone https://github.com/groovg/itch-book.git groovg-itch-book      # HEAD b502b00
cmake -S groovg-itch-book -B build-itchbook -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++            # fetched fixed-decimal, hash verified
cmake --build build-itchbook                                            # 18 of 18 targets built
ctest --test-dir build-itchbook                                         # 5/5 passed (parse stream book steady_state differential)
python3 -m venv venv && venv/bin/pip install pytest                     # test runner only
(cd bbalouki-itch && ITCH_NO_CPP=1 ../venv/bin/python -m pytest -q tests)   # 100 passed
```

No upstream build script ran with elevated rights. The Python tool was imported from its clone with `sys.path`, with no `setup.py` or `pip install` of the tool.

Prefix sample: first 6,111,472 frames of the 12302019 file, cut at a frame boundary, 200,000,045 bytes, SHA-256 `4620e56f2a0f9b0f942955157809b0df5d17dda47d441276724a008ecae3119e` (`mkprefix` logic: read BE16 length, copy payload, stop at the first boundary past 200,000,000 bytes). Not committed.

### itch-book on the real day

```
$ itch-replay 12302019.NASDAQ_ITCH50 --book
adds 118631456   executes 5822741   cancels 2787676   deletes 114360997   replaces 21639067
missing 0   dup refs 0   rejected 0   clamped 0
books 8907 (0 crossed at close)   live 0 orders
messages 268744780   elapsed 19.669 s   13.7 M msg/s
```

The same run on 01302019 gives 368,366,634 messages, all fault counters 0, 0 crossed at close, 28.1 s. Zero faults mean its repair policies (evict duplicate refs, clamp over-sized executes, reject zero-share adds) never fired on either day, so they cannot mask a collimate bug there.

### Decoder agreement, bbalouki against itch-book

The spike prints one `M` line per book-affecting message (`A F E C X D U`) from each tool in the same column layout, and compares SHA-256 digests of the streams. The fields compared are frame ordinal, tag, locate, tracking number, nanosecond timestamp, and the per-tag payload (ref, side, shares, raw price, symbol, match, printable, new ref).

| Input | M lines | bbalouki digest | itch-book digest |
|---|---|---|---|
| 12302019, all 268,744,780 frames | 263,241,937 (sum of the per-tag counts below) | `bde5ebebe9e6055988eeceb30f4491b01b7bf92b6171f3db9f212378b45f902b` | `bde5ebebe9e6055988eeceb30f4491b01b7bf92b6171f3db9f212378b45f902b` |
| 01302019, first 6,000,000 frames | not counted | `27984a417d25dc0ef4d354341252084e3b3566515a6c20074e3b2665b9cda846` | `27984a417d25dc0ef4d354341252084e3b3566515a6c20074e3b2665b9cda846` |

Two independently written decoders agree byte for byte on every book-affecting message of the primary day. The per-tag histogram from bbalouki (every frame decoded, nothing raised) is `A 117145568, C 99917, D 114360997, E 5722824, F 1485888, H 8966, I 4024315, J 34, K 3, L 215161, P 1218602, Q 17836, R 8906, S 6, U 21639067, V 1, X 2787676, Y 9013`. Types `B W N h O` do not occur on 12302019, so those five decoders are unexercised on real data.

### Snapshots from itch-book (spike adapter)

`docs/external-tools-spike/itchbook_dump.cpp` uses only the public C++ API. Build and run:

```
clang++ -std=c++23 -O2 -Wall -Wextra -I groovg-itch-book/include \
  -I build-itchbook/_deps/fixed_decimal-src/cpp/include \
  docs/external-tools-spike/itchbook_dump.cpp -o itchbook_dump
./itchbook_dump 12302019.NASDAQ_ITCH50 t34200000000000,t36000000000000,999999999 AAPL,SPY,QQQ,TSLA
./itchbook_dump 12302019.NASDAQ_ITCH50 t34200000000000,t36000000000000 '*'
```

| Run | Result |
|---|---|
| AAPL, SPY, QQQ, TSLA, cuts at 09:30, 10:00 | 37.3 s wall. 09:30 cut is frame 6,696,719, 10:00 cut is frame 39,513,963 (first frame with timestamp at or above the bound). Rows: 12,120 L, 46,293 R, 8 Z |
| All symbols, cuts at 09:30 and 10:00 | 4.7 s wall, 120 MB TSV. 255,863 and 714,068 L rows, 414,434 and 1,663,112 R rows, 8,906 Z rows per cut (every symbol in the stock directory, empty ones included) |
| Self-consistency (`check_snapshot.awk`) | Per level, L total shares equals the sum of R leaves and L order count equals the R row count. R ranks run 0..n-1. Z counts equal the L and R tallies. 969,931 levels and 17,812 symbol-cuts checked, 0 mismatches. At 10:00 the sum of R rows (1,663,112) equals the tool's own `live_orders()` |

Excerpt, AAPL (locate 13) at the 10:00 cut. Columns follow the R1 contract (`L frame locate side px4 total_qty order_count`, `R frame locate side px4 rank ref leaves mpid`):

```
L	39513963	13	B	2868300	100	1
L	39513963	13	B	2868100	200	2
R	39513963	13	B	2868300	0	39842197	100	-
R	39513963	13	B	2868100	0	39841813	100	-
Z	39513963	13	4649	21027
```

(Locates in the sample: AAPL 13, QQQ 6556, SPY 7451, TSLA 7992.)

### Miniature scenario

`make_mini.py` writes 12 frames on locate 1: stock directory, three adds at one price (the third is an `F` with MPID `GSCO`), a sell add, a partial `X`, a partial non-printable `C`, a partial `E`, a `U` of the `F` order, then three deletes. State after frames [0,N):

```
N=4    B 1000000  qty 600  3 orders   ranks 0,1,2 = refs 1,2,3  leaves 100,200,300
N=8    B 1000000  qty 410  3 orders   refs 1,2,3  leaves 60,150,200     (partial X, C, E keep rank)
N=9    B 1000000  qty 460  3 orders   refs 1,2,5  leaves 60,150,250     (U moved to tail, new ref 5)
N=12   B 1000000  qty 250  1 order    ref 5 leaves 250 mpid 4753434f    (only the replaced order is live)
```

Partial reductions keep queue position, a non-printable `C` still reduces the order, and `U` loses priority. These match SPEC §5.2 semantics. The refs in this scenario ascend in arrival order, so it cannot tell arrival priority from ref priority. The `GSCO` carry-over through `U` comes from the adapter side table, not from the tool.

### Rank model

`make_rank.py` writes a stock directory and two bid adds at one price: ref 20, then the older ref 10. collimate's v0 puts ref 10 first (`add_with_oldest_ref_lands_at_head` in `tests/v0_semantics_test.cpp`), because NASDAQ priority within a level is ascending ref (SPEC §5.2, A1: every gated E on both days hits the smallest live ref). itch-book keeps arrival order:

```
$ .ext/itchbook_dump .ext/rank.itch 3 AAPL
L	3	1	B	1000000	300	2
R	3	1	B	1000000	0	20	100	-
R	3	1	B	1000000	1	10	200	-
Z	3	1	1	2
```

Rank 0 is ref 20. collimate's rank 0 is ref 10. The two orders part wherever an add lands ahead of the tail: 310,513 inserts on 01302019 and 360,450 on 12302019 (`a1.level_non_tail_inserts` in `docs/stats/`). The level total, the order count and the set of (ref, leaves) rows still agree.

## Claim limits for §6.8

1. **`groovg/itch-book`: L3 claim allowed for quantities, not for queue order.** L and Z on all selected symbols, and R columns locate, side, price, ref, leaves compared as a set per level (per-order quantities). R rank is **unsupported**: itch-book ranks by arrival and collimate by ascending ref (see Rank model), so a rank mismatch is a model difference, not a bug. Queue order is verified by collimate's own walk and by A1 against NASDAQ executions (SPEC §6.3, §6.4), not by this tool.
2. **R `mpid_hex` is a gap.** The book does not store MPIDs. The adapter's side table is our own policy (set on `F`, carried across `U`), so equality there is not independent evidence. Report the column as unsupported, or compare it under an explicit "adapter-derived" label.
3. **`bbalouki/itch`: decode claim only.** It has no book, so it supports M equality and nothing about L, R or Z. Do not report it as an L2 source either.
4. **Not covered by either tool.**
   - Locate ownership (assumption A6). itch-book resolves `E C X D U` by ref and ignores the message locate. bbalouki does not track orders.
   - Malformed-frame and negative-test behavior. bbalouki raises or drops, itch-book skips and counts, and neither is a rejection oracle for collimate's failure contract.
   - Halt, auction and crossed-book classification (§6.5). itch-book tracks `H` state but does not gate on it.
   - Fills F for non-printable `C`. The `OnTrade` sink in itch-book emits `E` and printable `C` only.
5. **Second day.** The primary-day evidence above is full. For 01302019, itch-book runs the whole day clean. bbalouki and itch-book agree on the first 6,000,000 frames only. State that coverage in the W3 report.
6. **Unproven here.** Whether timestamps are monotone on either day. The spike takes the first frame with timestamp at or above the bound, so a regression would move the cut. W3 must make that rule explicit.
7. Both tools are young, single-author projects (itch-book: 4 stars, created July 2026). Independence is authorship, not maturity. Their agreement on 263M messages is the stronger evidence than either README.

## Adapter work for W3

| Piece | Status | Estimate |
|---|---|---|
| `itchbook_dump`: M for 17 decoded types, L, R, Z, frame and time cuts | Spike exists (`docs/external-tools-spike/itchbook_dump.cpp`, about 150 lines), runs on the full day | Add the contract's `M` columns (`offset`, `len`, all 17 payload layouts), `F` rows from the `OnTrade` sink plus an adapter path for non-printable `C`, locate-to-symbol mapping per day, `-` for absent fields: +100 to 150 lines |
| `bbalouki_dump.py`: M for 23 types | Spike covers `A F E C X D U` (about 40 lines) | Add the other 16 tags in wire order: +80 to 120 lines, plus hand-built fixtures for `B W N h O`, which never occur on 12302019 |
| Frame ordinal and byte offset | itch-book adapter has both. bbalouki exposes neither | Offset by summing `2 + message_size` per yielded message: +10 lines |
| Cut selection | `t<ns>` and numeric cuts work | Read collimate's manifest for the cut list and verify the two tools and collimate agree on the 09:30 and 10:00 frames |
| Compare driver | Not started | Streaming sorted compare of collimate TSV against each tool's TSV, stop at first mismatch, count matched and unsupported rows by tag and column: about 150 lines, in collimate |
| Build reproducibility | Fetches `fixed-decimal` over the network | Vendor the pinned tarball and verify SHA-256 |
| Runtime budget | itch-book 37 s per full-day run with 3 cuts. bbalouki about 8 min with output piped to a hash | Fine for local pre-release runs. Not a PR-time test |
| Storage | All-symbol snapshot at one cut is about 120 MB | Keep per-cut digests and mismatch context, not full TSVs, per r1-astra |

## Reproduce

```
python3 docs/external-tools-spike/make_mini.py .ext/mini.itch
.ext/itchbook_dump .ext/mini.itch 4,8,9,12 AAPL 100
python3 docs/external-tools-spike/make_rank.py .ext/rank.itch
.ext/itchbook_dump .ext/rank.itch 3 AAPL
ITCH_NO_CPP=1 python3 docs/external-tools-spike/bbalouki_dump.py .ext/bbalouki-itch .ext/mini.itch 100
awk -f docs/external-tools-spike/check_snapshot.awk snapshot.tsv
```

Spike files are evidence for this page, not product code. They link nothing into the collimate build.
