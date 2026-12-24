"""The rows of `dump messages`, from the pure-Python decoder of bbalouki/itch.

usage: bbalouki_dump.py ITCH_REPO_DIR FILE TAGS LIMIT
"""
import os
import sys

repo, path, tags, limit = sys.argv[1], sys.argv[2], sys.argv[3].encode(), int(sys.argv[4])
os.environ["ITCH_NO_CPP"] = "1"
sys.path.insert(0, repo)
import itch  # noqa: E402
from itch.parser import MessageParser  # noqa: E402

assert not itch.USING_CPP_BACKEND

HEADER = {"stock_locate", "tracking_number", "timestamp"}
out = sys.stdout.buffer
with open(path, "rb") as f:
    for frame, m in enumerate(MessageParser().parse_file(f, cachesize=1 << 20)):
        if frame >= limit:
            break
        if m.message_type not in tags:
            continue
        # The constructor assigns the fields in wire order, and prices stay integers.
        row = [frame, m.message_type, m.stock_locate, m.tracking_number, m.timestamp]
        row += [v for k, v in vars(m).items() if k not in HEADER]
        out.write(b"\t".join(v if isinstance(v, bytes) else b"%d" % v for v in row) + b"\n")
