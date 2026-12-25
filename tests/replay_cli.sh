#!/bin/sh
# replay CLI: every book ends with v0's digest, and a rejected update fails the run.
set -u
replay=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
fail() { echo "replay_cli: $*" >&2; exit 1; }

z6='\000\000\000\000\000\000'
add='\000\044A\000\001\000\000'$z6'\000\000\000\000\000\000\000\007B\000\000\000\144AAPL    \000\000\047\020'
del='\000\023D\000\001\000\000'$z6'\000\000\000\000\000\000\000\007'

printf "$add" >"$dir/one.itch"
for book in v0 v1 v2 v2b v3 v4; do
  "$replay" --book=$book "$dir/one.itch" >"$dir/$book" || fail "$book exited nonzero"
  grep -Eqx 'digest	[0-9a-f]{16}' "$dir/$book" || fail "$book printed no digest"
  grep -qx 'live_orders	1' "$dir/$book" || fail "$book: $(cat "$dir/$book")"
  [ "$(grep digest "$dir/$book")" = "$(grep digest "$dir/v0")" ] || fail "$book has another digest than v0"
done
"$replay" --book=diff "$dir/one.itch" >"$dir/out" || fail "diff exited nonzero: $(cat "$dir/out")"
grep -qx 'mismatches	0' "$dir/out" && grep -qx 'updates_in_order	1' "$dir/out" || fail "diff: $(cat "$dir/out")"

printf "$add$del$del" >"$dir/bad.itch"
for book in v0 v1 v2 v2b v3 v4 diff; do
  "$replay" --book=$book "$dir/bad.itch" >"$dir/out" 2>"$dir/err" && fail "$book accepted a delete of a dead order"
  grep -q 'frame 2, offset 59' "$dir/err" || fail "$book: $(cat "$dir/err")"
done
exit 0
