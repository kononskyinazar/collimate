#!/bin/sh
# The stats binary on malformed input: nonzero exit, and A9 never passes a
# replay that did not run.
set -u
stats=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
fail() { echo "stats_cli: $*" >&2; exit 1; }

printf '\000\000' >"$dir/zero.itch"
"$stats" --window 2 "$dir/zero.itch" >"$dir/out" && fail "--window on a zero-length frame exited 0"
if [ "$(uname)" = Darwin ]; then
  grep -q '^  A9  *FAIL ' "$dir/out" || fail "A9 is not FAIL on a zero-length frame: $(cat "$dir/out")"
fi

# A valid S, then an S cut at EOF; the byte budget covers the whole file.
sys='\000\014S\000\000\000\000\000\000\000\000\000\000Q'
printf "$sys"'\000\014S\000' >"$dir/truncated.itch"
"$stats" --window 1000 "$dir/truncated.itch" >"$dir/out" && fail "--window on a frame truncated at EOF exited 0"
if [ "$(uname)" = Darwin ]; then
  grep -q '^  A9  *FAIL ' "$dir/out" || fail "A9 is not FAIL on a frame truncated at EOF: $(cat "$dir/out")"
fi
# A budget that ends inside the second frame is a clean cut, not a truncation.
printf "$sys$sys" >"$dir/two.itch"
"$stats" --window 20 "$dir/two.itch" >"$dir/out" || fail "--window cutting a whole frame exited nonzero: $(cat "$dir/out")"

# A budget below the first frame replays nothing: UNMEASURED, and not exit 0.
if [ "$(uname)" = Darwin ]; then
  "$stats" --window 1 "$dir/two.itch" >"$dir/out" && fail "--window replaying zero frames exited 0"
  grep -q '^  A9  *UNMEASURED ' "$dir/out" || fail "A9 is not UNMEASURED on an empty replay: $(cat "$dir/out")"
fi

# D (length 19) of ref 7, which was never added.
printf '\000\023D\000\001\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\007' >"$dir/unknown.itch"
"$stats" --no-residency "$dir/unknown.itch" >"$dir/out" 2>/dev/null && fail "a rejected D exited 0"
grep -q '^  v0  *FAIL ' "$dir/out" || fail "v0 is not FAIL on a rejected D: $(cat "$dir/out")"
grep -q '^  A6  *UNMEASURED ' "$dir/out" || fail "A6 is not UNMEASURED without a live lookup: $(cat "$dir/out")"
exit 0
