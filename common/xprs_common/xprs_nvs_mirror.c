/*
 * xprs_nvs_mirror -- see include/xprs_nvs_mirror.h. Plain C, no IDF.
 */
#include "xprs_nvs_mirror.h"
#include <string.h>

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}
static uint16_t get16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t get32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t xnm_crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & -(c & 1));
    }
    return ~c;
}

void xnm_begin(uint8_t *buf, size_t cap)
{
    if (cap < XNM_HDR) return;
    memcpy(buf, "XNVM", 4);
    put16(buf + 4, 1);
    put16(buf + 6, 0);
    put32(buf + 8, 0);
    put32(buf + 12, 0);
}

bool xnm_add(uint8_t *buf, size_t cap, const xnm_entry_t *e)
{
    size_t nl = strnlen(e->ns, XNM_NS_MAX + 1), kl = strnlen(e->key, XNM_KEY_MAX + 1);
    if (!nl || nl > XNM_NS_MAX || !kl || kl > XNM_KEY_MAX) return false;
    size_t at = XNM_HDR + get32(buf + 8);
    size_t need = 1 + nl + 1 + kl + 1 + 2 + e->len;
    if (at + need > cap) return false;
    uint8_t *p = buf + at;
    *p++ = (uint8_t)nl; memcpy(p, e->ns, nl); p += nl;
    *p++ = (uint8_t)kl; memcpy(p, e->key, kl); p += kl;
    *p++ = e->type;
    put16(p, e->len); p += 2;
    if (e->len) memcpy(p, e->data, e->len);
    put32(buf + 8, get32(buf + 8) + (uint32_t)need);
    put16(buf + 6, get16(buf + 6) + 1);
    return true;
}

size_t xnm_finish(uint8_t *buf)
{
    uint32_t len = get32(buf + 8);
    put32(buf + 12, xnm_crc32(buf + XNM_HDR, len));
    return XNM_HDR + len;
}

int xnm_check(const uint8_t *buf, size_t cap)
{
    if (cap < XNM_HDR || memcmp(buf, "XNVM", 4) != 0 || get16(buf + 4) != 1)
        return -1;
    uint32_t len = get32(buf + 8);
    if (len > cap - XNM_HDR) return -1;
    if (xnm_crc32(buf + XNM_HDR, len) != get32(buf + 12)) return -1;
    /* And the entries walk to exactly the end. */
    size_t pos = 0;
    int n = 0;
    xnm_entry_t e;
    while (xnm_next(buf, &pos, &e)) n++;
    if (n != get16(buf + 6) || pos != len) return -1;
    return n;
}

bool xnm_next(const uint8_t *buf, size_t *pos, xnm_entry_t *out)
{
    uint32_t len = get32(buf + 8);
    const uint8_t *base = buf + XNM_HDR;
    size_t at = *pos;
    if (at >= len) return false;
    uint8_t nl = base[at++];
    if (!nl || nl > XNM_NS_MAX || at + nl + 1 > len) return false;
    memcpy(out->ns, base + at, nl); out->ns[nl] = 0; at += nl;
    uint8_t kl = base[at++];
    if (!kl || kl > XNM_KEY_MAX || at + kl + 3 > len) return false;
    memcpy(out->key, base + at, kl); out->key[kl] = 0; at += kl;
    out->type = base[at++];
    out->len = get16(base + at); at += 2;
    if (at + out->len > len) return false;
    out->data = base + at;
    at += out->len;
    *pos = at;
    return true;
}

bool xnm_wanted(const char *ns, const char *key)
{
    /* Whole namespaces that are caches, radio state or learned curves. */
    static const char *const skip_ns[] = {
        "phy",            /* RF calibration: redone at boot */
        "nvs.net80211",   /* the Wi-Fi driver's own cache */
        "xprsmt",         /* Meshtastic keys and nodes: heard again */
        "xprspwr",        /* the battery curve: learned again */
    };
    for (size_t i = 0; i < sizeof skip_ns / sizeof *skip_ns; i++)
        if (strcmp(ns, skip_ns[i]) == 0) return false;
    /* Counters and receipts that change in service. */
    static const char *const skip_key[][2] = {
        { "xprscfg", "bootcnt" },
        { "xprscfg", "acked" },
        { "xprscfg", "ackedpos" },
        { "xprskey", "life_s" },
    };
    for (size_t i = 0; i < sizeof skip_key / sizeof *skip_key; i++)
        if (strcmp(ns, skip_key[i][0]) == 0 && strcmp(key, skip_key[i][1]) == 0)
            return false;
    return true;
}
