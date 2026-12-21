/* xlease -- which key holds a callsign (XPRS.md 6.4.2). See xlease.h. */
#include "xlease.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CALL_MAX 24
#define LINE_MAX 160

const char XLEASE_PRIMARY_CALL[] = "X3N5K5";
/* npub1n5k53fd3csvu9gsj75yk9p6ccxhk2kdhasqj5am4na30gfhwp8ysn5669j */
const uint8_t XLEASE_PRIMARY_PUB[32] = {
    0x9d, 0x2d, 0x48, 0xa5, 0xb1, 0xc4, 0x19, 0xc2, 0xa2, 0x12, 0xf5,
    0x09, 0x62, 0x87, 0x58, 0xc1, 0xaf, 0x65, 0x59, 0xb7, 0xec, 0x01,
    0x2a, 0x77, 0x75, 0x9f, 0x62, 0xf4, 0x26, 0xee, 0x09, 0xc9};

/* [in] as a lease is keyed: uppercase, no device suffix. */
static bool key_of(const char *in, char out[CALL_MAX])
{
    size_t n = 0;
    while (in && in[n] == ' ') in++;
    if (!in) return false;
    for (; in[n] && in[n] != '-' && in[n] != ' ' && in[n] != '\n'; n++) {
        if (n + 1 >= CALL_MAX) return false;
        out[n] = (char)toupper((unsigned char)in[n]);
    }
    out[n] = 0;
    return n > 0;
}

bool xlease_leased(const char *call)
{
    char c[CALL_MAX];
    if (!key_of(call, c)) return false;
    return !(c[0] == 'X' && c[1] == '5');
}

/* The kind a key holds one of: "X1".."X4", "X6"; 0 for an issued callsign,
 * of which a key may hold any number. */
static char kind_of(const char *c)
{
    /* An issued callsign never begins X1..X6 (the grammar refuses it). */
    if (c[0] == 'X' && c[1] >= '1' && c[1] <= '6' && c[1] != '5' && c[2])
        return c[1];
    return 0;
}

static int hexv(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    ch |= 0x20;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

typedef struct {
    char call[CALL_MAX];
    uint8_t pub[32];
    uint32_t first, last;
} line_t;

static bool parse_line(const char *s, line_t *l)
{
    char hex[80];
    unsigned long first = 0, last = 0;
    char call[CALL_MAX + 8];
    if (sscanf(s, "%31s %79s %lu %lu", call, hex, &first, &last) != 4) return false;
    if (!key_of(call, l->call) || strlen(hex) != 64) return false;
    for (int i = 0; i < 32; i++) {
        int a = hexv(hex[2 * i]), b = hexv(hex[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        l->pub[i] = (uint8_t)(a << 4 | b);
    }
    l->first = (uint32_t)first;
    l->last = (uint32_t)last;
    return true;
}

static void write_line(FILE *f, const line_t *l)
{
    fprintf(f, "%s ", l->call);
    for (int i = 0; i < 32; i++) fprintf(f, "%02x", l->pub[i]);
    fprintf(f, " %lu %lu\n", (unsigned long)l->first, (unsigned long)l->last);
}

static bool lapsed(const line_t *l, uint32_t now)
{
    return now && l->last && l->last + XLEASE_YEAR_S < now;
}

xlease_verdict_t xlease_check(const char *path, const char *call,
                              const uint8_t pub[32], uint32_t now,
                              uint8_t holder[32])
{
    char c[CALL_MAX];
    if (!key_of(call, c) || !xlease_leased(c)) return XLEASE_FREE;
    if (strcmp(c, XLEASE_PRIMARY_CALL) == 0) {
        if (holder) memcpy(holder, XLEASE_PRIMARY_PUB, 32);
        return memcmp(pub, XLEASE_PRIMARY_PUB, 32) == 0 ? XLEASE_SAME : XLEASE_OTHER;
    }
    FILE *f = fopen(path, "r");
    if (!f) return XLEASE_FREE;
    char buf[LINE_MAX];
    line_t l;
    xlease_verdict_t v = XLEASE_FREE;
    while (fgets(buf, sizeof buf, f)) {
        if (!parse_line(buf, &l) || strcmp(l.call, c) != 0) continue;
        if (lapsed(&l, now)) break;
        if (holder) memcpy(holder, l.pub, 32);
        v = memcmp(l.pub, pub, 32) == 0 ? XLEASE_SAME : XLEASE_OTHER;
        break;
    }
    fclose(f);
    return v;
}

bool xlease_claim(const char *path, const char *call, const uint8_t pub[32],
                  uint32_t now, int max, char *gave_up, size_t gave_cap)
{
    char c[CALL_MAX];
    if (gave_up && gave_cap) gave_up[0] = 0;
    if (!key_of(call, c) || !xlease_leased(c) || max < 1) return false;
    if (strcmp(c, XLEASE_PRIMARY_CALL) == 0) return false;   /* pinned */
    const char kind = kind_of(c);
    char buf[LINE_MAX];
    line_t l;
    uint32_t first = now;
    long keep = 0, oldest = -1, idx = 0;
    uint32_t oldest_last = UINT32_MAX;

    /* Pass 1: what stays, and whether there is anything to write. */
    FILE *in = fopen(path, "r");
    if (in) {
        while (fgets(buf, sizeof buf, in)) {
            if (!parse_line(buf, &l)) continue;
            idx++;
            if (strcmp(l.call, c) == 0) {
                if (memcmp(l.pub, pub, 32) == 0 && !lapsed(&l, now)) {
                    /* Held already: written again only when a day has gone by
                     * (or the station has just found its clock). */
                    if (!now || (l.last && l.last + XLEASE_TOUCH_S > now)) {
                        fclose(in);
                        return false;
                    }
                    first = l.first ? l.first : now;
                }
                continue;
            }
            if (lapsed(&l, now)) continue;
            if (kind && kind_of(l.call) == kind && memcmp(l.pub, pub, 32) == 0)
                continue;
            keep++;
            if (l.last < oldest_last) { oldest_last = l.last; oldest = idx; }
        }
    }
    if (keep < max) oldest = -1;

    /* Pass 2: the file again, without what goes, and the new line. */
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        return false;
    }
    if (in) {
        rewind(in);
        idx = 0;
        while (fgets(buf, sizeof buf, in)) {
            if (!parse_line(buf, &l)) continue;
            idx++;
            if (strcmp(l.call, c) == 0 || lapsed(&l, now)) continue;
            if (kind && kind_of(l.call) == kind && memcmp(l.pub, pub, 32) == 0) {
                if (gave_up && gave_cap) snprintf(gave_up, gave_cap, "%s", l.call);
                continue;
            }
            if (idx == oldest) continue;
            write_line(out, &l);
        }
        fclose(in);
    }
    line_t n;
    snprintf(n.call, sizeof n.call, "%s", c);
    memcpy(n.pub, pub, 32);
    n.first = first;
    n.last = now;
    write_line(out, &n);
    bool ok = fclose(out) == 0;
    if (!ok) {
        remove(tmp);
        return false;
    }
    /* FAT (a card) does not rename over a file; LittleFS does either way. */
    remove(path);
    return rename(tmp, path) == 0;
}

int xlease_each(const char *path, uint32_t now,
                void (*cb)(const char *call, const uint8_t pub[32],
                           uint32_t last, void *ctx),
                void *ctx)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[LINE_MAX];
    line_t l;
    int n = 0;
    while (fgets(buf, sizeof buf, f)) {
        if (!parse_line(buf, &l) || lapsed(&l, now)) continue;
        cb(l.call, l.pub, l.last, ctx);
        n++;
    }
    fclose(f);
    return n;
}
