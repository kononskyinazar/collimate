#!/usr/bin/env bash
# Fetch and lock NASDAQ TotalView-ITCH 5.0 days in data/MANIFEST.tsv (SPEC §4).
#   scripts/fetch.sh MMDDYYYY [MMDDYYYY ...]
# Env: COLLIMATE_DATA (default <repo>/data), STATS (default <repo>/build/release/stats).
# Publisher .md5sum files 404, so verification uses Content-Length, gzip -t, and raw SHA-256.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
data=${COLLIMATE_DATA:-$root/data}
manifest=$root/data/MANIFEST.tsv
stats=${STATS:-$root/build/release/stats}
base='https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH'
header=$'day\tgz_bytes\traw_bytes\traw_sha256\tframes\ttypes'

die() { echo "fetch: $*" >&2; exit 1; }
say() { echo "fetch: $*" >&2; }
bytes_of() { [[ -e $1 ]] && wc -c <"$1" | tr -d ' ' || echo 0; }
sha256_of() {
  if command -v openssl >/dev/null; then openssl dgst -sha256 -r "$@" | cut -d' ' -f1
  else shasum -a 256 "$@" | cut -d' ' -f1; fi
}
remote_bytes() {
  curl -fsSIL --retry 3 "$1" | tr -d '\r' | awk 'tolower($1) == "content-length:" { n = $2 } END { print n }'
}
manifest_row() { [[ -f $manifest ]] && awk -F'\t' -v d="$1" '$1 == d' "$manifest" || true; }

# mkdir is atomic on macOS (no flock(1)).
lock=$manifest.lock locked='' tmp=''
cleanup() {
  [[ -n $tmp ]] && rm -f "$tmp"
  [[ -n $locked ]] && rmdir "$lock"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
lock_manifest() {
  local tries=0
  until mkdir "$lock" 2>/dev/null; do
    ((++tries < 60)) || die "$lock held for 60 s; remove it if no fetch is running"
    sleep 1
  done
  locked=1
}
# Clear locked first so a signal leaves a stale lock rather than removing another run's lock.
unlock_manifest() { locked=''; rmdir "$lock"; }

[[ -x $stats ]] || die "$stats not built (cmake --preset release && cmake --build --preset release)"
[[ $# -gt 0 ]] || die "usage: scripts/fetch.sh MMDDYYYY [MMDDYYYY ...]"
mkdir -p "$data" "$(dirname "$manifest")"

for day in "$@"; do
  [[ $day =~ ^[0-9]{8}$ ]] || die "$day: expected MMDDYYYY"
  name=$day.NASDAQ_ITCH50
  gz=$data/$name.gz raw=$data/$name url=$base/$name.gz
  row=$(manifest_row "$day")

  want=$(remote_bytes "$url" || true)
  if [[ -z $want ]]; then
    [[ -n $row ]] || die "$day: cannot read Content-Length of $url and no manifest row to fall back on"
    want=$(cut -f2 <<<"$row")
    say "$day: listing unreachable; using manifest gz byte count $want"
  fi

  have=$(bytes_of "$gz")
  ((have <= want)) || die "$day: $gz has $have bytes, publisher says $want"
  if ((have < want)); then
    say "$day: downloading ($have of $want bytes present)"
    curl -fL --retry 5 -C - -o "$gz" "$url"
    have=$(bytes_of "$gz")
    ((have == want)) || die "$day: download ended at $have of $want bytes"
  else
    say "$day: $gz complete ($have bytes), skipping download"
  fi

  say "$day: gzip -t"
  gzip -t "$gz" || die "$day: $gz fails gzip -t"

  if [[ ! -e $raw ]]; then
    say "$day: decompressing"
    gzip -dc "$gz" >"$raw.part"
    mv "$raw.part" "$raw"
  fi
  raw_bytes=$(bytes_of "$raw")
  isize=$(tail -c 4 "$gz" | od -An -tu4 | tr -d ' ')
  ((isize == raw_bytes % 4294967296)) || die "$day: $raw has $raw_bytes bytes, gzip trailer says $isize mod 2^32"

  say "$day: sha256 + frames"
  sha=$(sha256_of "$raw")
  if [[ -z $row ]]; then
    say "$day: checking $raw against gzip -dc $gz"
    gz_sha=$(gzip -dc "$gz" | sha256_of)
    [[ $gz_sha == "$sha" ]] || die "$day: $raw has sha256 $sha, gzip -dc $gz gives $gz_sha"
  fi
  IFS=$'\t' read -r scanned frames types < <("$stats" --manifest "$raw")
  ((scanned == raw_bytes)) || die "$day: stats scanned $scanned bytes of $raw_bytes"
  line=$(printf '%s\t%s\t%s\t%s\t%s\t%s' "$day" "$want" "$raw_bytes" "$sha" "$frames" "$types")

  lock_manifest
  row=$(manifest_row "$day")
  if [[ -n $row ]]; then
    if [[ $row != "$line" ]]; then
      echo "fetch: $day: MISMATCH against $manifest" >&2
      diff <(tr '\t' '\n' <<<"$row") <(tr '\t' '\n' <<<"$line") >&2 || true
      exit 1
    fi
    say "$day: verified against manifest"
  else
    tmp=$(mktemp "$manifest.XXXXXX")
    { echo "$header"; { [[ -s $manifest ]] && tail -n +2 "$manifest"; echo "$line"; } | sort; } >"$tmp"
    chmod 644 "$tmp"
    mv "$tmp" "$manifest"
    tmp=''
    say "$day: locked in manifest"
  fi
  unlock_manifest
done
