#!/bin/sh
# stats CLI on malformed input: nonzero exit, and A9 never passes without a clean replay.
set -u
stats=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
fail() { echo "stats_cli: $*" >&2; exit 1; }
darwin=0
[ "$(uname)" = Darwin ] && darwin=1
expect_verdict() { grep -q "^  $1  *$2 " "$dir/out" || fail "$1 is not $2: $(cat "$dir/out")"; }

printf '\000\000' >"$dir/zero.itch"
"$stats" --window 2 "$dir/zero.itch" >"$dir/out" && fail "--window on zero-length frame exited 0"
[ "$darwin" = 1 ] && expect_verdict A9 FAIL

sys='\000\014S\000\000\000\000\000\000\000\000\000\000Q'
printf "$sys"'\000\014S\000' >"$dir/truncated.itch"
"$stats" --window 1000 "$dir/truncated.itch" >"$dir/out" && fail "--window on truncated EOF exited 0"
[ "$darwin" = 1 ] && expect_verdict A9 FAIL

printf "$sys$sys" >"$dir/two.itch"
"$stats" --window 20 "$dir/two.itch" >"$dir/out" || fail "--window cutting a whole frame failed: $(cat "$dir/out")"

if [ "$darwin" = 1 ]; then
  "$stats" --window 1 "$dir/two.itch" >"$dir/out" && fail "--window replaying zero frames exited 0"
  expect_verdict A9 UNMEASURED
fi

printf '\000\023D\000\001\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\007' >"$dir/unknown.itch"
"$stats" --no-residency "$dir/unknown.itch" >"$dir/out" 2>/dev/null && fail "rejected D exited 0"
expect_verdict v0 FAIL
expect_verdict A6 UNMEASURED
exit 0
