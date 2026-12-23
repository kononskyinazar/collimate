"""Writes a 12-frame synthetic ITCH file: add, same-level add, F add, partial X, partial C, E, U, terminal D."""
import struct
import sys

def hdr(t, ts):
    return t + struct.pack(">HH", 1, 0) + ts.to_bytes(6, "big")

def frame(b):
    return struct.pack(">H", len(b)) + b

STK = b"AAPL    "
msgs = [
    hdr(b"R", 1) + STK + b"Q" + b"N" + struct.pack(">I", 100) + b"N" + b"C" + b"  " + b"P" + b"N" + b"N" + b"1" + b"N" + struct.pack(">I", 0) + b"N",
    hdr(b"A", 2) + struct.pack(">QcI", 1, b"B", 100) + STK + struct.pack(">I", 1000000),
    hdr(b"A", 3) + struct.pack(">QcI", 2, b"B", 200) + STK + struct.pack(">I", 1000000),
    hdr(b"F", 4) + struct.pack(">QcI", 3, b"B", 300) + STK + struct.pack(">I", 1000000) + b"GSCO",
    hdr(b"A", 5) + struct.pack(">QcI", 4, b"S", 50) + STK + struct.pack(">I", 1010000),
    hdr(b"X", 6) + struct.pack(">QI", 1, 40),
    hdr(b"C", 7) + struct.pack(">QIQ", 2, 50, 11) + b"N" + struct.pack(">I", 1005000),
    hdr(b"E", 8) + struct.pack(">QIQ", 3, 100, 12),
    hdr(b"U", 9) + struct.pack(">QQII", 3, 5, 250, 1000000),
    hdr(b"D", 10) + struct.pack(">Q", 1),
    hdr(b"D", 11) + struct.pack(">Q", 2),
    hdr(b"D", 12) + struct.pack(">Q", 4),
]
with open(sys.argv[1], "wb") as f:
    for m in msgs:
        f.write(frame(m))
