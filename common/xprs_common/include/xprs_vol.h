/**
 * @file xprs_vol.h
 * @brief The size of a mounted volume, whatever file system it is.
 *
 * The station's own flash (/idx) is LittleFS since 2026-12-10: FAT over
 * wear levelling lost clusters and directory sectors to every reset that
 * landed in a write, and the boot check then retired or formatted the
 * archive (docs/device.md, "Storage"). SD cards stay FAT. Every caller that
 * wants "how big, how free" asks here instead of esp_vfs_fat_info(), which
 * answers only for FAT.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Say that @p mount is a LittleFS volume on the partition @p label. */
void xprs_vol_set_littlefs(const char *mount, const char *label);

/** Is @p mount the LittleFS volume registered above? */
bool xprs_vol_is_littlefs(const char *mount);

/** Mount the LittleFS partition @p label at @p mount and register it for
 *  xprs_vol_info. With @p format a partition that holds no LittleFS is
 *  formatted; without it, the call fails and the partition is left alone. */
esp_err_t xprs_vol_mount_littlefs(const char *mount, const char *label, bool format);

/** Unmount it again (before a format or a migration). */
void xprs_vol_unmount_littlefs(const char *label);

/** Format the volume at @p mount with the file system it has: LittleFS when
 *  it was mounted as such (xprs_vol_mount_littlefs), else FAT over wear
 *  levelling on partition @p label. */
esp_err_t xprs_vol_format(const char *mount, const char *label);

/** Total and free bytes of the volume at @p mount (FAT or LittleFS). */
esp_err_t xprs_vol_info(const char *mount, uint64_t *total, uint64_t *freeb);

#ifdef __cplusplus
}
#endif
