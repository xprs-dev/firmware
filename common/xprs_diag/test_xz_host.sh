#!/bin/sh
# Host-side test for the zd: key of the owner's station API (xz.h): the
# percent-encoding, the item builder and the paging into whole items.
set -e
cd "$(dirname "$0")"
gcc -Wall -Wextra -Werror -O1 -I. \
    -o ${TMPDIR:-/tmp}/test_xz xz.c test_xz_host.c
${TMPDIR:-/tmp}/test_xz
