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
for args in --shards=1 --shards=3 '--shards=3 --digest'; do
  run b4 $args || fail "b4 $args: $(cat "$dir/out")"
  awk -F '\t' '$2 == "ok" { n++; if ($6 != 0) bad = 1 } END { exit bad || n != 3 }' "$dir/out" ||
    fail "b4 $args allocated: $(cat "$dir/out")"
done
run b3 --book=v1
awk -F '\t' '$2 == "ok" { n++; if ($6 == 0) bad = 1 } END { exit bad || n != 3 }' "$dir/out" ||
  fail "v1's allocations were not counted: $(cat "$dir/out")"
run b3 --book=v4 --tails || fail "tails: $(cat "$dir/out")"
grep -q 'batches	12$' "$dir/out" || fail "tails: $(cat "$dir/out")"  # 3 trials of 300 / 64 batches

cp "$dir/ref" "$dir/good"
for column in 4 5 6; do  # frames, digest, live orders
  awk -F '\t' -v OFS='\t' -v c=$column '{ $c = 7; print }' "$dir/good" >"$dir/ref"
  run b4 && fail "b4 accepted a wrong column $column"
  run b3 --book=v3 && fail "accepted a wrong column $column"
  grep -q 'warm-up gave a wrong result' "$dir/out" || fail "column $column: $(cat "$dir/out")"
done
awk -F '\t' -v OFS='\t' '{ $4 = $4 + 100; print }' "$dir/good" >"$dir/ref"
run b3 --book=v3 --tails && fail "--tails accepted a wrong frame count"
grep -q 'wrong frame count' "$dir/out" || fail "tails: $(cat "$dir/out")"
awk -F '\t' -v OFS='\t' '{ $7 = $7 + 1; print }' "$dir/good" >"$dir/ref"
run b1 && fail "b1 accepted a wrong update count"
run b2 --book=v3 && fail "b2 accepted a wrong update count"
cp "$dir/good" "$dir/ref"
cp "$dir/day" "$dir/original"
printf '\001' | dd of="$dir/day" bs=1 seek=12 conv=notrunc 2>/dev/null  # a timestamp, which no book reads
run b3 --book=v3 && fail "accepted another window"
grep -q 'does not match its reference row' "$dir/out" || fail "$(cat "$dir/out")"
cp "$dir/original" "$dir/day"
"$bench" b3 --bytes=$((size - 1)) --reference="$dir/ref" "$dir/day" 2>/dev/null && fail "accepted an unknown window"
printf '\000\014S\000\000\000\000'$z6'O' >"$dir/empty"  # one frame, no updates
"$bench" reference 14 "$dir/empty" >"$dir/ref" || fail "no reference row for a control frame"
"$bench" b2 --bytes=14 --reference="$dir/ref" "$dir/empty" >/dev/null 2>"$dir/err"
[ $? = 2 ] && grep -q 'no work' "$dir/err" || fail "timed an empty workload"
exit 0
