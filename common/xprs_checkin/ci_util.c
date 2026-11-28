/*
 * ci_util.c -- the few string, time and position helpers ci.c needs.
 *
 * COPIED, function for function, from apps/alerts/util.c (al_*) and
 * apps/sdk/wapp_stations.c (wst_pos_parse, wst_pos_ok), apps b6a48b9,
 * 2026-11-26. Only what ci.c calls came over: the rest of those files talks
 * to the wapp host (JSON rows, the map) and has no business on a station.
 */
#include "ci_util.h"

unsigned al_len(const char *s) { unsigned n = 0; while (s && s[n]) n++; return n; }

int al_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int al_cmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int al_starts(const char *s, const char *p)
{
    if (!s || !p) return 0;
    while (*p) if (*s++ != *p++) return 0;
    return 1;
}

void al_cpy(char *d, const char *s, unsigned cap)
{
    unsigned i = 0;
    if (!cap) return;
    while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

void al_cat(char *d, const char *s, unsigned cap)
{
    unsigned l = al_len(d), i = 0;
    while (s && s[i] && l + i < cap - 1) { d[l + i] = s[i]; i++; }
    if (l + i < cap) d[l + i] = 0;
}

void al_cat_u(char *d, unsigned long long v, unsigned cap)
{
    char b[24];
    int n = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 23);
    char r[24];
    for (int i = 0; i < n; i++) r[i] = b[n - 1 - i];
    r[n] = 0;
    al_cat(d, r, cap);
}

/* ── Time ─────────────────────────────────────────────────────────────── */
static void two(char *d, int v) { d[0] = (char)('0' + (v / 10) % 10); d[1] = (char)('0' + v % 10); }

void al_stamp(char *out, unsigned cap, unsigned long long epoch)
{
    if (cap < 20) { if (cap) out[0] = 0; return; }
    long z = (long)(epoch / 86400ULL) + 719468;
    int secs = (int)(epoch % 86400ULL);
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned long doe = (unsigned long)(z - era * 146097);
    unsigned long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = (long)yoe + era * 400;
    unsigned long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned long mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1);
    int m = (int)(mp < 10 ? mp + 3 : mp - 9);
    if (m <= 2) y++;
    out[0] = (char)('0' + (y / 1000) % 10); out[1] = (char)('0' + (y / 100) % 10);
    out[2] = (char)('0' + (y / 10) % 10);   out[3] = (char)('0' + y % 10);
    out[4] = '-'; two(out + 5, m); out[7] = '-'; two(out + 8, d);
    out[10] = '_'; two(out + 11, secs / 3600); out[13] = ':';
    two(out + 14, (secs / 60) % 60); out[16] = ':'; two(out + 17, secs % 60);
    out[19] = 0;
}

/* The epoch of a YYYY-MM-DD_HH:MM:SS stamp (section 4.8), 0 when it is
 * not one. The inverse of al_stamp. */
unsigned long long al_epoch(const char *ts)
{
    if (!ts || al_len(ts) < 19 || ts[4] != '-' || ts[7] != '-' || ts[10] != '_' ||
        ts[13] != ':' || ts[16] != ':') return 0;
    int v[6], at[6] = { 0, 5, 8, 11, 14, 17 }, wd[6] = { 4, 2, 2, 2, 2, 2 };
    for (int i = 0; i < 6; i++) {
        v[i] = 0;
        for (int k = 0; k < wd[i]; k++) {
            char c = ts[at[i] + k];
            if (c < '0' || c > '9') return 0;
            v[i] = v[i] * 10 + (c - '0');
        }
    }
    long y = v[0], m = v[1], d = v[2];
    if (m < 1 || m > 12 || d < 1 || d > 31) return 0;
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned long yoe = (unsigned long)(y - era * 400);
    unsigned long doy = (unsigned long)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = era * 146097 + (long)doe - 719468;
    if (days < 0) return 0;
    return (unsigned long long)days * 86400ULL + (unsigned long long)(v[3] * 3600 + v[4] * 60 + v[5]);
}

/* ── Reading ──────────────────────────────────────────────────────────── */
int al_field(const char *wire, const char *key, char *out, unsigned cap)
{
    unsigned kl = al_len(key);
    if (cap) out[0] = 0;
    for (const char *p = wire; p && *p; ) {
        if (al_starts(p, key) && p[kl] == ':') {
            const char *v = p + kl + 1;
            unsigned n = 0;
            int last = al_eq(key, "m");
            while (v[n] && (last || v[n] != ' ')) n++;
            unsigned c = n < cap - 1 ? n : cap - 1;
            for (unsigned i = 0; i < c; i++) out[i] = v[i];
            out[c] = 0;
            return 1;
        }
        if (al_starts(p, "m:")) return 0;          /* m: runs to the end */
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
    return 0;
}

int al_json(const char *json, const char *key, char *out, unsigned cap)
{
    char pat[40] = "\"";
    al_cat(pat, key, sizeof pat);
    al_cat(pat, "\":", sizeof pat);
    unsigned pl = al_len(pat), o = 0;
    if (cap) out[0] = 0;
    for (const char *p = json; p && *p; p++) {
        if (!al_starts(p, pat)) continue;
        p += pl;
        while (*p == ' ') p++;
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && o < cap - 1) {
                if (*p == '\\' && p[1]) {
                    p++;
                    out[o++] = *p == 'n' ? '\n' : *p;
                    p++;
                    continue;
                }
                out[o++] = *p++;
            }
        } else {
            while (*p && *p != ',' && *p != '}' && *p != ']' && o < cap - 1) out[o++] = *p++;
        }
        out[o] = 0;
        return 1;
    }
    return 0;
}

/* ── pure helpers ─────────────────────────────────────────────────────── */

/* One decimal number with at most [maxint] integer digits; its value into
 * [v] times 1e7 (truncated past seven decimals). */
static int dec7(const char **pp, long *v, int maxint)
{
    const char *p = *pp;
    int neg = 0, nint = 0, nfrac = 0;
    long iv = 0, fv = 0;
    if (*p == '-') { neg = 1; p++; }
    while (*p >= '0' && *p <= '9') { if (++nint > maxint) return 0; iv = iv * 10 + (*p++ - '0'); }
    if (!nint) return 0;
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            if (nfrac < 7) { fv = fv * 10 + (*p - '0'); nfrac++; }
            p++;
        }
        if (!nfrac) return 0;
    }
    while (nfrac < 7) { fv *= 10; nfrac++; }
    *v = (iv * 10000000L + fv) * (neg ? -1 : 1);
    *pp = p;
    return 1;
}

int wst_pos_parse(const char *pos, long *lat7, long *lon7)
{
    const char *p = pos;
    long la, lo;
    if (!p || !*p || !dec7(&p, &la, 2) || *p != ',') return 0;
    p++;
    if (!dec7(&p, &lo, 3) || *p) return 0;
    if (la < -900000000L || la > 900000000L || lo < -1800000000L || lo > 1800000000L) return 0;
    if (lat7) *lat7 = la;
    if (lon7) *lon7 = lo;
    return 1;
}

int wst_pos_ok(const char *pos) { return wst_pos_parse(pos, 0, 0); }
