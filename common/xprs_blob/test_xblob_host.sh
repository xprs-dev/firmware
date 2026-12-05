#!/bin/sh
# XBLOB host tests: the GATT lane as it always was, and the LoRa lane
# (XBLOB-L: session tag, no credits, ledger-paced, manifest v2).
set -e
cd "$(dirname "$0")"
OUT=${TMPDIR:-/tmp}/test_xblob_$$
${CC:-gcc} -Wall -Wextra -O1 -I../xprs_codec -o "$OUT" xprs_blob.c ../xprs_codec/xprs_sha256_sw.c test_xblob_host.c
"$OUT"
rm -f "$OUT"
