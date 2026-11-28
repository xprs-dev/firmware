/*
 * xci.c -- see xci.h.
 */
#include "xci.h"
#include "ci_util.h"

/* The configuration keys (NVS keys: fifteen characters at most). */
#define K_TAG   "ci_tag"
#define K_FILE  "ci_file"
#define K_M     "ci_m"
#define K_TITLE "ci_title"
#define K_EFILE "ci_efile"
#define K_UNTIL "ci_until"

/* Is [label] one of the comma list [list]'s labels? */
static int has_label(const char *list, const char *label)
{
    unsigned ll = al_len(label);
    for (const char *p = list; p && *p; ) {
        const char *s = p;
        while (*p && *p != ',') p++;
        if ((unsigned)(p - s) == ll && al_starts(s, label)) return 1;
        if (*p) p++;
    }
    return 0;
}

int xci_open(const xci_point_t *pt) { return pt && has_label(pt->tag, "checkin"); }
int xci_in_person(const xci_point_t *pt) { return pt && has_label(pt->tag, "in-person"); }

int xci_event_on(const xci_point_t *pt, unsigned long long now)
{
    return pt && pt->title[0] && pt->until > now;
}

const char *xci_badge(const xci_point_t *pt, unsigned long long now)
{
    if (xci_event_on(pt, now) && pt->efile[0]) return pt->efile;
    return pt->file;
}

int xci_set_any(const xci_set_t *s)
{
    return s && (s->tag || s->file || s->m || s->title || s->until);
}

/* A tag: value: labels a-z 0-9 -, comma separated, none empty. */
static int tag_ok(const char *v)
{
    if (!v[0]) return 0;
    int run = 0;
    for (const char *p = v; *p; p++) {
        char c = *p;
        if (c == ',') { if (!run) return 0; run = 0; continue; }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return 0;
        run++;
    }
    return run > 0;
}

static void say(char *why, unsigned cap, const char *s) { if (why && cap) al_cpy(why, s, cap); }

int xci_apply(xci_point_t *pt, const xci_set_t *s, unsigned long long now,
              char *why, unsigned wcap)
{
    xci_point_t n = *pt;                  /* applied whole, or not at all */
    const unsigned max = XCI_VAL_MAX - 1;
    if (why && wcap) why[0] = 0;

    if (s->tag) {
        if (al_eq(s->tag, "none")) n.tag[0] = 0;
        else if (al_len(s->tag) > max || !tag_ok(s->tag) || !has_label(s->tag, "checkin")) {
            say(why, wcap, "tag: checkin[,<kind>][,in-person] or none");
            return 400;
        } else al_cpy(n.tag, s->tag, sizeof n.tag);
    }
    char ref[XCI_VAL_MAX] = "";
    if (s->file && !al_eq(s->file, "none")) {
        if (al_len(s->file) > max) { say(why, wcap, "file: too long"); return 400; }
        ci_ref_of(s->file, ref, sizeof ref);
        if (!ref[0]) { say(why, wcap, "file: <digest>.<ext> or none"); return 400; }
    }
    if (s->m && al_len(s->m) > max) {
        say(why, wcap, "m: at most 79 bytes");
        return 400;
    }
    unsigned long long until = 0;
    if (s->until) {
        until = al_epoch(s->until);
        if (!until) { say(why, wcap, "until: YYYY-MM-DD_HH:MM:SS"); return 400; }
    }
    char label[32] = "";
    int end_event = 0;
    if (s->title) {
        if (al_eq(s->title, "none")) end_event = 1;
        else {
            ci_label(label, sizeof label, s->title);
            if (!label[0]) { say(why, wcap, "title: a label"); return 400; }
            if (!s->until) { say(why, wcap, "title: goes with until:"); return 400; }
        }
    }

    /* Everything checks: now it is written. */
    if (s->m) al_cpy(n.m, al_eq(s->m, "none") ? "" : s->m, sizeof n.m);
    /* A file: in the same command as the event is the event's badge
     * (11.9.1), as the core's XprsCheckinSettings.merge reads it. */
    int event = s->title || s->until;
    if (label[0]) {
        al_cpy(n.title, label, sizeof n.title);
        n.efile[0] = 0;
    }
    if (s->until && n.title[0]) n.until = until;
    if (s->file) {
        if (event) al_cpy(n.efile, ref, sizeof n.efile);
        else       al_cpy(n.file, ref, sizeof n.file);
    }
    if (end_event || (n.title[0] && n.until <= now)) {
        n.title[0] = 0;
        n.efile[0] = 0;
        n.until = 0;
    }
    *pt = n;
    return 200;
}

int xci_state(const xci_point_t *pt, unsigned long long now,
              char *out, unsigned cap)
{
    out[0] = 0;
    al_cat(out, "tag:", cap);
    al_cat(out, pt->tag[0] ? pt->tag : "none", cap);
    if (pt->file[0]) {
        al_cat(out, " file:", cap);
        al_cat(out, pt->file, cap);
    }
    if (xci_event_on(pt, now)) {
        char u[24];
        al_stamp(u, sizeof u, pt->until);
        al_cat(out, " title:", cap);
        al_cat(out, pt->title, cap);
        al_cat(out, " until:", cap);
        al_cat(out, u, cap);
    }
    return (int)al_len(out);
}

void xci_load(xci_point_t *pt, xci_get_fn get)
{
    for (unsigned i = 0; i < sizeof *pt; i++) ((char *)pt)[i] = 0;
    al_cpy(pt->tag, get(K_TAG, ""), sizeof pt->tag);
    al_cpy(pt->file, get(K_FILE, ""), sizeof pt->file);
    al_cpy(pt->m, get(K_M, ""), sizeof pt->m);
    al_cpy(pt->title, get(K_TITLE, ""), sizeof pt->title);
    al_cpy(pt->efile, get(K_EFILE, ""), sizeof pt->efile);
    unsigned long long u = 0;
    for (const char *p = get(K_UNTIL, ""); *p >= '0' && *p <= '9'; p++)
        u = u * 10 + (unsigned long long)(*p - '0');
    pt->until = u;
}

void xci_save(const xci_point_t *pt, xci_put_fn put)
{
    char u[24] = "";
    if (pt->until) al_cat_u(u, pt->until, sizeof u);
    put(K_TAG, pt->tag);
    put(K_FILE, pt->file);
    put(K_M, pt->m);
    put(K_TITLE, pt->title);
    put(K_EFILE, pt->efile);
    put(K_UNTIL, u);
}

int xci_announce(char *out, unsigned cap, const char *me,
                 const xci_point_t *pt, unsigned long long now,
                 const char *pos, int closing)
{
    if (!wst_pos_ok(pos)) return -1;
    int n = ci_build_point(out, cap, me, now, pos,
                           now + (closing ? XCI_POINT_CLOSE_S : XCI_POINT_FOR_S),
                           "", "", "");
    if (n < 0) return -1;
    /* The owner's other labels (the kind of place, in-person) follow
     * checkin on tag:, as they were set: the announcement says what the
     * owner set (11.9.1). ci_build_point wrote "tag:checkin" alone. */
    char extra[XCI_VAL_MAX] = "";
    for (const char *p = pt->tag; *p; ) {
        const char *s = p;
        while (*p && *p != ',') p++;
        unsigned l = (unsigned)(p - s);
        if (l && !(l == 7 && al_starts(s, "checkin")) &&
            al_len(extra) + l + 1 < sizeof extra) {
            unsigned e = al_len(extra);
            extra[e++] = ',';
            for (unsigned i = 0; i < l; i++) extra[e++] = s[i];
            extra[e] = 0;
        }
        if (*p) p++;
    }
    unsigned el = al_len(extra);
    if (el && (unsigned)n + el <= CI_WIRE_UNSIGNED && (unsigned)n + el + 1 < cap) {
        const char *at = 0;
        for (const char *q = out; *q; q++)
            if (al_starts(q, " tag:checkin") && (q[12] == ' ' || !q[12])) { at = q + 12; break; }
        if (at) {
            unsigned off = (unsigned)(at - out);
            for (int i = n; i >= (int)off; i--) out[i + el] = out[i];
            for (unsigned i = 0; i < el; i++) out[off + i] = extra[i];
            n += (int)el;
        }
    }
    /* The badge after the place and the labels: a point is a place and a
     * kind of place first, and one packet does not always hold all three
     * with a 47-character reference (11.9.1: the visitor fetches the
     * picture by hash; the certificate names it either way). */
    char ref[XCI_VAL_MAX];
    ci_ref_of(pt->file, ref, sizeof ref);
    if (ref[0] && (unsigned)n + 6 + al_len(ref) <= CI_WIRE_UNSIGNED &&
        (unsigned)n + 6 + al_len(ref) + 1 < cap) {
        al_cat(out, " file:", cap);
        al_cat(out, ref, cap);
        n = (int)al_len(out);
    }
    /* The welcome, last and cut to the room one signed packet leaves: a
     * board airs one packet, not parts, and m: is the field that bends. */
    if (!closing && pt->m[0] && (unsigned)n + 4 <= CI_WIRE_UNSIGNED) {
        unsigned room = CI_WIRE_UNSIGNED - (unsigned)n - 3, ml = al_len(pt->m);
        if (ml > room) {
            ml = room;
            /* At a word, so a cut welcome reads as a shorter one; a
             * single word that does not fit is left out, not halved. */
            while (ml && pt->m[ml] != ' ') ml--;
            while (ml && pt->m[ml - 1] == ' ') ml--;
        }
        if (ml && (unsigned)n + 3 + ml + 1 < cap) {
            al_cat(out, " m:", cap);
            unsigned o = al_len(out);
            for (unsigned i = 0; i < ml; i++) out[o + i] = pt->m[i];
            out[o + ml] = 0;
            n = (int)(o + ml);
        }
    }
    return n;
}

/* ── the book ─────────────────────────────────────────────────────────── */
int xci_book_today(const xci_book_t *bk, const char *call, unsigned long long day)
{
    for (unsigned i = 0; bk && i < XCI_SEEN_N; i++)
        if (bk->seen[i].call[0] && bk->seen[i].day == day && al_eq(bk->seen[i].call, call))
            return 1;
    return 0;
}

const char *xci_book_cert(const xci_book_t *bk, const char *id, int *len)
{
    for (unsigned i = 0; bk && id && id[0] && i < XCI_CERT_N; i++)
        if (bk->cert[i].len > 0 && al_eq(bk->cert[i].id, id)) {
            if (len) *len = bk->cert[i].len;
            return bk->cert[i].wire;
        }
    return 0;
}

void xci_book_note(xci_book_t *bk, const char *id, const char *call,
                   unsigned long long day, const char *wire, int len)
{
    if (!bk) return;
    unsigned s = bk->seen_w++ % XCI_SEEN_N;
    al_cpy(bk->seen[s].call, call, sizeof bk->seen[s].call);
    bk->seen[s].day = day;
    if (len <= 0 || len >= (int)sizeof bk->cert[0].wire) return;
    unsigned c = bk->cert_w++ % XCI_CERT_N;
    al_cpy(bk->cert[c].id, id, sizeof bk->cert[c].id);
    for (int i = 0; i < len; i++) bk->cert[c].wire[i] = wire[i];
    bk->cert[c].wire[len] = 0;
    bk->cert[c].len = len;
}

/* ── one ask ──────────────────────────────────────────────────────────── */
static int is_local_bearer(const char *b)
{
    return al_eq(b, "ble") || al_eq(b, "lan") || al_eq(b, "espnow") || al_eq(b, "wifi");
}

int xci_answer(const xci_point_t *pt, const xci_book_t *bk,
               const xci_heard_t *h, unsigned long long now, int tz_min,
               const char *me, const char *pos,
               char *out, unsigned cap, int *len, int *again)
{
    *again = 0;
    *len = 0;
    if (!xci_open(pt) || !h->id || !h->id[0] || !h->from || !h->from[0]) return -1;
    if (!me || !me[0] || al_eq(h->from, me) || cap < CI_WIRE_MAX + 1) return -1;

    /* The same ask again (the courier repeats until answered): the same
     * certificate, byte for byte, so it collapses at the asker. */
    int cl = 0;
    const char *c = xci_book_cert(bk, h->id, &cl);
    if (c) {
        for (int i = 0; i < cl; i++) out[i] = c[i];
        out[cl] = 0;
        *len = cl;
        *again = 1;
        return CI_OK;
    }
    if (!now) return -1;                  /* no clock: a certificate dates itself */

    /* The ask as the wapp's core would have reported it (ci_read_ask). In
     * range is 11.9.1's rule: heard directly, never carried, and on a local
     * bearer when it says scope:local. */
    ci_ask_t a;
    for (unsigned i = 0; i < sizeof a; i++) ((char *)&a)[i] = 0;
    al_cpy(a.id, h->id, sizeof a.id);
    al_cpy(a.from, h->from, sizeof a.from);
    al_cpy(a.cmd, "checkin", sizeof a.cmd);
    al_cpy(a.scope, h->scope ? h->scope : "", sizeof a.scope);
    al_cpy(a.bearer, h->bearer ? h->bearer : "", sizeof a.bearer);
    al_cpy(a.via, h->via ? h->via : "", sizeof a.via);
    al_cpy(a.sig, h->sig == XCI_SIG_OK ? "verified" : h->sig == XCI_SIG_UNKNOWN ? "unverified"
                : h->sig == XCI_SIG_BAD ? "forged" : "unsigned", sizeof a.sig);
    a.rssi = h->rssi;
    a.for_us = 1;
    a.ts = al_epoch(h->ts ? h->ts : "");
    a.in_range = !a.via[0] &&
                 (al_eq(a.scope, "local") ? is_local_bearer(a.bearer)
                                          : al_eq(a.scope, "regional"));

    unsigned long long day = ci_day(now, tz_min);
    ci_rules_t rules = { xci_in_person(pt) };
    int code = ci_decide(&a, &rules, now, xci_book_today(bk, a.from, day));
    if (code == CI_WAIT) return -1;
    const char *title = xci_event_on(pt, now) ? pt->title : "";
    if (code == CI_OK && !wst_pos_ok(pos ? pos : "")) code = CI_NO_PLACE;
    int n = ci_build_result(out, cap, me, &a, now, code, xci_badge(pt, now),
                            title, pos ? pos : "");
    if (n < 0) return -1;
    *len = n;
    return code;
}
