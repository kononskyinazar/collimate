#!/bin/sh
# stats CLI on malformed input: nonzero exit, and A9 never passes without a clean replay.
set -u
stats=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
fail() { echo "stats_cli: $*" >&2; exit 1; }
expect_verdict() { grep -qx "$1.verdict	$2" "$dir/out" || fail "$1 is not $2: $(cat "$dir/out")"; }

sys='\000\014S\000\000\000\000\000\000\000\000\000\000Q'
if [ "$(uname)" = Darwin ]; then
  printf '\000\000' >"$dir/zero.itch"
  "$stats" --window 2 "$dir/zero.itch" >"$dir/out" && fail "--window on zero-length frame exited 0"
  expect_verdict A9 FAIL

  printf "$sys"'\000\014S\000' >"$dir/truncated.itch"
  "$stats" --window 1000 "$dir/truncated.itch" >"$dir/out" && fail "--window on truncated EOF exited 0"
  expect_verdict A9 FAIL

  printf "$sys$sys" >"$dir/two.itch"
  "$stats" --window 20 "$dir/two.itch" >"$dir/out" || fail "--window cutting a whole frame failed: $(cat "$dir/out")"
  grep -qx 'a9.mapped_bytes	14' "$dir/out" || fail "--window 20 did not cut to one frame: $(cat "$dir/out")"
  printf "$sys"'\000\014?\000\000\000\000\000\000\000\000\000\000Q' >"$dir/bad_tail.itch"
  for limit in 14 16 20; do
    "$stats" --window $limit "$dir/bad_tail.itch" >"$dir/out" || fail "--window $limit read past its budget: $(cat "$dir/out")"
    grep -qx 'a9.mapped_bytes	14' "$dir/out" || fail "--window $limit did not cut to one frame"
  done
  "$stats" --window 1 "$dir/two.itch" >"$dir/out" && fail "--window replaying zero frames exited 0"
  expect_verdict A9 UNMEASURED
fi

printf "$sys"'\000\000' >"$dir/bad.itch"
"$stats" --no-residency "$dir/bad.itch" >"$dir/out" 2>/dev/null && fail "decode error exited 0"
expect_verdict frames FAIL

printf '\000\023D\000\001\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\007' >"$dir/unknown.itch"
"$stats" --no-residency "$dir/unknown.itch" >"$dir/out" 2>/dev/null && fail "rejected D exited 0"
expect_verdict v0 FAIL
expect_verdict A6 UNMEASURED
exit 0
