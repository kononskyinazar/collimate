# collimate

An order book is the exchange's list of everyone waiting to buy or sell a stock, and in what order. This program rebuilds that list from NASDAQ's raw data, for people who test trading ideas or study how prices form and need to know exactly who was next in line.

It is a NASDAQ order book in C++23 that keeps every order in its exact queue position. It reads a raw TotalView-ITCH 5.0 file and rebuilds the full depth of every symbol.

On an Apple M5 it takes **2.81 ns per message with 4 threads** (355 million messages per second), or **10.8 ns on one core**. It was checked against a simple reference book on two full trading days, 637 million messages, with no difference.

| Book | Threads | ns per message | Million messages/s |
|---|---|---|---|
| v0, `std::map` and `std::list` (the reference) | 1 | 209.4 | 4.8 |
| v4, the fastest on one core | 1 | 10.8 | 92 |
| **v5, one router and 3 workers** | **4** | **2.81** | **355** |

These are medians of 5 runs over the first 4.5 GB of January 30, 2019. The clock starts at raw bytes in memory and stops when every update is in the book. After each run the book must match the reference order for order, or the benchmark fails. [PERFORMANCE.md](PERFORMANCE.md) has every number, how it was measured, and what did not work.

## How it works

**One core (v4).** A message names an order by its reference number. A direct-mapped table finds the order, and an array indexed by price finds its level. The loop reads 40 messages ahead, so that the memory each update needs is already on its way. It applies messages in groups of four, with one jump for each group, because a jump on each message type is often mispredicted.

**Four threads (v5).** Symbols do not affect each other, so they can be split.

```mermaid
flowchart LR
  F[raw file] --> R[router]
  R --> P[9 partitions of the symbols, each with its own book]
  P --> W1[worker 1]
  P --> W2[worker 2]
  P --> W3[worker 3]
  P -.-> R
```

The router copies each message to the partition of its symbol. Any free worker claims any partition that has messages waiting. When the router gets ahead, it applies messages too. A partition has one owner at a time, so the messages of a symbol are always applied in file order.

The books never allocate memory while they run, from v2 on, and use no floating point. Malformed input is rejected, and the run stops at the first bad message.

## How it was checked

- **Two full days against the reference.** v1 to v4 are compared after every message: the result, fills, best prices, the levels it touched and the queue neighbours. v5 is compared at 74 and 54 points of the two days, order for order. No differences.
- **Two other open source projects.** [`bbalouki/itch`](https://github.com/bbalouki/itch) decodes every message of both days to the same fields. [`groovg/itch-book`](https://github.com/groovg/itch-book) has the same levels and orders as v3 in 40 million snapshot rows. It ranks orders by arrival, so queue rank is not part of that comparison.
- **109 planted bugs.** `scripts/mutants.py` breaks the code in 109 ways, one at a time, and a named test must catch each one. CI runs it.
- **Sanitizers and fuzzing.** CI runs the tests with ASan, UBSan and TSan, and fuzzes the decoder.

## Build and run

You need CMake, Ninja and a C++23 compiler. CI uses GCC 14 and Clang, and the numbers above are from Apple Clang 21.

```sh
cmake --preset release
cmake --build --preset release
ctest --preset release
```

The market data is not in this repository. This downloads one day from NASDAQ (4.8 GB, 11.2 GB unpacked) and checks it:

```sh
scripts/fetch.sh 01302019
```

Compare books with the reference on the full day:

```sh
build/release/replay --book=v5 data/01302019.NASDAQ_ITCH50     # 3 workers
build/release/replay --book=diff data/01302019.NASDAQ_ITCH50   # v1 to v4, after every message
```

Repeat the benchmark. It needs 16 GB of memory:

```sh
build/release/bench b4 --shards=3 --bytes=4499999989 data/01302019.NASDAQ_ITCH50
build/release/bench b3 --book=v4 --bytes=4499999989 data/01302019.NASDAQ_ITCH50
```

## Where things are

| Path | What it is |
|---|---|
| `include/collimate/wire.hpp` | decoder for all 23 message types |
| `include/collimate/book.hpp` | v0, the reference |
| `include/collimate/fast_book.hpp`, `lookahead.hpp` | v1 to v4 |
| `include/collimate/tick_book.hpp`, `sharded.hpp` | v5 |
| `include/collimate/verify.hpp`, `verify_sharded.hpp` | the comparisons with v0 |
| `apps/export.cpp`, `docs/export-format.md` | one symbol's day as fixed-size records, for other programs |
| `SPEC.md` | the design, the reasons behind it, and the evidence |

## Limits

- It replays files. It has no network code, and the times are throughput, not the latency of one message.
- The speed is for a 4.5 GB window, because the full day and the books do not fit in 16 GB together. The full days were used to check results.
- Speed was measured on one machine, an Apple M5. CI checks correctness on x86-64 Linux, but nothing was timed there.

## License

[MIT](LICENSE). The market data belongs to NASDAQ and is not included.
