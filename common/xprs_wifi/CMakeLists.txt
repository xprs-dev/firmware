idf_component_register(
    SRCS "wifi_bsp.c"
    INCLUDE_DIRS "." "include"
    REQUIRES esp_wifi esp_event nvs_flash xprs_common esp_netif esp_timer log
)
