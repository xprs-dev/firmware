#!/bin/sh
# Host test for relayed commands at the gate (XPRS.md 11.4): xprs_auth.c with
# a real key, OpenSSL standing in for mbedtls as in xprs_id's test.
set -e
cd "$(dirname "$0")"
T=${TMPDIR:-/tmp}/test_xauth_relay.$$
CC=${CC:-cc}
$CC -Wall -Wextra -Werror -Wno-type-limits -O1 -DXPRSSIG_HOST_TEST \
    -I. -I../xprs_codec -I../xprs_sig -I../xprs_id -I../xprs_nostr \
    -o "$T" xprs_auth.c ../xprs_id/xprsid.c ../xprs_sig/xprssig.c ../xprs_codec/xprs.c ../xprs_codec/xprs_sha256_sw.c \
    ../xprs_nostr/bech32.c test_xauth_relay_host.c -lcrypto
"$T"; rc=$?
rm -f "$T"
exit $rc
