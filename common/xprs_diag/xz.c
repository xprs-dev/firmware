/* xz.c -- see the header. */
#include "xz.h"

#include <stdio.h>
#include <string.h>

static bool must_encode(unsigned char c)
{
    return c <= 0x20 || c >= 0x7f || c == '%' || c == ',' || c == '/' || c == '=';
}

int xz_enc(const char *s, char *out, int cap)
{
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    if (!out || cap <= 0) return -1;
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        int need = must_encode(c) ? 3 : 1;
        if (o + need >= cap) { out[0] = 0; return -1; }
        if (need == 3) {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = 0;
    return o;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int xz_dec(const char *s, int n, char *out, int cap)
{
    int o = 0;
    if (!out || cap <= 0) return -1;
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c == '%' && i + 2 < n) {
            int h = hexval(s[i + 1]), l = hexval(s[i + 2]);
            if (h >= 0 && l >= 0) { c = (char)(h * 16 + l); i += 2; }
        }
        if (o + 1 >= cap) { out[0] = 0; return -1; }
        out[o++] = c;
    }
    out[o] = 0;
    return o;
}

void xz_init(xz_t *z, char *buf, int cap)
{
    z->buf = buf;
    z->cap = cap;
    z->len = 0;
    z->item = -1;
    z->parts = 0;
    z->full = false;
    if (buf && cap > 0) buf[0] = 0;
}

/* Append raw bytes to the open item. When they do not fit, the item is
 * marked spoilt (len = cap) and xz_close takes it back whole. */
static bool raw(xz_t *z, const char *s, int n)
{
    if (z->item < 0 || z->len >= z->cap) return false;
    if (z->len + n >= z->cap) {
        z->len = z->cap;
        return false;
    }
    memcpy(z->buf + z->len, s, (size_t)n);
    z->len += n;
    z->buf[z->len] = 0;
    return true;
}

bool xz_close(xz_t *z)
{
    if (z->item < 0) return true;
    bool ok = z->len < z->cap;
    if (!ok) {
        z->len = z->item;             /* take the item back whole */
        z->full = true;
        z->buf[z->len] = 0;
    }
    z->item = -1;
    z->parts = 0;
    return ok;
}

void xz_item(xz_t *z, const char *name)
{
    xz_close(z);
    if (!z->buf || z->cap <= 0) return;
    z->item = z->len;
    z->parts = 0;
    if (z->len > 0 && !raw(z, ",", 1)) return;
    if (!raw(z, name, (int)strlen(name))) return;
    raw(z, "=", 1);
}

void xz_part(xz_t *z, const char *s)
{
    if (z->item < 0 || z->len >= z->cap) return;
    if (z->parts++ > 0 && !raw(z, "/", 1)) return;
    char enc[3 * 64 + 1];
    int n = xz_enc(s ? s : "", enc, sizeof enc);
    if (n < 0) { z->len = z->cap; return; }   /* a part this long does not belong here */
    raw(z, enc, n);
}

void xz_num(xz_t *z, uint64_t v)
{
    char d[24];
    snprintf(d, sizeof d, "%llu", (unsigned long long)v);
    xz_part(z, d);
}

int xz_done(xz_t *z)
{
    xz_close(z);
    return z->len;
}

void xz_put(xz_t *z, const char *name, const char *part)
{
    xz_item(z, name);
    xz_part(z, part);
    xz_close(z);
}

void xz_putn(xz_t *z, const char *name, uint64_t v)
{
    xz_item(z, name);
    xz_num(z, v);
    xz_close(z);
}

/* The item at [s] up to the next `,` or the end: its name's and value's
 * spans. */
static const char *item_at(const char *s, int *nlen, const char **val, int *vlen)
{
    const char *end = strchr(s, ',');
    if (!end) end = s + strlen(s);
    const char *eq = memchr(s, '=', (size_t)(end - s));
    *nlen = (int)((eq ? eq : end) - s);
    *val = eq ? eq + 1 : end;
    *vlen = (int)(end - *val);
    return *end ? end + 1 : NULL;
}

bool xz_get(const char *zd, const char *name, char *out, int cap)
{
    if (!zd || !name) return false;
    int want = (int)strlen(name);
    for (const char *s = zd; s && *s;) {
        int nlen, vlen;
        const char *val;
        const char *next = item_at(s, &nlen, &val, &vlen);
        if (nlen == want && strncmp(s, name, (size_t)want) == 0)
            return xz_dec(val, vlen, out, cap) >= 0;
        s = next;
    }
    return false;
}

bool xz_unknown(const char *zd, const char *const *known, char *bad, int cap)
{
    if (!zd) return false;
    for (const char *s = zd; s && *s;) {
        int nlen, vlen;
        const char *val;
        const char *next = item_at(s, &nlen, &val, &vlen);
        bool ok = false;
        for (int k = 0; known && known[k]; k++)
            if ((int)strlen(known[k]) == nlen && strncmp(s, known[k], (size_t)nlen) == 0)
                ok = true;
        if (!ok && nlen > 0) {
            if (bad && cap > 0) snprintf(bad, (size_t)cap, "%.*s", nlen, s);
            return true;
        }
        s = next;
    }
    return false;
}

int xz_page(const char *items, int *pos, int room, char *out, int cap,
            int *dropped)
{
    int o = 0;
    if (!items || !pos || !out || cap <= 0) return 0;
    out[0] = 0;
    int total = (int)strlen(items);
    if (room > cap - 1) room = cap - 1;
    while (*pos < total) {
        const char *s = items + *pos;
        const char *end = strchr(s, ',');
        int n = end ? (int)(end - s) : (int)strlen(s);
        int need = n + (o ? 1 : 0);
        if (n > room) {                       /* can never be sent: skip it */
            if (dropped) (*dropped)++;
            *pos += n + (end ? 1 : 0);
            continue;
        }
        if (o + need > room) break;           /* the next page's */
        if (o) out[o++] = ',';
        memcpy(out + o, s, (size_t)n);
        o += n;
        out[o] = 0;
        *pos += n + (end ? 1 : 0);
    }
    return o;
}
