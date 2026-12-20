idf_component_register(
    SRCS "xprs_log_plain.c" "xprs_wifi_busy.c" "xprs_nvs_mirror.c" "xprs_nvs_guard.c" "xprs_vol.c" "xprs_fopen.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer nvs_flash esp_partition log heap fatfs
)

# Every fopen() in the image gets a 512-byte stdio buffer instead of LittleFS's
# 4 KB block size (xprs_fopen.c).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=fopen")
