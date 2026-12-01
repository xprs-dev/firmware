/*
 * xprs_nvs_guard -- one way to open NVS, for every board and every caller.
 *
 * nvs_flash_init() can fail in more ways than the two the IDF example cures
 * (NO_FREE_PAGES, NEW_VERSION_FOUND), and the cure it shows, erasing the
 * partition, destroys the station's identity. On 2026-12-01 the T-Deck
 * X3SEP2 failed with NOT_ENOUGH_SPACE, which nothing handled, and aborted at
 * every boot for two days with its keys intact on the flash.
 *
 * xprs_nvs_init():
 *   - opens NVS once; every later call returns the first result;
 *   - on ANY failure: keeps the raw partition in RAM (written later to the
 *     storage volume by xprs_nvs_rescue_write, for an offline rescue), erases,
 *     opens again, and puts back every value from the mirror; logs it loudly
 *     and counts it (xprsnvs/rec, and /api/status "nvs");
 *   - never aborts. A caller that cannot run without NVS decides that itself.
 *
 * xprs_nvs_mirror_sync(): rewrites the mirror (the phy_init partition, 4 KB,
 * which no board's PHY uses -- CONFIG_ESP_PHY_INIT_DATA_IN_PARTITION is off
 * everywhere) when the mirrored values differ from it, at most once an hour
 * after the first write of a boot. See xprs_nvs_mirror.h for what is kept.
 */
#pragma once
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t xprs_nvs_init(void);
void      xprs_nvs_mirror_sync(void);

/* After a recovery: the damaged partition as it was, to path; once. */
void      xprs_nvs_rescue_write(const char *path);

/* `"nvs":{...}` for /api/status, without the braces around it. */
int       xprs_nvs_status_json(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
