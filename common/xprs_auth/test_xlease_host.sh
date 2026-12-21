#!/bin/sh
# Host test for the callsign leases (xlease.c, XPRS.md 6.4.2): plain C over
# stdio, no other dependency.
set -e
cd "$(dirname "$0")"
T=${TMPDIR:-/tmp}/test_xlease.$$
CC=${CC:-cc}
$CC -Wall -Wextra -Werror -O1 -I. -o "$T" xlease.c test_xlease_host.c
"$T"; rc=$?
rm -f "$T"
exit $rc
