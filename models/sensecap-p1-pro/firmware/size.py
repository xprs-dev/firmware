# Size: -Os instead of the Adafruit builder's speed flag, so the image fits
# the 256 KB update slot (common/xprs_nrf52/update.cpp XFW_SLOT).
Import("env")
for k in ("CCFLAGS", "CFLAGS", "CXXFLAGS", "ASFLAGS", "LINKFLAGS"):
    v = env.get(k, [])
    env.Replace(**{k: [f for f in v if f not in ("-Ofast", "-O2", "-O3", "-O1", "-Og")]})
env.Append(CCFLAGS=["-Os"], LINKFLAGS=["-Os"])
print("size.py: CCFLAGS now", [f for f in env["CCFLAGS"] if str(f).startswith("-O")])
