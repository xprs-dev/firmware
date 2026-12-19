/* See xfw.h. */
#include "xfw.h"
#include "xprs.h"
#include "xprsid.h"
#include "xprs_folder.h"
#include "rns_link.h"
#include "rns_resource.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* ── cadence ─────────────────────────────────────────────────────────── */
#define ASK_FIRST_S      120u          /* after boot */
#define ASK_EVERY_S      (6u * 3600u)
#define ASK_UNANSWERED_S (10u * 60u)   /* the archiver said nothing: ask again (it may have been rebooting) */
#define ASK_UNANSWERED_N 3u            /* ...this many times before settling into ASK_EVERY_S */
#define ASK_JITTER_S     600u
#define ASK_WINDOW_DAYS  30u
#define CMD_WAIT_S       45u           /* a 202 for our cmd:file */
#define LINK_WAIT_S      20u           /* an LRPROOF */
#define LINK_TRIES       3
#define STALL_S          4u            /* no part: ask again */
#define DEAD_S           90u           /* no byte despite the asking: the link is gone */
#define RESUME_MAX       8             /* fresh links onto the same transfer (GET_RANGE from where it stopped) */
#define FETCH_MAX_S      (60u * 60u)   /* the whole transfer, resumes included */
#define FAIL_HOLD_S      (6u * 3600u)  /* a digest that failed is left alone */
#define PARKED_MAX       8

typedef enum { ST_IDLE, ST_ASKED, ST_SETTLING, ST_LINKING, ST_GETTING, ST_FINISHING } state_t;
#define SETTLE_S 5u   /* between opening the slot (which quiesces the station) and the link */

static xfw_cfg_t s_cfg;
static bool s_on;
static char s_pub_call[XPRS_CALL_LEN_MAX];
static uint8_t s_key[32];
static bool s_have_key;

#define XFW_VIA_MAX 3                    /* holders kept from via: */
/* Who is asked, in order: the publisher, the via: holders, the station
 * that replayed it, any archive (holder_at). */
#define XFW_HOLDERS (2 + XFW_VIA_MAX + 1)

/* What the publisher said: the newest image for this board and channel. */
static struct {
    bool used;
    xfolder_entry_t e;
    xfolder_image_t img;
    char from[XPRS_CALL_LEN_MAX];       /* who replayed it: a holder */
    /* The stations that aired it, from its `via:` (4.9, outside the
     * signature): a mirror re-airs the publisher's description with its
     * own name there, so these are the ones that hold the bytes. A phone
     * or a server that mirrors the firmware is found this way; the
     * archives keep the description but often not the image. */
    char via[XFW_VIA_MAX][XPRS_CALL_LEN_MAX];
} s_best;

/* An errand for another station (xfw_errand): a digest, and where its bytes go. */
static struct {
    bool open;
    uint8_t sha[32];
    const xfw_errand_sink_t *sink;
    uint32_t since_s;
} s_err;
#define ERRAND_MAX_S (2u * 3600u)

/* Digests that failed, and when: not tried again for FAIL_HOLD_S. */
static struct { uint8_t sha[32]; uint32_t at_s; } s_failed[3];
static int s_failed_n;

/* Wires parked by xfw_on_wire for xfw_poll (the verify is a curve op). */
/* [PARKED_MAX], claimed at the first park: 2 KB that a board with no
 * archiver publishing firmware never needs. */
static struct { char w[XPRS_MAX_WIRE + 1]; int len; bool used; } *s_parked;

/* The fetch under way. */
static struct {
    state_t  state;
    char     holder[XPRS_CALL_LEN_MAX];
    char     ask_id[XPRS_ID_LEN];
    uint32_t at_s, started_s, last_part_s, last_progress_s;
    int      link_tries;
    rns_link_t link;
    rns_res_t *res;
    bool     sink_open;
    uint32_t got;
    bool     resume;        /* the next link continues this transfer */
    bool     deferred;      /* this attempt ends for a reason of ours: keep the image, try later */
    int      resumes;
    char     why[48];
} s_f;

static uint32_t s_next_ask_s, s_asks, s_fetches, s_installs, s_fails;
static uint32_t s_asked_at_s, s_heard_at_s;   /* the last folder ask; the last publisher's description that verified */
static uint32_t s_unanswered;                 /* asks in a row with no description back */
static int s_try;                         /* which holder is being asked */
static uint32_t s_retry_s;                /* nobody to ask: try again then */
static bool     s_round_asked, s_round_429; /* this round cost a holder an ask; one said 429 */
#define ROUND_ASKED_S   (10u * 60u)       /* a round that asked and got nothing: next in */
#define ROUND_429_S     (35u * 60u)       /* a holder is over budget (2 asks an hour for a stranger) */
static char s_last[160];

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    snprintf(s_last, sizeof s_last, "%s", line);
    if (s_cfg.say) s_cfg.say(line);
}

static void lock(void)   { if (s_cfg.lock) s_cfg.lock(); }
static void unlock(void) { if (s_cfg.unlock) s_cfg.unlock(); }

/* ── the publisher's callsign ────────────────────────────────────────── */

/* X1 + the first four characters of the key's npub: the derived callsign
 * (XPRS.md 2, 6.1.3), as xauth_call_matches_npub reads it. */
void xfw_publisher_call(const uint8_t key[32], char out[XPRS_CALL_LEN_MAX])
{
    static const char cs[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";
    out[0] = 'X'; out[1] = '1';
    uint32_t acc = 0;
    int bits = 0, o = 2, i = 0;
    while (o < 6) {
        acc = (acc << 8) | key[i++];
        bits += 8;
        while (bits >= 5 && o < 6) {
            bits -= 5;
            char c = cs[(acc >> bits) & 31];
            out[o++] = (char)(c >= 'a' && c <= 'z' ? c - 32 : c);
        }
    }
    out[6] = 0;
}

/* Callsign equality up to a suffix or the end of the field (a space). */
static bool call_end(char c) { return c == 0 || c == '-' || c == ' '; }
static bool same_call(const char *a, const char *b)
{
    while (!call_end(*a) && !call_end(*b)) {
        char x = *a, y = *b;
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y) return false;
        a++; b++;
    }
    return call_end(*a) && call_end(*b);
}

/* ── start ───────────────────────────────────────────────────────────── */

void xfw_start(const xfw_cfg_t *cfg)
{
    s_cfg = *cfg;
    s_on = true;
    s_have_key = s_cfg.publisher_key && s_cfg.publisher_key(s_key);
    if (s_have_key) xfw_publisher_call(s_key, s_pub_call);
    uint32_t now = s_cfg.now_s();
    s_next_ask_s = now + ASK_FIRST_S + (uint32_t)(rand() % (ASK_JITTER_S / 4 + 1));
    memset(&s_f, 0, sizeof s_f);
    say("fwfetch: %s, publisher %s, channel %s, board %s",
        s_cfg.enabled && s_cfg.enabled() ? "on" : "off",
        s_have_key ? s_pub_call : "(no fwkey)",
        s_cfg.channel ? s_cfg.channel() : "?", s_cfg.board ? s_cfg.board : "?");
}

/* ── wires ───────────────────────────────────────────────────────────── */

void xfw_on_wire(const xprs_t *p, const char *wire, int len)
{
    if (!s_on || !p || !wire || len <= 0 || len > XPRS_MAX_WIRE) return;
    /* Cheap tests only here: the type and who it is from or for. */
    char type[8];
    xprs_type(p, type, sizeof type);
    if (strcmp(type, "file") == 0) {
        /* The publisher's, and about THIS board: a release airs a
         * description per board in one burst, and parking space is for
         * the one that matters. */
        if (!s_have_key || !s_cfg.board) return;
        char f[XPRS_CALL_LEN_MAX];
        if (!xprs_get_str(p, "f", f, sizeof f) || !same_call(f, s_pub_call)) return;
        int nl = 0;
        const char *nm = xprs_get(p, "name", &nl);
        if (!nm) return;
        int bl = (int)strlen(s_cfg.board);
        /* An errand wants another board's description, whichever it is:
         * the digest decides, in consider(). */
        if (!s_err.open && (nl <= bl || strncmp(nm, s_cfg.board, (size_t)bl) != 0 || nm[bl] != '-')) return;
    } else if (strcmp(type, "result") == 0) {
        if (s_f.state != ST_ASKED) return;
        int rl = 0, il = (int)strlen(s_f.ask_id);
        const char *r = xprs_get(p, "r", &rl);
        if (!r || rl < il || strncmp(r, s_f.ask_id, (size_t)il) != 0) return;
    } else {
        return;
    }
    lock();
    if (!s_parked) s_parked = calloc(PARKED_MAX, sizeof *s_parked);
    for (int i = 0; s_parked && i < PARKED_MAX; i++) {
        if (s_parked[i].used) continue;
        memcpy(s_parked[i].w, wire, (size_t)len);
        s_parked[i].w[len] = 0;
        s_parked[i].len = len;
        s_parked[i].used = true;
        break;
    }
    unlock();
}

static bool failed_recently(const uint8_t sha[32], uint32_t now)
{
    for (int i = 0; i < s_failed_n; i++)
        if (memcmp(s_failed[i].sha, sha, 32) == 0 && now - s_failed[i].at_s < FAIL_HOLD_S)
            return true;
    return false;
}

static void note_failed(const uint8_t sha[32], uint32_t now)
{
    int k = s_failed_n < 3 ? s_failed_n++ : 0;
    memcpy(s_failed[k].sha, sha, 32);
    s_failed[k].at_s = now;
}

/* Add the stations in [p]'s `via:` to the image's holders, first hop
 * first (the mirror that put it on the air), skipping ourselves, names
 * already listed and what does not fit. */
static void note_via(const xprs_t *p)
{
    int n = 0;
    const char *v = xprs_get(p, "via", &n);
    while (v && n > 0) {
        int k = 0;
        while (k < n && v[k] != ',') k++;
        char c[XPRS_CALL_LEN_MAX];
        if (k > 0 && k < (int)sizeof c) {
            memcpy(c, v, (size_t)k);
            c[k] = 0;
            bool skip = (s_cfg.self && same_call(c, s_cfg.self)) || same_call(c, s_pub_call);
            int free_at = -1;
            for (int i = 0; i < XFW_VIA_MAX && !skip; i++) {
                if (!s_best.via[i][0]) { if (free_at < 0) free_at = i; }
                else if (same_call(s_best.via[i], c)) skip = true;
            }
            if (!skip && free_at >= 0) snprintf(s_best.via[free_at], sizeof s_best.via[free_at], "%s", c);
        }
        v += k; n -= k;
        if (n > 0) { v++; n--; }
    }
}

/* A description from the publisher: is it a better image for us? */
static void consider(const xprs_t *p, const char *from, uint32_t now)
{
    if (!xprsid_verify(p, s_key)) { say("fwfetch: a t:file as %s did not verify", s_pub_call); return; }
    s_heard_at_s = now;                      /* the folder reached us, whatever it holds for this board */
    xfolder_entry_t e;
    if (!xfolder_desc_member(p, &e)) return;
    if (s_err.open) {
        /* The errand's digest, whatever board and channel it is for. */
        if (memcmp(e.sha, s_err.sha, 32) != 0) return;
        xfolder_image_t img;
        if (!xfolder_image_of(e.name, &img)) return;
        if (!s_best.used || memcmp(s_best.e.sha, e.sha, 32) != 0) memset(s_best.via, 0, sizeof s_best.via);
        s_best.used = true;
        s_best.e = e;
        s_best.img = img;
        snprintf(s_best.from, sizeof s_best.from, "%s", from ? from : "");
        note_via(p);
        s_retry_s = 0;
        say("fwfetch: errand: %s %s found (%u bytes)", img.board, img.version, (unsigned)e.size);
        return;
    }
    char tag[16] = "";
    xprs_get_str(p, "tag", tag, sizeof tag);
    const char *chan = s_cfg.channel ? s_cfg.channel() : "stable";
    if (strcasecmp(tag, chan) != 0) return;
    xfolder_image_t img;
    const char *running = s_cfg.running_version ? s_cfg.running_version() : "";
    if (!xfolder_newer_for(&e, s_cfg.board, running, &img)) return;
    if (failed_recently(e.sha, now)) return;
    /* The same image heard again from another mirror: one more holder. */
    if (s_best.used && memcmp(s_best.e.sha, e.sha, 32) == 0) { note_via(p); return; }
    if (s_best.used && xfolder_version_cmp(img.version, s_best.img.version) <= 0) return;
    memset(s_best.via, 0, sizeof s_best.via);
    s_best.used = true;
    s_best.e = e;
    s_best.img = img;
    snprintf(s_best.from, sizeof s_best.from, "%s", from ? from : "");
    note_via(p);
    say("fwfetch: %s %s is published (%u bytes), running %s",
        img.board, img.version, (unsigned)e.size, running);
}

/* The sink: this station's OTA slot, or an errand's. */
static bool sk_begin(void)
{
    if (s_err.open) return s_err.sink->begin(s_best.img.board, s_best.img.version, s_best.e.size, s_best.e.sha);
    return s_cfg.sink_begin(s_best.img.version, s_best.e.size, s_best.e.sha);
}
static bool sk_write(const uint8_t *d, size_t n) { return s_err.open ? s_err.sink->write(d, n) : s_cfg.sink_write(d, n); }
static bool sk_finish(void) { return s_err.open ? s_err.sink->finish() : s_cfg.sink_finish(); }
static void sk_abort(void)
{
    if (s_err.open) { if (s_err.sink->abort) s_err.sink->abort(); }
    else if (s_cfg.sink_abort) s_cfg.sink_abort();
}
static void errand_end(const char *why)
{
    if (!s_err.open) return;
    const xfw_errand_sink_t *sk = s_err.sink;
    memset(&s_err, 0, sizeof s_err);
    s_best.used = false;
    if (why && sk && sk->failed) sk->failed(why);
}

static void reset_fetch(const char *why)
{
    if (s_f.res) { rns_res_free(s_f.res); s_f.res = NULL; }
    if (s_f.sink_open) sk_abort();
    memset(&s_f, 0, sizeof s_f);
    if (why) snprintf(s_f.why, sizeof s_f.why, "%s", why);
}

static void fetch_failed(const char *why, uint32_t now)
{
    if (s_err.open) {
        /* An errand is not this station's update: nothing is held against
         * the digest, the asker is told, and our own cadence resumes. */
        say("fwfetch: errand failed: %s", why);
        reset_fetch(why);
        s_try = 0;
        errand_end(why);
        return;
    }
    s_try = 0;
    s_round_asked = s_round_429 = false;
    say("fwfetch: %s failed: %s", s_best.used ? s_best.img.version : "?", why);
    if (s_best.used) note_failed(s_best.e.sha, now);
    s_best.used = false;
    s_fails++;
    reset_fetch(why);
}

/* ── the sink, as the resource sees it ───────────────────────────────── */

static bool sink_write(const uint8_t *d, size_t len, void *ctx)
{
    (void)ctx;
    if (!s_f.sink_open) return false;
    if (!sk_write(d, len)) return false;
    s_f.got += (uint32_t)len;
    s_f.last_part_s = s_f.last_progress_s = s_cfg.now_s();
    return true;
}

static void sink_done(bool ok, const char *why, void *ctx)
{
    (void)ctx;
    if (!ok) { snprintf(s_f.why, sizeof s_f.why, "resource: %s", why); s_f.state = ST_FINISHING; return; }
    s_f.state = ST_FINISHING;
    s_f.why[0] = 0;
}

static void send_pkt(const uint8_t *pkt, size_t len, void *ctx)
{
    (void)ctx;
    if (s_cfg.send_packet) s_cfg.send_packet(pkt, len);
}

/* ── the fetch ───────────────────────────────────────────────────────── */

/* True when an ask went out; false when there was nobody to ask yet (the
 * uplink or its peers are not up), which is asked again in a minute rather
 * than next period. */
static bool ask_publisher(void)
{
    char arch[XPRS_CALL_LEN_MAX];
    if (!s_cfg.pick_archiver || !s_cfg.pick_archiver(arch, sizeof arch)) {
        say("fwfetch: no archiver to ask for %s's folder yet", s_pub_call);
        return false;
    }
    uint32_t ep = s_cfg.epoch_s ? s_cfg.epoch_s() : 0;
    if (!ep) return false;                  /* a signed ask needs a time */
    char ts[24], since[24];
    time_t t = (time_t)ep, ts0 = (time_t)(ep - ASK_WINDOW_DAYS * 86400u);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    strftime(ts, sizeof ts, "%Y-%m-%d_%H:%M:%S", &tmv);
    gmtime_r(&ts0, &tmv);
    strftime(since, sizeof since, "%Y-%m-%d_%H:%M:%S", &tmv);
    char w[XPRS_MAX_WIRE + 1];
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "command");
    xprs_put(&p, "f", s_cfg.self);
    xprs_put(&p, "d", arch);
    xprs_put(&p, "ts", ts);
    xprs_put(&p, "cmd", "history");
    xprs_put(&p, "kind", "file");
    xprs_put(&p, "only", s_pub_call);
    xprs_put(&p, "since", since);
    int n = xprs_encode(&p, w, sizeof w);
    if (n <= 0) return false;
    n = s_cfg.sign(w, n, (int)sizeof w);
    if (n <= 0 || !s_cfg.send_to(arch, w, n)) return false;
    s_asks++;
    snprintf(s_best.from, sizeof s_best.from, "%s", arch);
    say("fwfetch: asked %s for %s's firmware folder", arch, s_pub_call);
    return true;
}

/* Who to ask for the bytes, in order: the publisher itself when it can be
 * addressed (whoever published the folder holds its files, 12.9.2), then
 * the stations that aired the description (its `via:`: a phone, desktop
 * or server mirroring the firmware), then the archiver that replayed it,
 * then any archiver. One try each; a refusal moves to the next, so an
 * archiver that keeps the description but not the image does not end the
 * fetch. Before the via: holders (2026-12-19) a board heard the release
 * from the phone next to it and could not name that phone as a holder. */
static bool holder_at(int i, char *out, size_t cap)
{
    const char *c = NULL;
    char arch[XPRS_CALL_LEN_MAX];
    if (i == 0) c = s_pub_call;
    else if (i <= XFW_VIA_MAX) c = s_best.via[i - 1][0] ? s_best.via[i - 1] : NULL;
    else if (i == XFW_VIA_MAX + 1) c = s_best.from[0] ? s_best.from : NULL;
    else if (i == XFW_VIA_MAX + 2 && s_cfg.pick_archiver && s_cfg.pick_archiver(arch, sizeof arch)) c = arch;
    if (!c || !c[0]) return false;
    /* The same station twice in the list is tried once. */
    for (int k = 0; k < i; k++) {
        char prev[XPRS_CALL_LEN_MAX];
        if (holder_at(k, prev, sizeof prev) && same_call(prev, c)) return false;
    }
    if (!s_cfg.peer_route(c, NULL, NULL, NULL, NULL)) {
        if (s_cfg.want) s_cfg.want(c);      /* next time it may be */
        return false;
    }
    snprintf(out, cap, "%s", c);
    return true;
}

static void start_fetch(uint32_t now)
{
    char hbuf[XPRS_CALL_LEN_MAX];
    const char *holder = NULL;
    while (s_try < XFW_HOLDERS) {
        if (holder_at(s_try, hbuf, sizeof hbuf)) { holder = hbuf; break; }
        s_try++;
    }
    if (!holder) {
        /* Nobody addressable yet is not a failed image: the route may come
         * with the next announce. Try again in a minute, keep the digest.
         * A round that did ask somebody and got nothing waits longer: every
         * ask spends that holder's budget for us (31.2), and a 429 means
         * it is spent for a while. */
        uint32_t wait = s_round_429 ? ROUND_429_S : s_round_asked ? ROUND_ASKED_S : 60;
        say("fwfetch: nobody %sto fetch %s from; again in %us",
            s_round_asked ? "else " : "addressable yet ", s_best.img.version, (unsigned)wait);
        s_try = 0;
        s_round_asked = s_round_429 = false;
        s_retry_s = now + wait;
        return;
    }
    uint32_t ep = s_cfg.epoch_s ? s_cfg.epoch_s() : 0;
    if (!ep) return;
    char ts[24];
    time_t t = (time_t)ep;
    struct tm tmv;
    gmtime_r(&t, &tmv);
    strftime(ts, sizeof ts, "%Y-%m-%d_%H:%M:%S", &tmv);
    char w[XPRS_MAX_WIRE + 1];
    int n;
    /* The reference is the digest as base64url, the form a sender emits. */
    char ref[48];
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    {
        uint32_t acc = 0; int bits = 0, o = 0;
        for (int i = 0; i < 32; i++) {
            acc = (acc << 8) | s_best.e.sha[i]; bits += 8;
            while (bits >= 6) { bits -= 6; ref[o++] = b64[(acc >> bits) & 63]; }
        }
        if (bits) ref[o++] = b64[(acc << (6 - bits)) & 63];
        ref[o] = 0;
    }
    char file[56];
    snprintf(file, sizeof file, "%s.bin", ref);
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "command");
    xprs_put(&p, "f", s_cfg.self);
    xprs_put(&p, "d", holder);
    xprs_put(&p, "ts", ts);
    xprs_put(&p, "cmd", "file");
    xprs_put(&p, "file", file);
    n = xprs_encode(&p, w, sizeof w);
    if (n <= 0) return;
    n = s_cfg.sign(w, n, (int)sizeof w);
    if (n <= 0) return;
    if (!xprs_parse(w, n, &p)) return;
    memset(&s_f, 0, sizeof s_f);
    xprs_id(&p, s_f.ask_id);
    snprintf(s_f.holder, sizeof s_f.holder, "%s", holder);
    if (!s_cfg.send_to(holder, w, n)) { say("fwfetch: could not ask %s for the image", holder); memset(&s_f, 0, sizeof s_f); return; }
    s_f.state = ST_ASKED;
    s_f.at_s = s_f.started_s = now;
    s_fetches++;
    s_round_asked = true;
    say("fwfetch: asked %s for %s %s (%u bytes)", holder, s_best.img.board,
        s_best.img.version, (unsigned)s_best.e.size);
}

static void open_link(uint32_t now)
{
    uint8_t dest[RNS_HASH_LEN], pub[RNS_PUB_LEN], hop[RNS_HASH_LEN];
    bool have_hop = false;
    if (!s_cfg.peer_route(s_f.holder, dest, pub, hop, &have_hop)) {
        fetch_failed("holder has no files route", now);
        return;
    }
    rns_link_init(&s_f.link, dest, pub, have_hop ? hop : NULL);
    uint8_t pkt[RNS_MTU];
    int n = rns_link_request(&s_f.link, pkt, sizeof pkt);
    if (n <= 0 || !s_cfg.send_packet(pkt, (size_t)n)) { fetch_failed("link request not sent", now); return; }
    s_f.state = ST_LINKING;
    s_f.at_s = now;
    s_f.link_tries++;
}

static void on_result(const xprs_t *p, uint32_t now)
{
    char code[8] = "", m[64] = "";
    xprs_get_str(p, "code", code, sizeof code);
    xprs_get_str(p, "m", m, sizeof m);
    int c = atoi(code);
    if (c == 202) {
        /* The slot first, and the link only once the station has settled:
         * opening the slot quiesces the station (the hotspot comes down,
         * storage pauses), and on the C3 that bounced the hub socket a
         * second later -- under a link that had just come up, so the
         * GET_FILE went into a dead socket and the link died with it. A
         * resumed transfer has its slot and goes straight to the link. */
        if (s_f.resume) { open_link(now); return; }
        if (!sk_begin()) {
            fetch_failed("no slot for the image", now);
            return;
        }
        s_f.sink_open = true;
        s_f.state = ST_SETTLING;
        s_f.at_s = now;
        return;
    }
    if (c == 429) s_round_429 = true;
    say("fwfetch: %s answered cmd:file with %d%s%.40s", s_f.holder, c, m[0] ? " " : "", m);
    reset_fetch(NULL);
    s_try++;
    if (s_try < XFW_HOLDERS) { start_fetch(now); return; }
    s_try = 0;
    fetch_failed("every holder refused", now);
}

void xfw_on_link_packet(const rns_packet_t *p)
{
    if (!s_on) return;
    lock();
    if (s_f.state == ST_LINKING) {
        if (rns_link_owns(&s_f.link, p) && p->packet_type == RNS_PACKET_PROOF &&
            p->context == RNS_CTX_LRPROOF) {
            uint8_t pkt[RNS_MTU];
            int n = rns_link_proof(&s_f.link, p, pkt, sizeof pkt);
            if (n > 0 && s_cfg.send_packet(pkt, (size_t)n)) {
                /* The sink first, so a slot that cannot be opened costs no
                 * transfer; then GET_FILE. A resumed transfer keeps the sink
                 * it has and asks for the rest: GET_RANGE from the byte it
                 * stopped at (the files protocol's 0x06), which the holder
                 * serves as a resource like any other. */
                if (!s_f.sink_open && !sk_begin()) {
                    snprintf(s_f.why, sizeof s_f.why, "no slot for the image");
                    s_f.state = ST_FINISHING;
                } else {
                    s_f.sink_open = true;
                    rns_res_sink_t sk = { sink_write, sink_done, NULL };
                    s_f.res = rns_res_new(&s_f.link, &sk);
                    uint8_t get[45];
                    size_t gl;
                    if (s_f.resume) {
                        uint32_t off = s_f.got, rest = s_best.e.size - s_f.got;
                        get[0] = 0x06; memcpy(get + 1, s_best.e.sha, 32);
                        memset(get + 33, 0, 4);
                        get[37] = (uint8_t)(off >> 24); get[38] = (uint8_t)(off >> 16);
                        get[39] = (uint8_t)(off >> 8);  get[40] = (uint8_t)off;
                        get[41] = (uint8_t)(rest >> 24); get[42] = (uint8_t)(rest >> 16);
                        get[43] = (uint8_t)(rest >> 8);  get[44] = (uint8_t)rest;
                        gl = 45;
                        s_f.resume = false;
                    } else {
                        get[0] = 0x01; memcpy(get + 1, s_best.e.sha, 32);
                        gl = 33;
                    }
                    n = rns_link_encrypt(&s_f.link, RNS_CTX_NONE, get, gl, pkt, sizeof pkt);
                    if (n > 0 && s_f.res && s_cfg.send_packet(pkt, (size_t)n)) {
                        s_f.state = ST_GETTING;
                        s_f.at_s = s_f.last_part_s = s_f.last_progress_s = s_cfg.now_s();
                    } else {
                        /* Both are the station's moment, not the image's:
                         * no heap for the receiver (the C3, with 16 KB free
                         * and nothing contiguous), or the hub socket gone.
                         * Deferred, not failed: the digest is not held
                         * against for six hours. */
                        snprintf(s_f.why, sizeof s_f.why, "%s", !s_f.res ? "no memory for the receiver" : "GET_FILE not sent");
                        s_f.deferred = true;
                        s_f.state = ST_FINISHING;
                    }
                }
            }
        }
    } else if (s_f.state == ST_GETTING && s_f.res && rns_link_owns(&s_f.link, p)) {
        if (p->context == RNS_CTX_NONE && p->packet_type == RNS_PACKET_DATA) {
            uint8_t plain[64];
            int pn = rns_link_decrypt(&s_f.link, p, plain, sizeof plain);
            if (pn > 0 && plain[0] == 0x81) {
                snprintf(s_f.why, sizeof s_f.why, "holder does not have it");
                s_f.state = ST_FINISHING;
            }
        } else {
            rns_res_feed(s_f.res, p, send_pkt, NULL);
        }
    }
    unlock();
}

/* ── the cadence ─────────────────────────────────────────────────────── */

void xfw_poll(void)
{
    if (!s_on) return;
    lock();
    /* Read AFTER the lock: the link task may have moved the fetch's marks
     * past a clock read taken while waiting for it, and an unsigned
     * difference then wraps to "ninety seconds ago" (seen 2026-10-25: a
     * transfer declared dead three seconds in). */
    uint32_t now = s_cfg.now_s();

    /* Parked wires: descriptions and the answer to our ask. */
    for (int i = 0; s_parked && i < PARKED_MAX; i++) {
        if (!s_parked[i].used) continue;
        s_parked[i].used = false;
        xprs_t p;
        if (!xprs_parse(s_parked[i].w, s_parked[i].len, &p)) continue;
        char type[8], from[XPRS_CALL_LEN_MAX] = "";
        xprs_type(&p, type, sizeof type);
        xprs_get_str(&p, "f", from, sizeof from);
        if (strcmp(type, "file") == 0) consider(&p, s_best.from[0] ? s_best.from : from, now);
        else if (strcmp(type, "result") == 0 && s_f.state == ST_ASKED &&
                 same_call(from, s_f.holder)) on_result(&p, now);
    }

    bool enabled = s_cfg.enabled && s_cfg.enabled() && s_have_key;
    if (s_err.open) {
        /* The owner asked for it: fwauto does not decide, the key does. */
        enabled = s_have_key;
        if (now - s_err.since_s > ERRAND_MAX_S && s_f.state == ST_IDLE) {
            errand_end("the publisher's folder did not name that image");
        }
    }
    switch (s_f.state) {
    case ST_IDLE:
        if (enabled && now >= s_next_ask_s && !(s_cfg.busy && s_cfg.busy())) {
            /* An ask the archiver never answered (it was rebooting, as the
             * bench T-Deck was, installing its own update, the moment the
             * C3 asked it) is retried in ten minutes a few times, not in
             * six hours; an answered one, or a folder with nothing for this
             * board, settles into the long cadence. */
            bool unanswered = s_asked_at_s && s_heard_at_s < s_asked_at_s;
            s_unanswered = unanswered ? s_unanswered + 1 : 0;
            if (ask_publisher()) {
                s_asked_at_s = now;
                s_next_ask_s = (unanswered || !s_heard_at_s) && s_unanswered < ASK_UNANSWERED_N
                    ? now + ASK_UNANSWERED_S
                    : now + ASK_EVERY_S + (uint32_t)(rand() % (ASK_JITTER_S + 1));
            } else {
                s_next_ask_s = now + 60;
            }
        }
        if (enabled && s_best.used && now >= s_retry_s && !(s_cfg.busy && s_cfg.busy()))
            start_fetch(now);
        break;
    case ST_ASKED:
        if (now - s_f.at_s > CMD_WAIT_S) {
            say("fwfetch: %s did not answer cmd:file", s_f.holder);
            reset_fetch(NULL);
            if (++s_try < XFW_HOLDERS) start_fetch(now);
            else { s_try = 0; fetch_failed("no answer to cmd:file", now); }
        }
        break;
    case ST_SETTLING:
        if (now - s_f.at_s >= SETTLE_S) open_link(now);
        break;
    case ST_LINKING:
        if (now - s_f.at_s > LINK_WAIT_S) {
            if (s_f.link_tries < LINK_TRIES) open_link(now);
            else fetch_failed("no link to the holder", now);
        }
        break;
    case ST_GETTING:
        if (now - s_f.started_s > FETCH_MAX_S) { snprintf(s_f.why, sizeof s_f.why, "transfer took too long"); s_f.state = ST_FINISHING; break; }
        /* Asking again every few seconds recovers a lost part; asking for a
         * minute and a half with nothing back means the link is dead under
         * us (a hub between re-routed, the holder closed it as stale: seen
         * 2026-10-25 at 1.60 of 1.69 MB) and no amount of asking brings it
         * back. Drop it and ask the next holder from the start. */
        if (s_f.res && now > s_f.last_progress_s && now - s_f.last_progress_s >= DEAD_S) {
            if (s_f.got > 0 && s_f.got < s_best.e.size && s_f.resumes < RESUME_MAX &&
                s_cfg.peer_route(s_f.holder, NULL, NULL, NULL, NULL)) {
                /* The bytes so far are in the sink and the holder is still
                 * routable: a fresh link, and the rest from here. The link
                 * under a long transfer dies every ten minutes or so on a
                 * hub path (2026-10-25: twice at 1.2 and 1.6 MB of 1.69). */
                say("fwfetch: nothing from %s for %us; resuming at %u bytes on a fresh link (%d)",
                    s_f.holder, (unsigned)DEAD_S, (unsigned)s_f.got, s_f.resumes + 1);
                rns_res_free(s_f.res);
                s_f.res = NULL;
                s_f.resume = true;
                s_f.resumes++;
                s_f.link_tries = 0;
                open_link(now);
                break;
            }
            say("fwfetch: nothing from %s for %us at %u bytes; starting over",
                s_f.holder, (unsigned)DEAD_S, (unsigned)s_f.got);
            reset_fetch(NULL);
            if (++s_try < XFW_HOLDERS) start_fetch(now);
            else { s_try = 0; fetch_failed("the holder stopped answering", now); }
            break;
        }
        if (s_f.res && now > s_f.last_part_s && now - s_f.last_part_s >= STALL_S) {
            s_f.last_part_s = now;
            rns_res_retry(s_f.res, send_pkt, NULL);
        }
        break;
    case ST_FINISHING:
        if (s_f.why[0] && s_f.deferred) {
            say("fwfetch: %s deferred: %s; again in %u min", s_best.img.version, s_f.why,
                (unsigned)(ROUND_ASKED_S / 60));
            reset_fetch(s_f.why);
            s_try = 0;
            s_retry_s = now + ROUND_ASKED_S;
            break;
        }
        if (s_f.why[0]) { fetch_failed(s_f.why, now); break; }
        if (s_err.open) {
            say("fwfetch: errand: %s %s arrived (%u bytes)", s_best.img.board,
                s_best.img.version, (unsigned)s_f.got);
            if (s_f.res) { rns_res_free(s_f.res); s_f.res = NULL; }
            bool ok = sk_finish();
            s_f.sink_open = false;
            if (!ok) { fetch_failed("the image did not check", now); break; }
            reset_fetch(NULL);
            errand_end(NULL);
            break;
        }
        say("fwfetch: %s %s arrived (%u bytes), installing", s_best.img.board,
            s_best.img.version, (unsigned)s_f.got);
        if (s_f.res) { rns_res_free(s_f.res); s_f.res = NULL; }
        s_installs++;
        {
            bool ok = s_cfg.sink_finish();       /* restarts the station when it succeeds */
            s_f.sink_open = false;
            if (!ok) fetch_failed("install refused", now);
            else reset_fetch(NULL);
        }
        break;
    }
    unlock();
}

bool xfw_errand(const uint8_t sha[32], const xfw_errand_sink_t *sink)
{
    if (!s_on || !sink || !sha) return false;
    lock();
    bool ok = !s_err.open && s_f.state == ST_IDLE && s_have_key;
    if (ok) {
        memset(&s_err, 0, sizeof s_err);
        s_err.open = true;
        memcpy(s_err.sha, sha, 32);
        s_err.sink = sink;
        s_err.since_s = s_cfg.now_s();
        s_best.used = false;               /* our own candidate waits */
        s_next_ask_s = s_err.since_s;      /* ask the folder now */
        s_retry_s = 0;
        s_try = 0;
        say("fwfetch: errand for an image of another station");
    }
    unlock();
    return ok;
}

bool xfw_errand_active(void) { return s_err.open; }

const char *xfw_state(char *buf, size_t cap)
{
    static const char *names[] = { "idle", "asked", "settling", "linking", "getting", "finishing" };
    char st[120] = "";
    if (s_f.res) rns_res_state(s_f.res, st, sizeof st);
    snprintf(buf, cap, "%s publisher=%s chan=%s best=%s state=%s%s%s got=%u asks=%u fetches=%u installs=%u fails=%u last=%s",
             s_on && s_cfg.enabled && s_cfg.enabled() ? "on" : "off",
             s_have_key ? s_pub_call : "-", s_cfg.channel ? s_cfg.channel() : "-",
             s_best.used ? s_best.img.version : "-", names[s_f.state],
             st[0] ? " " : "", st, (unsigned)s_f.got,
             (unsigned)s_asks, (unsigned)s_fetches, (unsigned)s_installs, (unsigned)s_fails, s_last);
    return buf;
}
