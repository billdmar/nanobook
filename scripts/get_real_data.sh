#!/usr/bin/env bash
# get_real_data.sh — fetch one full-day NASDAQ TotalView-ITCH 5.0 feed for the
# real-data replay. Downloads a gzipped day into data/, resumes on
# interruption, then gunzips and verifies. The raw feed is multi-GB and is
# NEVER committed (see .gitignore). Idempotent: re-running skips completed work.
#
# Default day: 12302019 (Dec 30 2019), the smallest full day on the index
# (~3.28 GiB gz). Override with:  DAY=07302019 scripts/get_real_data.sh
set -euo pipefail

DAY="${DAY:-12302019}"
BASE="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH"
DATA_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/data"
GZ="${DATA_DIR}/${DAY}.NASDAQ_ITCH50.gz"
OUT="${DATA_DIR}/${DAY}.NASDAQ_ITCH50"

mkdir -p "${DATA_DIR}"

# --- Preflight: need comfortable headroom for gz + gunzipped copy -----------
avail_gb=$(df -g "${DATA_DIR}" | awk 'NR==2 {print $4}')
if [ "${avail_gb:-0}" -lt 12 ]; then
  echo "ERROR: only ${avail_gb} GiB free in ${DATA_DIR}; need >= 12 GiB." >&2
  exit 1
fi

if [ -f "${OUT}" ]; then
  echo "Already have decompressed feed: ${OUT} ($(du -h "${OUT}" | cut -f1))"
  exit 0
fi

echo "Downloading ${DAY} (resumable) -> ${GZ}"
# -C - resumes a partial download; --retry rides out transient network drops.
curl -fL -C - --retry 5 --retry-delay 5 -o "${GZ}" "${BASE}/${DAY}.NASDAQ_ITCH50.gz"

echo "Decompressing -> ${OUT}"
gunzip -k "${GZ}"

# --- Verify: a real full day is multiple GB; a truncated file is a red flag --
out_bytes=$(stat -f%z "${OUT}" 2>/dev/null || stat -c%s "${OUT}")
echo "Decompressed size: $((out_bytes / 1024 / 1024)) MiB"
if [ "${out_bytes}" -lt 1073741824 ]; then
  echo "ERROR: decompressed feed < 1 GiB; download likely truncated." >&2
  exit 1
fi
echo "OK: real-data feed ready at ${OUT}"
