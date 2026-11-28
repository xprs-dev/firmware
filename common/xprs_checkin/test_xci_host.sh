#!/bin/sh
# Host test for the station's check-in point (xci.h, XPRS.md 11.9.1), with
# the decision and the wire builders it shares with the Check-in wapp (ci.c).
set -e
cd "$(dirname "$0")"
gcc -Wall -Wextra -Werror -O1 -I. -o /tmp/test_xci \
    xci.c ci.c ci_util.c test_xci_host.c
/tmp/test_xci
