#!/bin/sh
# Every row of docs/bench, one process each, one after another. Takes about 9 minutes.
#   scripts/ladder.sh > OUT                     without CPU counters
#   sudo scripts/ladder.sh --counters > OUT     with them (macOS)
#   scripts/ladder.sh --shards > OUT            v5 instead, about 13 minutes, resting before each run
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

# Busy cores slow down within a minute on the M5 (SPEC §7).
rested() { sleep 60; run $headline "$@"; }
if [ "${1:-}" = --shards ]; then
  rested b3 --book=v4
  for shards in 3 1 2 4 6 8 9 10 3; do rested b4 --shards=$shards; done
  rested b3 --book=v4
  exit
fi

run $headline b1 "$@"
# v3 and v4 run twice, before and after the slow books, to show any drift.
for book in v4 v3 v2b v2 v1 v0 v3 v4; do run $headline b3 --book=$book "$@"; done
run $headline b3 --book=v4 --digest "$@"
for book in v3 v4; do run $headline b3 --book=$book --tails; done
for book in v2b v3 v4; do run $small b2 --book=$book "$@"; done
for depth in 0 1 2 4 8 16 31; do run $small b3 --book=v4 --depth=$depth "$@"; done
