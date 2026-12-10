#!/bin/sh
# Host test for xb_worth (what crosses between short-range bearers).
set -e
cd "$(dirname "$0")"
XPRS=../xprs_codec
SHA=../xprs_index/test_sha256_host.c
gcc -Wall -Wextra -Werror -O1 -DXB_HOST_TEST -I. -I"$XPRS" \
    -o /tmp/test_xbworth xb_worth.c "$XPRS"/xprs.c test_xbworth_host.c "$SHA"
/tmp/test_xbworth
