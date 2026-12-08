# A station that delivers a firmware update to another station for its owner
# (docs/update-carriers.md 2.2). Pure logic over XBLOB-L and the cmd:zfw text
# lane; test_xcarry_host.* are HOST gcc harnesses and stay out of SRCS.
idf_component_register(
    SRCS "xcarry.c"
    INCLUDE_DIRS "."
    REQUIRES xprs_blob xprs_sig xprs_codec
)
