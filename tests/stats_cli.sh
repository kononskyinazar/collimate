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

# D (length 19) of ref 7, which was never added.
printf '\000\023D\000\001\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\007' >"$dir/unknown.itch"
"$stats" --no-residency "$dir/unknown.itch" >"$dir/out" 2>/dev/null && fail "a rejected D exited 0"
grep -q '^  v0  *FAIL ' "$dir/out" || fail "v0 is not FAIL on a rejected D: $(cat "$dir/out")"
grep -q '^  A6  *UNMEASURED ' "$dir/out" || fail "A6 is not UNMEASURED without a live lookup: $(cat "$dir/out")"
exit 0
