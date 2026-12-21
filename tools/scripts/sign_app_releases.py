#!/usr/bin/env python3
"""Sign the XPRS app releases with the publisher key, as the firmware is.

    XPRS_PUBLISHER_NSEC=nsec1... tools/scripts/sign_app_releases.py [feed.json ...]

The app feed (xprs.dev/updates/stable.json and beta.json, written by the
site's sync) names each release file by size, name and sha256. This writes
one `t:file f:<publisher> ts: file: size: tag:update name:` description per
file, signed by the same key, with the same C signer (tools/xsign.c), as
the firmware folder (publish_folder.py), to docs/app-releases.json. The
site's sync copies the descriptions into the feed as `wires`; every XPRS
server keeps and relays them, and a server that cannot reach xprs.dev takes
a newer app release from another server because this key signed it (core
app_release_mirror.dart, app docs/updates.md 4.1).

Feeds are read from the arguments, or from xprs.dev when none are given.
The key never leaves the environment, and it must be the key fw_publisher.h
names (the key the app pins as kXprsFirmwarePublisherKey). The document is
rewritten only when the set of signed files changes, so a scheduled run
over an unchanged feed commits nothing.
"""
import json
import os
import subprocess
import sys
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from publish_folder import (ROOT, bech32_encode, file_ref, pinned_key,  # noqa: E402
                            private_scalar, sign, xsign_binary)

FEEDS = {"stable": "https://xprs.dev/updates/stable.json",
         "beta": "https://xprs.dev/updates/beta.json"}
TAG = "update"
OUT = os.path.join(ROOT, "docs", "app-releases.json")


def name_value(name):
    """A `name:` value as the app writes it (core xprsNameValue)."""
    v = "_".join(name.split())
    return v[:64]


def ext_of(name):
    """The type a name advises, as the app reads it (XprsFolderEntry.ext)."""
    i = name.rfind(".")
    if i < 0 or i == len(name) - 1:
        return ""
    e = name[i + 1:].lower()
    return e if 1 <= len(e) <= 8 and e.isalnum() and e.isascii() else ""


def load(src):
    if src.startswith("https://"):
        req = urllib.request.Request(src + "?t=" + str(int(time.time())),
                                     headers={"User-Agent": "xprs-firmware-ci"})
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.load(r)
    return json.load(open(src))


def main(argv):
    priv = private_scalar()
    xsign = xsign_binary()
    pub = subprocess.run([xsign, "--pub", priv], capture_output=True, text=True,
                         check=True).stdout.strip()
    pinned = pinned_key()
    if pub != pinned:
        sys.exit("sign_app_releases: the key given is not the publisher the apps pin "
                 f"(fw_publisher.h says {pinned[:8]}..., this key is {pub[:8]}...)")
    npub = bech32_encode("npub", bytes.fromhex(pub))
    self_call = "X1" + npub[5:9].upper()

    sources = argv or list(FEEDS.values())
    assets = {}  # sha -> (name, size), every channel together
    tags = []
    for src in sources:
        doc = load(src)
        tags.append(doc.get("tagName", ""))
        for a in doc.get("assets", []):
            sha = (a.get("sha256") or "").lower()
            name, size = a.get("name") or "", a.get("size")
            if len(sha) == 64 and name.startswith("xprs-") and isinstance(size, int):
                assets[sha] = (name, size)

    old = json.load(open(OUT)) if os.path.isfile(OUT) else {}
    if sorted(old.get("files", [])) == sorted(assets) and old.get("publisher", {}).get("key") == pub:
        print(f"sign_app_releases: {len(assets)} file(s) already signed, nothing to do")
        return

    ts = time.strftime("%Y-%m-%d_%H:%M:%S", time.gmtime())
    wires = []
    for sha, (name, size) in sorted(assets.items(), key=lambda kv: kv[1][0]):
        w = sign(xsign, priv, f"t:file f:{self_call} ts:{ts} file:{file_ref(sha, ext_of(name))} "
                              f"size:{size} tag:{TAG} name:{name_value(name)}")
        # Read back with the verifier the stations use, and keep the name:
        # it carries the version the servers sort by.
        line, _, sig = w.rpartition(" sig:")
        r = subprocess.run([xsign, "--verify", pub, line, sig], capture_output=True, text=True)
        if r.returncode != 0 or not line.endswith(f" name:{name_value(name)}"):
            sys.exit(f"sign_app_releases: a description did not verify: {w}")
        wires.append(w)

    out = {"generated": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
           "publisher": {"callsign": self_call, "key": pub},
           "tags": tags, "files": sorted(assets), "wires": wires}
    json.dump(out, open(OUT, "w"), indent=2)
    print(f"sign_app_releases: {len(wires)} file(s) of {', '.join(t for t in tags if t)} "
          f"signed by {self_call} -> docs/app-releases.json")


if __name__ == "__main__":
    main(sys.argv[1:])
