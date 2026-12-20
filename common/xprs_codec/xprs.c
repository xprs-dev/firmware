/*
 * XPRS wire format — C mirror of lib/services/xprs (Dart). See xprs.h.
 *
 * The parse loop below reproduces XprsPacket.parse decision-for-decision.
 * Two rules are load-bearing and easy to lose in a rewrite:
 *   1. `m:` is recognised AT A TOKEN START and runs to the end of the
 *      packet, spaces and colons included, less a final ` sig:` and then
 *      ` via:` (section 4: message, signature, via). Written in that order.
 *   2. A malformed token (no colon, colon first, bad key) is SKIPPED, never
 *      fatal — design rule 8. The only non-XPRS outcome is no leading `t:`.
 * Byte scanning is exact here: 0x20 and 0x3A never occur inside a multibyte
 * UTF-8 sequence, so byte offsets and Dart's string offsets agree, and the
 * identifier hashes the same UTF-8 bytes on both sides.
 */
#include "xprs.h"

#include <stdio.h>
#include <string.h>

static bool key_ok(const char *k, int n)
{
    if (n < 1 || n > 16) return false;   /* section 4: 1 to 16 characters */
    if (!(k[0] >= 'a' && k[0] <= 'z')) return false;
    for (int i = 1; i < n; i++) {
        char c = k[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
    }
    return true;
}

/* A wire never holds a NUL. One that does was written over an earlier,
 * longer copy in a buffer and sent with the old length: what follows the
 * first NUL is that copy's tail (Global, 2026-12-20:
 * `... via:X3PTZM,X3K9Y4,X333SM\0K9Y4,X333SM via:X3K9Y4`). The packet ends
 * there, here as in the core and the page. */
static int wire_end(const char *w, int len)
{
    if (!w || len <= 0) return len;
    const char *z = memchr(w, 0, (size_t)len);
    return z ? (int)(z - w) : len;
}

bool xprs_looks_like(const uint8_t *wire, int len)
{
    if (len < 2 || wire[0] != 't' || wire[1] != ':') return false;
    return memchr(wire, 0x1F, len) == NULL;
}

/* sig:'s value: no space, at least 40 characters (60, or 80 from a web
 * NOSTR signer). */
static bool sig_ok(const char *v, int n)
{
    if (n < 40) return false;
    for (int i = 0; i < n; i++) if (v[i] == ' ') return false;
    return true;
}

/* via:'s value: callsigns separated by commas. */
static bool via_ok(const char *v, int n)
{
    if (n < 1 || v[0] == ',' || v[n - 1] == ',') return false;
    for (int i = 0; i < n; i++) {
        char c = v[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '/' ||
                  (c == ',' && v[i - 1] != ',');
        if (!ok) return false;
    }
    return true;
}

static int rank_of(const char *k, int kl);

/* One word of what may follow the message: `via:` with its list or cut
 * short (`v`, `vi`, `via`), or a piece of a callsign list (upper case,
 * digits, commas, `-`, `/`). */
static bool trailer_word(const char *t, int n)
{
    if (n <= 0) return true;
    if ((n == 1 && t[0] == 'v') || (n == 2 && !memcmp(t, "vi", 2)) ||
        (n == 3 && !memcmp(t, "via", 3)))
        return true;
    int from = 0;
    bool lower_ok = false;
    if (n >= 4 && !memcmp(t, "via:", 4)) { from = 4; lower_ok = true; }
    for (int i = from; i < n; i++) {
        char c = t[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == ',' || c == '-' || c == '/' ||
                  (lower_ok && c >= 'a' && c <= 'z');
        if (!ok) return false;
    }
    return true;
}

/* Does [from, end) hold nothing but such words? */
static bool only_trailer(const char *w, int from, int end)
{
    int i = from;
    while (i < end) {
        int e = i;
        while (e < end && w[e] != ' ') e++;
        if (!trailer_word(w + i, e - i)) return false;
        i = e + 1;
    }
    return true;
}

/* The fields after the message (section 4): `sig:`, then `via:`. A packet
 * is a list of fields and the message is m:'s value only. The boundary is
 * the last ` sig:` of its own shape after which nothing but trailer is
 * left, or, unsigned, the first ` via:` list after which nothing but
 * trailer is left. What a broken copy leaves there (an earlier, longer
 * copy's tail sent after the real end by a Bluetooth hop, Global
 * 2026-12-20: `... sig:<s> via:X3PTZM,X3K9Y4,X333SM K9Y4,X333SM`) is
 * dropped: the words stay the author's, the signature still verifies, and
 * the identifier is the message's own. `via:` is the first list after the
 * boundary (one slice; a relay appends its own). Returns the end of the
 * message. Same rule as the core's XprsPacket._trailer and the page's
 * xpTrailer. */
static int trailer_split(const char *w, int from, int end,
                         const char **sig, int *sig_len,
                         const char **via, int *via_len)
{
    *sig = NULL; *via = NULL; *sig_len = 0; *via_len = 0;
    while (end > from && (w[end - 1] == '\r' || w[end - 1] == '\n' || w[end - 1] == 0)) end--;
    int cut = -1;
    /* The last sig: of its own shape with only trailer after it. */
    for (int j = end - 5; j >= from; j--) {
        if (w[j] != ' ' || memcmp(w + j + 1, "sig:", 4) != 0) continue;
        int vs = j + 5, ve = vs;
        while (ve < end && w[ve] != ' ') ve++;
        if (!sig_ok(w + vs, ve - vs) || !only_trailer(w, ve + 1, end)) continue;
        *sig = w + vs; *sig_len = ve - vs; cut = j;
        from = ve;   /* via: is looked for after the signature */
        break;
    }
    /* The first via: list with only trailer from it to the end. */
    for (int j = from; j + 5 < end; j++) {
        if (w[j] != ' ' || memcmp(w + j + 1, "via:", 4) != 0) continue;
        int vs = j + 5, ve = vs;
        while (ve < end && w[ve] != ' ') ve++;
        if (!via_ok(w + vs, ve - vs) || !only_trailer(w, j + 1, end)) continue;
        *via = w + vs; *via_len = ve - vs;
        if (cut < 0) {
            cut = j;
            /* A via: cut short by the size limit just before it (` vi`). */
            static const char *const shorts[] = { " v", " vi", " via", " via:" };
            for (int k = 3; k >= 0; k--) {
                int sl = (int)strlen(shorts[k]);
                if (cut - sl >= from && !memcmp(w + cut - sl, shorts[k], (size_t)sl)) {
                    cut -= sl;
                    break;
                }
            }
        }
        break;
    }
    return cut < 0 ? end : cut;
}


bool xprs_parse(const char *wire, int len, xprs_t *out)
{
    len = wire_end(wire, len);
    out->n = 0;
    out->old_order = false;
    if (len < 2 || len > XPRS_MAX_WIRE) return false;
    if (wire[0] != 't' || wire[1] != ':') return false;

    int i = 0;
    while (i < len) {
        /* m: at a token start: the message, followed by nothing but sig:
         * and then via: (section 4), which are read off the end. A packet
         * of the earlier order (sig:/via: ahead of m:) has neither there,
         * and its message runs to the end as before. */
        if (i + 2 <= len && wire[i] == 'm' && wire[i + 1] == ':') {
            for (int k = 0; k < out->n; k++)
                if (rank_of(out->f[k].key, out->f[k].klen) >= 2) out->old_order = true;
            const char *via, *sig;
            int via_len, sig_len;
            int mend = trailer_split(wire, i + 2, len, &sig, &sig_len, &via, &via_len);
            if (out->n + 1 + (sig ? 1 : 0) + (via ? 1 : 0) > XPRS_MAX_FIELDS) return false;
            xprs_field_t *f = &out->f[out->n++];
            f->key = wire + i; f->klen = 1;
            f->val = wire + i + 2; f->vlen = (uint16_t)(mend - i - 2);
            if (sig) {
                f = &out->f[out->n++];
                f->key = sig - 4; f->klen = 3; f->val = sig; f->vlen = (uint16_t)sig_len;
            }
            if (via) {
                f = &out->f[out->n++];
                f->key = via - 4; f->klen = 3; f->val = via; f->vlen = (uint16_t)via_len;
            }
            break;
        }
        int end = i;
        while (end < len && wire[end] != ' ') end++;
        const char *tok = wire + i;
        int tlen = end - i;
        i = end + 1;

        int colon = -1;
        for (int k = 0; k < tlen; k++)
            if (tok[k] == ':') { colon = k; break; }
        if (colon <= 0) continue;              /* not a field; keep reading */
        if (!key_ok(tok, colon)) continue;
        if (out->n >= XPRS_MAX_FIELDS) return false;   /* see xprs.h */
        xprs_field_t *f = &out->f[out->n++];
        f->key = tok; f->klen = (uint16_t)colon;
        f->val = tok + colon + 1; f->vlen = (uint16_t)(tlen - colon - 1);
    }

    if (out->n == 0) return false;
    if (!(out->f[0].klen == 1 && out->f[0].key[0] == 't')) return false;
    return true;
}

bool xprs_is_type(const char *wire, int len, const char *type)
{
    int tl = type ? (int)strlen(type) : 0;
    if (!wire || tl == 0 || len < 2 + tl) return false;
    if (wire[0] != 't' || wire[1] != ':' || memcmp(wire + 2, type, (size_t)tl) != 0)
        return false;
    return len == 2 + tl || wire[2 + tl] == ' ';
}

const char *xprs_peek(const char *wire, int len, const char *key, int *vlen)
{
    len = wire_end(wire, len);
    if (vlen) *vlen = 0;
    int kl = key ? (int)strlen(key) : 0;
    if (!wire || kl == 0 || len < 2 || wire[0] != 't' || wire[1] != ':') return NULL;
    int i = 0;
    while (i < len) {
        int end = i;
        while (end < len && wire[end] != ' ') end++;
        if (end - i >= 2 && wire[i] == 'm' && wire[i + 1] == ':') {
            /* The message runs on; only sig: and via: follow it, read off
             * the end exactly as xprs_parse reads them. */
            const char *via, *sig;
            int via_len, sig_len;
            trailer_split(wire, i + 2, len, &sig, &sig_len, &via, &via_len);
            const char *v = NULL;
            int n = 0;
            if (kl == 3 && memcmp(key, "via", 3) == 0) { v = via; n = via_len; }
            if (kl == 3 && memcmp(key, "sig", 3) == 0) { v = sig; n = sig_len; }
            if (!v) return NULL;
            if (vlen) *vlen = n;
            return v;
        }
        if (end - i > kl && wire[i + kl] == ':' && memcmp(wire + i, key, (size_t)kl) == 0) {
            if (vlen) *vlen = end - i - kl - 1;
            return wire + i + kl + 1;
        }
        i = end + 1;
    }
    return NULL;
}

bool xprs_peek_str(const char *wire, int len, const char *key, char *out, int cap)
{
    if (cap > 0) out[0] = 0;
    int vl = 0;
    const char *v = xprs_peek(wire, len, key, &vl);
    if (!v) return false;
    if (cap <= 0) return true;
    if (vl > cap - 1) vl = cap - 1;
    memcpy(out, v, (size_t)vl);
    out[vl] = 0;
    return true;
}

static bool key_is(const xprs_field_t *f, const char *key)
{
    return f->klen == strlen(key) && memcmp(f->key, key, f->klen) == 0;
}

const char *xprs_get(const xprs_t *p, const char *key, int *vlen)
{
    for (int i = 0; i < p->n; i++) {
        if (key_is(&p->f[i], key)) {
            if (vlen) *vlen = p->f[i].vlen;
            return p->f[i].val;
        }
    }
    if (vlen) *vlen = 0;
    return NULL;
}

int xprs_index_of(const xprs_t *p, const char *key, int from)
{
    for (int i = from < 0 ? 0 : from; i < p->n; i++)
        if (key_is(&p->f[i], key)) return i;
    return -1;
}

bool xprs_get_str(const xprs_t *p, const char *key, char *out, int cap)
{
    int vl = 0;
    const char *v = xprs_get(p, key, &vl);
    if (!v) { if (cap > 0) out[0] = 0; return false; }
    if (vl > cap - 1) vl = cap - 1;
    memcpy(out, v, vl);
    out[vl] = 0;
    return true;
}

void xprs_type(const xprs_t *p, char *out, int cap)
{
    int vl = p->f[0].vlen;
    if (vl > cap - 1) vl = cap - 1;
    memcpy(out, p->f[0].val, vl);
    out[vl] = 0;
}

/* Encode [p], leaving out sig: and via: when [skip_sig_via], optionally
 * replacing the first [rep_key] field's value with [rep_val] (or adding it
 * when absent). The order is section 4's: every other field as it stands,
 * then m:, then sig:, then via: (the one part nobody signs, last so a relay
 * appends to it). The single writer under encode, id and append_via, so
 * there is exactly one canonical form. Returns length or -1. */
static bool put_field(char *out, int cap, int *n, const char *k, int kl,
                      const char *v, int vl)
{
    if (*n + (*n ? 1 : 0) + kl + 1 + vl > cap - 1) return false;
    if (*n) out[(*n)++] = ' ';
    memcpy(out + *n, k, kl); *n += kl;
    out[(*n)++] = ':';
    memcpy(out + *n, v, vl); *n += vl;
    return true;
}

static int rank_of(const char *k, int kl)
{
    if (kl == 1 && k[0] == 'm') return 1;
    if (kl == 3 && memcmp(k, "sig", 3) == 0) return 2;
    if (kl == 3 && memcmp(k, "via", 3) == 0) return 3;
    return 0;
}

static int encode_ex(const xprs_t *p, bool skip_sig_via,
                     const char *rep_key, const char *rep_val,
                     char *out, int cap)
{
    /* A spoilt build (a refused put) and a value that would break the
     * line apart are not encoded. Parsed packets never hold either. */
    if (p->n < 0 || p->n > XPRS_MAX_FIELDS) return -1;
    for (int i = 0; i < p->n; i++) {
        const xprs_field_t *f = &p->f[i];
        if (f->klen == 0) return -1;
        if (rank_of(f->key, f->klen) == 1) continue;
        if (memchr(f->val, ' ', f->vlen)) return -1;
    }
    int n = 0;
    bool replaced = false;
    int rep_klen = rep_key ? (int)strlen(rep_key) : 0;
    int rep_vlen = rep_val ? (int)strlen(rep_val) : 0;
    int rep_rank = rep_key ? rank_of(rep_key, rep_klen) : -1;

    if (p->old_order && !skip_sig_via) {
        /* As it came (see xprs_t): every field in order, a new one after
         * them, m: last. */
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < p->n; i++) {
                const xprs_field_t *f = &p->f[i];
                if ((rank_of(f->key, f->klen) == 1) != (pass == 1)) continue;
                const char *v = f->val;
                int vl = f->vlen;
                if (rep_key && !replaced && f->klen == (uint16_t)rep_klen &&
                    memcmp(f->key, rep_key, rep_klen) == 0) {
                    v = rep_val; vl = rep_vlen;
                    replaced = true;
                }
                if (!put_field(out, cap, &n, f->key, f->klen, v, vl)) return -1;
            }
            if (pass == 0 && rep_key && !replaced && rep_rank != 1) {
                if (!put_field(out, cap, &n, rep_key, rep_klen, rep_val, rep_vlen)) return -1;
                replaced = true;
            }
        }
        out[n] = 0;
        return n;
    }

    for (int rank = 0; rank <= 3; rank++) {
        if (skip_sig_via && rank >= 2) break;
        for (int i = 0; i < p->n; i++) {
            const xprs_field_t *f = &p->f[i];
            if (rank_of(f->key, f->klen) != rank) continue;
            const char *v = f->val;
            int vl = f->vlen;
            if (rep_key && !replaced && f->klen == (uint16_t)rep_klen &&
                memcmp(f->key, rep_key, rep_klen) == 0) {
                v = rep_val; vl = rep_vlen;
                replaced = true;
            }
            if (!put_field(out, cap, &n, f->key, f->klen, v, vl)) return -1;
        }
        /* A new field goes at the end of its own place. */
        if (rep_key && !replaced && rep_rank == rank) {
            if (!put_field(out, cap, &n, rep_key, rep_klen, rep_val, rep_vlen)) return -1;
            replaced = true;
        }
    }
    out[n] = 0;
    return n;
}

void xprs_init(xprs_t *p)
{
    p->n = 0;
    p->old_order = false;
}

/* A refused put leaves a field with no key, which encode_ex refuses. */
static bool spoil(xprs_t *p)
{
    if (p->n < 0) p->n = 0;
    xprs_field_t *f = &p->f[p->n < XPRS_MAX_FIELDS ? p->n++ : XPRS_MAX_FIELDS - 1];
    f->key = ""; f->klen = 0; f->val = ""; f->vlen = 0;
    return false;
}

bool xprs_put_n(xprs_t *p, const char *key, const char *val, int vlen)
{
    if (!val || vlen <= 0) return true;              /* nothing to say */
    int kl = key ? (int)strlen(key) : 0;
    if (!key_ok(key, kl)) return spoil(p);
    if (vlen > XPRS_MAX_WIRE) return spoil(p);
    if (rank_of(key, kl) != 1 && memchr(val, ' ', (size_t)vlen)) return spoil(p);
    if (p->n < 0 || p->n >= XPRS_MAX_FIELDS) return spoil(p);
    xprs_field_t *f = &p->f[p->n++];
    f->key = key; f->klen = (uint16_t)kl;
    f->val = val; f->vlen = (uint16_t)vlen;
    return true;
}

bool xprs_put(xprs_t *p, const char *key, const char *val)
{
    return xprs_put_n(p, key, val, val ? (int)strlen(val) : 0);
}

bool xprs_put_fields(xprs_t *p, const char *text)
{
    if (!text) return true;
    int len = (int)strlen(text), i = 0;
    while (i < len) {
        int end = i;
        while (end < len && text[end] != ' ') end++;
        if (end == i) { i++; continue; }              /* a spare space */
        int colon = i;
        while (colon < end && text[colon] != ':') colon++;
        if (colon == end || !key_ok(text + i, colon - i)) return spoil(p);
        if (colon - i == 1 && text[i] == 'm') end = len;  /* the rest is the message */
        if (colon + 1 == end) { i = end + 1; continue; }  /* empty: skipped, as a put */
        if (p->n < 0 || p->n >= XPRS_MAX_FIELDS) return spoil(p);
        xprs_field_t *f = &p->f[p->n++];
        f->key = text + i; f->klen = (uint16_t)(colon - i);
        f->val = text + colon + 1; f->vlen = (uint16_t)(end - colon - 1);
        i = end + 1;
    }
    return true;
}

int xprs_encode(const xprs_t *p, char *out, int cap)
{
    return encode_ex(p, false, NULL, NULL, out, cap);
}

void xprs_id(const xprs_t *p, char id[XPRS_ID_LEN])
{
    /* sig: and via: come out before hashing (section 5): one is applied after
     * the packet exists, the other grows at every hop, and the identity must
     * survive both. */
    char buf[XPRS_MAX_WIRE + 1];
    int n = encode_ex(p, true, NULL, NULL, buf, sizeof buf);
    if (n < 0) n = 0;                     /* cannot happen: strip only shrinks */
    uint8_t h[32];
    xprs_sha256((const uint8_t *)buf, (size_t)n, h);
    static const char *hex = "0123456789abcdef";
    for (int i = 0; i < 3; i++) {
        id[i * 2]     = hex[h[i] >> 4];
        id[i * 2 + 1] = hex[h[i] & 0xF];
    }
    id[6] = 0;
}

int xprs_signed_text(const xprs_t *p, char *out, int cap)
{
    return encode_ex(p, true, NULL, NULL, out, cap);
}

bool xprs_id_of(const char *wire, int len, char id[XPRS_ID_LEN])
{
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return false;
    xprs_id(&p, id);
    return true;
}

/* ---- transport vocabulary ------------------------------------------------ */

int xprs_urg(const xprs_t *p)
{
    int vl = 0;
    const char *v = xprs_get(p, "urg", &vl);
    if (!v) return XPRS_URG_NORMAL;
    if (vl == 3 && memcmp(v, "low", 3) == 0) return XPRS_URG_LOW;
    if (vl == 4 && memcmp(v, "high", 4) == 0) return XPRS_URG_HIGH;
    if (vl == 6 && memcmp(v, "urgent", 6) == 0) return XPRS_URG_URGENT;
    return XPRS_URG_NORMAL;   /* unknown word: skip, don't fail (rule 8) */
}

int xprs_relay_limit(const xprs_t *p)
{
    /* NINE FOR EVERYTHING since 2026-08-31, where it used to be three for
     * anything but sos and warning.
     *
     * Three hops was a sensible number for a network whose bearers reach
     * kilometres. It is the wrong one for the bearer these stations
     * actually run on: BLE5 carries tens of metres through a building, so
     * three hops is a corridor, and the whole point of a room full of
     * relays is that a packet crosses terrain nobody's radio spans alone.
     * Nine is what sos already had, and what the field length allows before
     * via: crowds out the message.
     *
     * The budget was never what kept a flood bounded -- 13.2's own-callsign
     * check is, and it is absolute: a station in via: never relays again,
     * whatever the count says. */
    (void)p;
    return 9;
}

int xprs_via_count(const xprs_t *p)
{
    int vl = 0;
    const char *v = xprs_get(p, "via", &vl);
    if (!v || vl == 0) return 0;
    /* Count non-empty comma-separated entries (xprsVia filters empties). */
    int n = 0, run = 0;
    for (int i = 0; i < vl; i++) {
        if (v[i] == ',') { if (run) n++; run = 0; }
        else run++;
    }
    if (run) n++;
    return n;
}

static char upc(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

/* Does `via:` hold the @p n-byte callsign at @p s? Callsigns arrive as slices
 * of the `relay:` value, so this takes a length rather than a C string. */
static bool via_has_n(const xprs_t *p, const char *s, int n)
{
    int vl = 0;
    const char *v = xprs_get(p, "via", &vl);
    if (!v || n <= 0) return false;
    int start = 0;
    for (int i = 0; i <= vl; i++) {
        if (i == vl || v[i] == ',') {
            if (i - start == n) {
                bool eq = true;
                for (int k = 0; k < n; k++)
                    if (upc(v[start + k]) != upc(s[k])) { eq = false; break; }
                if (eq) return true;
            }
            start = i + 1;
        }
    }
    return false;
}

bool xprs_has_relay(const xprs_t *p)
{
    int rl = 0;
    const char *r = xprs_get(p, "relay", &rl);
    return r && rl > 0;
}

/* Section 13.2.2: "The next hop is the first callsign in `relay:` that does
 * not appear in `via:`."
 *
 * Nothing is consumed and nothing is rewritten -- `relay:` is inside the
 * signature and the section 5 identifier, so a station that edited it would
 * change the packet's identity at every hop. `via:` is what advances.
 *
 * False when there is no `relay:` (the caller decides what that means), and
 * false when the list is spent: at that point nobody relays.
 */
bool xprs_relay_next_is(const xprs_t *p, const char *self)
{
    int rl = 0;
    const char *r = xprs_get(p, "relay", &rl);
    if (!r || rl <= 0 || !self || !self[0]) return false;
    int slen = (int)strlen(self);
    int start = 0;
    for (int i = 0; i <= rl; i++) {
        if (i == rl || r[i] == ',') {
            int n = i - start;
            if (n > 0 && !via_has_n(p, r + start, n)) {
                /* The first hop not yet taken. Ours only if it names us --
                 * whole and case-insensitively, suffix included (3.0.1, 3.1). */
                if (n != slen) return false;
                for (int k = 0; k < n; k++)
                    if (upc(r[start + k]) != upc(self[k])) return false;
                return true;
            }
            start = i + 1;
        }
    }
    return false;
}

/* Is every callsign in `via:` this one?
 *
 * The question a digipeater actually has is not "has anybody relayed this"
 * but "has anybody OTHER THAN THE AUTHOR relayed this" -- section 13.2.1's
 * cancel exists to stand down when somebody else got there first, and the
 * author repeating itself is the opposite signal. An empty or absent `via:`
 * answers true: there is nobody in it who is not @p self.
 */
bool xprs_via_only(const xprs_t *p, const char *self)
{
    int vl = 0;
    const char *v = xprs_get(p, "via", &vl);
    if (!v || vl <= 0) return true;
    if (!self || !self[0]) return false;
    int slen = (int)strlen(self);
    int start = 0;
    for (int i = 0; i <= vl; i++) {
        if (i == vl || v[i] == ',') {
            int n = i - start;
            if (n > 0) {
                if (n != slen) return false;
                for (int k = 0; k < n; k++)
                    if (upc(v[start + k]) != upc(self[k])) return false;
            }
            start = i + 1;
        }
    }
    return true;
}

bool xprs_via_contains(const xprs_t *p, const char *self)
{
    int vl = 0;
    const char *v = xprs_get(p, "via", &vl);
    if (!v || !self || !self[0]) return false;
    int slen = (int)strlen(self);
    int start = 0;
    for (int i = 0; i <= vl; i++) {
        if (i == vl || v[i] == ',') {
            int n = i - start;
            if (n == slen) {
                bool eq = true;
                for (int k = 0; k < n; k++)
                    if (upc(v[start + k]) != upc(self[k])) { eq = false; break; }
                if (eq) return true;
            }
            start = i + 1;
        }
    }
    return false;
}

bool xprs_scope_local(const xprs_t *p)
{
    int vl = 0;
    const char *v = xprs_get(p, "scope", &vl);
    return v && vl == 5 && memcmp(v, "local", 5) == 0;
}

xprs_reach_t xprs_reach_of_value(const char *v, int vl)
{
    if (!v || vl <= 0) return XPRS_REACH_GLOBAL;
    if (vl == 5 && memcmp(v, "local", 5) == 0) return XPRS_REACH_LOCAL;
    if (vl == 8 && memcmp(v, "regional", 8) == 0) return XPRS_REACH_REGIONAL;
    if (vl == 6 && memcmp(v, "global", 6) == 0) return XPRS_REACH_GLOBAL;
    /* Country codes (9.11.2) are uppercase and comma-separated: global by
     * class, bounded by the country, which is a position question. Any
     * lowercase word other than the three is one this station does not
     * know, and it does not pass the packet on (9.11). */
    for (int i = 0; i < vl; i++)
        if (v[i] >= 'a' && v[i] <= 'z') return XPRS_REACH_UNKNOWN;
    return XPRS_REACH_GLOBAL;
}

xprs_reach_t xprs_scope_reach(const xprs_t *p)
{
    int vl = 0;
    const char *v = xprs_get(p, "scope", &vl);
    return xprs_reach_of_value(v, v ? vl : 0);
}

xprs_reach_t xprs_scope_reach_wire(const char *wire, int len)
{
    len = wire_end(wire, len);
    static const char k[] = " scope:";
    const int kl = (int)sizeof k - 1;
    for (int i = 0; i + kl <= len; i++) {
        if (wire[i] != ' ') continue;
        if (i + 3 < len && wire[i + 1] == 'm' && wire[i + 2] == ':') break;
        if (memcmp(wire + i, k, (size_t)kl) != 0) continue;
        int s = i + kl, e = s;
        while (e < len && wire[e] != ' ') e++;
        return xprs_reach_of_value(wire + s, e - s);
    }
    return XPRS_REACH_GLOBAL;
}

const char *xprs_reach_name(xprs_reach_t r)
{
    switch (r) {
    case XPRS_REACH_LOCAL:    return "local";
    case XPRS_REACH_REGIONAL: return "regional";
    case XPRS_REACH_GLOBAL:   return "global";
    default:                  return "unknown";
    }
}

bool xprs_is_station(const char *addr, int len)
{
    if (len <= 0) return false;
    if (len >= 2 && upc(addr[0]) == 'X' && addr[1] == '5') return false;
    for (int i = 0; i < len; i++)
        if (addr[i] >= '0' && addr[i] <= '9') return true;
    return false;
}

bool xprs_is_self_generated(const char *call, int len)
{
    return call && len >= 2 && upc(call[0]) == 'X' &&
           call[1] >= '1' && call[1] <= '5';
}

bool xprs_is_foreign_call(const char *call, int len)
{
    if (!call || len != 10 || call[0] != 'M' || (call[1] != 'T' && call[1] != 'C'))
        return false;
    for (int i = 2; i < 10; i++) {
        char c = call[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

bool xprs_is_unissued(const char *call, int len)
{
    return xprs_is_self_generated(call, len) || xprs_is_foreign_call(call, len);
}

int xprs_append_via(const char *wire, int len, const char *self,
                    char *out, int cap)
{
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return -1;
    if (xprs_via_contains(&p, self)) return -1;          /* loop (13.2) */
    /* The AUTHOR is in the path too, whatever via: says: a station that
     * hears its own packet come back from a neighbour and repeats it puts a
     * third copy on every medium it has, and the bench saw exactly that --
     * f:X3GSLC out on LoRa, back on BLE as via:X54W6W, out again on the LAN
     * and ESP-NOW as via:X54W6W,X3GSLC. */
    {
        int fl = 0;
        const char *f = xprs_get(&p, "f", &fl);
        if (f && fl > 0) {
            /* Compare the base callsign, case-insensitively: X3GSLC-7 is
             * X3GSLC's own packet as much as X3GSLC is. */
            int sl = 0;
            while (self[sl] && self[sl] != '-') sl++;
            int bl = 0;
            while (bl < fl && f[bl] != '-') bl++;
            if (bl == sl) {
                int i = 0;
                while (i < sl && upc(f[i]) == upc(self[i])) i++;
                if (i == sl) return -1;                  /* our own (13.2) */
            }
        }
    }
    if (xprs_via_count(&p) >= xprs_relay_limit(&p)) return -1; /* spent (13.1) */

    /* New via value: old path + ",SELF" (uppercased), or SELF alone. A path
     * is at most 9 callsigns of <=9 chars, so 128 covers it with slack. */
    char nv[128];
    int vl = 0;
    const char *v = xprs_get(&p, "via", &vl);
    int n = 0;
    if (v && vl > 0) {
        if (vl > (int)sizeof(nv) - 2) return -1;
        memcpy(nv, v, vl); n = vl;
        nv[n++] = ',';
    }
    for (const char *s = self; *s && n < (int)sizeof(nv) - 1; s++)
        nv[n++] = upc(*s);
    nv[n] = 0;

    return encode_ex(&p, false, "via", nv, out, cap);
}

int xprs_carry(const char *wire, int len, const char *self,
               char *out, int cap)
{
    len = wire_end(wire, len);
    if (len < 0 || len + 1 > cap) return -1;
    xprs_t p;
    int vl = 0;
    if (self && self[0] && xprs_parse(wire, len, &p) &&
        !(xprs_get(&p, "via", &vl) && vl > 0)) {
        /* Unmarked: ours (xprs_append_via refuses the author), or somebody
         * else's that leaves with this station in via:. No relay budget
         * applies: the path is empty. */
        char tmp[XPRS_MAX_WIRE + 1];
        int n = xprs_append_via(wire, len, self, tmp, (int)sizeof tmp);
        if (n > 0 && n <= XPRS_MAX_WIRE && n + 1 <= cap) {
            memcpy(out, tmp, n);
            out[n] = 0;
            return n;
        }
    }
    if (out != wire) memmove(out, wire, len);
    out[len] = 0;
    return len;
}

/* ---- where a station is (15.1, 6.2.1) ------------------------------- */
const uint32_t xprs_pos_ranges_m[XPRS_POS_RANGES] = {100000, 10000, 1000, 100, 10};

int xprs_pos_decimals(uint32_t m)
{
    return m <= 10 ? 4 : m <= 100 ? 3 : m <= 1000 ? 2 : m <= 10000 ? 1 : 0;
}

uint32_t xprs_pos_range_for(uint32_t acc_m)
{
    for (int i = XPRS_POS_RANGES - 1; i >= 0; i--)
        if (xprs_pos_ranges_m[i] >= acc_m) return xprs_pos_ranges_m[i];
    return xprs_pos_ranges_m[0];
}

/* One coordinate: four decimals, the digits past [keep] barred. */
static int pos_cut(double v, int keep, char *out, int cap)
{
    char t[24];
    /* Four decimals in integers, rounded half away from zero, so the C and
     * the Dart (toStringAsFixed) write the same digits. */
    long long u = (long long)(v * 10000.0 + (v < 0 ? -0.5 : 0.5));
    long long a = u < 0 ? -u : u;
    int tl = snprintf(t, sizeof t, "%s%lld.%04lld", u < 0 ? "-" : "", a / 10000, a % 10000);
    if (tl <= 0 || tl >= (int)sizeof t) return -1;
    int dot = (int)(strchr(t, '.') - t);
    int at = keep ? dot + 1 + keep : dot;
    int bars = tl - at, n = at + bars * 3;
    if (n >= cap) return -1;
    memcpy(out, t, at);
    for (int i = 0; i < bars; i++) memcpy(out + at + i * 3, "\xE2\x96\x88", 3);
    out[n] = 0;
    return n;
}

bool xprs_pos_barred(double lat, double lon, uint32_t range_m, char *out, int cap)
{
    if (!(lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180) || cap < 4) return false;
    int keep = xprs_pos_decimals(range_m);
    int a = pos_cut(lat, keep, out, cap - 1);
    if (a < 0) return false;
    out[a] = ',';
    int b = pos_cut(lon, keep, out + a + 1, cap - a - 1);
    return b >= 0;
}
