#!/usr/bin/env bash
# Fetch and lock NASDAQ TotalView-ITCH 5.0 days (SPEC §4).
#
#   scripts/fetch.sh MMDDYYYY [MMDDYYYY ...]
#
# Per day: resume the .gz download until it has the publisher's byte count,
# `gzip -t` it (CRC-32 + length trailer), decompress once, then lock the
# decompressed SHA-256, byte count, frame count and type histogram as one row
# of data/MANIFEST.tsv. A new row is locked only after the raw file's SHA-256
# matches a fresh `gzip -dc` of the verified .gz, and the manifest is replaced
# by an atomic rename under a lock, so concurrent runs cannot both add the
# same day or drop each other's rows. An existing row is verified, never
# rewritten; any mismatch fails loudly. Safe to rerun.
#
# NASDAQ's listing shows a .md5sum per file, but its IIS server answers 404
# for that extension, so the publisher md5 cannot be checked. The publisher
# evidence is the .gz byte count (Content-Length) and gzip's own CRC-32.
#
# Env: COLLIMATE_DATA (raw files, default <repo>/data), STATS (stats binary,
# default <repo>/build/release/stats). The manifest is always <repo>/data.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
data=${COLLIMATE_DATA:-$root/data}
manifest=$root/data/MANIFEST.tsv
stats=${STATS:-$root/build/release/stats}
base='https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH'
header=$'day\tgz_bytes\traw_bytes\traw_sha256\tframes\ttypes'

die() { echo "fetch: $*" >&2; exit 1; }
say() { echo "fetch: $*" >&2; }
bytes_of() { if [[ -e $1 ]]; then wc -c <"$1" | tr -d ' '; else echo 0; fi; }
# SHA-256 of the named file, or of stdin with no argument.
sha256_of() {
  if command -v openssl >/dev/null; then openssl dgst -sha256 -r "$@" | cut -d' ' -f1
  else shasum -a 256 "$@" | cut -d' ' -f1; fi
}
remote_bytes() {
  curl -fsSIL --retry 3 "$1" | tr -d '\r' | awk 'tolower($1) == "content-length:" { n = $2 } END { print n }'
}
manifest_row() { [[ -f $manifest ]] && awk -F'\t' -v d="$1" '$1 == d' "$manifest" || true; }

# mkdir is atomic everywhere, and macOS ships no flock(1).
lock=$manifest.lock locked='' tmp=''
cleanup() {
  if [[ -n $tmp ]]; then rm -f "$tmp"; fi
  if [[ -n $locked ]]; then rmdir "$lock"; fi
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
# Clear the flag first: a signal in between leaves a stale lock (a loud
# timeout later) instead of letting the trap remove another fetch's lock.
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
    say "$day: listing unreachable; using the manifest's gz byte count $want"
  fi

  have=$(bytes_of "$gz")
  if ((have > want)); then die "$day: $gz has $have bytes, publisher says $want"; fi
  if ((have < want)); then
    say "$day: downloading ($have of $want bytes present)"
    curl -fL --retry 5 -C - -o "$gz" "$url"
    have=$(bytes_of "$gz")
    ((have == want)) || die "$day: download ended at $have of $want bytes"
  else
    say "$day: $gz complete ($have bytes), not downloading"
  fi

  say "$day: gzip -t"
  gzip -t "$gz" || die "$day: $gz fails gzip -t"

  if [[ ! -e $raw ]]; then
    say "$day: decompressing"
    gzip -dc "$gz" >"$raw.part"
    mv "$raw.part" "$raw"
  fi
  raw_bytes=$(bytes_of "$raw")
  # gzip's trailer holds the decompressed length mod 2^32 (single member).
  isize=$(tail -c 4 "$gz" | od -An -tu4 | tr -d ' ')
  ((isize == raw_bytes % 4294967296)) || die "$day: $raw has $raw_bytes bytes, gzip trailer says $isize mod 2^32"

  say "$day: sha256 + frames"
  sha=$(sha256_of "$raw")
  if [[ -z $row ]]; then
    # Until the day has a row, only the verified .gz vouches for the raw file.
    say "$day: no manifest row; checking $raw against gzip -dc $gz"
    gz_sha=$(gzip -dc "$gz" | sha256_of)
    [[ $gz_sha == "$sha" ]] || die "$day: $raw has sha256 $sha, gzip -dc $gz gives $gz_sha"
  fi
  IFS=$'\t' read -r scanned frames types < <("$stats" --manifest "$raw")
  ((scanned == raw_bytes)) || die "$day: stats scanned $scanned bytes of $raw_bytes"
  line=$(printf '%s\t%s\t%s\t%s\t%s\t%s' "$day" "$want" "$raw_bytes" "$sha" "$frames" "$types")

  lock_manifest
  # Another run may have locked the day since the first read.
  row=$(manifest_row "$day")
  if [[ -n $row ]]; then
    if [[ $row != "$line" ]]; then
      echo "fetch: $day: MISMATCH against $manifest" >&2
      diff <(tr '\t' '\n' <<<"$row") <(tr '\t' '\n' <<<"$line") >&2 || true
      exit 1
    fi
    say "$day: verified against the manifest"
  else
    tmp=$(mktemp "$manifest.XXXXXX")
    {
      echo "$header"
      { [[ -s $manifest ]] && tail -n +2 "$manifest"; echo "$line"; } | sort
    } >"$tmp"
    chmod 644 "$tmp"
    mv "$tmp" "$manifest"
    tmp=''
    say "$day: locked in the manifest"
  fi
  unlock_manifest
done
