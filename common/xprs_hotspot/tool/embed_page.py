#!/usr/bin/env python3
"""Regenerate chat_page.c from the shared web chat page.

The page is no longer edited here: it lives in the sibling repo
xprs-dev/portal (../portal next to this checkout), which the Android app
and the server serve too. Boards get its board build (chat_page.lite: no
map, so it needs no library and nothing from the internet). Edit page/
there, then run this from anywhere:

    python3 common/xprs_hotspot/tool/embed_page.py

It asks the portal's build tool for the gzipped board page as the C array
this component links (served from flash with Content-Encoding: gzip).
"""
import os
import shutil
import subprocess
import sys
import tempfile

here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
repo = os.path.dirname(os.path.dirname(here))
build = os.path.join(os.path.dirname(repo), 'portal', 'tool', 'build.py')
if not os.path.exists(build):
    sys.exit('portal is not checked out next to this repo: expected ' + build)
out = tempfile.mkdtemp()
try:
    sys.exit(subprocess.call([sys.executable, build, '--out', out, '--c',
                              os.path.join(here, 'chat_page.c')]))
finally:
    shutil.rmtree(out, ignore_errors=True)
