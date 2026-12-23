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
exit 0
