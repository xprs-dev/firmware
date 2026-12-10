idf_component_register(
    SRCS "xprs_log_plain.c" "xprs_wifi_busy.c" "xprs_nvs_mirror.c" "xprs_nvs_guard.c" "xprs_vol.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer nvs_flash esp_partition log heap fatfs
)
