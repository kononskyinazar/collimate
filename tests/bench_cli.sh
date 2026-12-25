#!/bin/sh
# bench CLI: every book passes on a small window, and wrong reference data fails the run.
set -u
bench=$1
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
fail() { echo "bench_cli: $*" >&2; exit 1; }

z6='\000\000\000\000\000\000'
i=0
while [ $i -lt 200 ]; do
  ref='\000\000\000\000\000\000\000'$(printf '\\%03o' $i)
  printf '\000\044A\000\001\000\000'$z6$ref'B\000\000\000\144AAPL    \000\000\047\020'
  [ $((i % 2)) = 0 ] || printf '\000\023D\000\001\000\000'$z6$ref
  i=$((i + 1))
done >"$dir/day"
size=$(($(wc -c <"$dir/day")))

"$bench" reference $size "$dir/day" >"$dir/ref" || fail "no reference row"
run() { "$bench" "$@" --bytes=$size --trials=3 --reference="$dir/ref" "$dir/day" >"$dir/out" 2>&1; }
run b1 || fail "b1: $(cat "$dir/out")"
for args in --book=v0 --book=v1 --book=v2 --book=v2b --book=v3 --book=v4 '--book=v4 --depth=16' '--book=v4 --digest'; do
  run b2 $args || fail "b2 $args: $(cat "$dir/out")"
  run b3 $args || fail "b3 $args: $(cat "$dir/out")"
  grep -q '^summary	median' "$dir/out" || fail "b3 $args printed no summary"
done
run b3 --book=v4 --tails || fail "tails: $(cat "$dir/out")"
grep -q 'batches	12$' "$dir/out" || fail "tails: $(cat "$dir/out")"  # 3 trials of 300 / 64 batches

cp "$dir/ref" "$dir/good"
for column in 3 4 5 6 7; do  # frames, digest, live orders, updates, reference sum
  awk -F '\t' -v OFS='\t' -v c=$column '{ $c = $c + 1; print }' "$dir/good" >"$dir/ref"
  run b3 --book=v3 && fail "accepted a wrong column $column"
done
cp "$dir/good" "$dir/ref"
"$bench" b3 --bytes=$((size - 1)) --reference="$dir/ref" "$dir/day" 2>/dev/null && fail "accepted an unknown window"
exit 0
