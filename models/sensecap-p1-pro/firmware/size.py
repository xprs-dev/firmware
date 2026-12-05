# Size: -Os and link-time optimisation, so the image fits the 256 KB update
# slot (common/xprs_nrf52/update.cpp XFW_SLOT). Measured on a branch first.
Import("env")
for k in ("CCFLAGS", "CFLAGS", "CXXFLAGS", "LINKFLAGS"):
    v = env.get(k, [])
    env.Replace(**{k: [f for f in v if f not in ("-Ofast", "-O2", "-O3", "-O1", "-Og")]})
env.Append(CCFLAGS=["-Os", "-flto"], LINKFLAGS=["-Os", "-flto"])
