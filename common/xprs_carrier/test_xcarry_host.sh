#!/bin/sh
# The carrier (xcarry) against simulated old- and new-firmware targets on a
# lossy, metered LoRa channel. OpenSSL stands in for mbedtls (xprssig host).
set -e
cd "$(dirname "$0")"
OUT=${TMPDIR:-/tmp}/test_xcarry_$$
${CC:-gcc} -Wall -Wextra -O1 -DXPRSSIG_HOST_TEST -I. -I../xprs_blob -I../xprs_sig -I../xprs_codec \
    -o "$OUT" xcarry.c ../xprs_blob/xprs_blob.c ../xprs_sig/xprssig.c \
    ../xprs_codec/xprs.c ../xprs_codec/xprs_sha256_sw.c test_xcarry_host.c -lcrypto
"$OUT"
rm -f "$OUT"
