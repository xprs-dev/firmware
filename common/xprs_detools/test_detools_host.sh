#!/bin/sh
# The vendored detools applies the fixture patch in XBLOB-sized pieces.
set -e
cd "$(dirname "$0")"
OUT=${TMPDIR:-/tmp}/test_detools_$$
${CC:-gcc} -Wall -O1 -Wno-unused-parameter -Wno-sign-compare -I. -o "$OUT" \
    detools.c heatshrink_decoder.c test_detools_host.c
"$OUT" test/to_from.patch
rm -f "$OUT"
