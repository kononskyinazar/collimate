#!/usr/bin/env bash
# Fetch and lock NASDAQ TotalView-ITCH 5.0 days (SPEC §4).
#
#   scripts/fetch.sh MMDDYYYY [MMDDYYYY ...]
#
# Per day: resume the .gz download until it has the publisher's byte count,
# `gzip -t` it (CRC-32 + length trailer), decompress once, then lock the
# decompressed SHA-256, byte count, frame count and type histogram as one row
# of data/MANIFEST.tsv. An existing row is verified, never rewritten; any
# mismatch fails loudly. Safe to rerun.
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
sha256_of() {
  if command -v openssl >/dev/null; then openssl dgst -sha256 -r "$1" | cut -d' ' -f1
  else shasum -a 256 "$1" | cut -d' ' -f1; fi
}
remote_bytes() {
  curl -fsSIL --retry 3 "$1" | tr -d '\r' | awk 'tolower($1) == "content-length:" { n = $2 } END { print n }'
}
manifest_row() { [[ -f $manifest ]] && awk -F'\t' -v d="$1" '$1 == d' "$manifest" || true; }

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
  IFS=$'\t' read -r scanned frames types < <("$stats" --manifest "$raw")
  ((scanned == raw_bytes)) || die "$day: stats scanned $scanned bytes of $raw_bytes"
  line=$(printf '%s\t%s\t%s\t%s\t%s\t%s' "$day" "$want" "$raw_bytes" "$sha" "$frames" "$types")

  if [[ -n $row ]]; then
    if [[ $row != "$line" ]]; then
      echo "fetch: $day: MISMATCH against $manifest" >&2
      diff <(tr '\t' '\n' <<<"$row") <(tr '\t' '\n' <<<"$line") >&2 || true
      exit 1
    fi
    say "$day: verified against the manifest"
  else
    { [[ -s $manifest ]] && tail -n +2 "$manifest"; echo "$line"; } | sort >"$manifest.part"
    { echo "$header"; cat "$manifest.part"; } >"$manifest"
    rm "$manifest.part"
    say "$day: locked in the manifest"
  fi
done
