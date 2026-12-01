/*
 * xprs_nvs_guard -- see include/xprs_nvs_guard.h.
 */
#include "xprs_nvs_guard.h"
#include "xprs_nvs_mirror.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "xnvs";

#define MIRROR_CAP       4096
#define MIRROR_EVERY_US  (3600LL * 1000000LL)
#define VALUE_MAX        1024    /* a value bigger than this is not mirrored */
#define HEAP_FLOOR       (24 * 1024)

static bool      s_done;
static esp_err_t s_res = ESP_FAIL;
static uint32_t  s_recovered;     /* recoveries over the board's life */
static int       s_restored = -1; /* values put back this boot, -1 none */
static int       s_mirrored = -1; /* entries in the mirror, -1 none */
static int64_t   s_mirror_us;     /* last mirror write this boot, 0 none */
static uint8_t  *s_lost;          /* the damaged partition, until written */
static size_t    s_lost_n;

static const esp_partition_t *mirror_part(void)
{
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_PHY, NULL);
    return p && p->size >= MIRROR_CAP ? p : NULL;
}

/* The mirror as it is on the flash, checked; NULL when there is none. */
static uint8_t *mirror_read(int *count)
{
    const esp_partition_t *p = mirror_part();
    if (!p) return NULL;
    uint8_t *b = malloc(MIRROR_CAP);
    if (!b) return NULL;
    if (esp_partition_read(p, 0, b, MIRROR_CAP) != ESP_OK ||
        (*count = xnm_check(b, MIRROR_CAP)) < 0) {
        free(b);
        return NULL;
    }
    return b;
}

static esp_err_t put_back(const xnm_entry_t *e)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(e->ns, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    uint64_t v = 0;
    if (e->type < 0x20 && e->len <= 8) memcpy(&v, e->data, e->len);
    switch (e->type) {
    case NVS_TYPE_U8:  err = nvs_set_u8(h, e->key, (uint8_t)v); break;
    case NVS_TYPE_I8:  err = nvs_set_i8(h, e->key, (int8_t)v); break;
    case NVS_TYPE_U16: err = nvs_set_u16(h, e->key, (uint16_t)v); break;
    case NVS_TYPE_I16: err = nvs_set_i16(h, e->key, (int16_t)v); break;
    case NVS_TYPE_U32: err = nvs_set_u32(h, e->key, (uint32_t)v); break;
    case NVS_TYPE_I32: err = nvs_set_i32(h, e->key, (int32_t)v); break;
    case NVS_TYPE_U64: err = nvs_set_u64(h, e->key, v); break;
    case NVS_TYPE_I64: err = nvs_set_i64(h, e->key, (int64_t)v); break;
    case NVS_TYPE_STR: {
        char *s = malloc(e->len + 1u);
        if (!s) { err = ESP_ERR_NO_MEM; break; }
        memcpy(s, e->data, e->len);
        s[e->len] = 0;
        err = nvs_set_str(h, e->key, s);
        free(s);
        break;
    }
    case NVS_TYPE_BLOB: err = nvs_set_blob(h, e->key, e->data, e->len); break;
    default: err = ESP_ERR_INVALID_ARG; break;
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static void count_recovery(void)
{
    nvs_handle_t h;
    if (nvs_open("xprsnvs", NVS_READWRITE, &h) != ESP_OK) return;
    uint32_t n = 0;
    nvs_get_u32(h, "rec", &n);
    s_recovered = n + 1;
    nvs_set_u32(h, "rec", s_recovered);
    nvs_commit(h);
    nvs_close(h);
}

static void load_count(void)
{
    nvs_handle_t h;
    if (nvs_open("xprsnvs", NVS_READONLY, &h) != ESP_OK) return;
    nvs_get_u32(h, "rec", &s_recovered);
    nvs_close(h);
}

esp_err_t xprs_nvs_init(void)
{
    if (s_done) return s_res;
    s_done = true;
    esp_err_t err = nvs_flash_init();
    if (err == ESP_OK) {
        s_res = ESP_OK;
        load_count();
        return s_res;
    }

    ESP_LOGE(TAG, "NVS will not open (%s): erasing it and putting back the "
                  "mirrored settings", esp_err_to_name(err));
    /* The damaged partition as it is, for an offline rescue of whatever the
     * mirror does not carry (xprs_nvs_rescue_write, once /idx is up). */
    const esp_partition_t *np = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
    if (np && (s_lost = malloc(np->size)) != NULL) {
        if (esp_partition_read(np, 0, s_lost, np->size) == ESP_OK) {
            s_lost_n = np->size;
        } else {
            free(s_lost);
            s_lost = NULL;
        }
    }
    int count = -1;
    uint8_t *m = mirror_read(&count);
    err = nvs_flash_erase();
    if (err == ESP_OK) err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS still will not open after an erase: %s",
                 esp_err_to_name(err));
        free(m);
        s_res = err;
        return err;
    }
    s_restored = 0;
    if (m) {
        size_t pos = 0;
        xnm_entry_t e;
        int bad = 0;
        while (xnm_next(m, &pos, &e)) {
            if (put_back(&e) == ESP_OK) s_restored++;
            else bad++;
        }
        s_mirrored = count;
        ESP_LOGE(TAG, "NVS rebuilt: %d of %d mirrored values put back%s",
                 s_restored, count, bad ? ", some refused" : "");
        free(m);
    } else {
        ESP_LOGE(TAG, "NVS rebuilt EMPTY: no mirror was found, this station "
                      "starts with a new identity");
    }
    count_recovery();
    s_res = ESP_OK;
    return s_res;
}

/* Every wanted value, as a fresh image in buf. Returns its size, 0 on none. */
static size_t mirror_build(uint8_t *buf)
{
    xnm_begin(buf, MIRROR_CAP);
    nvs_iterator_t it = NULL;
    esp_err_t res = nvs_entry_find(NVS_DEFAULT_PART_NAME, NULL, NVS_TYPE_ANY, &it);
    uint8_t *val = malloc(VALUE_MAX);
    if (!val) {
        nvs_release_iterator(it);
        return 0;
    }
    while (res == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (xnm_wanted(info.namespace_name, info.key)) {
            nvs_handle_t h;
            if (nvs_open(info.namespace_name, NVS_READONLY, &h) == ESP_OK) {
                size_t len = 0;
                esp_err_t g = ESP_FAIL;
                uint64_t v = 0;
                switch (info.type) {
                case NVS_TYPE_U8:  g = nvs_get_u8(h, info.key, (uint8_t *)&v);   len = 1; break;
                case NVS_TYPE_I8:  g = nvs_get_i8(h, info.key, (int8_t *)&v);    len = 1; break;
                case NVS_TYPE_U16: g = nvs_get_u16(h, info.key, (uint16_t *)&v); len = 2; break;
                case NVS_TYPE_I16: g = nvs_get_i16(h, info.key, (int16_t *)&v);  len = 2; break;
                case NVS_TYPE_U32: g = nvs_get_u32(h, info.key, (uint32_t *)&v); len = 4; break;
                case NVS_TYPE_I32: g = nvs_get_i32(h, info.key, (int32_t *)&v);  len = 4; break;
                case NVS_TYPE_U64: g = nvs_get_u64(h, info.key, &v);             len = 8; break;
                case NVS_TYPE_I64: g = nvs_get_i64(h, info.key, (int64_t *)&v);  len = 8; break;
                case NVS_TYPE_STR:
                    len = VALUE_MAX;
                    g = nvs_get_str(h, info.key, (char *)val, &len);
                    if (g == ESP_OK && len) len--;      /* not the NUL */
                    break;
                case NVS_TYPE_BLOB:
                    len = VALUE_MAX;
                    g = nvs_get_blob(h, info.key, val, &len);
                    break;
                default: break;
                }
                nvs_close(h);
                if (g == ESP_OK) {
                    if (info.type < 0x20) memcpy(val, &v, len);
                    xnm_entry_t e = { .type = (uint8_t)info.type,
                                      .len = (uint16_t)len, .data = val };
                    strlcpy(e.ns, info.namespace_name, sizeof e.ns);
                    strlcpy(e.key, info.key, sizeof e.key);
                    if (!xnm_add(buf, MIRROR_CAP, &e))
                        ESP_LOGW(TAG, "mirror full: %s/%s (%u B) left out",
                                 info.namespace_name, info.key, (unsigned)len);
                }
            }
        }
        res = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    free(val);
    return xnm_finish(buf);
}

void xprs_nvs_mirror_sync(void)
{
    if (s_res != ESP_OK) return;
    const esp_partition_t *p = mirror_part();
    if (!p) return;
    int64_t now = esp_timer_get_time();
    if (s_mirror_us && now - s_mirror_us < MIRROR_EVERY_US) return;
    /* 5 KB for a moment, ten minutes apart; a board short of heap (the C3
     * runs near 14 KB) skips the round rather than starve a radio. */
    if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < HEAP_FLOOR) return;
    uint8_t *fresh = malloc(MIRROR_CAP);
    if (!fresh) return;
    memset(fresh, 0xFF, MIRROR_CAP);
    size_t n = mirror_build(fresh);
    int count = xnm_check(fresh, MIRROR_CAP);
    if (!n || count <= 0) goto out;
    /* The same as on the flash? Compared a piece at a time. */
    bool same = true;
    uint8_t piece[128];
    for (size_t at = 0; at < n && same; at += sizeof piece) {
        size_t k = n - at < sizeof piece ? n - at : sizeof piece;
        if (esp_partition_read(p, at, piece, k) != ESP_OK ||
            memcmp(piece, fresh + at, k) != 0)
            same = false;
    }
    if (same) {
        s_mirrored = count;
        goto out;
    }
    if (esp_partition_erase_range(p, 0, MIRROR_CAP) == ESP_OK &&
        esp_partition_write(p, 0, fresh, n) == ESP_OK) {
        s_mirror_us = now ? now : 1;
        s_mirrored = count;
        ESP_LOGI(TAG, "settings mirror written: %d values, %u B",
                 count, (unsigned)n);
    } else {
        ESP_LOGE(TAG, "settings mirror could not be written");
    }
out:
    free(fresh);
}

void xprs_nvs_rescue_write(const char *path)
{
    if (!s_lost) return;
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(s_lost, 1, s_lost_n, f);
        fclose(f);
        ESP_LOGE(TAG, "the damaged NVS is kept in %s for a rescue", path);
    }
    free(s_lost);
    s_lost = NULL;
}

int xprs_nvs_status_json(char *buf, size_t cap)
{
    return snprintf(buf, cap,
                    "\"nvs\":{\"recovered\":%lu,\"restored\":%d,\"mirror\":%d}",
                    (unsigned long)s_recovered, s_restored, s_mirrored);
}
