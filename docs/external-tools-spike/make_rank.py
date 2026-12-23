"""Writes a 3-frame ITCH file: stock directory, then two bid adds at one price, ref 20 before the older ref 10."""
import struct, sys
def hdr(t, ts): return t + struct.pack(">HH", 1, 0) + ts.to_bytes(6, "big")
def frame(b): return struct.pack(">H", len(b)) + b
STK = b"AAPL    "
msgs = [
    hdr(b"R", 1) + STK + b"Q" + b"N" + struct.pack(">I", 100) + b"N" + b"C" + b"  " + b"P" + b"N" + b"N" + b"1" + b"N" + struct.pack(">I", 0) + b"N",
    hdr(b"A", 2) + struct.pack(">QcI", 20, b"B", 100) + STK + struct.pack(">I", 1000000),
    hdr(b"A", 3) + struct.pack(">QcI", 10, b"B", 200) + STK + struct.pack(">I", 1000000),
]
with open(sys.argv[1], "wb") as f:
    for m in msgs: f.write(frame(m))
