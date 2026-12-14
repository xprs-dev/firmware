/* See xprs_vol.h. One LittleFS volume per station (its own flash), so one
 * registration is kept; everything else is asked of FAT. */
#include "xprs_vol.h"
#include <string.h>
#include "esp_vfs_fat.h"
#include "esp_littlefs.h"
#include "esp_log.h"

static char s_lfs_mount[16];
static char s_lfs_label[17];

void xprs_vol_set_littlefs(const char *mount, const char *label)
{
    strlcpy(s_lfs_mount, mount ? mount : "", sizeof s_lfs_mount);
    strlcpy(s_lfs_label, label ? label : "", sizeof s_lfs_label);
}

bool xprs_vol_is_littlefs(const char *mount)
{
    return mount && s_lfs_mount[0] && strcmp(mount, s_lfs_mount) == 0;
}

esp_err_t xprs_vol_info(const char *mount, uint64_t *total, uint64_t *freeb)
{
    if (!mount) return ESP_ERR_INVALID_ARG;
    if (xprs_vol_is_littlefs(mount)) {
        size_t t = 0, u = 0;
        esp_err_t e = esp_littlefs_info(s_lfs_label, &t, &u);
        if (e != ESP_OK) return e;
        if (total) *total = t;
        if (freeb) *freeb = t > u ? t - u : 0;
        return ESP_OK;
    }
    uint64_t t = 0, f = 0;
    esp_err_t e = esp_vfs_fat_info(mount, &t, &f);
    if (e != ESP_OK) return e;
    if (total) *total = t;
    if (freeb) *freeb = f;
    return ESP_OK;
}

esp_err_t xprs_vol_mount_littlefs(const char *mount, const char *label, bool format)
{
    esp_vfs_littlefs_conf_t c = {
        .base_path = mount,
        .partition_label = label,
        .format_if_mount_failed = format,
        .dont_mount = false,
    };
    /* Without format this is a probe: a board still on FAT answers it with
     * "Corrupted dir pair" and "Failed to initialize", which read like
     * damage to anybody reading the boot log (X3SEP2, 2026-12-10). The
     * caller says what it found instead. */
    if (!format) esp_log_level_set("esp_littlefs", ESP_LOG_NONE);
    esp_err_t e = esp_vfs_littlefs_register(&c);
    if (!format) esp_log_level_set("esp_littlefs", CONFIG_LOG_DEFAULT_LEVEL);
    if (e == ESP_OK) xprs_vol_set_littlefs(mount, label);
    return e;
}

void xprs_vol_unmount_littlefs(const char *label)
{
    if (label && esp_littlefs_mounted(label)) esp_vfs_littlefs_unregister(label);
    if (label && strcmp(label, s_lfs_label) == 0) s_lfs_mount[0] = '\0';
}

esp_err_t xprs_vol_format(const char *mount, const char *label)
{
    if (xprs_vol_is_littlefs(mount)) return esp_littlefs_format(s_lfs_label);
    return esp_vfs_fat_spiflash_format_rw_wl(mount, label);
}
