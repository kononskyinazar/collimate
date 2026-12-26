"""export CLI: every field of every record, and no file after an error.

usage: export_cli.py EXPORT [GOLDEN]    GOLDEN: also write the good TINY.day there
"""
import pathlib
import resource
import shutil
import signal
import struct
import subprocess
import sys
import tempfile

BIG = 2**62
LOCATE = 40000  # above the signed 16-bit range
NOISE = 2**16  # frames before the first order, so that frame numbers need more than 16 bits


def frame(tag, locate, time, body):
    payload = tag + struct.pack(">HH", locate, 9) + time.to_bytes(6, "big") + body
    return struct.pack(">H", len(payload)) + payload


def directory(name, locate):
    return frame(b"R", locate, 1, name.ljust(8).encode() + b"Q " + struct.pack(">I", 100) + b"NCZ PN 1N" + bytes(4) + b"N")


STOCK = b"TINY    "
# (locate, tag, body, expected record without time and frame: ref, aux, qty, price, tag, flag)
MESSAGES = [
    (LOCATE, b"H", STOCK + b"T     ", (0, 0, 0, 0, b"H", b"T")),
    (LOCATE, b"A", struct.pack(">QcI8sI", 10, b"B", 100, STOCK, 1000000), (10, 0, 100, 1000000, b"A", b"B")),
    (LOCATE, b"F", struct.pack(">QcI8sI4s", 12, b"B", 200, STOCK, 1000000, b"NITE"), (12, 0, 200, 1000000, b"A", b"B")),
    (8, b"A", struct.pack(">QcI8sI", 13, b"B", 5, b"OTHER   ", 1), None),
    (LOCATE, b"A", struct.pack(">QcI8sI", 11, b"B", 50, STOCK, 1000000), (11, 0, 50, 1000000, b"A", b"B")),
    (LOCATE, b"A", struct.pack(">QcI8sI", 14, b"S", 300, STOCK, 1000100), (14, 0, 300, 1000100, b"A", b"S")),
    (LOCATE, b"A", struct.pack(">QcI8sI", BIG - 1, b"S", 2**32 - 1, STOCK, 2**32 - 1),
     (BIG - 1, 0, 2**32 - 1, 2**32 - 1, b"A", b"S")),
    (LOCATE, b"E", struct.pack(">QIQ", 10, 40, 900), (10, 900, 40, 0, b"E", b"\0")),
    (LOCATE, b"C", struct.pack(">QIQcI", 14, 100, 901, b"N", 1000050), (14, 901, 100, 1000050, b"C", b"N")),
    (LOCATE, b"C", struct.pack(">QIQcI", 14, 50, 904, b"Y", 1000060), (14, 904, 50, 1000060, b"C", b"Y")),
    (LOCATE, b"X", struct.pack(">QI", 12, 30), (12, 0, 30, 0, b"X", b"\0")),
    (LOCATE, b"U", struct.pack(">QQII", 14, 2**40, 80, 1000200), (14, 2**40, 80, 1000200, b"U", b"\0")),
    (LOCATE, b"P", struct.pack(">QcI8sIQ", 0, b"B", 25, STOCK, 1000050, 902), (0, 902, 25, 1000050, b"P", b"B")),
    (LOCATE, b"P", struct.pack(">QcI8sIQ", 0, b"S", 26, STOCK, 1000040, 905), (0, 905, 26, 1000040, b"P", b"S")),
    (LOCATE, b"Q", struct.pack(">Q8sIQc", 2**33, STOCK, 1000000, 903, b"O"), (0, 903, 2**33, 1000000, b"Q", b"O")),
    (LOCATE, b"B", struct.pack(">Q", 902), (0, 902, 0, 0, b"B", b"\0")),
    (LOCATE, b"D", struct.pack(">Q", 11), (11, 0, 0, 0, b"D", b"\0")),
    (0, b"S", b"C", (0, 0, 0, 0, b"S", b"C")),
]


def main(export, golden=None):
    head = [frame(b"S", 0, 1, b"O"), directory("OTHER", 8), directory("TINY", LOCATE)]
    head += [frame(b"Y", LOCATE, 1, STOCK + b"0")] * NOISE
    feed, want = b"".join(head), [(1, 0, 0, 0, 0, 0, b"S", b"O", 0)]
    for i, (locate, tag, body, fields) in enumerate(MESSAGES):
        time, at = 2**40 + 1000 * (i // 2), len(head) + i  # pairs of equal times
        feed += frame(tag, locate, time, body)
        if fields:
            want.append((time, at, *fields, 0))

    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        out = tmp / "out"
        out.mkdir()

        def run(data, symbols, **options):
            (tmp / "feed").write_bytes(data)
            return subprocess.run([export, tmp / "feed", out, symbols], stderr=subprocess.PIPE, text=True, **options)

        def small_files():  # a write past 500 bytes fails, as on a full disk
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (500, 500))

        def fails(data, symbols, message):
            r = run(data, symbols)
            assert r.returncode == 1 and message in r.stderr, (symbols, message, r)
            assert not list(out.iterdir()), (symbols, list(out.iterdir()))

        end = f" at frame {len(head) + len(MESSAGES)}"
        fails(feed + b"\0", "TINY", "bad input" + end)
        for tag, body in [(b"D", struct.pack(">Q", BIG)), (b"E", struct.pack(">QIQ", 1, 1, BIG)),
                          (b"Q", struct.pack(">Q8sIQc", BIG, STOCK, 1, 1, b"O"))]:
            fails(feed + frame(tag, LOCATE, 2**41, body), "TINY", "62 bits" + end)
        fails(feed + directory("TINY", 9), "TINY", "two locate codes" + end)
        fails(feed + directory("THIRD", LOCATE), "TINY", "two symbols" + end)
        fails(feed + directory("THIRD", 0), "TINY", "without a symbol or locate code" + end)
        fails(feed + directory("TINY BAD", LOCATE), "TINY", "two symbols" + end)
        wrong = struct.pack(">QcI8sI", 30, b"B", 1, b"OTHER   ", 1)
        fails(feed + frame(b"A", LOCATE, 2**41, wrong), "TINY", "locate code of another symbol" + end)
        fails(feed + frame(b"D", 9, 2**41, bytes(8)), "TINY", "before the directory entry of its symbol" + end)
        fails(feed, "TINY,NONE", "missing from directory: NONE")
        fails(feed, "TINY,TINY", "given twice")
        fails(feed, "../TINY", "bad symbol")
        for odd in ["tiny", "TINY ", " TINY", "TI NY", "TINY\t", "TINY\x7f", "TINY\xe9"]:
            fails(feed, f"TINY,{odd}", "bad symbol")
            fails(feed, f"{odd},TINY", "bad symbol")
        fails(feed, "", "no symbols")
        fails(feed, "TINY,", "bad symbol")

        r = run(feed, "TINY,OTHER")
        assert r.returncode == 0, r
        assert sorted(p.name for p in out.iterdir()) == ["OTHER.day", "TINY.day"]
        data = (out / "TINY.day").read_bytes()
        assert struct.unpack_from("<8s8sQHHI", data) == (b"HSHADOW1", STOCK, len(want), LOCATE, 48, 0)
        got = list(struct.iter_unpack("<QQQQQIccH", data[32:]))
        assert got == want, [(g, w) for g, w in zip(got, want) if g != w]
        other = list(struct.iter_unpack("<QQQQQIccH", (out / "OTHER.day").read_bytes()[32:]))
        assert [x[6] for x in other] == [b"S", b"A", b"S"], other

        # An error in the input, in writing the second file, or in a rename leaves the good files alone.
        good = {p.name: p.read_bytes() for p in out.iterdir()}
        assert len(good["OTHER.day"]) < 500 < len(data)
        assert run(feed + b"\0", "TINY").returncode == 1
        order = b"B" + struct.pack(">I8s", 5, b"OTHER   ")
        later = feed.replace(order, b"B" + struct.pack(">I8s", 6, b"OTHER   "))
        assert later != feed
        assert run(later, "OTHER,TINY", preexec_fn=small_files).returncode == 1
        assert {p.name: p.read_bytes() for p in out.iterdir()} == good
        (out / "TINY.day").unlink()
        (out / "TINY.day").mkdir()
        assert run(feed, "TINY").returncode == 1
        assert sorted(p.name for p in out.iterdir()) == ["OTHER.day", "TINY.day"]
        (out / "TINY.day").rmdir()

        assert run(feed, "TINY").returncode == 0
        if golden:
            shutil.copy(out / "TINY.day", golden)


main(*sys.argv[1:])
