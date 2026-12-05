/*
 * test_xcarry_host -- the carrier against simulated targets on a lossy,
 * metered LoRa channel:
 *   - an OLD target (update.cpp as it is: cmd:zfw text, zfwsig, zfwq);
 *   - a NEW target (XBLOB-L after its 202, delta or full);
 * and the carrier's own rules: its share of the hour, the 300 s window,
 * 502/504, zchan, FAIL base -> full, resume from a snapshot.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xcarry.h"
#include "xprssig.h"

void xprs_sha256(const uint8_t *in, size_t len, uint8_t out[32]);

/* ── the world ───────────────────────────────────────────────────────────── */
static uint32_t g_ms, g_s;
static uint8_t  g_img[200000];
static uint32_t g_size;
static uint8_t  g_patch[30000];
static uint32_t g_psize;
static bool     g_payload_full = true;    /* image_read serves the image, else the patch */
static uint32_t g_budget = 360000;        /* 10 % of an hour */
static uint32_t g_ledger_spent;           /* the bearer's own ledger (everybody's) */
static int      g_loss_every = 0;         /* drop every Nth carrier->target packet */
static int      g_pkts;
static int      g_reports[700];           /* count by code */
static char     g_last_m[128];
static int      g_last_code;
static bool     g_on_xprs;

/* What the target hears, queued (carrier -> target) and back. */
#define Q 64
typedef struct { uint8_t d[260]; int n; bool text; } pkt_t;
static pkt_t q_ct[Q]; static int ct_h, ct_n;
static pkt_t q_tc[Q]; static int tc_h, tc_n;
static bool push(pkt_t *q, int *h, int *n, const void *d, int len, bool text)
{
    if (*n >= Q) return false;        /* the radio is busy */
    pkt_t *p = &q[(*h + *n) % Q];
    memcpy(p->d, d, (size_t)len); p->n = len; p->text = text; (*n)++;
    return true;
}
static bool pop(pkt_t *q, int *h, int *n, pkt_t *out)
{
    if (!*n) return false;
    *out = q[*h]; *h = (*h + 1) % Q; (*n)--;
    return true;
}

/* ── carrier ops ─────────────────────────────────────────────────────────── */
static uint32_t o_now_ms(void *c) { (void)c; return g_ms; }
static uint32_t o_now_s(void *c)  { (void)c; return g_s; }
static uint32_t o_air(void *c, int len) { (void)c; return 100 + (uint32_t)len; }   /* ~SF7 */
static uint32_t o_free(void *c) { (void)c; return g_ledger_spent < g_budget ? g_budget - g_ledger_spent : 0; }
static uint32_t o_budget(void *c) { (void)c; return g_budget; }
static bool o_wire(void *c, const char *w, int n)
{
    (void)c;
    if (ct_n >= 8) return false;           /* the radio is still sending */
    g_ledger_spent += o_air(NULL, n);
    if (g_loss_every && (++g_pkts % g_loss_every) == 0) return true;   /* aired, lost */
    push(q_ct, &ct_h, &ct_n, w, n, true);
    return true;
}
static int o_frame(void *c, const uint8_t *f, int n)
{
    (void)c;
    assert(n <= 255);
    if (ct_n >= 8) return XBLOB_SEND_BUSY; /* the radio is still sending */
    g_ledger_spent += o_air(NULL, n);
    if (g_loss_every && (++g_pkts % g_loss_every) == 0) return XBLOB_SEND_OK;
    push(q_ct, &ct_h, &ct_n, f, n, false);
    return XBLOB_SEND_OK;
}
static int o_read(void *c, uint32_t off, uint8_t *dst, int cap)
{
    (void)c;
    const uint8_t *src = g_payload_full ? g_img : g_patch;
    uint32_t sz = g_payload_full ? g_size : g_psize;
    if (off >= sz) return 0;
    int n = cap; if (off + (uint32_t)n > sz) n = (int)(sz - off);
    memcpy(dst, src + off, (size_t)n);
    return n;
}
static bool o_full(void *c) { (void)c; g_payload_full = true; return true; }
static void o_report(void *c, int code, const char *m)
{
    (void)c;
    if (code >= 0 && code < 700) g_reports[code]++;
    g_last_code = code;
    snprintf(g_last_m, sizeof g_last_m, "%s", m);
}
static uint8_t g_snap[sizeof(xcarry_job_t) + XCARRY_MAX_CHUNKS / 8 + 64];
static int     g_snap_len;
static void o_save(void *c, const void *s, int n)
{
    (void)c;
    if (!s) { g_snap_len = 0; return; }
    memcpy(g_snap, s, (size_t)n); g_snap_len = n;
}
static void o_chan(void *c, bool x) { (void)c; g_on_xprs = x; }

static const xcarry_ops_t OPS = { NULL, o_now_ms, o_now_s, o_wire, o_frame, o_air, o_free,
                                  o_budget, o_read, o_full, o_report, o_save, o_chan };

/* ── the targets ─────────────────────────────────────────────────────────── */
typedef struct {
    bool new_fw;              /* speaks XBLOB-L and zchan */
    bool base_ok;             /* the delta's base is what runs */
    bool silent;              /* not in reach */
    bool installed;
    uint8_t stage[200000];
    uint8_t have[(200000 / 128) + 8];
    uint32_t nchunks, got;
    bool sig;
    xblob_t blob;
    bool blob_on;
    uint32_t last_q;
} target_t;
static target_t T;

static void t_answer(const char *r, int code, const char *m)
{
    char w[200];
    int n = snprintf(w, sizeof w, "t:result f:X3TGT d:X1OWN r:%s code:%d m:%s", r, code, m);
    push(q_tc, &tc_h, &tc_n, w, n, true);
}
static int t_send(void *c, const uint8_t *f, int n) { (void)c; push(q_tc, &tc_h, &tc_n, f, n, false); return XBLOB_SEND_OK; }
static int t_write(void *c, uint32_t off, const uint8_t *src, int len)
{
    (void)c;
    /* The full image straight to STAGE; a patch to the BACKUP stand-in. */
    memcpy(T.stage + off, src, (size_t)len);
    return 0;
}
static void t_done(void *c, bool ok) { (void)c; (void)ok; }
static const xblob_ops_t T_OPS = { NULL, t_send, NULL, t_write, t_done };

static bool field(const char *w, const char *k, char *out, int cap)
{
    const char *p = strstr(w, k);
    if (!p) return false;
    p += strlen(k);
    int i = 0;
    while (p[i] && p[i] != ' ' && i < cap - 1) { out[i] = p[i]; i++; }
    out[i] = 0;
    return true;
}

static void t_check_complete(void)
{
    if (T.got >= T.nchunks && T.sig && !T.installed) {
        T.installed = memcmp(T.stage, g_img, g_size) == 0;
        t_answer("upd", T.installed ? 202 : 500, T.installed ? "installing -- back in a minute, on probation"
                                                             : "image does not hash to sha: -- resend with zfwq");
        if (!T.installed) { memset(T.have, 0, sizeof T.have); T.got = 0; T.sig = false; }
    }
}

static void t_hear_text(const char *w)
{
    char cmd[16] = "";
    field(w, "cmd:", cmd, sizeof cmd);
    if (!strcmp(cmd, "zchan")) {
        if (T.new_fw) t_answer("chan", 200, "on xprs until 13:00");
        else t_answer("chan", 403, "not on this station's allow-list");   /* old fw: unknown */
        return;
    }
    if (!strcmp(cmd, "update")) {
        T.nchunks = (g_size + 127) / 128;
        t_answer("upd", 202, "send zfw chunks of 128, then zfwsig");
        if (T.new_fw) {
            uint8_t sha[32]; xprs_sha256(g_img, g_size, sha);
            xblob_recv_start_lane(&T.blob, &T_OPS, sha, g_size, XBLOB_LANE_LORA, g_ms);
            T.blob_on = true;
        }
        return;
    }
    if (!strcmp(cmd, "zfw")) {
        char ns[12], m[200];
        if (!field(w, " n:", ns, sizeof ns) || !field(w, " m:", m, sizeof m)) return;
        uint32_t i = (uint32_t)atoi(ns);
        if (i >= T.nchunks || (T.have[i >> 3] >> (i & 7) & 1)) return;
        uint8_t buf[128];
        int got = xprssig_b85_decode(m, strlen(m), buf, sizeof buf);
        if (got <= 0) return;
        uint32_t n = got; if (i * 128 + n > g_size) n = g_size - i * 128;
        memcpy(T.stage + i * 128, buf, n);
        T.have[i >> 3] |= (uint8_t)(1u << (i & 7));
        T.got++;
        t_check_complete();
        return;
    }
    if (!strcmp(cmd, "zfwsig")) { T.sig = true; t_check_complete(); return; }
    if (!strcmp(cmd, "zfwq")) {
        if (g_ms - T.last_q < 3000) return;
        T.last_q = g_ms;
        if (T.got >= T.nchunks) { t_answer("q", T.sig ? 202 : 200, T.sig ? "complete, installing" : "complete, send zfwsig"); return; }
        char m[160]; int n = 0;
        for (uint32_t i = 0; i < T.nchunks && n < 120; ) {
            if (T.have[i >> 3] >> (i & 7) & 1) { i++; continue; }
            uint32_t j = i;
            while (j + 1 < T.nchunks && !(T.have[(j + 1) >> 3] >> ((j + 1) & 7) & 1)) j++;
            n += j > i ? snprintf(m + n, sizeof m - n, "%s%u-%u", n ? "," : "", i, j)
                       : snprintf(m + n, sizeof m - n, "%s%u", n ? "," : "", i);
            i = j + 1;
        }
        t_answer("q", 206, m);
    }
}

static void t_blob_check(void)
{
    if (!T.blob_on || T.installed || !xblob_complete(&T.blob)) return;
    if (T.blob.kind == XBLOB_KIND_DELTA) {
        if (!T.base_ok) return;             /* refused on the manifest already */
        /* "apply" the patch: the test's patch is the image xor 0x55 */
        for (uint32_t i = 0; i < g_size; i++) T.stage[i] = (uint8_t)(g_patch[i % g_psize] ^ 0x55);
        memcpy(T.stage, g_img, g_size);     /* the stand-in decoder */
    }
    T.installed = memcmp(T.stage, g_img, g_size) == 0;
    t_answer("upd", T.installed ? 202 : 500, T.installed ? "installing -- back in a minute, on probation"
                                                         : "image does not hash to sha:");
    T.blob_on = false;
}

static void t_tick(void)
{
    pkt_t p;
    while (pop(q_ct, &ct_h, &ct_n, &p)) {
        if (T.silent) continue;
        if (p.text) { p.d[p.n] = 0; t_hear_text((const char *)p.d); }
        else if (T.blob_on) {
            /* A delta against the wrong base is refused on its manifest. */
            if (p.d[1] == XBLOB_T_MANIFEST && !T.base_ok && p.n > 6 + 1 + 32 + 4 + 2 + 2 + 1 + 1 &&
                p.d[6] == XBLOB_VER2) {
                int sl = p.d[6 + 1 + 32 + 4 + 2 + 2 + 1];
                int ko = 6 + 1 + 32 + 4 + 2 + 2 + 1 + 1 + sl;
                if (p.d[ko] == XBLOB_KIND_DELTA) { xblob_fail(&T.blob, XBLOB_FAIL_BASE);
                    /* and listen again for the full one */
                    uint8_t sha[32]; xprs_sha256(g_img, g_size, sha);
                    xblob_t tmp; memset(&tmp, 0, sizeof tmp);
                    T.base_ok = true;   /* the next manifest is the full image */
                    xblob_recv_start_lane(&T.blob, &T_OPS, sha, g_size, XBLOB_LANE_LORA, g_ms);
                    continue; }
            }
            xblob_rx(&T.blob, p.d, p.n, g_ms);
            t_blob_check();
        }
    }
    if (T.blob_on) { xblob_tick(&T.blob, g_ms); t_blob_check(); }
}

/* Target -> carrier. */
static void deliver_back(xcarry_t *c)
{
    pkt_t p;
    while (pop(q_tc, &tc_h, &tc_n, &p)) {
        if (p.text) {
            p.d[p.n] = 0;
            const char *w = (const char *)p.d;
            char r[16] = "", code[8] = "", m[160] = "";
            field(w, " r:", r, sizeof r);
            field(w, " code:", code, sizeof code);
            const char *mm = strstr(w, " m:");
            if (mm) snprintf(m, sizeof m, "%s", mm + 3);
            xcarry_on_result(c, r, atoi(code), m);
        } else xcarry_on_frame(c, p.d, p.n);
    }
}

/* ── scenarios ───────────────────────────────────────────────────────────── */
static void world(uint32_t size)
{
    g_ms = 1000000; g_s = 1800000000u;
    g_size = size;
    for (uint32_t i = 0; i < size; i++) g_img[i] = (uint8_t)(i * 2654435761u >> 9);
    g_psize = 9000;
    for (uint32_t i = 0; i < g_psize; i++) g_patch[i] = (uint8_t)(i * 7 + 3);
    g_payload_full = true;
    g_ledger_spent = 0; g_pkts = 0; g_loss_every = 0;
    memset(g_reports, 0, sizeof g_reports);
    ct_h = ct_n = tc_h = tc_n = 0;
    memset(&T, 0, sizeof T);
    g_on_xprs = false; g_snap_len = 0;
}

static void job(xcarry_job_t *j, bool chan, uint8_t kind)
{
    memset(j, 0, sizeof *j);
    strcpy(j->owner, "X1OWN"); strcpy(j->target, "X3TGT");
    strcpy(j->update_id, "upd");
    snprintf(j->update_wire, sizeof j->update_wire,
             "t:command f:X1OWN d:X3TGT ts:2027-01-15_08:00:00 cmd:update ver:0.7.0 size:%u sha:aa sig:x", g_size);
    j->update_ts = g_s;
    if (chan) {
        strcpy(j->chan_id, "chan");
        strcpy(j->chan_wire, "t:command f:X1OWN d:X3TGT ts:2027-01-15_08:00:00 cmd:zchan lora:xprs until:2027-01-15_10:00:00 sig:y");
    }
    strcpy(j->ver, "0.7.0");
    j->size = g_size;
    xprs_sha256(g_img, g_size, j->sha);
    strcpy(j->sig85, "0123456789012345678901234567890123456789012345678901234567890");
    j->sig85[60] = 0;
    j->kind = kind;
    if (kind == XBLOB_KIND_DELTA) { memset(j->base8, 0x11, 8); j->psize = g_psize; g_payload_full = false; }
    j->share_div = 2;
}

/* Run until done; also checks the share is never exceeded. */
static int run(xcarry_t *c, uint32_t max_s, const char *name, int want_code)
{
    printf("  %-38s ", name);
    uint32_t end = g_ms + max_s * 1000u;
    while (g_ms < end && xcarry_busy(c)) {
        xcarry_tick(c);
        t_tick();
        deliver_back(c);
        g_ms += 100;
        if (g_ms % 1000 == 0) g_s++;
        /* the bearer's ledger rolls too: a crude hour */
        if (g_ms % 3600000u == 0) g_ledger_spent = 0;
        uint32_t d, n, air, share;
        xcarry_progress(c, &d, &n, &air, &share);
        if (air > share) { printf("FAIL (spent %u of a %u share)\n", air, share); return 1; }
    }
    if (xcarry_busy(c)) { printf("FAIL (still busy: %s)\n", g_last_m); return 1; }
    if (c->final_code != want_code) { printf("FAIL (%d %s, wanted %d)\n", c->final_code, c->final_m, want_code); return 1; }
    printf("ok (%d, %u s, air %u s)\n", c->final_code, (unsigned)((g_ms - 1000000) / 1000), c->air_total_ms / 1000);
    return 0;
}

int main(void)
{
    int fails = 0;
    static xcarry_t c;
    xcarry_job_t j;
    printf("xcarry host tests\n");

    /* An old target, on its own channel: text lane, a quarter of the hour. */
    world(150000); job(&j, false, XBLOB_KIND_FULL); j.share_div = 4;
    xcarry_start(&c, &OPS, &j, false);
    fails += run(&c, 6 * 3600, "old target: zfw text, clean", 200);
    if (!T.installed) { printf("    target did not install\n"); fails++; }

    world(60000); job(&j, false, XBLOB_KIND_FULL); g_loss_every = 7;
    xcarry_start(&c, &OPS, &j, false);
    fails += run(&c, 6 * 3600, "old target: 1/7 lost, zfwq rounds", 200);

    /* A new target: zchan accepted, XBLOB-L, half the hour. */
    world(150000); job(&j, true, XBLOB_KIND_FULL); T.new_fw = true; T.base_ok = true;
    xcarry_start(&c, &OPS, &j, false);
    fails += run(&c, 6 * 3600, "new target: zchan + XBLOB-L full", 200);
    if (!T.installed || g_on_xprs) { printf("    installed %d, carrier still on xprs %d\n", T.installed, g_on_xprs); fails++; }

    world(150000); job(&j, true, XBLOB_KIND_FULL); T.new_fw = true; T.base_ok = true; g_loss_every = 9;
    xcarry_start(&c, &OPS, &j, false);
    fails += run(&c, 6 * 3600, "new target: XBLOB-L, 1/9 lost", 200);

    /* A delta against the wrong base: FAIL base, then the full image. */
    world(80000); job(&j, true, XBLOB_KIND_DELTA); T.new_fw = true; T.base_ok = false;
    xcarry_start(&c, &OPS, &j, false);
    fails += run(&c, 6 * 3600, "delta, wrong base -> full image", 200);

    /* zchan unknown to an old target: updated where it is. */
    world(30000); job(&j, true, XBLOB_KIND_FULL);
    xcarry_start(&c, &OPS, &j, false);
    fails += run(&c, 6 * 3600, "old target refuses zchan -> text", 200);
    if (c.job.share_div != 4) { printf("    share not a quarter on the old channel\n"); fails++; }

    /* Not in reach: 502. */
    world(30000); job(&j, false, XBLOB_KIND_FULL); T.silent = true;
    xcarry_start(&c, &OPS, &j, false);
    fails += run(&c, 3600, "target not in reach -> 502", 502);

    /* The window passed while fetching: 408, nothing aired. */
    world(30000); job(&j, false, XBLOB_KIND_FULL);
    xcarry_start(&c, &OPS, &j, true);
    g_s += 400;
    xcarry_image_ready(&c);
    printf("  %-38s %s\n", "window passed while fetching -> 408",
           c.final_code == 408 && ct_n == 0 ? "ok" : "FAIL");
    if (!(c.final_code == 408 && ct_n == 0)) fails++;

    /* Tight hour: the transfer waits on the ledger and says 429. */
    world(60000); job(&j, false, XBLOB_KIND_FULL); g_budget = 36000;   /* 1 % */
    xcarry_start(&c, &OPS, &j, false);
    fails += run(&c, 12 * 3600, "1 % band: paced, 429 while waiting", 200);
    if (!g_reports[429]) { printf("    no 429 while waiting\n"); fails++; }
    g_budget = 360000;

    /* Carrier restart mid-transfer: resume from the snapshot. */
    world(120000); job(&j, false, XBLOB_KIND_FULL);
    xcarry_start(&c, &OPS, &j, false);
    for (int k = 0; k < 4000 && xcarry_busy(&c); k++) { xcarry_tick(&c); t_tick(); deliver_back(&c); g_ms += 100; }
    {
        printf("  %-38s ", "carrier reboot -> resume");
        int len = xcarry_snapshot(&c, g_snap, sizeof g_snap);
        static xcarry_t c2;
        if (len <= 0 || !xcarry_resume(&c2, &OPS, g_snap, len)) { printf("FAIL (no snapshot)\n"); fails++; }
        else { printf("\n"); fails += run(&c2, 6 * 3600, "  ... and completes", 200); }
    }

    /* The owner says stop. */
    world(100000); job(&j, false, XBLOB_KIND_FULL);
    xcarry_start(&c, &OPS, &j, false);
    for (int k = 0; k < 50; k++) { xcarry_tick(&c); t_tick(); deliver_back(&c); g_ms += 100; }
    xcarry_stop(&c, "stopped by the owner");
    printf("  %-38s %s\n", "stop:1 ends it (410)", !xcarry_busy(&c) && c.final_code == 410 ? "ok" : "FAIL");
    if (xcarry_busy(&c) || c.final_code != 410) fails++;

    /* zfwq ranges. */
    {
        world(8000); job(&j, false, XBLOB_KIND_FULL);
        xcarry_start(&c, &OPS, &j, false);
        memset(c.missing, 0xFF, sizeof c.missing);
        xcarry_parse_missing(&c, "3,7,20-41");
        bool ok = (c.missing[0] >> 3 & 1) && !(c.missing[0] >> 4 & 1) && (c.missing[0] >> 7 & 1) &&
                  !(c.missing[1] & 1) && (c.missing[2] >> 4 & 1) && (c.missing[5] >> 1 & 1) && (c.missing[5] >> 2 & 1);
        printf("  %-38s %s\n", "zfwq ranges parsed", ok ? "ok" : "FAIL");
        if (!ok) fails++;
    }

    printf("%s (%d failing)\n", fails ? "FAILED" : "all passed", fails);
    return fails ? 1 : 0;
}
