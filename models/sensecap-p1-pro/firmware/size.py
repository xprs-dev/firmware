# Size: -Os instead of the Adafruit builder's speed flag, so the image fits
# the 256 KB update slot (common/xprs_nrf52/update.cpp XFW_SLOT).
Import("env")
for k in ("CCFLAGS", "CFLAGS", "CXXFLAGS", "ASFLAGS", "LINKFLAGS"):
    v = env.get(k, [])
    env.Replace(**{k: [f for f in v if f not in ("-Ofast", "-O2", "-O3", "-O1", "-Og")]})
env.Append(CCFLAGS=["-Os"], LINKFLAGS=["-Os"])
print("size.py: CCFLAGS now", [f for f in env["CCFLAGS"] if str(f).startswith("-O")])

# What takes the room: the largest symbols and the total per source file,
# printed after the link (a trial branch reads them in the CI log).
def _report(source, target, env):
    import subprocess, collections, re
    elf = str(target[0])
    nm = env.subst("$CC").replace("gcc", "nm")
    out = subprocess.run([nm, "--size-sort", "-S", "-l", "-C", elf], capture_output=True, text=True).stdout
    per = collections.Counter(); rows = []
    for line in out.splitlines():
        m = re.match(r"([0-9a-f]+) ([0-9a-f]+) ([tTrRdD]) (.*)", line)
        if not m: continue
        size = int(m.group(2), 16); rest = m.group(4)
        parts = rest.split("\t")
        name = parts[0]; where = parts[1] if len(parts) > 1 else "?"
        f = re.sub(r":\d+$", "", where)
        f = re.sub(r".*/(common|models|framework-[^/]*|libraries|lib[a-zA-Z_]*|cores)/", r"\1/", f)
        f = "/".join(f.split("/")[:3])
        per[f] += size; rows.append((size, name[:60], f))
    print("SIZE-TOP-FILES")
    for f, s in per.most_common(40): print("SIZE %7d %s" % (s, f))
    print("SIZE-TOP-SYMBOLS")
    for s, n, f in sorted(rows, reverse=True)[:40]: print("SYM %7d %s (%s)" % (s, n, f))
env.AddPostAction("$BUILD_DIR/${PROGNAME}.elf", _report)
