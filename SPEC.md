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
- **CI:** GitHub Actions Ubuntu 24.04 x86-64, pinned image/compilers: GCC 14 release; pinned Clang+libc++ with ASan+UBSan; short libFuzzer smoke. TSan job for v5, on `tests/sharded_test.cpp` only: `replay` needs up to 15 GB under TSan. No performance gates, no feed downloads in PR CI.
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

- **Order: 32 B, `alignas(32)`** — `u64 ref; u32 qty; u32 lvl; u32 prev, next; u32 price; u16 loc; Side side`. The price fills what would be padding, so a removal needs no load of the level to find it. No hot/cold split (nothing is cold).
- **Level: 16 B** — `u32 head, tail, price, qty`. Every Order stores `lvl`, so E/C/X/D never touch the price structure unless a level empties.
- **Pools:** `Pool<T, &T::link>` of `cap+1`, value-initialized (prefaulted at setup), slot 0 = zeroed sentinel (failed lookups stay in bounds; empty `top()` is branch-free), LIFO free list through an existing field (no unions, no casts).
- One global order pool + one global ref index (refs are day-unique); per-`stock_locate` ladder.
- `key_of(side, x) = x ^ (u32(side) − 1)`: smaller key = better on both sides; ladders are side-agnostic.
- **Semantics:** A/F insert at the order's ascending-ref position in its level, normally the tail: NASDAQ priority within a level is ascending ref, not arrival (A1: all 8,096,995 E on 01302019 and all 5,722,824 on 12302019 hit the smallest live ref of their level). An independent program that shares no collimate code compared the two orders on E in continuous trading. Arrival order predicts 99.9121% (01302019) and 99.8141% (12302019). On the 7,032 and 10,565 E where the two orders name different heads, every E hit the smallest ref and none hit the first arrival. Every rung finds the position by walking back from the tail, FastBook rungs (W2+) included. E: fill at resting price, printable. C: fill at message price with its printable flag; the order keeps its resting price and position. X reduces (to zero removes). D removes. U = remove old + add new ref at its ascending-ref position in the new level (normally the tail, so U loses priority), inherits side/locate. FastBook rungs keep the pool slot and GC the old level last, so a same-price U never frees or recreates the level; v0 may. Nothing ever moves forward in a queue.
- **Capacities** from `stats` × documented headroom (incl. U transients and hash slack); overflow → loud abort. Nothing grows on the hot path.

### 5.3 Validation contract (replaces "unchecked in release")

Always-on checks that read only lines the handler already loads: side/printable already typed by the decoder (§5.1); locate in range; ref found and `o.loc == loc`; `n − 1u < o.qty`; qty > 0 on A/U; level total representable; duplicate ref (fully in Flat, ring-slot-only in Ring; v0 catches the rest). Failure returns `false`; the book is then **poisoned** (memory-safe, state unspecified) and the driver stops — stop-on-first-error in diff, bench, and replay. No pre-validation pass, no rollback, no `[[assume]]`. Capacity exhaustion is a separate always-on abort.

### 5.4 The ladder

| Rung | RefIndex | PriceLadder | Loop | Compares |
|---|---|---|---|---|
| v0 | `unordered_map` | `std::map` + `std::list` | plain | oracle; independent code; counts violations |
| v1 | `StdRefIndex` | `SortedLadder` | plain | pools + intrusive queue + Order→Level (allocates by design; count reported) |
| v2 | `FlatRefIndex` | `SortedLadder` | plain | the hash alone |
| v2b | `RingRefIndex` | `SortedLadder` | plain | ref locality alone |
| v3 | `RingRefIndex` (A3) | `DenseLadder<W>` | plain | the price structure alone |
| v4 | same as v3 | same as v3 | reads ahead and applies **groups of four** (§5.5) | the loop alone |
| v5 | `ShardRefIndex`, per partition | `TickSide<W>`: v3's window, with the queues inside it (§5.6) | 1 router + W workers, v4's loop | sharding and its own book (aggregate, core count stated) |

- **FlatRefIndex (v2):** linear probing, pow2, Fibonacci hash of low-32 ref bits, 8 B slots {tag, idx}, idx 0 = empty, load ≤ 0.5. Full-ref check reads `pool[idx].ref` (the line needed next anyway). **Backward-shift deletion** (Knuth Alg. R): no tombstones, so probe lengths depend only on the live set, never on 300M messages of history.
- **RingRefIndex (v2b):** `u32 ring[2^k]` by `ref & mask` (k=24, 64 MB). An insert into an occupied slot moves the older live order to an empty slot of the same 32-byte block of 8 slots, or to a FlatRefIndex spill if the block is full. Occupied slot ⇔ live order (take clears it), so there are no flags. Correct for any ref distribution. The bet is locality (16–32 adjacent refs per line).
- **DenseLadder<W> (v3):** per side: anchor, `u64 sum` + `bits[W/64]`, `u32 slot[W]` (level indices), sorted overflow vector (searched from the end for 4 entries, then by halves). Whole-cent ticks only (`px % 100 != 0` → overflow). `best() = min(window via ctz, overflow.back())`, so **correctness is independent of the anchor policy**. When an add goes to the overflow and the side's best is then a whole-cent overflow price, recenter; the new anchor puts that best at W/8. A recenter merges the window into the overflow in place and moves back what fits, so it moves (key, level index) pairs, needs no scratch memory and does not allocate. Count recenters and report them with tail figures. W is a power of two from 64 to 4096, stored inline. Neither day meets p99.9 at any supported W, so A8 falls back to 4096. **W = 1024 is the default.** It covers 99.50% (01302019) and 97.24% (12302019) of the A8 distances, which leave out sub-penny prices and empty sides, so this is not a window hit rate. Ladders for 10,000 locates take about 85 MB at 1024 and 339 MB at 4096, without the overflow, and both ran equally fast (below). The sweep in §7 gives 11.1 ns at 1024 and 10.9 at 2048 and 4096, so 1024 stays.
- **Recorded prediction:** v2b→v3 is small or negative (E/C/X/D already bypass the ladder). v3→v4 is the large step.
- **First look (W3, not a benchmark): the v2b→v3 prediction looks wrong.** First 40,000,000 frames of 01302019, `replay` unwarmed, Low Power Mode on, 5 interleaved runs each, median (range) in ns/frame: v2b 81 (81–82), v3 W=256 65 (64–66), W=1024 61 (60–62), W=4096 60 (60–61). All 20 runs ended with the same digest.
- **Measured (§7):** v2b→v3 is 28.9 to 17.8 ns (−38%) and v3→v4 is 17.8 to 10.8 ns (−39%). The v3 prediction was wrong. v3 cuts 11.1 ns and v4 7.0, so v3 is the larger step.

### 5.5 v4: read ahead, apply in groups

v4 is v3's book with another loop (`lookahead.hpp`). The loop reads raw frames ahead of the updates and applies them four at a time.

- **Hints.** For the frame 2d ahead, v4 prefetches the slot in the order index and the start of the symbol's ladder. For the frame d ahead, it prefetches the order that the slot points to. Default d = 20, at most 31. It was 8 until v5 was tuned for four threads (§7).
- **Groups of four.** Message types come in close to random order, so a jump on the type is often mispredicted. v4 sorts each frame into one of four kinds (A, D, U and all others) and takes one jump for each group of four frames. 256 handlers cover every combination. Each handler applies its frames one by one, in file order, with every check.
- **Unvalidated bytes.** The read-ahead runs before the framing checks. It masks the length, so that a group always stays inside the input whatever the length fields say. A length that the mask changes fails its frame's check later. A reference is masked into the ring, and a locate out of range gives no hint.
- **Same results.** Any frame that is not whole and valid goes to `wire::scan_from`, the plain loop, which names the error. `tests/lookahead_test.cpp` compares results and errors with the plain loop on valid, cut and damaged input, and checks which frame each hint is for.
- **B2** gets the index and order hints from the event window.

**The first v4 (W4)** had a cursor with the two order hints and a jump for each frame. The table below is from that work.

**What did not work.** Same machine, first 1,199,999,970 bytes of 01302019, median ns/frame of 3 trials, v3 = 23.6 to 23.7. These were development runs and their logs were not kept. Only the first row is a commit on the `w4` branch. The published d=8 result is 19.7 (§7).

| Variant | ns/frame | |
|---|---|---|
| Council design: 64-slot ring of decoded messages, three stages per message type | 29.4 (d=2) to 34.4 (d=0) | slower than v3 at every d |
| Three raw cursors, one per stage | 20.8 (d=8) | |
| One cursor, three stages (adds level and queue neighbours) | 19.5 to 19.6 (d=8) | the third stage showed no gain |
| One cursor, two stages | 19.3 (d=8) in the prototype, 19.8 after cleanup | kept |
| One cursor, plus ladder slot and level hints for A | 23.7 (d=8) | needs a branch on the type |
| One cursor, order hint only | 20.5 (d=8) | |

Branch prediction is a possible cause. The ring decodes, then branches on the type in every stage and once more to run the update. The A hints add one such branch and cost about 4 ns. The counter run (§7) covers only the shipped books, so this is not confirmed.

### 5.6 v5: sharded

`sharded.hpp` and `tick_book.hpp`. One router thread, W workers and P partitions of the symbols. Each partition has a book of its own and runs v4's loop. P is 3W up to 4 workers and 2W above, or 1 for one worker. **The main configuration is 3 workers, so 4 threads.**

- **Router.** It reads the raw mapping, four frame lengths at a time. It checks that a frame is complete, has a locate and fits a 64-byte copy, then copies it into the current 128 KB chunk of its partition, which is `locate % P`. The worker's scan checks the tag, both length bytes against the type, the side and the printable byte. Control frames follow their own locate.
- **The router helps.** Routing takes about half as long as the books do with 3 workers. When the chunk pool is empty, the router claims a partition as a worker would, applies up to four chunks and looks for a free chunk again. After the last frame it works as one more worker.
- **Any worker takes any partition.** The M5 has fast and slow cores, and a fixed split makes the fast ones wait. A partition with chunks and no owner has its bit set in one 64-bit word. A thread clears the bit to become the owner. A worker applies every queued chunk and gives the partition up when none is left. The router may give it back earlier by setting the bit again.
- **Order is kept.** One counter per partition says how many chunks are queued. Only the owner lowers it, after the chunk is applied, and the step to 0 is what ends the ownership. So one partition never has two owners, and its chunks are applied in file order. An earlier version kept this state in two variables, and 77 of 70,268 stress runs ended with a wrong book.
- **Chunks** come from one pool of 512 (64 MB) for all partitions.
- **The book** (`TickBook`). v3 finds a level in two steps: price to level index, then the level. Here the window holds the queue itself (head, tail, quantity) at `(symbol, side, tick key mod W)`, so an update reaches it in one step. The queue of an emptied level is zero without extra work, so only its bit is cleared, and the hard-to-predict branch on "was it the last order at this price" is gone. A window that moves leaves the levels that stay inside it where they are. Every other price is in a sorted overflow that holds its queue in the entry. An order keeps its tick key, not a level index. W = 1024.
- **Memory.** Each partition gets a share of the configured order capacity with headroom for uneven symbols. It holds windows only for its own symbols, so all partitions together have one pair per symbol, 24 KB, or about 245 MB for 10,000 symbols. Each has a reference ring of 2^23 slots up to 9 partitions and 2^22 above.
- **`ShardRefIndex`** uses `ref >> 2`. The day's references come from streams that each count up by 4. One partition uses few of them, so without the shift nearly every add touches a new cache line.
- **Threads.** The threads ask for `QOS_CLASS_USER_INTERACTIVE`. macOS does not let a program check which cores it got.
- **Failure.** A router or worker failure sets a stop flag that ends every wait, and the run is rejected. It does not say which frame failed. v4 on the same bytes does.
- **Limit.** A reference that is reused in another partition goes unseen. v0 checks for duplicates, and both days have none (A5).

**Verification** (`verify_sharded.hpp`, `replay --book=v5`). v0 reads a piece of 5,000,000 frames first, then v5 replays it. Every message that a worker decodes is compared, in order, with a separate filter of the file for that partition, controls included, and the filter must end with nothing left. Then all workers have stopped, and each book must pass the structural walk and hold exactly v0's queues for its symbols. The shard digests must add up to v0's. `tests/sharded_test.cpp` does the same on generated traces with 1 to 16 workers and up to 32 partitions, and compares the verdict with v4 on cut and damaged input. With one frame per chunk it also makes the router run out of chunks, help and hand partitions back all the time. CI runs it under TSan. `tests/tick_book_test.cpp` compares the partition book with v0 after every update.
**Result (3 workers, 9 partitions):** 0 mismatches on 01302019 (368,366,634 frames, 74 cuts) and 12302019 (268,744,780 frames, 54 cuts). 9 workers with 18 partitions gave 0 mismatches on 01302019.

## 6. Verification

1. **State digest** (DigestSink): `D = Σ qty_i · G(ref_i, price_i, locate_i, side_i) mod 2^64`, G = splitmix64 finalizer forced odd; each Delta does `D += (u64(new) − u64(old))·G` (wrapping u64, operands widened first). Inputs come from **book state** (resting level price, book-computed qty), never echoed from the message. A single changed quantity at fixed identity with faithful deltas is detected with certainty (odd G invertible mod 2^64); other errors probabilistically. No `priority_seq`.
2. **Diff mode (`replay --book=diff`, v0 vs vN in lockstep):** after **every** message compare handler results, fills, quantity deltas, top-of-book of the touched locate, every touched level's (qty, head ref, tail ref) — U touches two levels; E/C/X/D/U take their level from v0's state *before* the message; an absent level compares as (0, 0, 0) — plus (prev ref, next ref) of every order whose links the message changed, and "not live" for every removed ref. The set of orders whose links changed is identified from v0's state before the message. With the neighbour-link check, every planted queue-order and link mutant, and the index-leak mutant, was caught at its first-effect message with walks disabled. An index entry dropped without a book-state change (ring eviction) surfaces at the next use of that ref (6 messages later in council r2) and is caught at once by the hash/ring stress test (§6.6). While an order with reference 0 is live, every step also runs the full walk, because the link check reads 0 as no neighbour. The first mismatch therefore has an exact frame ordinal; the dump is that locate's live orders before its last 32 updates, then those updates, and it becomes a scenario test. It cannot rebuild a failure that needs another locate's orders, such as a ring collision. A mismatch that only a full walk finds has no dump, because the latest update need not have caused it.
   **After the four-thread work (§7):** repeated for v1 to v4, 0 mismatches on both days.
   **W5 result:** repeated for v1 to v4 after the unlink change (§7), again with 0 mismatches on both days.
   **W4 result:** the same comparison with v4 (d=8) added also gave 0 mismatches on both days, with the same frame and walk counts.
   **W3 result:** v1, v2, v2b and v3 (W=1024) matched v0 after every message, with 0 mismatches, on 01302019 (368,366,634 frames, 74 full walks) and 12302019 (268,744,780 frames, 54 full walks).
   **W2 result:** v1, v2 and v2b matched v0 after every message, with 0 mismatches, on 01302019 (368,366,634 frames, 74 full walks) and 12302019 (268,744,780 frames, 54 full walks). v0 rejected nothing and the shares reconcile. An update that v0 rejects ends the run before it reaches the other books; `tests/fast_book_test.cpp` checks their own rejections.
3. **Queue order is verified explicitly** (an insert reads refs from the tail to find its place, but no message checks the order, so a misplaced order can stay unnoticed): every 5M frames and at EOD, a full structural walk — links valid both ways, head/tail, price order, no cycles, no stale bitmask bits, no window price in the overflow, free/live partition, one index entry per live order, **strictly ascending ref within each level** (an invariant by construction, since every insert takes its ascending-ref position, §5.2; A1 checks that this is NASDAQ's priority) — and the digest recomputed from the walk equals the incremental one; queue rows are compared against v0 at each walk, and after **every** step on scenario and generated traces.
   **What is claimed:** per-message equality of everything listed in §6.2 (first *observed* mismatch reported), and exact full-queue equality at compared cuts. Nothing stronger.
4. **Model check against NASDAQ:** v0 counts every accepted E and how many of them target the head of their level *before* the fill (A1). There is no trading-hours gate. W1: 8,096,995 of 8,096,995 on 01302019 and 5,722,824 of 5,722,824 on 12302019. A miss means NASDAQ broke ref priority or v0 is wrong. C is excluded: a printable C fills at a price better than displayed and usually is not the head (25,684 of 152,304 printable C hit the smallest ref on 01302019; 12,888 of 91,408 on 12302019). This tests the priority model against NASDAQ, not v0-vs-vN.
5. **Invariants on real days:** v0 violation counters all 0; global share reconciliation at EOF (Σ added [A + F + U-new] = Σ E + Σ C + Σ X + Σ D residual + Σ U-old residual + Σ live); crossed books classified and reported with examples, not waived.
6. **Test pyramid:** golden fixtures for every field of all 23 types (hand-recorded expected values) → scenario tests per message/edge case → adversarial generator (3 symbols, 5 for v5, tied prices, same-price U, slot reuse, both printable flags) with v0-vs-vN diff after every op and a shrinker (v1 to v4; v5 is compared at cuts, §5.6) → **small-config tests** that the full day cannot reach: W=64 dense window, every ladder against `std::map` with a moving touch (`tests/ladder_test.cpp`), 2^6 ring, adversarial hash stress vs `unordered_map` with forced tag collisions, malformed-op cases → full-day diff on both days.
7. **Mutation check:** the planted-bug list from council r1 (incl. U-keeps-head, backward-shift off-by-one) must each be caught by a named test: at its first-effect message where §6.2 applies, and for index-only mutants (ring eviction drop) by the hash/ring stress test. The wrong-anchor mutant is excluded: it preserves correctness by design and is tracked as a recenter-count observation. Kept as `scripts/mutants.py`, which CI runs. **Result:** the named tests catch all 109 planted bugs, 16 of them in v5's book and 16 in its router and workers. A row marked CHECK accepts any failed assertion in its test. The script does not measure the first affected frame.
8. **Independent cross-check:** W1 capability test of `bbalouki/itch` (decoder) and `groovg/itch-book` (book) at pinned commits. Compare TSV snapshots (L = level totals, R = per-order rows in FIFO rank, Z = counts) at timestamp cuts for AAPL/SPY/QQQ/TSLA full day and all symbols over [09:30, 10:00], built from file start. If a tool exposes only aggregates, the claim is limited to L2 for that tool. Unsupported comparisons are reported as gaps, not passes. **W1 result** (`docs/external-tools.md`): the adapters agreed on selected fields of A/F/E/C/X/D/U (excluding F attribution) across 12302019 and the first 6,000,000 frames of 01302019. `bbalouki/itch` has no book. `groovg/itch-book` supports level totals, counts and per-order quantity, but ranks by arrival rather than ascending ref (§5.2), so R rank and adapter-supplied MPID remain gaps. **W3 result:** `scripts/crosscheck.py` compares text rows byte for byte. `groovg/itch-book` equals collimate on every A/F/E/C/X/D/U message of both days (363,118,215 on 01302019, 263,241,937 on 12302019) and on the v3 book: AAPL, SPY, QQQ and TSLA every 5 minutes from 04:00 to 20:00, and all symbols every 5 minutes from 09:30 to 10:00 (20,125,637 and 19,839,484 rows). `bbalouki/itch` equals collimate on every field after the header, for one generated frame of each of the 23 types and every frame of both days.
9. **Allocation guard:** "zero intercepted global `operator new` calls on the replay thread in the armed scope" — abort in tests, count in bench, applies to v2+ (v1's count is reported, never a rejection). One atomic counter covers all threads, so v5's router and workers are included; v0/diff observers excluded. Linked once into an unsanitized executable with a deliberate-allocation positive control; sanitizer jobs build without it. Does not claim to cover `malloc`/`mmap`/system libs.
10. **Fuzzing:** libFuzzer on `scan` with seeds for every length, truncation, ±1 lengths, unknown tags, unaligned starts; every accessor forced into a checksum.

### Assumptions `stats` must prove (W1)

| # | Assumption | Used by | If false |
|---|---|---|---|
| A1 | NASDAQ priority within a level is ascending ref: every E hits its level's smallest live ref. **W1 PASS:** 8,096,995 of 8,096,995 (01302019) and 5,722,824 of 5,722,824 (12302019), `docs/stats/`. Refs are not monotone day-wide or per locate | insert by ref (§5.2), ascending-ref invariant (§6.3) | back to an explicit arrival seq: u32 seq in Order padding (free), order and check by seq |
| A2 | displayed prices ≥ $1 are whole-cent | v3 hit rate | still correct (overflow), slower |
| A3 | at least 99% of E/C/X/D/U lookups hit the 2^22 ring. **W1 FAIL:** k=22 gives 97.53% (01302019) and 96.96% (12302019); 99% needs k=25 on 01302019 and no k up to 26 reaches it on 12302019 | v2b speed | still correct. Single unwarmed W2 replays favour v2b (59 to 60 ns/frame, v2 70 to 71), so v2b stays. W5 confirms it: v2b takes 29.9 ns, v2 39.2 |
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
- **Results.** Apple M5, Darwin 25.6, Apple Clang 21 `-O3`, on mains power, Low Power Mode off, code f1c49f6. The first 4,499,999,989 bytes (147,387,197 frames) of 01302019, 5 accepted trials after a warm-up. Every trial ended with v0's digest. The only rejected trials are three of the first v4 run, which read from disk. v0 to v4 are B3 (`docs/bench/m5.txt`), v5 is B4 (`docs/bench/m5-v5.txt`).

  | Book | Threads | ns/frame, median (range) | Million frames/s | Allocates |
  |---|---|---|---|---|
  | v0 | 1 | 209.4 (209.3–209.7) | 4.8 | yes |
  | v1 | 1 | 95.5 (95.4–96.6) | 10.5 | yes |
  | v2 | 1 | 37.8 (37.7–37.9) | 26.4 | no |
  | v2b | 1 | 28.9 (28.8–29.0) | 34.6 | no |
  | v3 | 1 | 17.8 (17.8–18.0) | 56.1 | no |
  | **v4** | 1 | **10.8 (10.8–11.0)** | **92.3** | no |
  | **v5, 3 workers** | 4 | **2.81 (2.81–2.82)** | **355** | no |

  Each log has two runs of some books, and the table has the later one from its log. The other runs gave v3 17.7, v4 10.9 (`m5.txt`), 10.9 and 10.8 (`m5-v5.txt`), and v5 with 3 workers 2.82. B1 (decode only) is 4.4 ns. DigestSink adds 0.7 ns to v4. B2 on the first 37,086,847 updates, in ns/update: v2b 27.2, v3 16.4, v4 12.2. The v4 distance sweep on that window: d=0 15.5, 1 14.2, 2 13.3, 4 12.2, 8 11.5, 16 11.2, 31 11.3.
  Batches of 64 frames, in ns: v3 p50 1,125, p99 2,208, p99.9 3,458, max 238,375. v4 p50 750, p99 1,708, p99.9 3,041, max 95,333. These are batch times, not message latencies.
- **B4 (v5).** Timed from the start of `run` to the end of the last worker, so it includes waking the workers.

  | Workers | Threads | ns/frame, median (range) | Million frames/s per thread |
  |---|---|---|---|
  | 1 | 2 | 10.4 (10.4–10.5) | 48.0 |
  | 2 | 3 | 3.52 (3.49–3.57) | 94.7 |
  | **3** | **4** | **2.81 (2.81–2.82)** | **88.9** |
  | 4 | 5 | 2.54 (2.54–2.67) | 78.7 |
  | 6 | 7 | 2.22 (2.21–2.25) | 64.3 |
  | 8 | 9 | 2.28 (2.24–2.29) | 48.7 |
  | 9 | 10 | 2.24 (2.21–2.26) | 44.7 |
  | 10 | 11 | 2.27 (2.18–2.35) | 40.1 |

  - **Speedup.** With 4 threads v5 is 3.9 times as fast as v4, so it does nearly as much per thread. The M5 has 4 fast cores. Threads beyond that run on slow ones, and past 6 workers nothing is gained.
  - **One worker** has one partition, so the router can only help when it holds that partition itself. It is hardly faster than v4.
  - **Limit.** With workers that only count frames, 3 workers take 1.72 ns on the small window, against 3.02 with the books. So with free books the router would cap v5 at about 580 million frames/s.
  - **Memory.** Peak is 5.55 GB with 3 workers against 5.07 GB for v4. Both include the 4.5 GB file window.
  - **Limit.** @LIMIT@
  - **Heat.** v5 slows down when it runs without a pause, so each row follows a minute of rest.
- **The speed work after W5.** PR #5 took 17.1 ns for v4 and, with 3 workers, 6.7 for v5. A first round (groups of four frames, larger or shifted reference rings, partitions that any worker can take) gave v4 12.4 and v5 4.70 with 3 workers. The second round aimed at 4 threads. Its steps on the headline window, each a development run of 3 rounds, except the first row:

  | v5, 3 workers | ns/frame |
  |---|---|
  | Before the round (published run) | 4.70 |
  | The router applies messages too | 3.96 |
  | 128 KB chunks, 9 partitions, ring blocks, hints 20 frames ahead | 3.20 |
  | A book with its queues inside the price window (`TickBook`) | 2.90 |
  | The router reads four lengths at a time | 2.83 |

  The order pool that starts with every slot on its free list gave about 1% on the small window.
- **Counters and what they show (W4).**
  `docs/bench/m5-counters.txt`, run as root on the W4 code (55c76fd), same window, none rejected. Medians per frame. **That code is older than the speed work, so these counts do not explain the current v3 to v5 times.** Counts include kernel work. Refills and load misses are `ARM_L1D_CACHE_REFILL` and `ARM_L1D_CACHE_LMISS_RD`.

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
  - **v3→v4** adds 37 instructions and takes 19 fewer cycles, with 0.7 fewer L1D load misses and 0.35 fewer branch misses. The counters do not say how much each saves.
  - **Distance:** from d=1 to d=8 the miss count barely moves (1.12 to 1.11) but cycles fall from 100 to 85. That fits hints that start too late at d=1, but the counters do not show it directly.
  - **What is left in v4:** 2.1 branch misses and 1.3 load misses per frame. B1, which is a different loop, has 1.2 branch misses.

  **Conventions.** B3 and B4 check frames, the final digest and the live orders, not a separate update count. The median of an even number of trials is the upper middle one. `bench` checks disk reads with page-ins and bytes read on macOS, and with major faults everywhere.
  **Gaps.** `bench` does not report bytes per live order or memory compression. The full day does not fit in 16 GB with the books (A9), so the headline is this window. Full-day speed is not claimed.
- **Recorded hypotheses (Gemini r1, to be confirmed or refuted):** M5 B3 credible 6.5–8.5 ns/msg (stretch 4.8–6.0), **not reached: v4 takes 10.8**; M5 B4 (1 router + 3 workers) 2.4–3.2 ns/msg aggregate, **reached: 2.81**; router ceiling ~6 cycles/msg, **not shown: 1.72 ns with workers that only count frames, about 7 cycles at the 4.3 GHz of the counter run**. These are predictions, not claims.
- **What did not work, and what did** (`scripts/experiments.py`, `docs/bench/m5-experiments.txt`). Each variant patches the shipped code. First 1,199,999,970 bytes of 01302019, medians of 3 rounds in ns/frame, with a rest before each run. v5 has 3 workers. On this window v4 takes 11.07, v4 with DigestSink 11.65, v2b 27.52 and v5 3.02.

  | Variant | ns/frame | Shipped | |
  |---|---|---|---|
  | v5, v4's book in each partition | 3.50 | 3.02 | what `TickBook` is for |
  | v5, router only routes | 3.31 | 3.02 | what helping is for |
  | v5, W=512, 2048 | 3.13, 2.97 | 3.02 | 2% for twice the window memory |
  | v5, 1, 2, 4 partitions per worker | 3.67, 3.10, 3.04 | 3.02 | 3 is shipped |
  | v5, 32, 64, 256 KB chunks | 3.12, 3.08, 3.00 | 3.02 | 128 KB is shipped |
  | v5, hints 8, 16, 24, 28 frames ahead | 3.20, 3.05, 2.99, 2.99 | 3.02 | 20 is shipped, 1% behind |
  | v5, 2^20, 2^22 reference slots | 3.39, 3.10 | 3.02 | 2^23 is shipped |
  | v5, slot from `ref`, not `ref >> 2` | 3.28 | 3.02 | slower |
  | v4, W=64, 256, 512 | 14.27, 12.20, 11.46 | 11.07 | slower |
  | v4, W=2048, 4096 | 10.90, 10.95 | 11.07 | 1 to 2% for two and four times the ladder memory |
  | v4, 2^22, 2^23 reference slots | 12.78, 11.60 | 11.07 | 2^24 is shipped |
  | v4, no queue links (an L2 book) | 10.63 | 11.65 | keeping every order's queue place costs 1.0 ns, 9% |
  | v4, unlink that branches | 11.62 | 11.07 | slower |
  | v4, groups of 2 | 11.89 | 11.07 | slower |
  | v4, no ladder hint | 11.31 | 11.07 | slower |
  | v4, linear or NEON scan of the price overflow | 11.76, 11.32 | 11.07 | slower |
  | v2b, NEON scan of the sorted levels | 26.17 | 27.52 | 5%, not worth ARM-only code that CI cannot test |
  | v4, ThinLTO, and with PGO trained on 12302019 | 10.98, 10.90 | 11.07 | 1 to 2%. Not in the published numbers, which need only `-O3` |

  The prefetch distance sweep of v4 and DenseLadder against SortedLadder (v2b to v3) are above.
- Build presets: `dev` (ASan+UBSan), `tsan`, `release`, `fuzz`. PGO is an experiment, not a preset.

## 8. Layout

```
include/collimate/   wire.hpp  book.hpp (v0)  fast_book.hpp (v1+)  lookahead.hpp (v4)  sharded.hpp, tick_book.hpp (v5)  event.hpp  sinks.hpp  verify.hpp  verify_sharded.hpp  measure.hpp  (header-only)
apps/                replay (--book=v0|v1|v2|v2b|v3|v4|v5|v5x9|diff), stats, dump (rows for the cross-check)
tests/ bench/ fuzz/ scripts/ (fetch.sh, mutants.py, crosscheck.py, ladder.sh, experiments.py)
```

## 9. Roadmap (verification first)

### Evidence by variant

| Book | 12302019 diff | 01302019 diff | Allocation test | External book snapshots |
|---|---|---|---|---|
| v0 | Oracle | Oracle | Excluded | — |
| v1 | Matched | Matched | Positive control | — |
| v2 | Matched | Matched | Zero intercepted calls | — |
| v2b | Matched | Matched | Zero intercepted calls | — |
| v3 | Matched at W=1024 | Matched at W=1024 | Zero intercepted calls at W=64 | Both days, §6.8 |
| v4 | Matched at d=8 | Matched at d=8 | Zero intercepted calls in every `bench` trial | Not run (v3's book) |
| v5 | Matched with 9 workers, at cuts (§5.6) | Matched with 9 workers, at cuts (§5.6) | Zero intercepted calls in every `bench` trial | Not run |

### Milestones

- **W1** wire.hpp (23 types, golden fixtures), fuzz, `stats` (A1–A9), v0, scenario tests, kperf session gate, residency gate, external-tool capability test, CI skeleton
- **W2** v1, v2, v2b, DigestSink, diff mode, adversarial generator + shrinker, small-config tests, full-day diff + invariants on both days
- **W3** structural walk, cross-check, mutation script, v3 + W=64 small-config tests → **correctness complete for v0–v3** (evidence table per variant; v4/v5 repeat every applicable gate)
- **W4** bench harness (B1–B3, protocol, batch tails, counters), first ladder table, v4 pipelining
- **W5** v5-sharded + TSan, B4, "What Didn't Work" experiments
- **W6** optional x86 live-USB run, PERFORMANCE.md + README
- If time is tight, cut in this order: v5, v2b, external cross-check of the second tool.

## 10. Open (resolved by data)

Anchor policy.
