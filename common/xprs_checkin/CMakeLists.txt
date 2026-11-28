# A check-in point given by the station itself (XPRS.md 11.9.1). ci.c and
# ci_util.c are copies of the Check-in wapp's pure C (see their headers);
# xci.c is the station's side: the setting, the book, the answer. No HAL:
# signing, sending and the configuration store are xprs_app.c's.
idf_component_register(
    SRCS "xci.c" "ci.c" "ci_util.c"
    INCLUDE_DIRS ".")
