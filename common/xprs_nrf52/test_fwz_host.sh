#!/bin/sh
# Host test for fwz (the compressed firmware slots): the station's deflate
# and inflate against Python's zlib, on generated inputs and, when given, a
# real image:  sh test_fwz_host.sh [firmware.bin]
set -e
cd "$(dirname "$0")"
T=${TMPDIR:-/tmp}/fwz_test.$$
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
CC=${CC:-cc}
$CC -Wall -Wextra -Werror -O1 -I. -o "$T/test_fwz" fwz.c test_fwz_host.c
python3 - "$T" "$@" <<'PY'
import random, sys, zlib
t = sys.argv[1]
random.seed(7)
cases = {
    "zeros": bytes(70000),
    "random": bytes(random.getrandbits(8) for _ in range(30000)),
    "text": (b"t:observation f:X3S7S8 link:ble peers:6 " * 3000),
    "small": b"abc",
}
if len(sys.argv) > 2:
    cases["image"] = open(sys.argv[2], "rb").read()
for name, raw in cases.items():
    open(f"{t}/{name}.raw", "wb").write(raw)
    for lvl in (9, 0, 1):          # dynamic, stored, and zlib's fast path
        c = zlib.compressobj(lvl, zlib.DEFLATED, 12)
        open(f"{t}/{name}.{lvl}.z", "wb").write(c.compress(raw) + c.flush())
PY
for f in "$T"/*.raw; do
    b=${f%.raw}
    for l in 9 0 1; do
        "$T/test_fwz" "$f" "$b.$l.z" "$b.dev.z" | sed "s/^/[level $l] /"
    done
    python3 -c "import sys,zlib; r=open(sys.argv[1],'rb').read(); d=open(sys.argv[2],'rb').read(); assert zlib.decompress(d)==r, 'zlib cannot read the station stream'" "$f" "$b.dev.z"
done
echo "fwz: all good"
