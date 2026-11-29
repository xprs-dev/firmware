# Diagnostics over the air (see xprs_diag.h). One implementation for every
# board; the app and the dongle register it with callbacks. xz.c is the
# zd: key of the owner's station API (docs/station-api.md), host-tested.
idf_component_register(
    SRCS "xprs_diag.c" "xz.c"
    INCLUDE_DIRS "."
    REQUIRES log esp_timer esp_hw_support esp_system app_update esp_app_format
             espcoredump esp_netif esp_wifi xprs_codec xprs_auth xprs_health)
