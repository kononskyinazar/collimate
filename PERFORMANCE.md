# Performance

Every number here is from one Apple M5 (4 fast and 6 slow cores, 16 GB) on Darwin 25.6, with Apple Clang 21 and `-O3`, on mains power with Low Power Mode off. The raw logs are in [`docs/bench`](docs/bench).

## What is measured

- **Input:** the first 4,499,999,989 bytes (147,387,197 messages) of 01302019, the largest window that stays in memory next to the books. Some comparisons use the first 1,199,999,970 bytes and say so.
- **Clock:** it starts with raw bytes in memory and stops when the last update is in the book. For v5 it includes waking the workers. Reading from disk is not included.
- **Trials:** one untimed warm-up, then 5 accepted trials, each on an empty book. The tables show the median and the range.
- **Rejected trials:** `bench` drops a trial that read from disk, or that allocated memory (v2 and later). A trial whose book differs from the reference ends the run as a failure.
- **Throughput, not latency.** 2.81 ns is the time for the window divided by its messages. No single message is that fast.

## Results

| Book | Threads | ns per message | Million messages/s | What it adds |
|---|---|---|---|---|
| v0 | 1 | 209.4 (209.3–209.7) | 4.8 | the reference: `std::map` and `std::list` |
| v1 | 1 | 95.5 (95.4–96.6) | 10.5 | pools, and queues linked through the orders |
| v2 | 1 | 37.8 (37.7–37.9) | 26.4 | a flat hash table for order references |
| v2b | 1 | 28.9 (28.8–29.0) | 34.6 | a direct-mapped table in its place |
| v3 | 1 | 17.8 (17.8–18.0) | 56.1 | price levels in an array instead of a sorted list |
| v4 | 1 | **10.8** (10.8–11.0) | 92.3 | reading ahead, and groups of four |
| v5, 3 workers | 4 | **2.81** (2.81–2.82) | 355 | a router, workers, and a book of its own |

Decoding alone takes 4.4 ns on one core.

### v5 by number of workers

The router is one more thread, and it also applies messages.

| Workers | Threads | ns per message | Million messages/s per thread |
|---|---|---|---|
| 1 | 2 | 10.4 (10.4–10.5) | 48 |
| 2 | 3 | 3.52 (3.49–3.57) | 95 |
| **3** | **4** | **2.81 (2.81–2.82)** | **89** |
| 4 | 5 | 2.54 (2.54–2.67) | 79 |
| 6 | 7 | 2.22 (2.21–2.25) | 64 |
| 8 | 9 | 2.28 (2.24–2.29) | 49 |
| 9 | 10 | 2.24 (2.21–2.26) | 45 |
| 10 | 11 | 2.27 (2.18–2.35) | 40 |

The M5 has 4 fast cores, so 4 threads are the best use of it. Past 6 workers nothing is gained.

## What each part of v5 is worth

Each row takes one part out of the shipped code. This is the small window, with 3 workers, where the shipped code takes 3.02 ns.

| Without | ns per message |
|---|---|
| A book with the queues inside the price window (v4's book instead) | 3.50 |
| The router applying messages (it only routes) | 3.31 |
| Three partitions per worker (one instead) | 3.67 |
| `ref >> 2` as the table slot (`ref` instead) | 3.28 |

**What limits it now.** With workers that only count messages, v5 takes 1.72 ns on this window, so the books are still the larger part. During development a worker's time went mostly to instructions and mispredicted branches. Prefetching more memory did not help.

## Predictions

These are in SPEC.md, written before the benchmarks ran.

| Prediction | Result |
|---|---|
| Going from v2b to v3 gains little or nothing | **Wrong.** It took 38% off |
| Going from v3 to v4 is the largest step | **Wrong in ns.** v4 saves 7.0 ns, v3 saves 11.1 |
| One core reaches 6.5 to 8.5 ns | **Not reached.** 10.8 |
| One router and 3 workers reach 2.4 to 3.2 ns | **Reached.** 2.81, but the first v5 took 6.7 |

## Why each step is faster

These are CPU counters for the same code and window, read as root in a separate run. Values are per message.

| Book | Cycles | Instructions | Instructions per cycle | Branch misses | L1 load misses |
|---|---|---|---|---|---|
| Decoding only | 19 | 46 | 2.3 | 1.19 | 0.01 |
| v0 | 930 | 1,233 | 1.3 | 7.96 | 12.20 |
| v1 | 430 | 646 | 1.5 | 3.78 | 5.70 |
| v2 | 169 | 194 | 1.1 | 4.04 | 3.28 |
| v2b | 130 | 174 | 1.3 | 3.14 | 2.73 |
| v3 | 81 | 137 | 1.7 | 1.68 | 2.00 |
| v4 | 48 | 168 | 3.5 | 0.56 | 1.07 |

- **v2b to v3.** An array finds a price level with 36 fewer instructions than a search, and with half the branch misses.
- **v3 to v4.** v4 runs 31 more instructions in 32 fewer cycles. Reading ahead costs instructions and saves waiting for memory. Groups of four take one jump for four messages, so v4 mispredicts less often than decoding alone.

The counters do not say how much of the time each change saved. There are none for v5.

## What did not work

`scripts/experiments.py` patches the shipped code and times each variant next to it, on the small window. v5 has 3 workers.

| Variant | ns per message | Shipped | |
|---|---|---|---|
| v5, price window of 2,048 instead of 1,024 | 2.97 | 3.02 | 2% for twice the memory |
| v5, 256 KB chunks instead of 128 KB | 3.00 | 3.02 | no real difference |
| v5, 64 KB chunks | 3.08 | 3.02 | slower |
| v5, hints 28 messages ahead instead of 20 | 2.99 | 3.02 | 1% |
| v4, removing an order with branches | 11.62 | 11.07 | slower |
| v4, groups of 2 | 11.89 | 11.07 | slower |
| v4, NEON search of the far price levels | 11.32 | 11.07 | slower |
| v4, profile-guided and link-time optimization | 10.90 | 11.07 | 2%, and the build gets harder |
| v4, no queue positions (an L2 book) | 10.63 | 11.65 | the exact queue costs 1.0 ns, 9% |

The last row is timed with a running checksum, because a book without queues cannot be compared at the end.

The first design for v4 decoded messages into a ring and passed them through three stages. It was slower than v3 at every setting. SPEC §5.5 has those runs.

## Limits of these numbers

- One machine, one market day, one window of it. Full-day speed is not claimed, because the day and the books do not fit in 16 GB.
- macOS does not let a program pick its cores or check which ones it got.
- The M5 slows down when it gets hot. Every v5 row was timed after a minute of rest.
- Nothing was timed on x86.

## Run it yourself

```sh
scripts/fetch.sh 01302019
scripts/ladder.sh > one-core.txt           # v0 to v4, about 9 minutes
scripts/ladder.sh --shards > v5.txt        # v5, about 13 minutes
python3 scripts/experiments.py > what-did-not-work.txt
sudo scripts/ladder.sh --counters > counters.txt
```
