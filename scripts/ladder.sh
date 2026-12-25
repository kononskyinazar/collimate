#!/bin/sh
# Every row of docs/bench, one process each, one after another. Takes about 9 minutes.
#   scripts/ladder.sh > OUT                     without CPU counters
#   sudo scripts/ladder.sh --counters > OUT     with them (macOS)
set -eu
cd "$(dirname "$0")/.."
bench=build/release/bench
file=data/01302019.NASDAQ_ITCH50
headline=4499999989 # the window that stays in memory on 16 GB (SPEC, A9)
small=1199999970

run() {
  bytes=$1
  shift
  echo "# bench $*"
  "$bench" "$@" --bytes="$bytes" "$file"
  echo
}
date '+# %Y-%m-%d %H:%M'
uname -mrs | sed 's/^/# /'
if [ "$(uname)" = Darwin ]; then
  sysctl -n machdep.cpu.brand_string | sed 's/^/# /'
  pmset -g batt | head -1 | sed 's/^/# /'
  pmset -g | awk '/lowpowermode/ { print "# lowpowermode", $2 }'
fi
uptime | sed 's/^.*load/# load/'

run $headline b1 "$@"
# v3 and v4 run twice, before and after the slow books, to show any drift.
for book in v4 v3 v2b v2 v1 v0 v3 v4; do run $headline b3 --book=$book "$@"; done
run $headline b3 --book=v4 --digest "$@"
for book in v3 v4; do run $headline b3 --book=$book --tails; done
[ "${1:-}" = --counters ] || for shards in 1 2 3 4 6 3; do run $headline b4 --shards=$shards; done
for book in v2b v3 v4; do run $small b2 --book=$book "$@"; done
for depth in 0 1 2 4 8 16 31; do run $small b3 --book=v4 --depth=$depth "$@"; done
