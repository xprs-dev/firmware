/* xcarry -- see xcarry.h. */

#include "xcarry.h"
#include "xprssig.h"
#include "xprs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline bool bm_get(const uint8_t *b, uint32_t i) { return (b[i >> 3] >> (i & 7)) & 1; }
static inline void bm_set(uint8_t *b, uint32_t i)   { b[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static inline void bm_clr(uint8_t *b, uint32_t i)   { b[i >> 3] &= (uint8_t)~(1u << (i & 7)); }

static uint32_t now_ms(const xcarry_t *c) { return c->ops->now_ms(c->ops->ctx); }

/* ── reports ─────────────────────────────────────────────────────────────── */

static void report(xcarry_t *c, int code, const char *m, bool force)
{
    uint32_t t = now_ms(c);
    if (!force && c->reported_once && t - c->last_report_ms < XCARRY_REPORT_MS) return;
    c->last_report_ms = t;
    c->reported_once = true;
    if (c->ops->report) c->ops->report(c->ops->ctx, code, m);
}

static void finish(xcarry_t *c, xc_phase_t phase, int code, const char *m)
{
    c->phase = phase;
    c->final_code = code;
    snprintf(c->final_m, sizeof c->final_m, "%s", m);
    if (c->on_xprs && c->ops->set_chan) { c->ops->set_chan(c->ops->ctx, false); }
    c->on_xprs = false;
    report(c, code, m, true);
    if (c->ops->save) c->ops->save(c->ops->ctx, NULL, 0);   /* nothing to resume */
}

/* ── this transfer's share of the hour ───────────────────────────────────── */

static void roll(xcarry_t *c)
{
    uint32_t minute = now_ms(c) / 60000u;
    if (minute == c->spent_min) return;
    uint32_t gap = minute - c->spent_min;
    if (gap >= 60) memset(c->spent, 0, sizeof c->spent);
    else for (uint32_t k = 1; k <= gap; k++) c->spent[(c->spent_min + k) % 60] = 0;
    c->spent_min = minute;
}

static uint32_t hour_spent(xcarry_t *c)
{
    roll(c);
    uint32_t s = 0;
    for (int i = 0; i < 60; i++) s += c->spent[i];
    return s;
}

static uint32_t share_ms(const xcarry_t *c)
{
    uint32_t b = c->ops->hour_budget_ms ? c->ops->hour_budget_ms(c->ops->ctx) : 0;
    uint8_t div = c->job.share_div ? c->job.share_div : 2;
    return b ? b / div : 0xFFFFFFFFu;    /* an unmetered bearer: no share to keep */
}

/* May [len] bytes go now? Both limits: this transfer's share, and what the
 * bearer's ledger has left for everybody. */
static bool afford(xcarry_t *c, int len, uint32_t *air)
{
    uint32_t a = c->ops->airtime_ms ? c->ops->airtime_ms(c->ops->ctx, len) : 0;
    *air = a;
    uint32_t share = share_ms(c);
    if (share != 0xFFFFFFFFu && hour_spent(c) + a > share) return false;
    if (c->ops->ledger_free_ms && a > c->ops->ledger_free_ms(c->ops->ctx)) return false;
    return true;
}

static void charge(xcarry_t *c, uint32_t air)
{
    roll(c);
    c->spent[c->spent_min % 60] += air;
    c->air_total_ms += air;
}

/* A text wire, paced. False when it could not go now. */
static bool send_wire(xcarry_t *c, const char *w, int n)
{
    uint32_t air;
    if (!afford(c, n, &air)) { c->waiting_air = true; return false; }
    if (!c->ops->air_wire(c->ops->ctx, w, n)) { c->waiting_air = true; return false; }
    charge(c, air);
    c->waiting_air = false;
    return true;
}

/* The XBLOB-L transport: the session's send, through the same pacing. */
static int blob_send(void *ctx, const uint8_t *f, int len)
{
    xcarry_t *c = (xcarry_t *)ctx;
    uint32_t air;
    if (!afford(c, len, &air)) { c->waiting_air = true; return XBLOB_SEND_BUSY; }
    int rc = c->ops->air_frame(c->ops->ctx, f, len);
    if (rc == XBLOB_SEND_OK) { charge(c, air); c->waiting_air = false; c->done_frames++; }
    else if (rc == XBLOB_SEND_BUSY) c->waiting_air = true;
    return rc;
}
static int blob_read(void *ctx, uint32_t off, uint8_t *dst, int cap)
{
    xcarry_t *c = (xcarry_t *)ctx;
    return c->ops->image_read(c->ops->ctx, off, dst, cap);
}
static void blob_done(void *ctx, bool ok) { (void)ctx; (void)ok; }   /* read in tick */

static void blob_begin(xcarry_t *c)
{
    c->blob_ops.ctx = c;
    c->blob_ops.send = blob_send;
    c->blob_ops.block_read = blob_read;
    c->blob_ops.block_write = NULL;
    c->blob_ops.done = blob_done;
    xblob_server_start_lane(&c->blob, &c->blob_ops, c->job.sha, c->job.size, XCARRY_BLOCK,
                            c->job.sig85, XBLOB_LANE_LORA, c->job.kind,
                            c->job.kind == XBLOB_KIND_DELTA ? c->job.base8 : NULL,
                            c->job.psize, now_ms(c));
    c->blob_started = true;
    c->finished_ms = 0;
    c->phase = XCP_BLOB;
    c->phase_ms = now_ms(c);
}

/* ── the text lane (update.cpp as it is) ─────────────────────────────────── */

static int zfw_wire(xcarry_t *c, uint32_t i, char *out, int cap)
{
    uint8_t buf[XCARRY_CHUNK];
    uint32_t off = i * XCARRY_CHUNK;
    int want = XCARRY_CHUNK;
    if (off + want > c->job.size) want = (int)(c->job.size - off);
    int got = c->ops->image_read(c->ops->ctx, off, buf, want);
    if (got <= 0) return -1;
    /* The receiver pads the last chunk with 0xFF to a word; base85 wants a
     * multiple of 4. */
    int padded = (got + 3) & ~3;
    for (int k = got; k < padded; k++) buf[k] = 0xFF;
    char b85[XCARRY_CHUNK / 4 * 5 + 1];
    int bl = xprssig_b85_encode(buf, (size_t)padded, b85, sizeof b85);
    if (bl <= 0) return -1;
    b85[bl] = 0;
    char ns[24];
    snprintf(ns, sizeof ns, "%lu", (unsigned long)i);
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "command");
    xprs_put(&p, "f", c->job.owner);
    xprs_put(&p, "d", c->job.target);
    xprs_put(&p, "cmd", "zfw");
    xprs_put(&p, "n", ns);
    xprs_put(&p, "m", b85);
    return xprs_encode(&p, out, cap);
}

/* A command to the target with no chunk in it: cmd:zfwsig carries the
 * signature as its message, cmd:zfwq asks what is missing. */
static int zfw_plain(xcarry_t *c, const char *cmd, const char *m, char *out, int cap)
{
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "command");
    xprs_put(&p, "f", c->job.owner);
    xprs_put(&p, "d", c->job.target);
    xprs_put(&p, "cmd", cmd);
    xprs_put(&p, "m", m);
    return xprs_encode(&p, out, cap);
}

static void text_tick(xcarry_t *c)
{
    char w[XCARRY_WIRE_MAX + 1];
    if (c->phase == XCP_TEXT) {
        /* One chunk a tick at most: the radio and the ledger set the pace. */
        while (c->cursor < c->nchunks && !bm_get(c->missing, c->cursor)) c->cursor++;
        if (c->cursor < c->nchunks) {
            int n = zfw_wire(c, c->cursor, w, sizeof w);
            if (n <= 0 || n > XCARRY_WIRE_MAX) { finish(c, XCP_FAILED, 500, "cannot read the image"); return; }
            if (send_wire(c, w, n)) {
                /* Sent is taken as held until a zfwq answer names it again:
                 * that answer lists only the first missing ranges, so a map
                 * that kept everything "missing" would resend the whole tail
                 * on every pass. */
                bm_clr(c->missing, c->cursor);
                c->cursor++; c->sent++;
            }
            return;
        }
        if (!c->sig_sent) {
            int n = zfw_plain(c, "zfwsig", c->job.sig85, w, sizeof w);
            if (n <= 0 || !send_wire(c, w, n)) return;
            c->sig_sent = true;
        }
        c->phase = XCP_QUERY;
        c->phase_ms = 0;            /* ask at once */
        c->rounds = 0;
    }
    if (c->phase == XCP_QUERY) {
        uint32_t t = now_ms(c);
        if (c->phase_ms && t - c->phase_ms < XCARRY_ROUND_MS) return;
        if (c->phase_ms && ++c->rounds > XCARRY_ROUNDS) {
            char m[80];
            uint32_t have = 0;
            for (uint32_t i = 0; i < c->nchunks; i++) if (!bm_get(c->missing, i)) have++;
            snprintf(m, sizeof m, "%s stopped answering after %lu/%lu",
                     c->job.target, (unsigned long)have, (unsigned long)c->nchunks);
            finish(c, XCP_FAILED, 504, m);
            return;
        }
        int n = zfw_plain(c, "zfwq", NULL, w, sizeof w);
        if (n > 0 && send_wire(c, w, n)) c->phase_ms = t;
    }
}

void xcarry_parse_missing(xcarry_t *c, const char *m)
{
    /* The listed ranges are what is missing, as many as fit the answer;
     * everything before the last one named is held; what lies after it is
     * unknown and stays as our map has it. */
    uint32_t last = 0;
    bool any = false;
    uint8_t *named = c->named;
    memset(named, 0, sizeof c->named);
    const char *p = m;
    while (p && *p) {
        char *e;
        unsigned long a = strtoul(p, &e, 10);
        if (e == p) break;
        unsigned long b = a;
        if (*e == '-') { p = e + 1; b = strtoul(p, &e, 10); if (e == p) break; }
        for (unsigned long i = a; i <= b && i < c->nchunks; i++) bm_set(named, (uint32_t)i);
        if (b >= last) last = (uint32_t)b;
        any = true;
        p = (*e == ',') ? e + 1 : NULL;
    }
    if (!any) return;
    for (uint32_t i = 0; i <= last && i < c->nchunks; i++) {
        if (bm_get(named, i)) bm_set(c->missing, i); else bm_clr(c->missing, i);
    }
}

/* ── results from the target ─────────────────────────────────────────────── */

static void begin_offer(xcarry_t *c)
{
    c->phase = XCP_OFFER;
    c->phase_ms = 0;        /* air at once */
    c->rounds = 0;
}

void xcarry_on_result(xcarry_t *c, const char *r, int code, const char *m)
{
    if (!c || !c->ops || c->phase == XCP_IDLE || c->phase == XCP_DONE || c->phase == XCP_FAILED) return;
    if (!m) m = "";
    char line[96];

    if (c->phase == XCP_CHAN) {
        if (r && strcmp(r, c->job.chan_id) != 0) return;
        if (code == 200) {
            /* The target moved; follow it. */
            if (c->ops->set_chan) c->ops->set_chan(c->ops->ctx, true);
            c->on_xprs = true;
            c->job.share_div = 2;
        }
        /* Anything else (an old target refusing a command it does not know):
         * update it where it is, at a quarter of the hour. */
        else c->job.share_div = 4;
        begin_offer(c);
        return;
    }

    /* The answer to the cmd:update. */
    if (r && strcmp(r, c->job.update_id) == 0 &&
        (c->phase == XCP_OFFER || c->phase == XCP_LANE)) {
        if (code == 202) {
            if (c->phase == XCP_OFFER) {
                c->phase = XCP_LANE;
                c->phase_ms = now_ms(c);
                snprintf(line, sizeof line, "delivering to %s", c->job.target);
                report(c, 202, line, false);
            }
            return;
        }
        if (code == 200) {
            snprintf(line, sizeof line, "%s took %s: %s", c->job.target, c->job.ver, m);
            finish(c, XCP_DONE, 200, line);
            return;
        }
        snprintf(line, sizeof line, "%s refused the update: %d %s", c->job.target, code, m);
        finish(c, XCP_FAILED, code >= 400 ? code : 502, line);
        return;
    }

    /* "installing" closes the job on either lane. */
    if (code == 202 && strstr(m, "installing")) {
        snprintf(line, sizeof line, "%s took %s: %s", c->job.target, c->job.ver, m);
        finish(c, XCP_DONE, 200, line);
        return;
    }

    /* zfwq answers, text lane. */
    if (c->phase == XCP_QUERY || c->phase == XCP_TEXT) {
        if (code == 206) {
            xcarry_parse_missing(c, m);
            c->cursor = 0;
            c->rounds = 0;
            c->phase = XCP_TEXT;
        } else if (code == 200 && strstr(m, "zfwsig")) {
            c->sig_sent = false;          /* it lacks the approval: send it again */
            c->phase = XCP_TEXT;
            c->cursor = c->nchunks;
            c->rounds = 0;
        } else if (code == 500) {
            /* The whole image hashed wrong: every chunk again. */
            for (uint32_t i = 0; i < c->nchunks; i++) bm_set(c->missing, i);
            c->cursor = 0; c->sig_sent = false; c->rounds = 0;
            c->phase = XCP_TEXT;
        } else if (code == 403) {
            snprintf(line, sizeof line, "%s: approval does not verify", c->job.target);
            finish(c, XCP_FAILED, 403, line);
        }
    }
    if (c->phase == XCP_BLOB && code == 500) {
        /* The blob arrived and hashed wrong (or the patch did): again, full. */
        if (c->job.kind == XBLOB_KIND_DELTA && c->ops->use_full && c->ops->use_full(c->ops->ctx)) {
            c->job.kind = XBLOB_KIND_FULL;
            c->job.psize = c->job.size;
        }
        blob_begin(c);
    }
}

void xcarry_on_frame(xcarry_t *c, const uint8_t *f, int len)
{
    if (!c || !c->ops || len < 6 || f[0] != XBLOB_MAGIC) return;
    if (memcmp(f + 2, c->job.sha, XBLOB_TAGLEN) != 0) return;     /* not ours */
    if (c->phase == XCP_LANE || c->phase == XCP_OFFER || c->phase == XCP_QUERY || c->phase == XCP_TEXT) {
        /* START(tag): the target speaks XBLOB-L. From here on, blocks. */
        if (f[1] == XBLOB_T_START) {
            if (c->phase == XCP_OFFER) {   /* its 202 was lost, the START was not */
                char line[64];
                snprintf(line, sizeof line, "delivering to %s", c->job.target);
                report(c, 202, line, false);
            }
            blob_begin(c);
        }
        return;
    }
    if (c->phase == XCP_BLOB) xblob_rx(&c->blob, f, len, now_ms(c));
}

/* ── tick ────────────────────────────────────────────────────────────────── */

static void progress_report(xcarry_t *c)
{
    uint32_t done = 0, total = 0, air = 0, share = 0;
    xcarry_progress(c, &done, &total, &air, &share);
    char m[96];
    if (c->waiting_air) {
        snprintf(m, sizeof m, "airtime: %lu/%lus this hour, waiting", (unsigned long)(air / 1000),
                 (unsigned long)(share / 1000));
        report(c, 429, m, false);
    } else {
        snprintf(m, sizeof m, "%lu/%lu %s, air %lu/%lus this hour", (unsigned long)done,
                 (unsigned long)total, c->phase == XCP_BLOB ? "blocks" : "chunks",
                 (unsigned long)(air / 1000), (unsigned long)(share / 1000));
        report(c, 206, m, false);
    }
}

void xcarry_tick(xcarry_t *c)
{
    if (!c || !c->ops) return;
    uint32_t t = now_ms(c);
    switch (c->phase) {
    case XCP_IDLE: case XCP_DONE: case XCP_FAILED: case XCP_FETCH:
        return;
    case XCP_CHAN: {
        if (c->phase_ms && t - c->phase_ms < XCARRY_ROUND_MS) return;
        if (c->phase_ms && ++c->rounds > 3) {
            /* No answer to zchan: an old target, or not in reach. Try the
             * update on the channel it is on. */
            c->job.share_div = 4;
            begin_offer(c);
            return;
        }
        if (send_wire(c, c->job.chan_wire, (int)strlen(c->job.chan_wire))) c->phase_ms = t;
        return;
    }
    case XCP_OFFER: {
        if (c->phase_ms && t - c->phase_ms < XCARRY_ROUND_MS) return;
        uint32_t s = c->ops->now_s ? c->ops->now_s(c->ops->ctx) : 0;
        if (s && c->job.update_ts && (s > c->job.update_ts + XCARRY_WINDOW_S - 10 ||
                                      s + XCARRY_WINDOW_S < c->job.update_ts)) {
            finish(c, XCP_FAILED, 408, "the update command expired before it could be aired");
            return;
        }
        if (c->phase_ms && ++c->rounds > 3) {
            char m[64];
            snprintf(m, sizeof m, "%s did not answer cmd:update", c->job.target);
            finish(c, XCP_FAILED, 502, m);
            return;
        }
        /* The owner's command, verbatim, as our own first hop: no via:. A
         * re-air within the window is a repeat the target answers as before. */
        if (send_wire(c, c->job.update_wire, (int)strlen(c->job.update_wire))) c->phase_ms = t;
        return;
    }
    case XCP_LANE:
        if (t - c->phase_ms < XCARRY_LANE_WAIT_MS) return;
        /* No START: a target with the text receiver only. */
        c->phase = XCP_TEXT;
        c->cursor = 0;
        c->rounds = 0;
        if (c->job.kind == XBLOB_KIND_DELTA) {
            /* The text lane carries whole images only. */
            if (!c->ops->use_full || !c->ops->use_full(c->ops->ctx)) {
                finish(c, XCP_FAILED, 404, "only a delta is at hand and the target needs the full image");
                return;
            }
            c->job.kind = XBLOB_KIND_FULL;
            c->job.psize = c->job.size;
        }
        break;
    case XCP_TEXT: case XCP_QUERY:
        break;
    case XCP_BLOB:
        xblob_tick(&c->blob, t);
        xblob_tx_ready(&c->blob);
        if (xblob_server_finished(&c->blob)) {
            /* Every block is there; the target now hashes, checks the
             * approval and answers 202 "installing" (or 500). Wait for it. */
            if (!c->finished_ms) c->finished_ms = t ? t : 1;
            if (t - c->finished_ms > (uint32_t)XCARRY_ROUND_MS * XCARRY_ROUNDS)
                finish(c, XCP_FAILED, 504, "every block delivered, no word from the target");
            return;
        }
        if (xblob_dead(&c->blob) && !c->blob.finished_ok) {
            if (c->blob.fail_reason == XBLOB_FAIL_BASE && c->job.kind == XBLOB_KIND_DELTA) {
                if (c->ops->use_full && c->ops->use_full(c->ops->ctx)) {
                    c->job.kind = XBLOB_KIND_FULL;
                    c->job.psize = c->job.size;
                    report(c, 206, "the delta's base is not what runs there: sending the full image", true);
                    blob_begin(c);
                    return;
                }
                finish(c, XCP_FAILED, 404, "delta refused (base) and no full image at hand");
                return;
            }
            char m[80];
            uint32_t d = 0, n = 0;
            xblob_counts(&c->blob, &d, &n);
            snprintf(m, sizeof m, "%s stopped answering after %lu/%lu", c->job.target,
                     (unsigned long)d, (unsigned long)n);
            finish(c, XCP_FAILED, 504, m);
            return;
        }
        break;
    }
    if (c->phase == XCP_TEXT || c->phase == XCP_QUERY) text_tick(c);
    if (c->phase == XCP_TEXT || c->phase == XCP_QUERY || c->phase == XCP_BLOB) {
        progress_report(c);
        if (c->ops->save && (c->sent % 64 == 0 || c->done_frames % 64 == 0)) {
            int n = xcarry_snapshot(c, c->snap, sizeof c->snap);
            if (n > 0) c->ops->save(c->ops->ctx, c->snap, n);
        }
    }
}

/* ── start / stop / status ───────────────────────────────────────────────── */

void xcarry_start(xcarry_t *c, const xcarry_ops_t *ops, const xcarry_job_t *job, bool fetching)
{
    memset(c, 0, sizeof *c);
    c->ops = ops;
    c->job = *job;
    if (!c->job.share_div) c->job.share_div = 2;
    if (!c->job.psize) c->job.psize = c->job.size;
    c->nchunks = (c->job.size + XCARRY_CHUNK - 1) / XCARRY_CHUNK;
    for (uint32_t i = 0; i < c->nchunks && i < XCARRY_MAX_CHUNKS; i++) bm_set(c->missing, i);
    c->spent_min = now_ms(c) / 60000u;
    char m[80];
    if (fetching) {
        c->phase = XCP_FETCH;
        snprintf(m, sizeof m, "fetching %s", c->job.ver);
        report(c, 202, m, true);
        return;
    }
    snprintf(m, sizeof m, "delivering to %s", c->job.target);
    report(c, 202, m, true);
    xcarry_image_ready(c);
}

bool xcarry_image_ready(xcarry_t *c)
{
    if (!c || !c->ops) return false;
    uint32_t s = c->ops->now_s ? c->ops->now_s(c->ops->ctx) : 0;
    if (s && c->job.update_ts && s > c->job.update_ts + XCARRY_WINDOW_S - 10) {
        finish(c, XCP_FAILED, 408, "the update command expired before it could be aired");
        return false;
    }
    if (c->job.chan_wire[0]) { c->phase = XCP_CHAN; c->phase_ms = 0; c->rounds = 0; }
    else begin_offer(c);
    return true;
}

void xcarry_fetch_failed(xcarry_t *c, int code, const char *why)
{
    if (!c || !c->ops) return;
    finish(c, XCP_FAILED, code ? code : 404, why ? why : "not in the folder");
}

void xcarry_stop(xcarry_t *c, const char *why)
{
    if (!c || !c->ops || !xcarry_busy(c)) return;
    finish(c, XCP_FAILED, 410, why ? why : "stopped by the owner");
}

bool xcarry_busy(const xcarry_t *c)
{
    return c && c->ops && c->phase != XCP_IDLE && c->phase != XCP_DONE && c->phase != XCP_FAILED;
}

void xcarry_progress(const xcarry_t *c, uint32_t *done, uint32_t *total,
                     uint32_t *air_hour_ms, uint32_t *share)
{
    uint32_t d = 0, n = 0;
    if (c && c->phase == XCP_BLOB) xblob_counts(&c->blob, &d, &n);
    else if (c) {
        n = c->nchunks;
        for (uint32_t i = 0; i < c->nchunks; i++) if (!bm_get(c->missing, i)) d++;
        /* Sent this pass but not yet confirmed counts as sent. */
        if (c->phase == XCP_TEXT && c->cursor > 0) {
            d = 0;
            for (uint32_t i = 0; i < c->nchunks; i++) if (i < c->cursor || !bm_get(c->missing, i)) d++;
        }
    }
    if (done) *done = d;
    if (total) *total = n;
    if (air_hour_ms) *air_hour_ms = c ? hour_spent((xcarry_t *)c) : 0;
    if (share) *share = c ? share_ms(c) : 0;
}

/* ── persistence ─────────────────────────────────────────────────────────── */

#define SNAP_MAGIC 0x58434131u   /* "XCA1" */

int xcarry_snapshot(const xcarry_t *c, void *out, int cap)
{
    int need = 4 + 1 + (int)sizeof c->job + (int)sizeof c->missing;
    if (!c || cap < need) return -1;
    uint8_t *o = (uint8_t *)out;
    uint32_t m = SNAP_MAGIC;
    memcpy(o, &m, 4); o += 4;
    *o++ = (uint8_t)c->phase;
    memcpy(o, &c->job, sizeof c->job); o += sizeof c->job;
    memcpy(o, c->missing, sizeof c->missing);
    return need;
}

bool xcarry_resume(xcarry_t *c, const xcarry_ops_t *ops, const void *in, int len)
{
    int need = 4 + 1 + (int)sizeof(xcarry_job_t) + XCARRY_MAX_CHUNKS / 8;
    if (!in || len != need) return false;
    const uint8_t *p = (const uint8_t *)in;
    uint32_t m;
    memcpy(&m, p, 4); p += 4;
    if (m != SNAP_MAGIC) return false;
    xc_phase_t was = (xc_phase_t)*p++;
    xcarry_job_t job;
    memcpy(&job, p, sizeof job); p += sizeof job;
    memset(c, 0, sizeof *c);
    c->ops = ops;
    c->job = job;
    c->nchunks = (job.size + XCARRY_CHUNK - 1) / XCARRY_CHUNK;
    memcpy(c->missing, p, sizeof c->missing);
    c->spent_min = now_ms(c) / 60000u;
    /* The target's session is still open (6 h idle on XBLOB-L firmware,
     * 30 min on the old one): ask it what it lacks. A blob transfer starts a
     * fresh manifest pass; a receiver that holds blocks answers it with NEED. */
    if (was == XCP_BLOB) blob_begin(c);
    else { c->phase = XCP_QUERY; c->phase_ms = 0; c->sig_sent = true; }
    report(c, 202, "resumed after a restart", true);
    return true;
}
