# collimate — Specification (final, council-approved 10/10 ×3)

NASDAQ TotalView-ITCH 5.0 feed handler and full-depth (L3) order book in C++23.
Original brief: `../01-itch-l3-orderbook-cpp.md`. This spec supersedes it where they differ.
Council inputs: `council/r{1,2}-{opus,astra,gemini}.md`, resolutions in `council/r*-resolution.md`. Reference sketches: `council/r1-opus-code/collimate/book.hpp` (book core, compiled + tested), `council/r1-astra.md` §§1–5 (wire/harness/verify headers, compiled + smoke-tested). They are seeds, not the product.

## 1. Thesis

The field is crowded (~10 public ITCH books). The "249.85M msg/s = 4 ns/msg" claim (Apex-Wire) appears only in that repo's description; its README reports 8.72M msg/s single-thread full-day and 95.56 ns median tick-to-trade, i.e. 4 ns is a multi-core aggregate. collimate's headline is **verified correctness + counter-explained performance**, reported single-core first, with a sharded aggregate that states its core count. Cross-microarchitecture (M5 vs x86) is a bonus.

Every number names its boundary, hardware, dataset hash, build, and counters. Predictions are written down **before** measuring and kept in `PERFORMANCE.md` next to the result.

## 2. Non-goals (hard scope fence)

Networking, DPDK/kernel bypass, FIX/OUCH, matching engine, UI, FPGA, Python bindings, multi-day analytics, export schema (deferred until Project 2A/2B is chosen), stats-fitted synthetic generator (deferred; CI uses the adversarial generator). Concurrency exists in exactly one place: the bounded `v5-sharded` rung (§5.6), built only after v4 is verified.

## 3. Platforms

- **Dev + primary measurement:** Apple M5 (4P + 6E cores), 16 GB, macOS. Time: `mach_absolute_time` with `mach_timebase_info` (125/3 ns/tick measured), calibrated; no per-message timing on Mac. Counters: private `kperf`/`kperfdata` via `dlopen`, in an optional Mac-only tool. Measured on this M5: the kpep DB resolves `FIXED_CYCLES`, `FIXED_INSTRUCTIONS`, `ARM_BR_MIS_PRED`, `ARM_L1D_CACHE_REFILL`, `ARM_L1D_CACHE_LMISS_RD`.
  - W1 gate (`apps/kperf_gate_mac.cpp`, needs `sudo`): **PASS** (`docs/kperf/gate.txt`). Thread counters start just below 2^64 and wrap during a run, so every delta must be modular. An earlier version clamped wrapped deltas to zero and read them as broken counters. The counts include kernel instructions, so a long, slow loop reads high, and the gate does not check instructions on the 64 MiB chase.
  - Mac headline rows publish cycles/msg, instructions/msg, IPC, branch misses/msg and L1D refills/msg. Instruments CPU Counters is not a fallback here (needs full Xcode). No invented selectors, no older-chip plist, no SIP/boot-arg changes. Scheduling: `QOS_CLASS_USER_INTERACTIVE` (macOS has no pinning; stated as a limitation).
- **CI:** GitHub Actions Ubuntu 24.04 x86-64, pinned image/compilers: GCC 14 release; pinned Clang+libc++ with ASan+UBSan; short libFuzzer smoke. TSan job only once `v5-sharded` exists. No performance gates, no feed downloads in PR CI.
- **Optional x86 bare metal (after verification):** Ubuntu live USB with persistence on a Windows PC, never installed. `perf`, serialized `rdtsc` pairs, affinity, 2 MB hugepages.
- Toolchain: C++23 (no modules), Homebrew LLVM (libFuzzer) + Apple Clang, CMake + Ninja, `FetchContent` pinned to reviewed commits with archive hashes. Configure-time probes for `__cpp_lib_expected`, `__cpp_lib_byteswap`. **No floating point anywhere** (prices are integer Price(4) on the wire). Zero budget.

## 4. Data

- `emi.nasdaq.com/ITCH/Nasdaq ITCH/`, ~4.8 GB .gz, ~10 GB raw. Never committed. The listed `.md5sum` files are unreachable (the server answers 404), so `scripts/fetch.sh` verifies the .gz byte count against the publisher's Content-Length and `gzip -t` (CRC-32 + length trailer), then locks our own decompressed SHA-256, byte count, frame count, type histogram in a committed manifest (`data/MANIFEST.tsv`).
- **01302019** (FOMC day): benchmarks + oracle. **12302019** (quiet): oracle, shard-imbalance and PGO training only — never timed.
- Spec revision pinned: TotalView-ITCH 5.0 PDF (rev. Apr 28 2023); all 23 message layouts checked (Astra r1 §1).

## 5. Architecture

```
mmap (read-only) ─► scan(): one checked loop, one switch, one std::expected per SCAN (not per message)
                     │  typed lazy views (memcpy + byteswap; 6-byte timestamp via the 2 preceding bytes + mask)
                     ▼
           FastBook<RefIndex, PriceLadder, Sink>   ← handlers written once; each rung swaps ONE component
                     │
                     └─► Sink: on_delta(Delta) on every qty transition, on_fill(Fill) on E/C
                          NullSink (compiles away) | DigestSink | AuditSink (diff mode only)
```

### 5.1 Decoder

- Framing: BE16 length (includes type byte) + payload. Reject zero length, truncation, unknown tag, known tag with wrong length; report frame ordinal, byte offset, declared length, tag. Errors are built on the cold exit only. Arbitrary input is memory-safe (fuzzed).
- **No raw byte ever becomes an index.** The decoder maps side `B`/`S` → `Side::Bid`/`Side::Ask` and printable `Y`/`N` → `bool`, and rejects every other byte as a framing error (§5.3). Error reports include length/tag only when present.
- Book-relevant projection: A, F, E, C, X, D, U → handler calls. P, Q, I, B, R, S, H, h, L, N, … are decoded, counted, and handed to the audit consumer; they never mutate the displayed book. The benchmark workload is named **displayed-book E2E** (control state skipped, all frames still validated).
- Book-only boundary input: 32 B host-endian `Event` {ref, aux, qty, px, loc, tag, flag, pad} for a fixed window (50M updates ≈ 1.6 GB). Private format, never the export schema; the B2 events come from the validating decoder in the same process, so `apply` checks the tag and trusts the flag.

### 5.2 Book core (all rungs)

- **Order: 32 B, `alignas(32)`** — `u64 ref; u32 qty; u32 lvl; u32 prev, next; u16 loc; Side side; 5 B pad`. No price (it lives on the Level), no hot/cold split (nothing is cold).
- **Level: 16 B** — `u32 head, tail, price, qty`. Every Order stores `lvl`, so E/C/X/D never touch the price structure unless a level empties.
- **Pools:** `Pool<T, &T::link>` of `cap+1`, value-initialized (prefaulted at setup), slot 0 = zeroed sentinel (failed lookups stay in bounds; empty `top()` is branch-free), LIFO free list through an existing field (no unions, no casts).
- One global order pool + one global ref index (refs are day-unique); per-`stock_locate` ladder.
- `key_of(side, x) = x ^ (u32(side) − 1)`: smaller key = better on both sides; ladders are side-agnostic.
- **Semantics:** A/F insert at the order's ascending-ref position in its level, normally the tail: NASDAQ priority within a level is ascending ref, not arrival (A1: all 8,096,995 E on 01302019 and all 5,722,824 on 12302019 hit the smallest live ref of their level). An independent program that shares no collimate code compared the two orders on E in continuous trading. Arrival order predicts 99.9121% (01302019) and 99.8141% (12302019). On the 7,032 and 10,565 E where the two orders name different heads, every E hit the smallest ref and none hit the first arrival. Every rung finds the position by walking back from the tail, FastBook rungs (W2+) included. E: fill at resting price, printable. C: fill at message price with its printable flag; the order keeps its resting price and position. X reduces (to zero removes). D removes. U = remove old + add new ref at its ascending-ref position in the new level (normally the tail, so U loses priority), inherits side/locate. FastBook rungs keep the pool slot and GC the old level last, so a same-price U never frees or recreates the level; v0 may. Nothing ever moves forward in a queue.
- **Capacities** from `stats` × documented headroom (incl. U transients and hash slack); overflow → loud abort. Nothing grows on the hot path.

### 5.3 Validation contract (replaces "unchecked in release")

Always-on checks that read only lines the handler already loads: side/printable already typed by the decoder (§5.1); locate in range; ref found and `o.loc == loc`; `n − 1u < o.qty`; qty > 0 on A/U; level total representable; duplicate ref (fully in Flat, ring-slot-only in Ring; v0 catches the rest). Failure returns `false`; the book is then **poisoned** (memory-safe, state unspecified) and the driver stops — stop-on-first-error in diff, bench, and replay. No pre-validation pass, no rollback, no `[[assume]]`. Capacity exhaustion is a separate always-on abort.

### 5.4 The ladder (each row changes one component)

| Rung | RefIndex | PriceLadder | Loop | Compares |
|---|---|---|---|---|
| v0 | `unordered_map` | `std::map` + `std::list` | plain | oracle; independent code; counts violations |
| v1 | `StdRefIndex` | `SortedLadder` | plain | pools + intrusive queue + Order→Level (allocates by design; count reported) |
| v2 | `FlatRefIndex` | `SortedLadder` | plain | the hash alone |
| v2b | `RingRefIndex` | `SortedLadder` | plain | ref locality alone |
| v3 | `RingRefIndex` (A3) | `DenseLadder<W>` | plain | the price structure alone |
| v4 | same as v3 | same as v3 | plus a **prefetching cursor** (§5.5) | prefetching alone |
| v5 | same as v4, per shard | same | 1 router + S workers | sharding (aggregate, core count stated) |

- **FlatRefIndex (v2):** linear probing, pow2, Fibonacci hash of low-32 ref bits, 8 B slots {tag, idx}, idx 0 = empty, load ≤ 0.5. Full-ref check reads `pool[idx].ref` (the line needed next anyway). **Backward-shift deletion** (Knuth Alg. R): no tombstones, so probe lengths depend only on the live set, never on 300M messages of history.
- **RingRefIndex (v2b):** `u32 ring[2^k]` by `ref & mask` (k=22 → 16 MB default; k from the A3 ring hit rates); an older live order that collides on insert is evicted into a FlatRefIndex spill, which peaks at 1,520,985 (01302019) and 1,689,758 (12302019) orders for k=22. Occupied slot ⇔ live order (take clears it), so no flags. Correct for any ref distribution; the bet is locality (16–32 adjacent refs per line).
- **DenseLadder<W> (v3):** per side: anchor, `u64 sum` + `bits[W/64]`, `u32 slot[W]` (level indices), sorted overflow vector. Whole-cent ticks only (`px % 100 != 0` → overflow). `best() = min(window via ctz, overflow.back())`, so **correctness is independent of the anchor policy**. When an add goes to the overflow and the side's best is then a whole-cent overflow price, recenter; the new anchor puts that best at W/8. A recenter merges the window into the overflow in place and moves back what fits, so it moves (key, level index) pairs, needs no scratch memory and does not allocate. Count recenters and report them with tail figures. W is a power of two from 64 to 4096, stored inline. Neither day meets p99.9 at any supported W, so A8 falls back to 4096. **W = 1024 is the default.** It covers 99.50% (01302019) and 97.24% (12302019) of the A8 distances, which leave out sub-penny prices and empty sides, so this is not a window hit rate. Ladders for 10,000 locates take about 85 MB at 1024 and 339 MB at 4096, without the overflow, and both ran equally fast (below). W5 sweeps W properly.
- **Recorded prediction:** v2b→v3 is small or negative (E/C/X/D already bypass the ladder). v3→v4 is the large step.
- **First look (W3, not a benchmark): the v2b→v3 prediction looks wrong.** First 40,000,000 frames of 01302019, `replay` unwarmed, Low Power Mode on, 5 interleaved runs each, median (range) in ns/frame: v2b 81 (81–82), v3 W=256 65 (64–66), W=1024 61 (60–62), W=4096 60 (60–61). All 20 runs ended with the same digest.
- **W4 result (§7):** v2b→v3 is 32.1 to 22.7 ns (−29%) and v3→v4 is 22.7 to 18.1 ns (−20%). The v3 prediction was wrong. v4 gains a lot, as predicted, but v3 gains more.

### 5.5 v4: a cursor that prefetches

v4 is v3's book and v3's loop, plus one cursor (`lookahead.hpp`) that reads the raw frames ahead of the decoder. Each step reads the order reference of the frame 2d ahead and prefetches its ring slot, then prefetches the order that the ring slot of the frame d ahead points to. Default d = 8, at most 31.

- **Hints only.** Every update still runs through the same checked handlers, so results and errors are v3's by construction. `tests/lookahead_test.cpp` compares them on valid, cut and damaged input, and checks which frame each hint is for.
- **Unvalidated bytes.** The cursor runs ahead of framing checks. It stops before the end of the input, masks the reference into the ring, and reads only pool indices that the book stored. It does not read locates or prices.
- **No branch on the message type.** Every update has its reference at byte 11. Other frames give a useless hint. The variant below that did branch was slower.
- **B2** gets the same two hints from the event window.

**What did not work.** Same machine, first 1,199,999,970 bytes of 01302019, median ns/frame of 3 trials, v3 = 23.6 to 23.7. These were development runs and their logs were not kept. Only the first row is a commit on the `w4` branch. The published d=8 result is 19.6 (§7).

| Variant | ns/frame | |
|---|---|---|
| Council design: 64-slot ring of decoded messages, three stages per message type | 29.4 (d=2) to 34.4 (d=0) | slower than v3 at every d |
| Three raw cursors, one per stage | 20.8 (d=8) | |
| One cursor, three stages (adds level and queue neighbours) | 19.5 to 19.6 (d=8) | the third stage showed no gain |
| One cursor, two stages | 19.3 (d=8) in the prototype, 19.8 after cleanup | kept |
| One cursor, plus ladder slot and level hints for A | 23.7 (d=8) | needs a branch on the type |
| One cursor, order hint only | 20.5 (d=8) | |

A possible cause is branch prediction: the ring decodes, then branches on the type again in every stage and once more to run the update. The A hints add one such branch and cost about 4 ns. This is not confirmed: the counter run (§7) covers only the shipped books, not these variants.

### 5.6 v5: sharded (bounded, ~250 LOC, after v4 is verified)

- **Router** (one core) reads the raw mmap (no offline pre-sharding), runs the same framing validation as `scan`, requires a complete frame with ≥3 payload bytes before reading `stock_locate`, routes by a fixed symbol-agnostic hash, and copies the framed bytes into the shard's current 16 KB chunk after checking space (prefix included). Per shard: SPSC ring of 64–128 chunks, `alignas(128)` indices, one release-store per chunk. Control frames go to every shard (or to a designated shard, stated).
- **Workers** each run an unmodified, verified v4 book with **per-shard `Caps`**: ring k scaled so S rings fit the M5's 16 MB shared L2, pools and ladders scaled so total RAM ≈ 1× single-core. No `thread_local` state anywhere in the book (a DenseLadder recenter works in place; council r2 found and fixed a thread_local bug).
- **Default S = 3** workers + 1 router on the M5's 4 P-cores, all threads `QOS_CLASS_USER_INTERACTIVE`; P/E placement is unverifiable on macOS and stated as a limitation.
- **Failure:** any router or worker failure sets a shared abort flag that unblocks ring waits; the run is rejected.
- **Verification (v5's substitute for global lockstep):** in verification builds each worker compares the frames it consumed, in order, against an independent filter of the raw file for its shard, including controls and final exhaustion (catches a dropped A/E pair that EOD walks could miss). At common global cuts all shards drain, then Σ shard digests == v0 digest and per-locate walks equal v0. TSan job in CI.
- **Report** aggregate ns/msg, total cores (router included), per-core msg/s (÷ S+1), worst-shard imbalance on both days (timing on 01302019 only). B4 is timed from first routing to last worker drain.

## 6. Verification

1. **State digest** (DigestSink): `D = Σ qty_i · G(ref_i, price_i, locate_i, side_i) mod 2^64`, G = splitmix64 finalizer forced odd; each Delta does `D += (u64(new) − u64(old))·G` (wrapping u64, operands widened first). Inputs come from **book state** (resting level price, book-computed qty), never echoed from the message. A single changed quantity at fixed identity with faithful deltas is detected with certainty (odd G invertible mod 2^64); other errors probabilistically. No `priority_seq`.
2. **Diff mode (`replay --book=diff`, v0 vs vN in lockstep):** after **every** message compare handler results, fills, quantity deltas, top-of-book of the touched locate, every touched level's (qty, head ref, tail ref) — U touches two levels; E/C/X/D/U take their level from v0's state *before* the message; an absent level compares as (0, 0, 0) — plus (prev ref, next ref) of every order whose links the message changed, and "not live" for every removed ref. The set of orders whose links changed is identified from v0's state before the message. With the neighbour-link check, every planted queue-order and link mutant, and the index-leak mutant, was caught at its first-effect message with walks disabled. An index entry dropped without a book-state change (ring eviction) surfaces at the next use of that ref (6 messages later in council r2) and is caught at once by the hash/ring stress test (§6.6). While an order with reference 0 is live, every step also runs the full walk, because the link check reads 0 as no neighbour. The first mismatch therefore has an exact frame ordinal; the dump is that locate's live orders before its last 32 updates, then those updates, and it becomes a scenario test. It cannot rebuild a failure that needs another locate's orders, such as a ring collision. A mismatch that only a full walk finds has no dump, because the latest update need not have caused it.
   **W4 result:** the same comparison with v4 (d=8) added also gave 0 mismatches on both days, with the same frame and walk counts.
   **W3 result:** v1, v2, v2b and v3 (W=1024) matched v0 after every message, with 0 mismatches, on 01302019 (368,366,634 frames, 74 full walks) and 12302019 (268,744,780 frames, 54 full walks).
   **W2 result:** v1, v2 and v2b matched v0 after every message, with 0 mismatches, on 01302019 (368,366,634 frames, 74 full walks) and 12302019 (268,744,780 frames, 54 full walks). v0 rejected nothing and the shares reconcile. An update that v0 rejects ends the run before it reaches the other books; `tests/fast_book_test.cpp` checks their own rejections.
3. **Queue order is verified explicitly** (an insert reads refs from the tail to find its place, but no message checks the order, so a misplaced order can stay unnoticed): every 5M frames and at EOD, a full structural walk — links valid both ways, head/tail, price order, no cycles, no stale bitmask bits, no window price in the overflow, free/live partition, one index entry per live order, **strictly ascending ref within each level** (an invariant by construction, since every insert takes its ascending-ref position, §5.2; A1 checks that this is NASDAQ's priority) — and the digest recomputed from the walk equals the incremental one; queue rows are compared against v0 at each walk, and after **every** step on scenario and generated traces.
   **What is claimed:** per-message equality of everything listed in §6.2 (first *observed* mismatch reported), and exact full-queue equality at compared cuts. Nothing stronger.
4. **Model check against NASDAQ:** v0 counts every accepted E and how many of them target the head of their level *before* the fill (A1). There is no trading-hours gate. W1: 8,096,995 of 8,096,995 on 01302019 and 5,722,824 of 5,722,824 on 12302019. A miss means NASDAQ broke ref priority or v0 is wrong. C is excluded: a printable C fills at a price better than displayed and usually is not the head (25,684 of 152,304 printable C hit the smallest ref on 01302019; 12,888 of 91,408 on 12302019). This tests the priority model against NASDAQ, not v0-vs-vN.
5. **Invariants on real days:** v0 violation counters all 0; global share reconciliation at EOF (Σ added [A + F + U-new] = Σ E + Σ C + Σ X + Σ D residual + Σ U-old residual + Σ live); crossed books classified and reported with examples, not waived.
6. **Test pyramid:** golden fixtures for every field of all 23 types (hand-recorded expected values) → scenario tests per message/edge case → adversarial generator (3 symbols, tied prices, same-price U, slot reuse, both printable flags) with v0-vs-vN diff after every op and a shrinker → **small-config tests** that the full day cannot reach: W=64 dense window, every ladder against `std::map` with a moving touch (`tests/ladder_test.cpp`), 2^6 ring, adversarial hash stress vs `unordered_map` with forced tag collisions, malformed-op cases → full-day diff on both days.
7. **Mutation check:** the planted-bug list from council r1 (incl. U-keeps-head, backward-shift off-by-one) must each be caught by a named test: at its first-effect message where §6.2 applies, and for index-only mutants (ring eviction drop) by the hash/ring stress test. The wrong-anchor mutant is excluded: it preserves correctness by design and is tracked as a recenter-count observation. Kept as `scripts/mutants.py`, which CI runs. **W4 result:** the named tests catch all 58 planted bugs. A row marked CHECK accepts any failed assertion in its test. The script does not measure the first affected frame.
8. **Independent cross-check:** W1 capability test of `bbalouki/itch` (decoder) and `groovg/itch-book` (book) at pinned commits. Compare TSV snapshots (L = level totals, R = per-order rows in FIFO rank, Z = counts) at timestamp cuts for AAPL/SPY/QQQ/TSLA full day and all symbols over [09:30, 10:00], built from file start. If a tool exposes only aggregates, the claim is limited to L2 for that tool. Unsupported comparisons are reported as gaps, not passes. **W1 result** (`docs/external-tools.md`): the adapters agreed on selected fields of A/F/E/C/X/D/U (excluding F attribution) across 12302019 and the first 6,000,000 frames of 01302019. `bbalouki/itch` has no book. `groovg/itch-book` supports level totals, counts and per-order quantity, but ranks by arrival rather than ascending ref (§5.2), so R rank and adapter-supplied MPID remain gaps. **W3 result:** `scripts/crosscheck.py` compares text rows byte for byte. `groovg/itch-book` equals collimate on every A/F/E/C/X/D/U message of both days (363,118,215 on 01302019, 263,241,937 on 12302019) and on the v3 book: AAPL, SPY, QQQ and TSLA every 5 minutes from 04:00 to 20:00, and all symbols every 5 minutes from 09:30 to 10:00 (20,125,637 and 19,839,484 rows). `bbalouki/itch` equals collimate on every field after the header, for one generated frame of each of the 23 types and every frame of both days.
9. **Allocation guard:** "zero intercepted global `operator new` calls on the replay thread in the armed scope" — abort in tests, count in bench, applies to v2+ (v1's count is reported, never a rejection). Armed separately on the replay thread, the router and every worker; hits are summed; v0/diff observers excluded. Linked once into an unsanitized executable with a deliberate-allocation positive control; sanitizer jobs build without it. Does not claim to cover `malloc`/`mmap`/system libs.
10. **Fuzzing:** libFuzzer on `scan` with seeds for every length, truncation, ±1 lengths, unknown tags, unaligned starts; every accessor forced into a checksum.

### Assumptions `stats` must prove (W1)

| # | Assumption | Used by | If false |
|---|---|---|---|
| A1 | NASDAQ priority within a level is ascending ref: every E hits its level's smallest live ref. **W1 PASS:** 8,096,995 of 8,096,995 (01302019) and 5,722,824 of 5,722,824 (12302019), `docs/stats/`. Refs are not monotone day-wide or per locate | insert by ref (§5.2), ascending-ref invariant (§6.3) | back to an explicit arrival seq: u32 seq in Order padding (free), order and check by seq |
| A2 | displayed prices ≥ $1 are whole-cent | v3 hit rate | still correct (overflow), slower |
| A3 | at least 99% of E/C/X/D/U lookups hit the 2^22 ring. **W1 FAIL:** k=22 gives 97.53% (01302019) and 96.96% (12302019); 99% needs k=25 on 01302019 and no k up to 26 reaches it on 12302019 | v2b speed | still correct. Single unwarmed W2 replays favour v2b (59 to 60 ns/frame, v2 70 to 71), so v2b stays. W4 confirms it: v2b takes 32.1 ns, v2 41.4 |
| A4 | max level total < 2^32 | 16 B Level | link rejects; widen → 32 B Level |
| A5 | no duplicate refs in a day | ring's partial dup check | v0 counts; must be 0 |
| A6 | E/C/X/D/U locate = order's locate | ownership check | rejected as malformed |
| A7 | peak live orders/levels, per-locate levels per side, per-side overflow-level peak, max locate | Caps (incl. DenseLadder overflow reserve) | loud abort |
| A8 | p99.9 of A/F/U distance-from-best fits a supported W. **W1 FAIL:** p99.9 is at most 4,991 (01302019) and 10,367 (12302019) ticks (histogram bucket upper bounds; the exact values are 4,947 and 10,267) | W | W clamps to 4096, which covers 99.87% and 99.68%; the rest goes to overflow |
| A9 | full day stays resident on 16 GB: Δmajor faults = 0, Δ`ri_pageins` = 0, Δ`ri_diskio_bytesread` = 0 (`proc_pid_rusage`). **W1 FAIL** on both days | full-day E2E headline | headline = a fault-free window: the first 4.5e9 bytes of 01302019 (147,387,197 frames) pass, though not while other programs compete for memory. **W4:** confirmed with the real books. All 60 headline-window trials passed with none rejected |

## 7. Benchmarks

| Boundary | Timed work | Notes |
|---|---|---|
| B1 decode | scan + project + consume every projected field into sums | exact totals vs fixtures |
| B2 book-only | read Event window → handlers, NullSink | no parser |
| B3 displayed-book E2E, 1 core | scan + fused projection + book, NullSink | **primary headline** |
| B4 sharded E2E | v5 on the raw file | aggregate + core count + per-core |

- Never add B1+B2 to predict B3. One variant per process. Anti-DCE: after the timer stops, compute the canonical state digest by walk and assert equality with v0's — costs 0 ns inside the timed loop. A separate row shows DigestSink overhead.
- **Protocol:** verify input identity; preflight memory (mapping + arenas + slack + OS); fault in and touch everything; one untimed identical replay, verified; reset to identical logical state keeping pages resident; 5 accepted repetitions (≤10 attempts), each shown with median and range, no outlier deletion. Reject a trial on: nonzero Δmajor faults / Δpageins / Δdisk bytes read; any intercepted allocation (v2+); invalid timer; replay not completed; frame/update counts not exactly the frozen interval's (checked in release, assertions off); output mismatch; B1 sums ≠ the interval's reference totals. Log rejections. Cuts are frozen before timing; any preceding prefix is replayed untimed before each trial. Denominators: B1/B3/B4 per raw frame, B2 per update. Report minor faults, peak RSS, page-ins/compression.
- **Mac tails:** exclusive end offsets of 64-frame batches built before timing; successive `mach_absolute_time` stamps at batch ends after an initial baseline (short remainder processed outside the histogram); report ns per 64 (p50/p99/p99.9/max) — labeled batch tails, never per-message. x86 (optional): serialized rdtsc pairs per message, empty-pair cost reported.
- **Counters per headline row:** cycles/msg, instructions/msg, IPC, branch-misses/msg, L1D refills/msg (exact event names), plus allocs (0), peak RSS, bytes/live order, recenters, dataset hash, flags. x86 adds LLC/dTLB misses and MLP (`L1D_PEND_MISS`).
- **W4 first ladder** (`docs/bench/m5.txt`, `scripts/ladder.sh`). Apple M5, Darwin 25.6, Apple Clang 21 `-O3`, on battery, Low Power Mode off. B3 on the first 4,499,999,989 bytes (147,387,197 frames) of 01302019, 5 accepted trials after a warm-up, none rejected. Every trial ended with v0's digest.

  | Book | ns/frame, median (range) | Million frames/s | Allocates |
  |---|---|---|---|
  | v0 | 216.8 (216.5–217.3) | 4.6 | yes |
  | v1 | 101.1 (100.9–101.6) | 9.9 | yes |
  | v2 | 41.4 (41.3–41.5) | 24.1 | no |
  | v2b | 32.1 (32.0–32.2) | 31.1 | no |
  | v3 | 22.7 (22.6–22.8) | 44.1 | no |
  | **v4** | **18.1 (18.1–18.2)** | **55.2** | no |

  v3 and v4 ran twice, first and last. The table has the last runs; the first gave 22.8 and 18.3. B1 (decode only) is 4.4 ns. DigestSink adds 0.9 ns to v4. B2 on the first 37,086,847 updates, in ns/update: v2b 33.3, v3 23.8, v4 18.8. The v4 distance sweep on that window: d=0 26.5, 1 23.1, 2 21.6, 4 20.3, 8 19.6, 16 19.5, 31 19.6.
  Batches of 64 frames, in ns: v3 p50 1,416, p99 2,916, p99.9 10,041, max 54,750. v4 p50 1,083, p99 2,458, p99.9 8,833, max 45,500. These are batch times, not message latencies.
  **Counters** (`docs/bench/m5-counters.txt`, a second full run as root, same window, none rejected). Medians per frame. The times agree with the table above to within 2%. Counts include kernel work. Refills and load misses are `ARM_L1D_CACHE_REFILL` and `ARM_L1D_CACHE_LMISS_RD`.

  | | ns | Cycles | Instructions | IPC | Branch misses | L1D refills | L1D load misses |
  |---|---|---|---|---|---|---|---|
  | B1 decode | 4.5 | 19.4 | 45.6 | 2.35 | 1.18 | 0.01 | 0.01 |
  | v0 | 212.6 | 920.2 | 1,234.5 | 1.34 | 7.93 | 12.98 | 12.18 |
  | v1 | 99.4 | 430.6 | 649.9 | 1.51 | 4.08 | 6.50 | 5.90 |
  | v2 | 41.4 | 179.3 | 196.2 | 1.09 | 4.25 | 3.97 | 3.54 |
  | v2b | 31.8 | 137.7 | 177.5 | 1.29 | 3.27 | 3.36 | 2.98 |
  | v3 | 22.6 | 97.8 | 148.3 | 1.52 | 2.47 | 2.50 | 2.04 |
  | v4 | 18.1 | 78.4 | 185.7 | 2.37 | 2.12 | 1.71 | 1.29 |

  - **v2b→v3** comes with 29 fewer instructions, 0.8 fewer branch misses and 0.9 fewer load misses per frame. The first prediction in §5.4 assumed that the ladder hardly mattered.
  - **v3→v4** adds 37 instructions and still takes 19 fewer cycles. 0.7 fewer loads miss L1D and 0.35 fewer branches are mispredicted. The counters do not say how much each saves.
  - **Distance:** from d=1 to d=8 the miss count barely moves (1.12 to 1.11) but cycles fall from 100 to 85. That fits hints that start too late at d=1, but the counters do not show it directly.
  - **What is left in v4:** 2.1 branch misses and 1.3 load misses per frame. B1, which is a different loop, has 1.2 branch misses.

  **After the runs.** Review made `bench` smaller and stricter: it now hashes the window, checks B2's update count and rejects empty work. The timed loops kept their speed (before and after, in ns: v4 18.1 to 18.2 and 18.1 on the headline window, 19.5 to 19.6 and 19.4 to 19.5 on the small one; v3 23.3 and 23.3, B1 4.5 and 4.4), so both logs were kept. One process of the new build read 19.4 on the headline window, and the next two read 18.1, so a whole process can be about 7% slow. They come from commit 55c76fd.
  **Conventions.** B3 checks frames, the final digest and the live orders, not a separate update count. The median of an even number of trials is the upper middle one. Disk reads are checked through page-ins and bytes read on macOS, and through major faults everywhere.
  **Gaps:** Bytes per live order and memory compression are not reported. The full day does not fit in 16 GB with the books (A9), so the headline is this window. Full-day speed is not claimed.
- **Recorded hypotheses (Gemini r1, to be confirmed or refuted):** M5 B3 credible 6.5–8.5 ns/msg (stretch 4.8–6.0), **not reached: v4 takes 18.1**; M5 B4 (1 router + 3 workers) 2.4–3.2 ns/msg aggregate; router ceiling ~6 cycles/msg. These are predictions, not claims.
- **Experiments for "What Didn't Work"** (each one row, kept or reverted on numbers): branchless sentinel DLL, no-links ablation (cost of L3 vs L2), dispatch variants (switch vs PGO-ordered ifs), prefetch distance sweep, DenseLadder vs SortedLadder, W sweep, SIMD in the book.
- Build presets: `dev` (ASan+UBSan, checked), `release`, `release-pgo` (+ThinLTO, trained out-of-sample on 12302019; timed on 01302019).

## 8. Layout

```
include/collimate/   wire.hpp  book.hpp (v0)  fast_book.hpp (v1+)  lookahead.hpp (v4)  event.hpp  sinks.hpp  verify.hpp  measure.hpp  (header-only)
apps/                replay (--book=v0|v1|v2|v2b|v3|v4|v5|diff), stats, dump (rows for the cross-check)
tests/ bench/ fuzz/ scripts/ (fetch.sh, mutants.py, crosscheck.py, ladder.sh)
```

## 9. Roadmap (verification first)

### Evidence by variant (W4)

| Book | 12302019 diff | 01302019 diff | Allocation test | External book snapshots |
|---|---|---|---|---|
| v0 | Oracle | Oracle | Excluded | — |
| v1 | Matched | Matched | Positive control | — |
| v2 | Matched | Matched | Zero intercepted calls | — |
| v2b | Matched | Matched | Zero intercepted calls | — |
| v3 | Matched at W=1024 | Matched at W=1024 | Zero intercepted calls at W=64 | Both days, §6.8 |
| v4 | Matched at d=8 | Matched at d=8 | Zero intercepted calls in every `bench` trial | Not run (v3's book) |

### Milestones

- **W1** wire.hpp (23 types, golden fixtures), fuzz, `stats` (A1–A9), v0, scenario tests, kperf session gate, residency gate, external-tool capability test, CI skeleton
- **W2** v1, v2, v2b, DigestSink, diff mode, adversarial generator + shrinker, small-config tests, full-day diff + invariants on both days
- **W3** structural walk, cross-check, mutation script, v3 + W=64 small-config tests → **correctness complete for v0–v3** (evidence table per variant; v4/v5 repeat every applicable gate)
- **W4** bench harness (B1–B3, protocol, batch tails, counters), first ladder table, v4 pipelining
- **W5** v5-sharded + TSan, B4, "What Didn't Work" experiments
- **W6** optional x86 live-USB run, PERFORMANCE.md + README
- If time is tight, cut in this order: v5, v2b, external cross-check of the second tool.

## 10. Open (resolved by data)

Anchor policy; ring size k.
