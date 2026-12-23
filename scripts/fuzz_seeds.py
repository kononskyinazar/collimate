#!/usr/bin/env python3
"""Write the fuzz_scan seed corpus into the directory given as argv[1].

Covers every message length, truncation points, +/-1 lengths, unknown tags,
bad side/printable bytes, and multi-frame streams. Layouts are restated from
the ITCH 5.0 spec (rev. Apr 28 2023), independently of wire.hpp.
"""
import pathlib
import sys

# tag: (length, side offset, printable offset)
SPECS = {
    "S": (12, None, None), "R": (39, None, None), "H": (25, None, None),
    "Y": (20, None, None), "L": (26, None, None), "V": (35, None, None),
    "W": (12, None, None), "K": (28, None, None), "J": (35, None, None),
    "h": (21, None, None), "A": (36, 19, None), "F": (40, 19, None),
    "E": (31, None, None), "C": (36, None, 31), "X": (23, None, None),
    "D": (19, None, None), "U": (35, None, None), "P": (44, 19, None),
    "Q": (40, None, None), "B": (19, None, None), "I": (50, None, None),
    "N": (20, None, None), "O": (48, None, None),
}


def frame(tag, length=None, side=b"B", printable=b"Y"):
    spec_len, side_at, printable_at = SPECS[tag]
    length = spec_len if length is None else length
    body = bytearray(range(1, length + 1))
    body[0] = ord(tag)
    if side_at is not None and side_at < len(body):
        body[side_at] = side[0]
    if printable_at is not None and printable_at < len(body):
        body[printable_at] = printable[0]
    return length.to_bytes(2, "big") + bytes(body)


def seeds():
    yield "empty", b""
    yield "one-byte", b"\x00"
    yield "zero-length", b"\x00\x00"
    for t in (0x00, ord("a"), ord("Z"), ord("T"), 0xFF):
        yield f"unknown-{t:02x}", b"\x00\x05" + bytes([t]) + b"\x00" * 4
    for tag, (length, side_at, printable_at) in SPECS.items():
        name = f"{ord(tag):02x}"
        good = frame(tag)
        yield f"{name}-valid", good
        yield f"{name}-valid-x2", good + good
        yield f"{name}-plus1", frame(tag, length + 1)
        yield f"{name}-minus1", frame(tag, length - 1)
        for k in sorted({1, 2, 3, length // 2, length + 1}):
            yield f"{name}-cut{k}", good[:k]
        if side_at is not None:
            yield f"{name}-side-S", frame(tag, side=b"S")
            yield f"{name}-side-bad", frame(tag, side=b"X")
        if printable_at is not None:
            yield f"{name}-printable-N", frame(tag, printable=b"N")
            yield f"{name}-printable-bad", frame(tag, printable=b"y")
    stream = b"".join(frame(t) for t in SPECS)
    yield "all-types", stream
    yield "all-types-then-cut", stream + frame("A")[:5]
    yield "all-types-then-zero", stream + b"\x00\x00"


def main():
    out = pathlib.Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    count = 0
    for name, data in seeds():
        (out / name).write_bytes(data)
        count += 1
    print(f"wrote {count} seeds to {out}")


if __name__ == "__main__":
    main()
