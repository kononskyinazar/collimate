"""export CLI: every field of every record, and no file after an error.

usage: export_cli.py EXPORT [GOLDEN]    GOLDEN: also write the good TINY.day there
"""
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile

BIG = 2**62


def frame(tag, locate, time, body):
    payload = tag + struct.pack(">HH", locate, 9) + time.to_bytes(6, "big") + body
    return struct.pack(">H", len(payload)) + payload


def directory(name, locate):
    return frame(b"R", locate, 1, name.ljust(8).encode() + b"Q " + struct.pack(">I", 100) + b"NCZ PN 1N" + bytes(4) + b"N")


STOCK = b"TINY    "
# (locate, tag, body, expected record without time and frame: ref, aux, qty, price, tag, flag)
MESSAGES = [
    (7, b"H", STOCK + b"T     ", (0, 0, 0, 0, b"H", b"T")),
    (7, b"A", struct.pack(">QcI8sI", 10, b"B", 100, STOCK, 1000000), (10, 0, 100, 1000000, b"A", b"B")),
    (7, b"F", struct.pack(">QcI8sI4s", 12, b"B", 200, STOCK, 1000000, b"NITE"), (12, 0, 200, 1000000, b"A", b"B")),
    (8, b"A", struct.pack(">QcI8sI", 13, b"B", 5, b"OTHER   ", 1), None),
    (7, b"A", struct.pack(">QcI8sI", 11, b"B", 50, STOCK, 1000000), (11, 0, 50, 1000000, b"A", b"B")),
    (7, b"A", struct.pack(">QcI8sI", 14, b"S", 300, STOCK, 1000100), (14, 0, 300, 1000100, b"A", b"S")),
    (7, b"A", struct.pack(">QcI8sI", BIG - 1, b"S", 1, STOCK, 2**32 - 1), (BIG - 1, 0, 1, 2**32 - 1, b"A", b"S")),
    (7, b"E", struct.pack(">QIQ", 10, 40, 900), (10, 900, 40, 0, b"E", b"\0")),
    (7, b"C", struct.pack(">QIQcI", 14, 100, 901, b"N", 1000050), (14, 901, 100, 1000050, b"C", b"N")),
    (7, b"X", struct.pack(">QI", 12, 30), (12, 0, 30, 0, b"X", b"\0")),
    (7, b"U", struct.pack(">QQII", 14, 20, 80, 1000200), (14, 20, 80, 1000200, b"U", b"\0")),
    (7, b"P", struct.pack(">QcI8sIQ", 0, b"B", 25, STOCK, 1000050, 902), (0, 902, 25, 1000050, b"P", b"B")),
    (7, b"Q", struct.pack(">Q8sIQc", 2**33, STOCK, 1000000, 903, b"O"), (0, 903, 2**33, 1000000, b"Q", b"O")),
    (7, b"B", struct.pack(">Q", 902), (0, 902, 0, 0, b"B", b"\0")),
    (7, b"D", struct.pack(">Q", 11), (11, 0, 0, 0, b"D", b"\0")),
    (0, b"S", b"C", (0, 0, 0, 0, b"S", b"C")),
]


def main(export, golden=None):
    head = [frame(b"S", 0, 1, b"O"), directory("OTHER", 8), directory("TINY", 7)]
    feed, want = b"".join(head), [(1, 0, 0, 0, 0, 0, b"S", b"O", 0)]
    for i, (locate, tag, body, fields) in enumerate(MESSAGES):
        time, at = 2**40 + 1000 * i, len(head) + i
        feed += frame(tag, locate, time, body)
        if fields:
            want.append((time, at, *fields, 0))

    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        out = tmp / "out"
        out.mkdir()

        def run(data, symbols):
            (tmp / "feed").write_bytes(data)
            return subprocess.run([export, tmp / "feed", out, symbols], stderr=subprocess.PIPE, text=True)

        def fails(data, symbols, message):
            r = run(data, symbols)
            assert r.returncode == 1 and message in r.stderr, (symbols, message, r)
            assert not list(out.iterdir()), (symbols, list(out.iterdir()))

        too_big = frame(b"D", 7, 2**41, struct.pack(">Q", BIG))
        fails(feed + b"\0", "TINY", "bad input at frame 19")
        fails(feed + too_big, "TINY", "62 bits at frame 19")
        fails(feed + directory("TINY", 9), "TINY", "two locate codes at frame 19")
        fails(feed, "TINY,NONE", "missing from directory: NONE")
        fails(feed, "TINY,TINY", "given twice")
        fails(feed, "../TINY", "bad symbol")
        fails(feed, "", "no symbols")
        fails(feed, "TINY,", "bad symbol")

        r = run(feed, "TINY,OTHER")
        assert r.returncode == 0, r
        assert sorted(p.name for p in out.iterdir()) == ["OTHER.day", "TINY.day"]
        data = (out / "TINY.day").read_bytes()
        assert struct.unpack_from("<8s8sQHHI", data) == (b"HSHADOW1", STOCK, len(want), 7, 48, 0)
        got = list(struct.iter_unpack("<QQQQQIccH", data[32:]))
        assert got == want, [(g, w) for g, w in zip(got, want) if g != w]
        other = list(struct.iter_unpack("<QQQQQIccH", (out / "OTHER.day").read_bytes()[32:]))
        assert [x[6] for x in other] == [b"S", b"A", b"S"], other
        if golden:
            shutil.copy(out / "TINY.day", golden)


main(*sys.argv[1:])
