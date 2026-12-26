# The `.day` format

`export` writes one symbol's trading day as one file. [halfshadow](https://github.com/kononskyinazar/halfshadow) reads it.

```sh
build/release/export data/01302019.NASDAQ_ITCH50 out AAPL,MSFT   # out/AAPL.day, out/MSFT.day
```

A file is a 32-byte header and then records of 48 bytes, in the order of the raw file. So `frame` always increases. `time` should never decrease: `export` does not check it, and halfshadow rejects a file where it does. All numbers are little-endian and unsigned. Unused fields are zero.

The files get their names one by one after all of them are complete. If a rename fails, the files before it stay. A run that is killed can leave `SYMBOL.day.PID.tmp` files, which can be deleted.

## Header

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `HSHADOW1`. The digit is the format version |
| 8 | 8 | symbol, padded with spaces. Printable ASCII without lower case, `/` or a space inside |
| 16 | 8 | number of records |
| 24 | 2 | locate code of the symbol on this day |
| 26 | 2 | record size, 48 |
| 28 | 4 | zero |

## Record

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `time`, nanoseconds since midnight |
| 8 | 8 | `frame`, the position of the message in the raw file, from 0 |
| 16 | 8 | `ref`, the order reference number |
| 24 | 8 | `aux` |
| 32 | 8 | `qty`, shares |
| 40 | 4 | `price`, in 1/10000 dollar |
| 44 | 1 | `tag` |
| 45 | 1 | `flag` |
| 46 | 2 | zero |

`ref`, `aux` and `qty` are below 2^62, so a 63-bit signed integer can hold them. `export` fails on a larger number.

| `tag` | Message | Fields used |
|---|---|---|
| `A` | add, with or without attribution (ITCH `A` and `F`) | `ref`, `qty`, `price`, `flag` = side, `B` or `S` |
| `E` | execution at the order's price | `ref`, `qty`, `aux` = match number |
| `C` | execution at another price | `ref`, `qty`, `price`, `aux` = match number, `flag` = printable, `Y` or `N` |
| `X` | partial cancel | `ref`, `qty` = shares removed |
| `D` | delete | `ref` |
| `U` | replace | `ref` = old reference, `aux` = new reference, `qty`, `price` |
| `P` | trade against a non-displayed order | `qty`, `price`, `aux` = match number, `flag` = side |
| `Q` | cross | `qty` (can be 0), `price`, `aux` = match number, `flag` = cross type |
| `B` | broken trade | `aux` = match number |
| `H` | trading action | `flag` = trading state |
| `S` | system event, written to every file | `flag` = event code |

The other ITCH messages are left out. They do not change the book and do not report a trade.

Priority within a price level is ascending `ref`, not the order of the records ([SPEC.md](../SPEC.md) §5.2).
