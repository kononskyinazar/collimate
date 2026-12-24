"""W1 spike: dump book-affecting M lines from bbalouki/itch (pure Python, raw integer prices).

usage: ITCH_NO_CPP=1 python3 bbalouki_dump.py ITCH_REPO_DIR FILE MLIMIT
"""
import os
import sys
from collections import Counter

repo, path, mlimit = sys.argv[1], sys.argv[2], int(sys.argv[3])
os.environ["ITCH_NO_CPP"] = "1"
sys.path.insert(0, repo)
import itch  # noqa: E402
from itch.parser import MessageParser  # noqa: E402

assert not itch.USING_CPP_BACKEND


def fields(m, t):
    if t in "AF": return (m.order_reference_number, m.buy_sell_indicator.decode(), m.shares, m.price, m.stock.decode())
    if t == "E": return (m.order_reference_number, m.executed_shares, m.match_number)
    if t == "C": return (m.order_reference_number, m.executed_shares, m.match_number, m.printable.decode(), m.execution_price)
    if t == "X": return (m.order_reference_number, m.cancelled_shares)
    if t == "D": return (m.order_reference_number,)
    if t == "U": return (m.order_reference_number, m.new_order_reference_number, m.shares, m.price)
    return None


counts = Counter()
with open(path, "rb") as f:
    for frame, m in enumerate(MessageParser().parse_file(f, cachesize=1 << 20)):
        if frame >= mlimit:
            break
        t = m.message_type.decode()
        counts[t] += 1
        if (v := fields(m, t)) is not None:
            print("\t".join(map(str, ("M", frame, t, m.stock_locate, m.tracking_number, m.timestamp) + v)))
print(dict(sorted(counts.items())), file=sys.stderr)
