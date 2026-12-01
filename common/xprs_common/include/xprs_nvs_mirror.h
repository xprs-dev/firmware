/*
 * xprs_nvs_mirror -- the station's irreplaceable settings, as one image.
 *
 * NVS is the only home of a station's identity (its signing key, its
 * Reticulum key, its owner, its Wi-Fi), and NVS can refuse to open: on
 * 2026-12-01 the T-Deck X3SEP2 boot-looped on ESP_ERR_NVS_NOT_ENOUGH_SPACE
 * with every value still readable on the flash. The usual cure, erasing it,
 * throws the identity away with the damage. So a copy of what cannot be
 * re-learned is kept outside NVS (xprs_nvs_guard puts it in the phy_init
 * partition, which no board uses), and an NVS that will not open is erased
 * and filled back from it.
 *
 * This file is only the image: entries in, bytes out, and back. No IDF, so
 * the host test (test_nvs_mirror_host.c) runs it as it is.
 *
 * Image: "XNVM" u16 version u16 count u32 payload_len u32 crc32(payload),
 * then per entry: u8 ns_len, ns, u8 key_len, key, u8 type, u16 len, data.
 * Little endian throughout.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XNM_HDR      16
#define XNM_NS_MAX   15      /* NVS_KEY_NAME_MAX_SIZE - 1 */
#define XNM_KEY_MAX  15

/* The value kinds, numbered as nvs_type_t numbers them (nvs.h), so the guard
 * passes them through: U8 0x01 .. I64 0x18, STR 0x21, BLOB 0x42. */
typedef struct {
    char        ns[XNM_NS_MAX + 1];
    char        key[XNM_KEY_MAX + 1];
    uint8_t     type;
    uint16_t    len;
    const uint8_t *data;     /* into the caller's buffer or the image */
} xnm_entry_t;

/* Start an image in buf (cap bytes). */
void xnm_begin(uint8_t *buf, size_t cap);

/* Append one entry; false when it does not fit (the image stays valid). */
bool xnm_add(uint8_t *buf, size_t cap, const xnm_entry_t *e);

/* Seal it: count, length, checksum. Returns the image's total size. */
size_t xnm_finish(uint8_t *buf);

/* Is buf a sealed, intact image? Returns its entry count, or -1. */
int xnm_check(const uint8_t *buf, size_t cap);

/* Walk a checked image: *pos starts at 0; false at the end. */
bool xnm_next(const uint8_t *buf, size_t *pos, xnm_entry_t *out);

/* Is (ns, key) one of the values worth a mirror? Caches, counters and
 * learned state are not: they come back on their own, and mirroring them
 * would rewrite the copy as often as they change. */
bool xnm_wanted(const char *ns, const char *key);

uint32_t xnm_crc32(const uint8_t *p, size_t n);

#ifdef __cplusplus
}
#endif
