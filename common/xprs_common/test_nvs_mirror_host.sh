#!/bin/sh
# Host test for the NVS settings mirror (xprs_nvs_mirror.c). No board.
set -e
cd "$(dirname "$0")"
gcc -Wall -Wextra -Werror -O1 -Iinclude \
    -o /tmp/test_nvs_mirror xprs_nvs_mirror.c test_nvs_mirror_host.c
/tmp/test_nvs_mirror
