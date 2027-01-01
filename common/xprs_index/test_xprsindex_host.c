/*
 * Host test for the XPRS index. Runs on a temp directory instead of a card, so
 * the record layout, the two derived indexes, the eviction of what must not be
 * served and the recovery path are all testable without hardware.
 *
 * Build + run:  ./test_xprsindex_host.sh
 */
#include <stdio.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "xprsindex.h"
#include "xprs.h"

static int g_fail = 0;
/* The store converts ts: to epoch internally; the test needs the same number. */
static uint32_t xi_expect_ts(const char *str)
{
    int Y,M,D,h,m,sec;
    if (sscanf(str, "%4d-%2d-%2d_%2d:%2d:%2d", &Y,&M,&D,&h,&m,&sec) != 6) return 0;
    static const int cum[12] = {0,31,59,90,120,151,181,212,243,273,304,334};
    long days = (long)(Y - 1970) * 365 + ((Y - 1969) / 4) + cum[M - 1] + (D - 1);
    if (M > 2 && ((Y % 4 == 0 && Y % 100 != 0) || Y % 400 == 0)) days++;
    return (uint32_t)(days * 86400L + h * 3600 + m * 60 + sec);
}

static int g_checks = 0;

#define CHECK(cond, ...) do {                                              \
    g_checks++;                                                            \
    if (!(cond)) {                                                         \
        g_fail++;                                                          \
        printf("  FAIL %s:%d  ", __func__, __LINE__);                      \
        printf(__VA_ARGS__);                                               \
        printf("\n");                                                      \
    }                                                                      \
} while (0)

/* 2026-08-13_09:00:00 and a year earlier, as the epochs the codec derives. */
#define TS_2026 "2026-08-13_09:00:00"
#define TS_2025 "2025-08-13_09:00:00"

typedef struct { int n; xprsidx_rec_t last; xprsidx_rec_t first; } collect_t;

static bool collect(const xprsidx_rec_t *r, void *ctx)
{
    collect_t *c = ctx;
    if (c->n == 0) c->first = *r;
    c->last = *r;
    c->n++;
    return true;
}

static void rm_rf(const char *dir)
{
    char cmd[256];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0) { /* first run: nothing to remove */ }
}

/* ── the two questions the user asked for ───────────────────────────────── */

static void test_recent_of_a_type(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");

    /* Noise, then warnings, then more noise: the warnings are NOT at the end,
     * so a naive "read the last N records" would get this wrong. */
    char w[280];
    for (int i = 0; i < 40; i++) {
        snprintf(w, sizeof w, "t:observation f:X3WX%02d link:ble peers:2 ts:%s", i, TS_2026);
        xprsindex_add(st, w, (int)strlen(w), -60, false, 0);
    }
    for (int i = 0; i < 5; i++) {
        snprintf(w, sizeof w, "t:warning f:X3RLY%d pos:39.40,-8.20 kind:fire sev:danger ts:%s", i, TS_2026);
        xprsindex_add(st, w, (int)strlen(w), -60, false, 0);
    }
    for (int i = 0; i < 40; i++) {
        snprintf(w, sizeof w, "t:status f:X1A6%02d ts:%s m:here", i, TS_2026);
        xprsindex_add(st, w, (int)strlen(w), -60, false, 0);
    }

    collect_t c = {0};
    xprsidx_query_t q = { .type = XI_T_WARNING, .newest_first = true, .limit = 3 };
    size_t n = xprsindex_query(st, &q, collect, &c);

    CHECK(n == 3, "wanted 3 recent warnings, got %zu", n);
    CHECK(c.n == 3, "callback saw %d", c.n);
    CHECK(c.first.type == XI_T_WARNING, "first is type %d", c.first.type);
    /* Newest first: X3RLY4 was the last warning written. */
    CHECK(strcmp(c.first.from, "X3RLY4") == 0, "newest warning is %s", c.first.from);
    CHECK(strstr(c.first.wire, "kind:fire") != NULL, "wire not kept verbatim");
    xprsindex_close(st);
}

/* The web chat's room=: a busy room cannot hide a quiet one, a 1:1 is in
 * none, and scope:local in the text is not a scope. */
static void test_one_room_at_a_time(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    char w[280];
    /* Record 0 is not in a type tail (xi_query_recent_typed): a beacon first. */
    const char *b0 = "t:observation f:X3WX00 link:ble peers:1 ts:" TS_2026;
    xprsindex_add(st, b0, (int)strlen(b0), -60, false, 0);
    const char *loc = "t:message f:X1LOC1 scope:local ts:" TS_2026 " m:near";
    xprsindex_add(st, loc, (int)strlen(loc), -60, false, 0);
    const char *glo = "t:message f:X1GLO1 ts:" TS_2026 " m:say scope:local here";
    xprsindex_add(st, glo, (int)strlen(glo), -60, false, 0);
    const char *dm = "t:message f:X1DM01 d:X1LOC1 scope:local ts:" TS_2026 " m:psst";
    xprsindex_add(st, dm, (int)strlen(dm), -60, false, 0);
    for (int i = 0; i < 60; i++) {
        snprintf(w, sizeof w, "t:message f:MT%06d scope:regional ts:%s m:flood %d",
                 i, TS_2026, i);
        xprsindex_add(st, w, (int)strlen(w), -60, false, 0);
    }
    collect_t c = {0};
    xprsidx_query_t q = { .type = XI_T_MESSAGE, .newest_first = true, .limit = 20,
                          .trusted = true, .room = XPRS_REACH_LOCAL + 1 };
    size_t n = xprsindex_query(st, &q, collect, &c);
    CHECK(n == 1 && strcmp(c.first.from, "X1LOC1") == 0,
          "local room: %zu rows, first %s", n, c.first.from);
    memset(&c, 0, sizeof c);
    q.room = XPRS_REACH_GLOBAL + 1;
    n = xprsindex_query(st, &q, collect, &c);
    CHECK(n == 1 && strcmp(c.first.from, "X1GLO1") == 0,
          "global room: %zu rows, first %s", n, c.first.from);
    memset(&c, 0, sizeof c);
    q.room = XPRS_REACH_REGIONAL + 1;
    n = xprsindex_query(st, &q, collect, &c);
    CHECK(n == 20, "regional room: %zu rows", n);
    memset(&c, 0, sizeof c);
    q.room = 0xFF;
    CHECK(xprsindex_query(st, &q, collect, &c) == 0, "an unknown room matched");
    xprsindex_close(st);
}

static void test_a_year_ago(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    char w[280];

    for (int i = 0; i < 10; i++) {
        snprintf(w, sizeof w, "t:blog f:X1OLD%d ts:%s m:last year %d", i, TS_2025, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }
    for (int i = 0; i < 10; i++) {
        snprintf(w, sizeof w, "t:blog f:X1NEW%d ts:%s m:this year %d", i, TS_2026, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }

    /* Everything in 2025. */
    collect_t c = {0};
    xprsidx_query_t q = {
        .since_ts = 1735689600u,   /* 2025-01-01 */
        .until_ts = 1767225599u,   /* 2025-12-31 */
        .type = -1, .limit = 100,
    };
    size_t n = xprsindex_query(st, &q, collect, &c);
    CHECK(n == 10, "wanted the 10 from last year, got %zu", n);
    CHECK(strncmp(c.first.from, "X1OLD", 5) == 0, "first is %s", c.first.from);

    /* And the same range narrowed to a type that is not there. */
    collect_t c2 = {0};
    xprsidx_query_t q2 = q;
    q2.type = XI_T_WARNING;
    CHECK(xprsindex_query(st, &q2, collect, &c2) == 0, "warnings appeared from nowhere");
    xprsindex_close(st);
}

/* ── section 36: what may be served ─────────────────────────────────────── */

static void test_mail_is_not_public(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);

    const char *mail = "t:message f:X1QZ3N d:X1RD89 ts:" TS_2026 " x:pQ4m9xT2vB8kR";
    const char *pub  = "t:warning f:X3RLY7 pos:39.40,-8.20 kind:fire sev:danger ts:" TS_2026;
    CHECK(xprsindex_add(st, mail, (int)strlen(mail), -50, false, 0), "mail not stored");
    CHECK(xprsindex_add(st, pub, (int)strlen(pub), -50, false, 0), "publication not stored");

    /* A stranger sees the publication and never the mail. */
    collect_t c = {0};
    xprsidx_query_t q = { .type = -1, .limit = 50 };
    size_t n = xprsindex_query(st, &q, collect, &c);
    CHECK(n == 1, "a stranger saw %zu records", n);
    CHECK(c.first.type == XI_T_WARNING, "the wrong one survived");

    /* The addressee sees theirs. */
    collect_t c2 = {0};
    xprsidx_query_t q2 = { .type = -1, .limit = 50, .asker = "X1RD89" };
    CHECK(xprsindex_query(st, &q2, collect, &c2) == 2, "addressee cannot read own mail");

    /* So does the sender, and nobody else. */
    collect_t c3 = {0};
    xprsidx_query_t q3 = { .type = -1, .limit = 50, .asker = "X1QZ3N" };
    CHECK(xprsindex_query(st, &q3, collect, &c3) == 2, "sender cannot see what they sent");

    collect_t c4 = {0};
    xprsidx_query_t q4 = { .type = -1, .limit = 50, .asker = "X9NOSY" };
    CHECK(xprsindex_query(st, &q4, collect, &c4) == 1, "a third party read somebody's mail");
    xprsindex_close(st);
}

static void test_refuses_what_it_should(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);

    const char *ping = "t:ping f:X1A67X ts:" TS_2026;
    const char *pong = "t:pong f:X1A67X ts:" TS_2026;
    CHECK(!xprsindex_add(st, ping, (int)strlen(ping), 0, false, 0), "stored a ping");
    CHECK(!xprsindex_add(st, pong, (int)strlen(pong), 0, false, 0), "stored a pong");

    const char *notxprs = "X1A67X\x1FX1RD89\x1Fhello";
    CHECK(!xprsindex_add(st, notxprs, (int)strlen(notxprs), 0, false, 0),
          "stored a compact frame as XPRS");

    /* The same packet heard twice on two bearers is one record. */
    const char *w = "t:warning f:X3RLY7 kind:fire sev:danger ts:" TS_2026;
    CHECK(xprsindex_add(st, w, (int)strlen(w), -50, false, 0), "first copy refused");
    CHECK(!xprsindex_add(st, w, (int)strlen(w), -80, false, 0), "duplicate stored twice");

    collect_t c = {0};
    xprsidx_query_t q = { .type = -1, .limit = 50 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 1, "store holds the wrong count");
    xprsindex_close(st);
}

/* ── survives a restart, and a truncated index ──────────────────────────── */

static void test_reopen(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    char w[280];
    for (int i = 0; i < 12; i++) {
        snprintf(w, sizeof w, "t:place f:X1PL%02d ts:%s m:spot %d", i, TS_2026, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }
    uint32_t latest = xprsindex_latest_index(st);
    xprsindex_close(st);

    xprsidx_t *re = xprsindex_open(dir);
    CHECK(xprsindex_ready(re), "did not reopen");
    CHECK(xprsindex_latest_index(re) == latest, "index moved across a restart: %u vs %u",
          (unsigned)xprsindex_latest_index(re), (unsigned)latest);

    /* And it keeps counting from where it left off rather than overwriting. */
    const char *more = "t:place f:X1PLNEW ts:" TS_2026 " m:after reboot";
    CHECK(xprsindex_add(re, more, (int)strlen(more), 0, false, 0), "append after reopen failed");
    CHECK(xprsindex_latest_index(re) == latest + 1, "did not continue the sequence");

    /* And every record is READABLE afterwards -- the old ones the scan
     * recovered and the new one written after it. A store that accepts
     * records and then answers nothing is the failure that looks like an
     * empty archive while the count keeps climbing. */
    collect_t c = { 0 };
    xprsidx_query_t q = { .type = -1, .limit = 50, .trusted = true };
    size_t n = xprsindex_query(re, &q, collect, &c);
    CHECK(n == 13, "reopened store served %zu of 13 records", n);
    xprsindex_close(re);
}

static void test_survives_a_lost_index(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    char w[280];
    for (int i = 0; i < 6; i++) {
        snprintf(w, sizeof w, "t:warning f:X3W%02d kind:fire sev:danger ts:%s", i, TS_2026);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }
    xprsindex_close(st);

    /* A power cut between the record and its indexes: the derived files go. */
    char cmd[256];
    snprintf(cmd, sizeof cmd, "rm -f '%s'/zone.idx '%s'/t/*.idx", dir, dir);
    if (system(cmd) != 0) { /* nothing to remove is fine */ }

    xprsidx_t *re = xprsindex_open(dir);
    collect_t c = {0};
    /* A range query walks segments, so it answers from the records alone. */
    xprsidx_query_t q = { .type = XI_T_WARNING, .limit = 50 };
    size_t n = xprsindex_query(re, &q, collect, &c);
    CHECK(n == 6, "records unreadable without the indexes: got %zu", n);
    xprsindex_close(re);
}

/* ── the shape of the thing on disk ─────────────────────────────────────── */

static void test_wire_is_kept_verbatim(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);

    /* A packet at the format's limit must survive whole — this is what the
     * 192-byte APRS record could not do, and the reason for a second store. */
    char w[XPRSIDX_WIRE_MAX + 1];
    int n = snprintf(w, sizeof w, "t:blog f:X1LONG ts:%s m:", TS_2026);
    while (n < XPRSIDX_WIRE_MAX) w[n++] = 'x';
    w[XPRSIDX_WIRE_MAX] = '\0';
    CHECK((int)strlen(w) == XPRSIDX_WIRE_MAX, "test packet is %d bytes", (int)strlen(w));
    CHECK(xprsindex_add(st, w, XPRSIDX_WIRE_MAX, 0, false, 0), "250-byte packet refused");

    collect_t c = {0};
    xprsidx_query_t q = { .type = -1, .limit = 5 };
    xprsindex_query(st, &q, collect, &c);
    CHECK(c.n == 1, "got %d records", c.n);
    CHECK(c.first.len == XPRSIDX_WIRE_MAX, "length changed: %u", (unsigned)c.first.len);
    CHECK(strcmp(c.first.wire, w) == 0, "the packet came back different");
    CHECK(c.first.id[0] != '\0', "no identifier derived");
    xprsindex_close(st);
}

/* ── a torn tail must not hide the answers behind it ─────────────────────── */

/*
 * The dongle produced exactly this: the newest entries of t/08.idx were zeroes
 * (FatFs had the file's size but not its bytes), so "the most recent warning"
 * answered nothing while the record sat readable in its segment — and asking
 * for three answered three, because a bigger window reached past the damage.
 */
static void test_torn_tail_still_answers(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    char w[280];

    /* Record 0 is deliberately NOT a warning, as it was on the dongle: that is
     * what let four zero entries quietly answer "no recent warnings". */
    const char *first = "t:observation f:X3WX01 link:ble peers:2 "
                        "ts:2026-08-09_09:00:00";
    xprsindex_add(st, first, (int)strlen(first), -60, false, 0);
    for (int i = 0; i < 6; i++) {
        snprintf(w, sizeof w, "t:warning f:X3RLY%d pos:39.40,-8.20 kind:fire "
                              "sev:danger ts:2026-08-1%d_09:00:00", i, i);
        xprsindex_add(st, w, (int)strlen(w), -60, false, 0);
    }
    /* Real newest warning, the one a reader must get back. */
    const char *newest = "t:warning f:X1LAST pos:38.72,-9.14 kind:flood "
                         "sev:danger ts:2026-08-17_09:00:00";
    CHECK(xprsindex_add(st, newest, (int)strlen(newest), -60, false, 0),
          "newest warning not stored");
    xprsindex_close(st);

    /* Tear the tail: four zero entries appended, as a half-synced file reads. */
    char path[256];
    snprintf(path, sizeof path, "%s/t/%02d.idx", dir, XI_T_WARNING);
    FILE *f = fopen(path, "ab");
    CHECK(f != NULL, "no warning tail to tear");
    if (f) {
        uint32_t zero = 0;
        for (int i = 0; i < 4; i++) fwrite(&zero, sizeof zero, 1, f);
        fclose(f);
    }

    st = xprsindex_open(dir);
    collect_t c = {0};
    xprsidx_query_t q = { .type = XI_T_WARNING, .newest_first = true, .limit = 1 };
    size_t n = xprsindex_query(st, &q, collect, &c);
    CHECK(n == 1, "asked for 1 recent warning past a torn tail, got %zu", n);
    CHECK(strcmp(c.first.from, "X1LAST") == 0,
          "wrong warning came back: %s", c.first.from);

    /* And the same store answers a larger request consistently. */
    collect_t c3 = {0};
    xprsidx_query_t q3 = { .type = XI_T_WARNING, .newest_first = true, .limit = 3 };
    CHECK(xprsindex_query(st, &q3, collect, &c3) == 3, "limit 3 did not fill");
    CHECK(strcmp(c3.first.from, "X1LAST") == 0, "newest-first order broken");
    xprsindex_close(st);
}

/*
 * A hole is not a record, whatever the bytes in it say.
 *
 * A segment slot that was never written holds whatever the cluster held
 * before it was freed. On the bench that was the rotated log file, so a
 * store served records whose from: was a piece of an ESP log line and whose
 * ts: was a log timestamp -- and the JSON they were rendered into carried a
 * raw newline, which emptied the page reading it.
 *
 * Written here the way the card writes it: a real record, then a slot filled
 * with log text, then a real record after the hole. Both real records must
 * come back and the hole must not.
 */
static void test_a_hole_is_not_a_record(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    const char *a = "t:status f:X1AAAA ts:2026-08-17_10:00:00 m:first";
    const char *b = "t:status f:X1CCCC ts:2026-08-17_10:05:00 m:third";
    CHECK(xprsindex_add(st, a, (int)strlen(a), -50, false, 1786000000),
          "first record not stored");
    xprsindex_close(st);

    /* After the record: bytes that are not one -- log text, the way a
     * cluster holding the rotated log reads at the end of a segment that a
     * power cut left longer than what was written into it. */
    char path[256];
    snprintf(path, sizeof path, "%s/seg_%010u.v3", dir, 0u);
    FILE *f = fopen(path, "r+b");
    CHECK(f != NULL, "no segment to punch");
    if (f) {
        static const char junk[] =
            "xprs: ble -79 dBm 131B t:observation f:X3H3MZ link:ble peers:2\n"
            "I (239679) wifi:state: run -> init (0)\n"
            "W (241788) health: station up: http api+ lan bearer+\n";
        fseek(f, 0, SEEK_END);
        fwrite(junk, sizeof junk - 1, 1, f);
        fclose(f);
    }

    /* Reopened, the store keeps its place: the hole is a slot something was
     * written into as far as the file is concerned, so the next record goes
     * after it rather than on top of the records already there. */
    st = xprsindex_open(dir);

    /* And a record written after it is still reachable. */
    CHECK(xprsindex_add(st, b, (int)strlen(b), -50, false, 1786000300),
          "record after the hole not stored");
    collect_t c = {0};
    xprsidx_query_t q = { .type = -1, .limit = 50, .newest_first = false };
    size_t n = xprsindex_query(st, &q, collect, &c);
    CHECK(n == 2, "expected the two real records and not the hole, got %zu", n);
    CHECK(strstr(c.first.from, "xprs") == NULL &&
          strchr(c.first.from, '\n') == NULL,
          "log text was served as a callsign: %s", c.first.from);
    xprsindex_close(st);
}

/* ── authorship (XPRS.md §9.1) ───────────────────────────────────────────── */

/* A verifier the test drives: X1GOOD signs for itself, X1EVIL does not, and
 * nobody has ever heard of X1WHO. */
static int fake_verify(const char *wire, int len, const char *from)
{
    (void)wire; (void)len;
    if (strcmp(from, "X1GOOD") == 0) return 1;
    if (strcmp(from, "X1EVIL") == 0) return -1;
    return 0;
}

/* 9.12: a declaration is acted on only once its signature held. The
 * retention tests are about what a declaration does, not about keys, so
 * they trust every signed packet. */
static int trust_all_verify(const char *wire, int len, const char *from)
{
    (void)wire; (void)len; (void)from;
    return 1;
}

static bool collect_flags(const xprsidx_rec_t *rec, void *ctx)
{
    uint8_t *out = (uint8_t *)ctx;
    if (strcmp(rec->from, "X1GOOD") == 0) out[0] = rec->flags;
    if (strcmp(rec->from, "X1EVIL") == 0) out[1] = rec->flags;
    if (strcmp(rec->from, "X1WHO")  == 0) out[2] = rec->flags;
    if (strcmp(rec->from, "X1BARE") == 0) out[3] = rec->flags;
    return true;
}

static void test_verifies_what_it_stores(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(st != NULL, "open failed");
    xprsindex_set_verifier(st, fake_verify);

    CHECK(xprsindex_add(st, "t:status f:X1GOOD ts:2026-08-17_10:00:00 sig:aaa m:hello",
                        56, -40, false, 1786000000), "signed+valid refused");
    CHECK(xprsindex_add(st, "t:status f:X1WHO ts:2026-08-17_10:00:01 sig:bbb m:hello",
                        55, -40, false, 1786000001), "signed+unknown refused");
    CHECK(xprsindex_add(st, "t:status f:X1BARE ts:2026-08-17_10:00:02 m:hello",
                        47, -40, false, 1786000002), "unsigned refused");
    /* Accepted by add() — it is only a lie once the signature has been checked,
     * and that happens a thread later. */
    xprsindex_add(st, "t:status f:X1EVIL ts:2026-08-17_10:00:03 sig:ccc m:hello",
                  56, -40, false, 1786000003);

    uint8_t f[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    xprsidx_query_t q = { .type = -1, .limit = 50, .newest_first = false };
    xprsindex_query(st, &q, collect_flags, f);

    CHECK(f[0] != 0xFF, "the verified record was not stored");
    CHECK(xprsidx_sig_of(f[0]) == XI_SIG_VERIFIED,
          "a checked signature did not read as verified (flags %02x)", f[0]);
    CHECK(f[1] == 0xFF, "a FORGED record was stored — it must be refused");
    CHECK(xprsidx_sig_of(f[2]) == XI_SIG_UNVERIFIED,
          "an author we hold no key for should be unverified, not a verdict");
    CHECK(xprsidx_sig_of(f[3]) == XI_SIG_UNSIGNED,
          "an unsigned packet is not the same as an unverified one");

    xprsidx_stats_t stats;
    xprsindex_stats(st, &stats);
    CHECK(stats.verified == 1 && stats.unverified == 1 && stats.forged == 1,
          "counters wrong: %u/%u/%u", (unsigned)stats.verified,
          (unsigned)stats.unverified, (unsigned)stats.forged);
    CHECK(stats.count == 3, "the forged record still counts (%u)",
          (unsigned)stats.count);

    /* With no verifier a station says the honest thing: it cannot tell. */
    xprsindex_close(st);
    rm_rf(dir);
    st = xprsindex_open(dir);
    xprsindex_add(st, "t:status f:X1GOOD ts:2026-08-17_10:00:00 sig:aaa m:hello",
                  56, -40, false, 1786000000);
    uint8_t g[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    xprsindex_query(st, &q, collect_flags, g);
    CHECK(xprsidx_sig_of(g[0]) == XI_SIG_UNVERIFIED,
          "without a verifier, a signature must not read as verified");
    xprsindex_close(st);
}

/* ── the directory an archiver publishes (XPRS.md §36.9) ──────────────────── */

static void test_directory(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);

    /* Two stations, one heard twice, plus a piece of mail — whose ADDRESSEE
     * must not appear. A directory says who this archiver archives; naming the
     * recipient would publish the envelope §36.7 keeps. */
    const char *feed[] = {
        "t:warning f:X3RLY7 kind:fire sev:danger ts:2026-08-10_09:00:00",
        "t:info f:X3RLY7 ts:2026-08-14_09:00:00 m:later",
        "t:blog f:X1BOA3 ts:2026-08-12_09:00:00 m:hello",
        "t:message f:X1QZ3N d:X1SECRET ts:2026-08-13_09:00:00 x:pQ4m9",
    };
    for (size_t i = 0; i < sizeof feed / sizeof feed[0]; i++) {
        xprsindex_add(st, feed[i], (int)strlen(feed[i]), -60, false, 0);
    }

    xprsidx_dir_entry_t e[8];
    int n = xprsindex_directory(st, e, 8);
    CHECK(n == 3, "listed %d stations, wanted 3", n);
    if (n == 3) {
        CHECK(strcmp(e[0].call, "X1BOA3") == 0, "not sorted: first is %s", e[0].call);
        CHECK(strcmp(e[1].call, "X1QZ3N") == 0, "second is %s", e[1].call);
        CHECK(strcmp(e[2].call, "X3RLY7") == 0, "third is %s", e[2].call);
        CHECK(e[2].last_ts == xi_expect_ts("2026-08-14_09:00:00"),
              "kept the older timestamp for a station heard twice");
    }
    for (int i = 0; i < n; i++) {
        CHECK(strcmp(e[i].call, "X1SECRET") != 0,
              "a mail addressee was published in the directory");
    }

    char text[512];
    int len = xprsindex_dir_render(e, n, text, sizeof text);
    CHECK(len > 0, "render refused");
    CHECK(strncmp(text, "XDIR1\n", 6) == 0, "no XDIR1 header");
    CHECK(strstr(text, "X3RLY7 2026-08-14_09:00:00") != NULL,
          "line missing or misformatted:\n%s", text);

    /* A directory that does not fit is truncated, never overrun. */
    char tiny[16];
    CHECK(xprsindex_dir_render(e, n, tiny, sizeof tiny) == -1,
          "rendered into a buffer too small for it");
    xprsindex_close(st);
}

/* The directory is CACHED, so what it says must keep matching the store. It is
 * rebuilt by walking every record, which on a filled card is hundreds of
 * thousands of reads with the store's lock held -- the announce path asked for
 * one every ten minutes. Appends fold in instead; this pins that the folding
 * agrees with the walk. */
static void test_directory_tracks_the_store(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);

    const char *first = "t:info f:X1AAAA ts:2026-08-10_09:00:00 m:one";
    CHECK(xprsindex_add(st, first, (int)strlen(first), -60, false, 0), "first");

    xprsidx_dir_entry_t e[8];
    CHECK(xprsindex_directory(st, e, 8) == 1, "wanted one station");

    /* Now the cache is warm. A station heard for the FIRST time after that
     * has to appear, and one heard again has to move its last_ts forward. */
    const char *second = "t:info f:X1BBBB ts:2026-08-11_09:00:00 m:two";
    const char *again  = "t:info f:X1AAAA ts:2026-08-12_09:00:00 m:three";
    CHECK(xprsindex_add(st, second, (int)strlen(second), -60, false, 0), "second");
    CHECK(xprsindex_add(st, again, (int)strlen(again), -60, false, 0), "again");

    int n = xprsindex_directory(st, e, 8);
    CHECK(n == 2, "cached directory listed %d, wanted 2", n);
    if (n == 2) {
        CHECK(strcmp(e[0].call, "X1AAAA") == 0, "first is %s", e[0].call);
        CHECK(e[0].last_ts == xi_expect_ts("2026-08-12_09:00:00"),
              "a cached entry kept a stale last_ts");
        CHECK(strcmp(e[1].call, "X1BBBB") == 0, "second is %s", e[1].call);
    }

    /* A packet the store REFUSES must not reach the directory: the station
     * publishes this list, and it may only name what it actually holds. */
    const char *ping = "t:ping f:X1NOPE ts:2026-08-13_09:00:00";
    xprsindex_add(st, ping, (int)strlen(ping), -60, false, 0);
    n = xprsindex_directory(st, e, 8);
    for (int i = 0; i < n; i++) {
        CHECK(strcmp(e[i].call, "X1NOPE") != 0,
              "a refused packet was published in the directory");
    }

    /* Reopening rebuilds by walking: the walk and the cache must agree. */
    xprsindex_close(st);
    st = xprsindex_open(dir);
    xprsidx_dir_entry_t w[8];
    int m = xprsindex_directory(st, w, 8);
    CHECK(m == 2, "the walk found %d where the cache had 2", m);
    if (m == 2) {
        CHECK(strcmp(w[0].call, "X1AAAA") == 0 &&
              w[0].last_ts == xi_expect_ts("2026-08-12_09:00:00"),
              "the walk disagrees with the cache about X1AAAA");
    }
    xprsindex_close(st);
}

/* Eviction is billed on the bytes the store REALLY holds. It used to bill
 * every segment as full, so a store that had just opened its second segment
 * was charged for 8192 records when it held 4100 -- and threw away 4096 of
 * them, other people's mail included, to get under a budget it was already
 * inside. */
static void test_evicts_on_real_bytes(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);

    char w[300];
    const char *oldest = "t:info f:X1FRST ts:2026-01-01_09:00:00 m:the oldest";
    CHECK(xprsindex_add(st, oldest, (int)strlen(oldest), 0, false, 0), "oldest");
    /* Just over one segment: 4096 records fill segment 0, the rest open
     * segment 1 and leave it nearly empty. */
    for (int i = 0; i < 4100; i++) {
        snprintf(w, sizeof w, "t:info f:X1FL%02d ts:2026-02-01_09:00:00 m:fill %d",
                 i % 90, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }

    xprsidx_stats_t s0;
    xprsindex_stats(st, &s0);
    CHECK(s0.segments == 2, "wanted 2 segments, got %u", (unsigned)s0.segments);

    /* 1.5 MB. The store holds ~4101 short records, under half a megabyte,
     * and is INSIDE it; billed as two full segments of 320-byte slots it
     * would read as 2.5 MB and evict. */
    xprsindex_set_max_bytes(st, 1536u * 1024u);
    snprintf(w, sizeof w, "t:info f:X1LST2 ts:2026-02-02_09:00:00 m:the trigger");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, 0), "trigger add");

    xprsidx_stats_t s1;
    xprsindex_stats(st, &s1);
    CHECK(s1.segments == 2, "evicted while inside the budget (%u segments left)",
          (unsigned)s1.segments);
    xprsidx_query_t q = { .type = -1, .from = "X1FRST", .limit = 5,
                          .trusted = true };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 1,
          "the oldest record was evicted while the store was inside its budget");

    /* Past the budget for real, and it must still evict. */
    xprsindex_set_max_bytes(st, 256u * 1024u);
    snprintf(w, sizeof w, "t:info f:X1LST3 ts:2026-02-03_09:00:00 m:over");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    xprsidx_stats_t s2;
    xprsindex_stats(st, &s2);
    CHECK(s2.segments == 1, "did not evict over budget (%u segments)",
          (unsigned)s2.segments);
    /* And the type tails lost the evicted segment's entries, in place: they
     * held ~4100 (16 KB) and only the surviving segment's few may remain. */
    char tdir[300];
    snprintf(tdir, sizeof tdir, "%s/t", dir);
    long tail_bytes = 0;
    DIR *td = opendir(tdir);
    struct dirent *te;
    while (td && (te = readdir(td))) {
        if (te->d_name[0] == '.') continue;
        char tp[600];
        snprintf(tp, sizeof tp, "%s/%s", tdir, te->d_name);
        struct stat tst;
        if (stat(tp, &tst) == 0) tail_bytes += (long)tst.st_size;
    }
    if (td) closedir(td);
    CHECK(tail_bytes < 1024, "type tails still %ld bytes after eviction", tail_bytes);
    xprsindex_close(st);
}

/* The tails are written again a slice at a time, into a file beside them: what
 * is kept is found as before, in order, nothing is left behind, and a power cut
 * between the two files costs nothing (T-Deck, 2026-12-31). */
extern uint32_t xprsindex_test_slice;
static void test_tail_trim_in_slices(const char *dir)
{
    rm_rf(dir);
    xprsindex_test_slice = 1;
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(st != NULL, "open");
    xprsindex_set_max_bytes(st, 500u * 1024u);
    char w[160];
    for (int i = 0; i < 9000; i++) {
        snprintf(w, sizeof w, "t:%s f:X1TRIM ts:2026-03-%02d_%02d:%02d:%02d m:n%d",
                 i % 3 ? "info" : "warning", 1 + i / 1000, (i / 3600) % 24, (i / 60) % 60, i % 60, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    CHECK(s.count < 9000, "nothing was retired (%u held)", (unsigned)s.count);
    xprsidx_query_t q = { .type = xprsidx_type_code("warning"), .limit = 20,
                          .newest_first = true };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 20, "the newest warnings are not all found");
    xprsindex_close(st);

    char path[320], npath[320];
    long bytes = 0;
    for (int t = 0; t < 40; t++) {
        struct stat sb;
        snprintf(path, sizeof path, "%s/t/%02d.idx", dir, t);
        snprintf(npath, sizeof npath, "%s/t/%02d.new", dir, t);
        if (stat(path, &sb) == 0) bytes += (long)sb.st_size;
        CHECK(stat(npath, &sb) != 0, "a copy of tail %d was left behind", t);
    }
    /* An eighth of a tail, or 1 KB of it, may stay dead. */
    CHECK(bytes <= (long)s.count * 4 * 5 / 4 + 4096, "the tails hold %ld bytes for %u records",
          bytes, (unsigned)s.count);

    /* Cut between the two: the tail gone, its copy whole. */
    snprintf(path, sizeof path, "%s/t/%02d.idx", dir, xprsidx_type_code("warning"));
    snprintf(npath, sizeof npath, "%s/t/%02d.new", dir, xprsidx_type_code("warning"));
    CHECK(rename(path, npath) == 0, "cut");
    st = xprsindex_open(dir);
    c = (collect_t){ 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 20, "the copy did not become the tail");
    xprsindex_close(st);

    /* Cut in the middle of the copy: the tail stands, the copy goes. */
    FILE *f = fopen(npath, "wb");
    CHECK(f && fwrite("12345", 1, 5, f) == 5 && fclose(f) == 0, "half a copy");
    st = xprsindex_open(dir);
    c = (collect_t){ 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 20, "half a copy hid the tail");
    struct stat sb;
    CHECK(stat(npath, &sb) != 0, "half a copy was kept");
    xprsindex_close(st);
    xprsindex_test_slice = 0;
}

/* The count of the letters held is made after the store opened, a slice at a
 * time: what is filed and asked meanwhile is right, and nothing is counted
 * twice or missed. */
extern uint32_t xprsindex_test_left(const xprsidx_t *st, bool *counting);
static void test_census_in_slices(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(st != NULL, "open");
    const uint32_t now = 1772355600u;                    /* 2026-03-01 09:00 */
    char w[200];
    /* The first is record 0, which no tail holds. */
    for (int i = 0; i < 60; i++) {
        snprintf(w, sizeof w, "t:message f:X1LE%02d d:X1AWAY ts:2026-03-01_09:00:00 m:word %d", i, i);
        CHECK(xprsindex_add3(st, w, (int)strlen(w), -50, false, now, XI_B_BLE) == XI_ADD_STORED, "letter %d", i);
    }
    bool counting = true;
    const uint32_t before = xprsindex_test_left(st, &counting);
    CHECK(before == 60 && !counting, "%u letters filed", (unsigned)before);
    xprsindex_close(st);

    xprsindex_test_slice = 1;
    st = xprsindex_open(dir);
    CHECK(xprsindex_test_left(st, &counting) == 1 && counting, "the opening did the count");
    /* Found at once, count or no count. */
    xprsidx_query_t q = { .type = -1, .types = xprsidx_type_mask("message,receipt"), .to = "X1AWAY",
                          .trusted = true, .limit = 100, .newest_first = true };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 60, "a letter is not found while counting");
    /* One more letter while it counts. */
    snprintf(w, sizeof w, "t:message f:X1NEW d:X1AWAY ts:2026-03-01_09:00:00 m:new");
    CHECK(xprsindex_add3(st, w, (int)strlen(w), -50, false, now, XI_B_BLE) == XI_ADD_STORED, "the new letter");
    int adds = 1;
    for (; adds < 200; adds++) {
        xprsindex_test_left(st, &counting);
        if (!counting) break;
        snprintf(w, sizeof w, "t:info f:X1IN ts:2026-03-01_09:%02d:%02d m:i%d", adds / 60, adds % 60, adds);
        xprsindex_add(st, w, (int)strlen(w), 0, false, now);
    }
    CHECK(!counting && adds >= 59, "counted after %d packets", adds);
    CHECK(xprsindex_test_left(st, NULL) == 61, "%u letters counted, 61 held",
          (unsigned)xprsindex_test_left(st, NULL));
    xprsindex_close(st);
    xprsindex_test_slice = 0;
    st = xprsindex_open(dir);
    CHECK(xprsindex_test_left(st, &counting) == 61 && !counting, "counted whole: %u",
          (unsigned)xprsindex_test_left(st, NULL));
    xprsindex_close(st);
}

/* A volume short of room takes the oldest segment even while the archive is
 * inside its own budget: on a C3 the log, gossip and cluster slack filled
 * the volume with the archive at 382 of 633 KB (2026-11-14). */
extern uint64_t xprsindex_host_total, xprsindex_host_free;
static void test_evicts_on_a_full_volume(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    char w[300];
    for (int i = 0; i < 4100; i++) {
        snprintf(w, sizeof w, "t:info f:X1FL%02d ts:2026-02-01_09:00:00 m:fill %d",
                 i % 90, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }
    xprsindex_set_max_bytes(st, 10u * 1024u * 1024u);   /* far inside it */
    xprsidx_stats_t s;

    /* Room to spare: nothing goes. */
    xprsindex_host_total = 792u * 1024u;
    xprsindex_host_free = 200u * 1024u;
    snprintf(w, sizeof w, "t:info f:X1ROOM ts:2026-02-02_09:00:00 m:room");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    xprsindex_stats(st, &s);
    CHECK(s.segments == 2, "evicted with room to spare (%u segments)", (unsigned)s.segments);

    /* Under an eighth of the volume free: the oldest segment goes. */
    xprsindex_host_free = 40u * 1024u;
    snprintf(w, sizeof w, "t:info f:X1FULL ts:2026-02-03_09:00:00 m:full");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    xprsindex_stats(st, &s);
    CHECK(s.segments == 1, "a full volume kept the oldest segment (%u segments)",
          (unsigned)s.segments);
    xprsidx_query_t q = { .type = -1, .from = "X1FULL", .limit = 5, .trusted = true };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 1, "the newest record went with it");

    /* Never the active segment, however full. */
    snprintf(w, sizeof w, "t:info f:X1LAST ts:2026-02-04_09:00:00 m:last");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    xprsindex_stats(st, &s);
    CHECK(s.segments == 1, "the active segment went (%u segments)", (unsigned)s.segments);
    xprsindex_host_total = xprsindex_host_free = 0;
    xprsindex_close(st);
}


/*
 * XPRS.md 10.7: a station with no clock stamps epoch:B.S, and a receiver that
 * HAS a clock "records the wall-clock time at which it first heard a given
 * epoch, and can then date every packet of that epoch, including packets
 * delivered days later".
 *
 * Before this, such a record was stored with the arrival time or with nothing,
 * and a record with ts 0 is invisible to every since:/until: window -- so a
 * station that could not say the time could not be caught up with either.
 */
static void test_epoch_is_anchored(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    const uint32_t now = 1787000000u;      /* what OUR clock says */
    char w[300];

    /* X3WX01 has no clock. Its first packet is 3600 s into boot 7, heard now:
     * boot 7 therefore began at now - 3600. */
    snprintf(w, sizeof w,
             "t:observation f:X3WX01 link:ble peers:2 epoch:7.3600");
    CHECK(xprsindex_add(st, w, (int)strlen(w), -60, false, now), "first epoch packet");

    /* A second packet of the same boot, 4210 s in, but CARRIED to us two days
     * later. Its date is the epoch's, not the day it arrived. */
    snprintf(w, sizeof w,
             "t:observation f:X3WX01 link:ble peers:3 epoch:7.4210");
    CHECK(xprsindex_add(st, w, (int)strlen(w), -60, false, now + 172800u),
          "carried epoch packet");

    collect_t c = { 0 };
    xprsidx_query_t q = { .type = -1, .limit = 10, .newest_first = false,
                          .trusted = true };
    CHECK(xprsindex_query(st, &q, collect, &c) == 2, "both packets stored");
    const uint32_t started = now - 3600u;
    CHECK(c.first.ts == started + 3600u, "first packet dated %u, wanted %u",
          (unsigned)c.first.ts, (unsigned)(started + 3600u));
    CHECK(c.last.ts == started + 4210u,
          "a carried packet was dated by its arrival (%u), not its epoch (%u)",
          (unsigned)c.last.ts, (unsigned)(started + 4210u));

    /* And now it can be paged, which is the whole point. */
    collect_t c2 = { 0 };
    xprsidx_query_t q2 = { .type = -1, .limit = 10, .trusted = true,
                           .since_ts = started + 4000u };
    CHECK(xprsindex_query(st, &q2, collect, &c2) == 1,
          "since: over an anchored epoch returned %d", c2.n);

    /* A different boot of the same station is a different epoch. */
    snprintf(w, sizeof w, "t:observation f:X3WX01 link:ble peers:1 epoch:8.10");
    CHECK(xprsindex_add(st, w, (int)strlen(w), -60, false, now + 200000u),
          "next boot stored");
    collect_t c3 = { 0 };
    xprsidx_query_t q3 = { .type = -1, .limit = 10, .trusted = true,
                           .since_ts = now + 190000u };
    CHECK(xprsindex_query(st, &q3, collect, &c3) == 1,
          "the new boot was not dated from its own anchor");
    xprsindex_close(st);
}

/*
 * XPRS.md 13.12.3: `q:mail` asks how much mail a station holds, `only:`
 * names whose. One packet answers a question whose usual answer is nothing,
 * where the alternative -- cmd:history only:X -- replays the mail itself.
 */
/* The receipt the recipient sent for "waiting 0": its identifier, found the
 * way a station finds it, by querying the record back. */
static char s_acked_id[XPRSIDX_ID_LEN];
static bool find_waiting0(const xprsidx_rec_t *rec, void *ctx)
{
    (void)ctx;
    if (strstr(rec->wire, "m:waiting 0")) {
        snprintf(s_acked_id, sizeof s_acked_id, "%s", rec->id);
        return false;
    }
    return true;
}
static bool skip_waiting0(const char *id)
{
    return s_acked_id[0] && strcmp(id, s_acked_id) == 0;
}

/*
 * XPRS.md 12.8.3 step zero: the visitors this station took in as their
 * mailbox. Remembered across a restart, refreshed when seen, the one seen
 * longest ago let go when the table is full, and their mail class 3.
 */
static void test_served(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    CHECK(!xprsindex_serves(st, "X1VIS"), "a stranger is served before anything happened");
    CHECK(xprsindex_serve_note(st, "X1VIS", 1000), "serve_note refused");
    CHECK(xprsindex_serves(st, "X1VIS") && xprsindex_serves(st, "X1VIS-7"),
          "the visitor (and their suffixed device, 3.1) is not served");
    CHECK(xprsindex_served_count(st) == 1, "served count %d", xprsindex_served_count(st));
    xprsindex_serve_note(st, "X1VIS", 2000);               /* again: no second row */
    CHECK(xprsindex_served_count(st) == 1, "a visitor was taken in twice");

    /* Full: the one seen longest ago goes, not the newest. */
    int max = xprsindex_served_max();
    char c[16];
    for (int i = 1; i < max; i++) {
        snprintf(c, sizeof c, "X1V%03d", i);
        xprsindex_serve_note(st, c, 3000 + (uint32_t)i);
    }
    CHECK(xprsindex_served_count(st) == max, "table not full (%d of %d)",
          xprsindex_served_count(st), max);
    xprsindex_serve_touch(st, "X1VIS", 9000);            /* seen just now */
    xprsindex_serve_note(st, "X1NEW", 9500);
    CHECK(xprsindex_serves(st, "X1NEW") && xprsindex_serves(st, "X1VIS") &&
          !xprsindex_serves(st, "X1V001"),
          "the wrong visitor was let go when the table filled");
    CHECK(xprsindex_served_count(st) == max, "the table grew past its size");

    /* Persisted: the writer saves served.txt; a reopened store knows them. */
    xprsindex_close(st);
    st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not reopen");
    CHECK(xprsindex_serves(st, "X1VIS") && xprsindex_serves(st, "X1NEW") &&
          xprsindex_served_count(st) == max,
          "served visitors did not survive a restart (%d)", xprsindex_served_count(st));
    xprsindex_close(st);
}

/*
 * XPRS.md 9.12, 9.12.1, 9.12.2, 12.8.1: a t:mailbox is consumed once its
 * signature held (never before), windows pick the narrowest declaration
 * that contains the moment, a cancellation names one, and "who holds for
 * X" comes back in hold: order with this station first when it serves X.
 */
static void test_declarations(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, fake_verify);      /* X1GOOD verifies, X1WHO cannot */
    char w[300], hold[64];

    /* Unverifiable: X1WHO's key is unknown, so its declaration is nothing. */
    snprintf(w, sizeof w, "t:mailbox f:X1WHO ts:" TS_2026 " hold:X3ARC1 sig:aaa");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    CHECK(xprsindex_holders_for(st, "X1WHO", 1800000000u, hold, sizeof hold) == 0,
          "an unverifiable declaration was consumed (%s)", hold);
    /* Unsigned, from a station whose key we know: still nothing. */
    snprintf(w, sizeof w, "t:mailbox f:X1GOOD ts:" TS_2026 " hold:X3ARC1");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    CHECK(xprsindex_holders_for(st, "X1GOOD", 1800000000u, hold, sizeof hold) == 0,
          "an unsigned declaration was consumed (%s)", hold);

    /* Verified and open-ended: home stations all year. */
    /* `archive:` is the key (XPRS.md 9.12) and is taken when both are there;
     * `hold:` alone, as the declarations below, is read as before. */
    snprintf(w, sizeof w, "t:mailbox f:X1GOOD ts:2026-08-08_14:26:40 hold:X3OLD1 "
                          "archive:X3RLY7,X3ARC1 sig:aaa");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, 0), "declaration refused");
    CHECK(xprsindex_holders_for(st, "X1GOOD", 1800000000u, hold, sizeof hold) == 2 &&
          strcmp(hold, "X3RLY7,X3ARC1") == 0, "holders: %s", hold);
    /* A marina through September (2026-09-01 .. 2026-09-30): the narrower
     * window wins inside it, the open-ended one outside. */
    snprintf(w, sizeof w, "t:mailbox f:X1GOOD ts:2026-08-08_14:26:41 hold:CT1MAR "
             "since:2026-09-01_00:00:00 until:2026-09-30_23:59:59 sig:aaa");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, 0), "windowed declaration refused");
    uint32_t sept = 1789000000u;    /* 2026-09-10 */
    CHECK(xprsindex_holders_for(st, "X1GOOD", sept, hold, sizeof hold) == 1 &&
          strcmp(hold, "CT1MAR") == 0, "in September the marina should hold (%s)", hold);
    CHECK(xprsindex_holders_for(st, "X1GOOD", 1800000000u, hold, sizeof hold) == 2 &&
          strcmp(hold, "X3RLY7,X3ARC1") == 0, "outside it, the home stations (%s)", hold);

    /* Cancelling the marina by its identifier (9.12.2), signed. */
    char mid[XPRSIDX_ID_LEN] = "";
    {
        xprsidx_query_t q = { .type = -1, .trusted = true, .limit = 10,
                              .types = xprsidx_type_mask("mailbox") };
        struct { char *out; } ctx = { mid };
        bool grab(const xprsidx_rec_t *rec, void *c) {
            if (strstr(rec->wire, "hold:CT1MAR")) { snprintf(((typeof(ctx) *)c)->out, XPRSIDX_ID_LEN, "%s", rec->id); return false; }
            return true;
        }
        xprsindex_query(st, &q, grab, &ctx);
    }
    CHECK(mid[0], "the marina declaration was not stored");
    snprintf(w, sizeof w, "t:mailbox f:X1GOOD ts:2026-08-20_09:00:00 r:%s remove:mailbox sig:aaa", mid);
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, 0), "cancellation refused");
    CHECK(xprsindex_holders_for(st, "X1GOOD", sept, hold, sizeof hold) == 2 &&
          strcmp(hold, "X3RLY7,X3ARC1") == 0, "the cancelled marina still holds (%s)", hold);

    /* A visitor this station serves with no declaration: itself. Once the
     * visitor declares elsewhere, the station stands first, the rest after. */
    xprsindex_serve_note(st, "X1GOOD", 1800000000u);
    CHECK(xprsindex_holders_for(st, "X1GOOD", 1800000000u, hold, sizeof hold) == 2 &&
          strcmp(hold, "X3RLY7,X3ARC1") == 0, "serving adds nothing when already named (%s)", hold);
    xprsindex_serve_note(st, "X1VIS", 1800000000u);
    CHECK(xprsindex_holders_for(st, "X1VIS", 1800000000u, hold, sizeof hold) == 1 &&
          strcmp(hold, "X3ARC1") == 0, "a served visitor's holder is this station (%s)", hold);

    /* decl.txt survives a restart, windows included. */
    xprsindex_close(st);
    st = xprsindex_open(dir);
    xprsindex_set_own(st, "X3ARC1");
    CHECK(xprsindex_holders_for(st, "X1GOOD", 1800000000u, hold, sizeof hold) == 2,
          "declarations did not survive a restart (%s)", hold);
    xprsindex_close(st);

    /* A v1 decl.txt (one bare callsign a line) is read as naming us. */
    rm_rf(dir);
    st = xprsindex_open(dir);
    xprsindex_close(st);
    {
        char path[300];
        snprintf(path, sizeof path, "%s/decl.txt", dir);
        FILE *f = fopen(path, "w");
        CHECK(f != NULL, "could not write a v1 decl.txt");
        if (f) { fputs("X1OLD\n", f); fclose(f); }
    }
    st = xprsindex_open(dir);
    xprsindex_set_own(st, "X3ARC1");
    CHECK(xprsindex_holders_for(st, "X1OLD", 1800000000u, hold, sizeof hold) == 1 &&
          strcmp(hold, "X3ARC1") == 0, "a v1 declaration was not upgraded (%s)", hold);
    xprsindex_close(st);
}

static void test_mail_count(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");

    char w[300];
    for (int i = 0; i < 3; i++) {
        snprintf(w, sizeof w,
                 "t:message f:X1QZ3N d:X1BOA3 ts:" TS_2026 " m:waiting %d", i);
        CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, 0), "mail %d", i);
    }
    {
        xprsidx_query_t fq = { .type = -1, .trusted = true, .limit = 10 };
        xprsindex_query(st, &fq, find_waiting0, NULL);
        CHECK(s_acked_id[0], "could not find the record to acknowledge");
    }
    snprintf(w, sizeof w,
             "t:message f:X1QZ3N d:X1OTHR ts:" TS_2026 " m:for somebody else");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    /* Not mail: no d:, so it is the spool and must not be counted. */
    snprintf(w, sizeof w, "t:status f:X1QZ3N ts:" TS_2026 " m:just talking");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);

    CHECK(xprsindex_mail_count(st, "X1BOA3", 99, NULL) == 3,
          "wanted 3 for X1BOA3, got %d", xprsindex_mail_count(st, "X1BOA3", 99, NULL));
    CHECK(xprsindex_mail_count(st, "X1NONE", 99, NULL) == 0,
          "a callsign with no mail was told there is some");
    CHECK(xprsindex_mail_count(st, NULL, 99, NULL) == 4,
          "the station's own total is wrong (%d)",
          xprsindex_mail_count(st, NULL, 99, NULL));
    /* The cap is a cap: the question is whether there is any. */
    CHECK(xprsindex_mail_count(st, "X1BOA3", 2, NULL) == 2, "cap not honoured");
    /* A suffixed device of the same operator is the same recipient (3.1). */
    CHECK(xprsindex_mail_count(st, "X1BOA3-7", 99, NULL) == 3,
          "a suffixed callsign did not find its own mail");

    /* What is NOT mail for X1BOA3, and once was counted as such: a message
     * X1BOA3 wrote (only: matched the author), an observation that merely
     * lists X1BOA3 in hears: (only: matched the list field), and this
     * station's own words to X1BOA3 (a station carries mail for other
     * people, 15.6.5, not its own sayings). */
    snprintf(w, sizeof w, "t:message f:X1BOA3 d:X1QZ3N ts:" TS_2026 " m:a reply");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    snprintf(w, sizeof w,
             "t:observation f:X3RLY7 link:lan peers:1 hears:X1BOA3 ts:" TS_2026);
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    xprsindex_set_own(st, "X3ARC1");
    snprintf(w, sizeof w, "t:message f:X3ARC1 d:X1BOA3 ts:" TS_2026 " m:from the station");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    CHECK(xprsindex_mail_count(st, "X1BOA3", 99, NULL) == 3,
          "the author's own words, a hears: mention or the station's message "
          "were counted as mail for X1BOA3 (%d)",
          xprsindex_mail_count(st, "X1BOA3", 99, NULL));
    /* The total the beacon's mail: carries: mail for others, not ours. */
    CHECK(xprsindex_mail_count(st, NULL, 99, NULL) == 5,
          "the station's total counts its own message (%d)",
          xprsindex_mail_count(st, NULL, 99, NULL));
    /* A receipt releases held mail (12.8.2): an acknowledged record is not
     * waiting, and a count that ignored the receipt said "3" for ever. */
    CHECK(xprsindex_mail_count(st, "X1BOA3", 99, skip_waiting0) == 2,
          "an acknowledged message is still counted (%d)",
          xprsindex_mail_count(st, "X1BOA3", 99, skip_waiting0));
    xprsindex_close(st);
}

/*
 * XPRS.md 36.11, in the order it states: the spool goes first, then mail for
 * callsigns that did not name this station, and mail for a callsign whose
 * t:mailbox hold: names it is the last thing an archiver may drop.
 *
 * Being present every day used to earn that last class too. It does not:
 * the section says the classes read off the packet, and a station somebody
 * declared is not outranked by a station that merely talks a lot. X1HERE is
 * here daily and declares nothing; X1DECL declares. Only X1DECL's mail is
 * promised.
 */
static void test_declared_mail_is_the_last_to_go(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, trust_all_verify);

    char w[300];
    const uint32_t day0 = 1787000000u;

    /* X1HERE turns up every day and never declares. */
    for (int d = 0; d < 5; d++) {
        snprintf(w, sizeof w,
                 "t:status f:X1HERE ts:" TS_2026 " m:morning %d", d);
        xprsindex_add(st, w, (int)strlen(w), 0, false, day0 + (uint32_t)d * 86400u);
    }
    /* X1DECL names this station as where to leave its mail (13.12). */
    snprintf(w, sizeof w,
             "t:mailbox f:X1DECL ts:" TS_2026 " hold:X3ARC1,X32DVA sig:aaa");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "declaration");

    /* Mail for each, then fill past the cap so eviction has to choose. */
    snprintf(w, sizeof w,
             "t:message f:X1QZ3N d:X1DECL ts:" TS_2025 " m:for the declarer");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "declared mail");
    snprintf(w, sizeof w,
             "t:message f:X1QZ3N d:X1HERE ts:" TS_2025 " m:for the regular");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "undeclared mail");
    for (int i = 0; i < 9000; i++) {
        snprintf(w, sizeof w, "t:info f:X1SP%02d ts:" TS_2026 " m:filler %d",
                 i % 90, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, day0);
    }
    xprsindex_set_max_bytes(st, 512u * 1024u);
    snprintf(w, sizeof w, "t:info f:X1LAST ts:" TS_2026 " m:the drop");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "post-cap add");

    xprsidx_query_t q = { .type = -1, .from = "X1QZ3N", .asker = "X1DECL",
                          .limit = 5 };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) >= 1,
          "the declarer's mail was evicted -- 36.11 keeps it longest");

    /* Eviction really ran, so the choice above was a choice: the 9000 filler
     * records filled three segments and at least one was retired. */
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    CHECK(s.segments < 3, "nothing was evicted (%u segments)",
          (unsigned)s.segments);
    xprsindex_close(st);
}

/*
 * A store full of other people's mail must still shrink when a segment
 * goes. Seen on a C3 (2026-11-23): 250 of a segment's 256 records were
 * mail for strangers, all of it was carried forward, the segment gave back
 * six records and the next one went fifty seconds later, for ever, with
 * the store held 48 s each time. Half a segment at most is carried, the
 * newest of it.
 */
static void test_strangers_mail_does_not_fill_the_store(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, trust_all_verify);
    char w[300];
    const uint32_t day0 = 1787000000u;
    for (int i = 0; i < 256 * 3; i++) {
        snprintf(w, sizeof w,
                 "t:message f:X1AA%02d d:X1ZZ%02d ts:" TS_2026 " m:letter %04d",
                 i % 40, i % 37, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, day0);
    }
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    const uint32_t before = s.count;
    xprsindex_set_max_bytes(st, s.used_bytes - 1);
    snprintf(w, sizeof w, "t:info f:X1LAST ts:" TS_2026 " m:the drop");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "post-cap add");
    xprsindex_stats(st, &s);
    CHECK(s.count + 100 <= before,
          "a retired segment gave nothing back (%u records before, %u after)",
          (unsigned)before, (unsigned)s.count);
    xprsindex_close(st);
}

/*
 * The station as a meeting point. A sealed message its author left here
 * first-hand, for somebody who has never been here and declared nothing, is
 * kept with declared mail when the store runs out of room, and so is its
 * author's identity: the letter opens only against the author's key, and the
 * reader may come months after the author's last announcement. Seen on a C3
 * (2026-11-22): the letter was held, its author's key was gone in minutes,
 * and the reader could open nothing.
 *
 * Sealed or in the clear alike: a station stores what it is given and needs
 * nobody's key for that. No such promise for a relay's copy, or past what
 * one author may leave in a day.
 */
static void test_a_letter_left_for_a_stranger(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, trust_all_verify);

    char w[300];
    const uint32_t day0 = 1787000000u;

    /* Maria announces herself, then leaves a sealed letter for Bob. */
    snprintf(w, sizeof w, "t:identity f:X1MARI ts:2026-08-17_20:53:20 k:npub1maria sig:aaa");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "the author's identity");
    snprintf(w, sizeof w, "t:message f:X1MARI d:X1BOBB ts:2026-08-17_20:53:20 x:c2VhbGVkLWxldHRlcg sig:bbb");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "the letter");
    /* The same kind of letter, but a relay's copy: carried, not promised. */
    snprintf(w, sizeof w, "t:identity f:X1FARR ts:2026-08-17_20:53:20 k:npub1far sig:aaa");
    xprsindex_add(st, w, (int)strlen(w), 0, false, day0);
    snprintf(w, sizeof w, "t:message f:X1FARR d:X1BOBB ts:2026-08-17_20:53:20 x:cmVsYXllZA sig:ccc via:X3OTHR");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "a relayed letter");
    /* Words left in the clear: kept the same. */
    snprintf(w, sizeof w, "t:message f:X1CLEA d:X1BOBB ts:2026-08-17_20:53:20 m:in the clear");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "a clear letter");

    /* One author, one day: the twenty-first is not promised. */
    for (int i = 0; i < 25; i += 1) {
        snprintf(w, sizeof w, "t:message f:X1LOUD d:X1BOBB ts:2026-08-17_20:53:20 x:bG91ZC0%02d sig:ddd", i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, day0);
    }

    /* A volume with no room to spare: only the longest-kept class is
     * carried when a segment goes. */
    for (int i = 0; i < 9000; i += 1) {
        snprintf(w, sizeof w, "t:info f:X1SP%02d ts:2026-08-17_20:53:20 m:filler %d", i % 90, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, day0);
    }
    xprsindex_host_total = 8ull * 1024u * 1024u;
    xprsindex_host_free = 16u * 1024u;
    snprintf(w, sizeof w, "t:info f:X1LAST ts:2026-08-17_20:53:20 m:the drop");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "post-cap add");

    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    CHECK(s.segments < 3, "nothing was evicted (%u segments)", (unsigned)s.segments);

    collect_t c = { 0 };
    xprsidx_query_t q = { .type = -1, .from = "X1MARI", .asker = "X1BOBB", .limit = 5,
                          .types = xprsidx_type_mask("message") };
    CHECK(xprsindex_query(st, &q, collect, &c) == 1, "the letter left first-hand is gone");
    CHECK(c.first.flags & XI_F_LEFT, "the letter is not marked as left here");

    collect_t ci = { 0 };
    xprsidx_query_t qi = { .type = -1, .from = "X1MARI", .limit = 5,
                           .types = xprsidx_type_mask("identity") };
    CHECK(xprsindex_query(st, &qi, collect, &ci) == 1,
          "the author's identity went with the spool: the letter cannot be opened");

    collect_t cf = { 0 };
    xprsidx_query_t qf = { .type = -1, .from = "X1FARR", .asker = "X1BOBB", .limit = 5,
                           .types = xprsidx_type_mask("message") };
    CHECK(xprsindex_query(st, &qf, collect, &cf) == 0, "a relay's copy was promised like a first-hand one");
    collect_t cc = { 0 };
    xprsidx_query_t qc = { .type = -1, .from = "X1CLEA", .asker = "X1BOBB", .limit = 5,
                           .types = xprsidx_type_mask("message") };
    CHECK(xprsindex_query(st, &qc, collect, &cc) == 1,
          "words left in the clear were not kept: a station needs no key to store");

    collect_t cl = { 0 };
    xprsidx_query_t ql = { .type = -1, .from = "X1LOUD", .asker = "X1BOBB", .limit = 50,
                           .types = xprsidx_type_mask("message") };
    size_t loud = xprsindex_query(st, &ql, collect, &cl);
    CHECK(loud == 20, "one author's day: %zu kept, twenty are promised", loud);

    /* A year on, the letter has waited long enough and makes room. */
    xprsindex_host_total = 0;
    xprsindex_host_free = 0;
    xprsindex_close(st);
}

/*
 * XPRS.md 25.3 and 12.11: a standing alert (scope:local, until:) and its
 * withdrawal are kept with custody mail when the spool goes, so an alert
 * posted months ago is still there for the next visitor. A warning for
 * everyone, or a local one with no end, is spool like any other.
 */
typedef struct { int n; char wire[20][XPRSIDX_WIRE_MAX + 1]; } wires_t;
static bool collect_wires(const xprsidx_rec_t *rec, void *ctx)
{
    wires_t *w = ctx;
    if (w->n >= 20) return false;
    memcpy(w->wire[w->n], rec->wire, rec->len);
    w->wire[w->n][rec->len] = 0;
    w->n++;
    return true;
}

static void test_standing_alerts_are_carried(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    char w[300];
    const uint32_t day0 = 1787000000u;
    const char *alert = "t:warning f:X1QZ3N kind:flood sev:watch scope:local "
                        "ts:" TS_2026 " until:2099-01-01_00:00:00 m:car park";
    const char *gone = "t:info f:X1QZ3N scope:local ts:" TS_2026
                       " until:2099-01-01_00:00:00 r:abcdef remove:info";
    const char *wide = "t:warning f:X1WIDE kind:fire sev:danger "
                       "ts:" TS_2026 " until:2099-01-01_00:00:00 m:everyone";
    const char *open = "t:info f:X1OPEN kind:fog scope:local ts:" TS_2026
                       " m:no end";
    CHECK(xprsindex_add(st, alert, (int)strlen(alert), 0, false, day0), "alert");
    CHECK(xprsindex_add(st, gone, (int)strlen(gone), 0, false, day0), "withdrawal");
    CHECK(xprsindex_add(st, wide, (int)strlen(wide), 0, false, day0), "wide");
    CHECK(xprsindex_add(st, open, (int)strlen(open), 0, false, day0), "open");
    for (int i = 0; i < 9000; i++) {
        snprintf(w, sizeof w, "t:status f:X1SP%02d ts:" TS_2026 " m:filler %d",
                 i % 90, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, day0);
    }
    /* Just under what it holds: one segment goes, and there is room for
     * class 2 afterwards (12.11 carries custody only while there is). */
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    const uint32_t before = s.segments;
    xprsindex_set_max_bytes(st, s.used_bytes - 1);
    snprintf(w, sizeof w, "t:status f:X1LAST ts:" TS_2026 " m:the drop");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, day0), "post-cap add");
    xprsindex_stats(st, &s);
    CHECK(s.segments < before, "nothing was evicted (%u segments)", (unsigned)s.segments);

    static wires_t c;
    c.n = 0;
    xprsidx_query_t q = { .type = -1,
                          .types = xprsidx_type_mask("warning,info"),
                          .limit = 20 };
    xprsindex_query(st, &q, collect_wires, &c);
    bool got_alert = false, got_gone = false, got_wide = false, got_open = false;
    for (int i = 0; i < c.n; i++) {
        if (strstr(c.wire[i], "m:car park")) got_alert = true;
        if (strstr(c.wire[i], "remove:info")) got_gone = true;
        if (strstr(c.wire[i], "m:everyone")) got_wide = true;
        if (strstr(c.wire[i], "m:no end")) got_open = true;
    }
    CHECK(got_alert, "the standing alert went with the spool (25.3)");
    CHECK(got_gone, "its withdrawal went, which would bring the alert back");
    CHECK(!got_wide, "a warning for everyone was carried like an alert");
    CHECK(!got_open, "a local notice with no until: was carried like an alert");
    xprsindex_close(st);
}

/*
 * `only:` is a CALLSIGN (36.6) and `kind:` is a TYPE (25.2). Reading only: as
 * a type made only:message appear to work while the spec's own only:X5A3F2
 * matched nothing at all.
 */
static void test_only_is_a_callsign(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");

    const char *a = "t:message f:X1AAAA ts:" TS_2026 " m:from aaaa";
    const char *b = "t:message f:X1BBBB ts:" TS_2026 " m:from bbbb";
    const char *o = "t:observation f:X1AAAA ts:" TS_2026 " link:lan peers:1";
    xprsindex_add(st, a, (int)strlen(a), 0, false, 0);
    xprsindex_add(st, b, (int)strlen(b), 0, false, 0);
    xprsindex_add(st, o, (int)strlen(o), 0, false, 0);

    /* only: picks the station, whatever the type. */
    xprsidx_query_t q = { .type = -1, .only = "X1AAAA", .limit = 10,
                          .trusted = true };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 2,
          "only: did not match a callsign across types");

    /* kind: picks the type, whatever the station. */
    xprsidx_query_t q2 = { .type = xprsidx_type_code("message"), .limit = 10,
                           .trusted = true };
    collect_t c2 = { 0 };
    CHECK(xprsindex_query(st, &q2, collect, &c2) == 2,
          "kind: did not match a type across stations");

    /* Together they intersect. */
    xprsidx_query_t q3 = { .type = xprsidx_type_code("message"),
                           .only = "X1AAAA", .limit = 10, .trusted = true };
    collect_t c3 = { 0 };
    CHECK(xprsindex_query(st, &q3, collect, &c3) == 1,
          "only: and kind: did not intersect");

    /* With neither, a replay serves the talking and not the beacons. */
    xprsidx_query_t q4 = { .type = -1, .talk_only = true, .limit = 10,
                           .trusted = true };
    collect_t c4 = { 0 };
    CHECK(xprsindex_query(st, &q4, collect, &c4) == 2,
          "an unfiltered replay handed back presence chatter");
    xprsindex_close(st);
}

/* XPRS.md 25.2: kind: may be a comma-separated list, and 36.9.3's
 * neighbourhood ask depends on it. The failure this pins: the responder used
 * to truncate the list into a 16-byte buffer, xprsidx_type_code mapped the
 * fragment to OTHER, and the replay served nothing -- silently, for exactly
 * the ask the spec standardises. */
static void test_kind_takes_a_list(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");

    const char *m = "t:message f:X1AAAA ts:" TS_2026 " m:town channel";
    const char *i = "t:info f:X1BBBB pos:38.72,-9.14 kind:rain ts:" TS_2026;
    const char *w = "t:warning f:X3RLY7 kind:fire sev:danger ts:" TS_2026;
    const char *o = "t:observation f:X1AAAA ts:" TS_2026 " link:lan peers:1";
    xprsindex_add(st, m, (int)strlen(m), 0, false, 0);
    xprsindex_add(st, i, (int)strlen(i), 0, false, 0);
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    xprsindex_add(st, o, (int)strlen(o), 0, false, 0);

    /* The mask parser itself. */
    CHECK(xprsidx_type_mask(NULL) == 0, "NULL did not map to no-mask");
    CHECK(xprsidx_type_mask("") == 0, "empty did not map to no-mask");
    CHECK(xprsidx_type_mask("message") == (1u << XI_T_MESSAGE),
          "single name did not map to its bit");
    CHECK(xprsidx_type_mask("info,warning") ==
              ((1u << XI_T_INFO) | (1u << XI_T_WARNING)),
          "list did not OR its bits");
    CHECK(xprsidx_type_mask("nonsense") == (1u << XI_T_OTHER),
          "unknown name did not map to OTHER, as storage does");

    /* The 36.9.3 ask, minus the kinds this store happens not to hold. */
    xprsidx_query_t q = {
        .type = -1,
        .types = xprsidx_type_mask("info,warning,event,status,blog,message"),
        .limit = 10, .trusted = true,
    };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 3,
          "the list ask did not match every listed type");

    /* A one-entry list behaves exactly like the single form. */
    xprsidx_query_t q1 = { .type = -1, .types = xprsidx_type_mask("message"),
                           .limit = 10, .trusted = true };
    collect_t c1 = { 0 };
    CHECK(xprsindex_query(st, &q1, collect, &c1) == 1,
          "a one-entry list diverged from the single form");

    /* The mask REPLACES talk_only: the asker said what it wants, and what it
     * wants here includes a presence type an unfiltered replay would drop. */
    xprsidx_query_t q2 = { .type = -1,
                           .types = xprsidx_type_mask("observation"),
                           .talk_only = true, .limit = 10, .trusted = true };
    collect_t c2 = { 0 };
    CHECK(xprsindex_query(st, &q2, collect, &c2) == 1,
          "a listed presence type was suppressed by talk_only");
    xprsindex_close(st);
}

/* The owner's order (2026-12-10): a small store (a C3) keeps what people
 * wrote and its regulars' traffic, not visitors' beacons and other stations'
 * commands and results. */
static void test_small_store_keeps_people_first(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_max_bytes(st, 1024u * 1024u);
    const uint32_t day0 = 1787000000u;
    const char *keep[] = {
        "t:message f:X1VIS1 ts:" TS_2026 " m:hello all",
        "t:message f:X1VIS1 d:X1AWAY ts:" TS_2026 " m:for you",
        "t:receipt f:X1AWAY d:X1VIS1 ts:" TS_2026 " r:abcdef",
        "t:warning f:X1VIS2 kind:fire sev:danger ts:" TS_2026 " m:fire",
        "t:identity f:X1VIS3 ts:" TS_2026 " k:npub1xyz",
        "t:command f:X3OTH1 d:X3ARC1 ts:" TS_2026 " cmd:history",
    };
    for (unsigned i = 0; i < sizeof keep / sizeof keep[0]; i++)
        CHECK(xprsindex_add(st, keep[i], (int)strlen(keep[i]), 0, false, day0),
              "not kept on a small store: %s", keep[i]);
    const char *skip[] = {
        "t:command f:X3OTH1 d:X3OTH2 ts:" TS_2026 " cmd:history since:1",
        "t:result f:X3OTH2 d:X3OTH1 ts:" TS_2026 " code:200",
        "t:observation f:X3OTH1 ts:" TS_2026 " uptime:5",
    };
    for (unsigned i = 0; i < sizeof skip / sizeof skip[0]; i++)
        CHECK(!xprsindex_add(st, skip[i], (int)strlen(skip[i]), 0, false, day0),
              "a visitor's station talk was kept: %s", skip[i]);
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    CHECK(s.skipped == 3, "skipped %u, wanted 3", (unsigned)s.skipped);

    /* Heard on three days, X3OTH1 is a regular: its traffic is kept. */
    char w[200];
    for (int d = 1; d <= 3; d++) {
        snprintf(w, sizeof w, "t:status f:X3OTH1 ts:" TS_2026 " m:day %d", d);
        xprsindex_add(st, w, (int)strlen(w), 0, false, day0 + (uint32_t)d * 86400u);
    }
    const char *reg = "t:command f:X3OTH1 d:X3OTH2 ts:" TS_2026 " cmd:history since:2";
    CHECK(xprsindex_add(st, reg, (int)strlen(reg), 0, false, day0 + 4u * 86400u),
          "a regular's command was not kept");

    /* A big store keeps everything, as before. */
    xprsindex_set_max_bytes(st, 64u * 1024u * 1024u);
    const char *vis = "t:result f:X3OTH9 d:X3OTH8 ts:" TS_2026 " code:200";
    CHECK(xprsindex_add(st, vis, (int)strlen(vis), 0, false, day0),
          "a big store refused a visitor's result");
    xprsindex_close(st);
}

static void test_retention_priorities(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, trust_all_verify);

    /* X1FAV declares this station its mailbox (class 3 for its mail). */
    const char *decl =
        "t:mailbox f:X1FAV ts:" TS_2026 " hold:X3ARC1,X3OTHER sig:aaa";
    CHECK(xprsindex_add(st, decl, (int)strlen(decl), 0, false, 0),
          "declaration not stored");

    /* Mail for the declared callsign, mail for a stranger, and spool. */
    char w[300];
    snprintf(w, sizeof w,
             "t:message f:X1QZ3N d:X1FAV ts:" TS_2025 " m:for the favourite");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, 0), "fav mail");
    snprintf(w, sizeof w,
             "t:message f:X1QZ3N d:X1WHO ts:" TS_2025 " m:custody mail");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, 0), "custody mail");
    for (int i = 0; i < 9000; i++) {   /* fill past two segments of spool */
        snprintf(w, sizeof w,
                 "t:info f:X1SP%02d ts:" TS_2026 " m:spool filler %d",
                 i % 90, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }

    /* Cap below the store's size: eviction must fire on the next add. The
     * 9000 fillers are about a megabyte in three segments; at 300 KB the
     * store is still over budget once the oldest segment goes, so class 2
     * cannot be carried. */
    const uint64_t cap = 300u * 1024u;
    xprsindex_set_max_bytes(st, cap);
    snprintf(w, sizeof w, "t:info f:X1LAST ts:" TS_2026 " m:the drop");
    CHECK(xprsindex_add(st, w, (int)strlen(w), 0, false, 0), "post-cap add");

    /*
     * 36.11 is an ORDER, not a set. Class 3 -- mail for a station that chose
     * this one -- must survive; class 2, somebody else's mail carried as a
     * favour, is what pays when the store is still over budget after the
     * segment goes.
     *
     * The old version of this test asserted only that BOTH survived, which is
     * why nobody noticed that xi_evict_locked computed the class and threw the
     * answer away: classes 2 and 3 were the same thing and the test could not
     * tell.
     */
    xprsidx_query_t q = { .type = -1, .from = "X1QZ3N", .asker = "X1FAV",
                          .limit = 5 };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) >= 1,
          "declared mail was evicted");
    xprsidx_query_t q2 = { .type = -1, .from = "X1QZ3N", .asker = "X1WHO",
                           .limit = 5 };
    collect_t c2 = { 0 };
    size_t custody = xprsindex_query(st, &q2, collect, &c2);
    CHECK(custody == 0, "custody mail outlived the budget it should have paid");
    xprsidx_query_t q3 = { .type = -1, .from = "X1SP00", .limit = 500,
                           .trusted = true };
    collect_t c3 = { 0 };
    size_t remaining = xprsindex_query(st, &q3, collect, &c3);
    xprsidx_stats_t xs;
    xprsindex_stats(st, &xs);
    CHECK(xs.used_bytes <= cap, "store did not shrink under its cap "
          "(%llu bytes in %u segments)", (unsigned long long)xs.used_bytes,
          (unsigned)xs.segments);
    (void)remaining;

    /* The newest-ts the store reports is the catch-up since: (36.10). */
    CHECK(xprsindex_newest_ts(st) >= xprsindex_ts_to_epoch(TS_2026,
          (int)strlen(TS_2026)), "newest ts wrong");
    xprsindex_close(st);
}

/* ── variable-length records ─────────────────────────────────────────────── */

/* A record costs its header and its own bytes, not a 320-byte slot. */
static void test_records_take_only_their_bytes(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_ready(st), "store did not open");

    char w[300];
    uint64_t wire = 0;
    for (int i = 0; i < 100; i++) {
        int n = snprintf(w, sizeof w, "t:message f:X1AB%02d d:X1CD%02d ts:" TS_2026
                         " m:hi %d", i % 50, i % 7, i);
        CHECK(xprsindex_add(st, w, n, -50, false, 0), "add %d", i);
        wire += (uint64_t)n;
    }
    /* A full-size packet round-trips byte for byte. */
    memset(w, 'x', sizeof w);
    int head = snprintf(w, sizeof w, "t:info f:X1BIG0 ts:" TS_2026 " m:");
    w[head] = 'x';
    w[250] = '\0';
    CHECK(xprsindex_add(st, w, 250, -50, false, 0), "a 250-byte packet");
    wire += 250;

    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    /* The segment's table is not in it (v3): it is written beside it, once,
     * when the segment is sealed, and this one is still being written. */
    const uint64_t expect = 8u + 101u * 56u + wire;
    CHECK(s.used_bytes == expect, "used %llu bytes, expected %llu",
          (unsigned long long)s.used_bytes, (unsigned long long)expect);
    CHECK(s.used_bytes * 2 < 101u * 320u,
          "short packets still cost more than half a fixed slot each");

    xprsidx_rec_t r;
    CHECK(xprsindex_get(st, 100, &r) && r.len == 250 && memcmp(r.wire, w, 250) == 0,
          "the 250-byte packet did not come back whole");
    CHECK(xprsindex_get(st, 3, &r) && strcmp(r.from, "X1AB03") == 0 &&
          strcmp(r.to, "X1CD03") == 0 && (r.flags & 0x01),
          "the metadata did not come back");
    xprsindex_close(st);

    /* And all of it after a reopen. */
    st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_get(st, 100, &r) && r.len == 250, "lost across a reopen");
    xprsindex_stats(st, &s);
    CHECK(s.used_bytes == expect, "reopen counted %llu bytes, expected %llu",
          (unsigned long long)s.used_bytes, (unsigned long long)expect);
    const char *more = "t:status f:X1MORE ts:" TS_2026 " m:after";
    CHECK(xprsindex_add(st, more, (int)strlen(more), 0, false, 0), "add after reopen");
    CHECK(xprsindex_latest_index(st) == 101, "next index after reopen is %u",
          (unsigned)xprsindex_latest_index(st));
    xprsindex_close(st);
}

/* A store keeps the segment size it was made with: a record's segment is
 * index / slots, and a reopen with another number would look in the wrong
 * file for every record. */
static void test_segment_size_is_the_stores(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    char w[300];
    for (int i = 0; i < 600; i++) {
        int n = snprintf(w, sizeof w, "t:info f:X1S%03d ts:" TS_2026 " m:%d", i, i);
        xprsindex_add(st, w, n, 0, false, 0);
    }
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    CHECK(s.segments == 3, "600 records in 256-slot segments are 3, got %u",
          (unsigned)s.segments);
    xprsindex_close(st);

    st = xprsindex_open(dir);                  /* asks for the default 4096 */
    xprsidx_rec_t r;
    CHECK(xprsindex_get(st, 599, &r) && strcmp(r.from, "X1S599") == 0,
          "a reopen with another size lost record 599");
    CHECK(xprsindex_add(st, "t:info f:X1NEXT ts:" TS_2026 " m:n", 33, 0, false, 0),
          "add after a reopen with another size");
    xprsindex_stats(st, &s);
    CHECK(s.segments == 3, "a reopen with another size made a new segment (%u)",
          (unsigned)s.segments);
    xprsindex_close(st);
}

/* Small segments are what let a sub-megabyte volume hold an archive: the
 * segment being written is never evicted, so it bounds what the budget can
 * get back to. 1000+ messages under 300 KB, and the oldest go first. */
static void test_small_volume_keeps_a_thousand(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    const uint64_t cap = 300u * 1024u;
    xprsindex_set_max_bytes(st, cap);
    char w[300];
    for (int i = 0; i < 5000; i++) {
        int n = snprintf(w, sizeof w, "t:message f:X1T%03d ts:" TS_2026
                         " m:a message of an ordinary length, number %d", i % 500, i);
        xprsindex_add(st, w, n, 0, false, 0);
    }
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    CHECK(s.used_bytes <= cap, "over budget: %llu bytes",
          (unsigned long long)s.used_bytes);
    xprsidx_query_t q = { .type = -1, .limit = 5000, .trusted = true };
    collect_t c = { 0 };
    size_t held = xprsindex_query(st, &q, collect, &c);
    CHECK(held >= 1000, "a 300 KB store held only %zu messages", held);
    CHECK(c.n > 0 && strstr(c.last.wire, "number 4999") != NULL,
          "the newest message is not the last one kept");
    xprsidx_rec_t r;
    CHECK(!xprsindex_get(st, 0, &r), "the oldest message survived eviction");
    /* The message tail indexes what is kept, not everything ever heard. */
    char tail[256];
    snprintf(tail, sizeof tail, "%s/t/00.idx", dir);
    FILE *tf = fopen(tail, "rb");
    long tsize = -1;
    if (tf) { fseek(tf, 0, SEEK_END); tsize = ftell(tf); fclose(tf); }
    CHECK(tsize > 0 && tsize < (long)(held * 4 + 2048),
          "the message tail is %ld bytes for %zu kept records", tsize, held);
    xprsidx_query_t qt = { .type = 0, .newest_first = true, .limit = 3,
                           .trusted = true };
    collect_t ct = { 0 };
    CHECK(xprsindex_query(st, &qt, collect, &ct) == 3 &&
          strstr(ct.first.wire, "number 4999") != NULL,
          "the trimmed tail no longer finds the newest messages");
    xprsindex_close(st);
}

/* The record layout every store wrote before this format, mirrored here so
 * a test can lay one down the way a station already in the field has it. */
typedef struct __attribute__((packed)) {
    uint32_t index, ts;
    int8_t rssi;
    uint8_t flags, type, bearer;
    uint16_t len;
    char id[8], from[16], to[16];
    char wire[251];
    uint8_t pad[15];
} old_rec_t;

static void old_write(FILE *f, uint32_t index, const char *from, const char *wire)
{
    old_rec_t r;
    memset(&r, 0, sizeof r);
    r.index = index;
    r.ts = xi_expect_ts(TS_2025);
    r.type = 9;                                  /* info */
    r.len = (uint16_t)strlen(wire);
    snprintf(r.from, sizeof r.from, "%s", from);
    memcpy(r.wire, wire, r.len);
    fseek(f, (long)index * 320L, SEEK_SET);
    fwrite(&r, sizeof r, 1, f);
}

/* A station updated in the field keeps its archive: the old 320-byte
 * segments are read as they are, new records go into new-format segments
 * after them, and eviction retires the old ones like any other. */
static void test_old_segments_still_read(const char *dir)
{
    rm_rf(dir);
    char sub[256];
    snprintf(sub, sizeof sub, "mkdir -p '%s'", dir);
    if (system(sub) != 0) { CHECK(0, "mkdir"); return; }
    CHECK(sizeof(old_rec_t) == 320, "the mirrored old record is not 320 bytes");

    char path[256];
    snprintf(path, sizeof path, "%s/seg_%010u.bin", dir, 0u);
    FILE *f = fopen(path, "w+b");
    CHECK(f != NULL, "could not lay down an old segment");
    if (!f) return;
    old_write(f, 1, "X1OLD1", "t:info f:X1OLD1 ts:" TS_2025 " m:from before");
    old_write(f, 2, "X1OLD2", "t:info f:X1OLD2 ts:" TS_2025 " m:also before");
    fclose(f);

    xprsidx_t *st = xprsindex_open2(dir, 256);   /* old segments are 4096 */
    xprsidx_rec_t r;
    CHECK(xprsindex_get(st, 1, &r) && strcmp(r.from, "X1OLD1") == 0,
          "an old record did not read back");
    CHECK(xprsindex_get(st, 2, &r) && strstr(r.wire, "also before") != NULL,
          "the second old record did not read back");
    xprsidx_stats_t ss;
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 3, "held counts the old segment's empty slots: %u",
          (unsigned)ss.count);

    const char *n1 = "t:info f:X1NEW1 ts:" TS_2026 " m:after the update";
    CHECK(xprsindex_add(st, n1, (int)strlen(n1), 0, false, 0), "new record");
    CHECK(xprsindex_latest_index(st) == 4096,
          "the new record should start the next segment, got index %u",
          (unsigned)xprsindex_latest_index(st));
    xprsidx_query_t q = { .type = -1, .limit = 10, .trusted = true };
    collect_t c = { 0 };
    CHECK(xprsindex_query(st, &q, collect, &c) == 3, "wanted old+old+new, got %d", c.n);
    CHECK(strcmp(c.first.from, "X1OLD1") == 0 && strcmp(c.last.from, "X1NEW1") == 0,
          "out of order: %s .. %s", c.first.from, c.last.from);
    xprsindex_close(st);

    /* Reopened: still both formats, and the next record follows the last. */
    st = xprsindex_open(dir);
    const char *n2 = "t:info f:X1NEW2 ts:" TS_2026 " m:later";
    CHECK(xprsindex_add(st, n2, (int)strlen(n2), 0, false, 0), "second new record");
    CHECK(xprsindex_latest_index(st) == 4097, "index after reopen is %u",
          (unsigned)xprsindex_latest_index(st));
    CHECK(xprsindex_get(st, 1, &r) && strcmp(r.from, "X1OLD1") == 0,
          "old record lost across a reopen");
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 5, "held after a reopen: %u", (unsigned)ss.count);

    /* Over budget: the old segment is the oldest, so it is the one to go. */
    xprsindex_set_max_bytes(st, 1000);   /* the old segment alone is 960 */
    const char *n3 = "t:info f:X1NEW3 ts:" TS_2026 " m:trigger";
    xprsindex_add(st, n3, (int)strlen(n3), 0, false, 0);
    CHECK(!xprsindex_get(st, 1, &r), "the old segment was not evicted");
    CHECK(xprsindex_get(st, 4096, &r) && strcmp(r.from, "X1NEW1") == 0,
          "eviction took the new segment instead");
    FILE *gone = fopen(path, "rb");
    CHECK(gone == NULL, "the old segment file is still there");
    if (gone) fclose(gone);
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 3, "held after the old segment went: %u", (unsigned)ss.count);
    xprsindex_close(st);
}

/* A T-Deck's first boot after the update made its first new-format segment
 * and was reset before the file's size reached the directory, so its second
 * boot read no slot count, took the board's own (2048) and laid that segment
 * down again with it. With old segments on the volume the slot count is
 * 4096 whatever is asked, and a segment in another layout starts over. */
static void test_old_segments_fix_the_slot_count(const char *dir)
{
    rm_rf(dir);
    char sub[256];
    snprintf(sub, sizeof sub, "mkdir -p '%s'", dir);
    if (system(sub) != 0) { CHECK(0, "mkdir"); return; }
    char path[256];
    snprintf(path, sizeof path, "%s/seg_%010u.bin", dir, 0u);
    FILE *f = fopen(path, "w+b");
    if (!f) { CHECK(0, "old segment"); return; }
    old_write(f, 0, "X1OLD1", "t:info f:X1OLD1 ts:" TS_2025 " m:one");
    old_write(f, 1, "X1OLD2", "t:info f:X1OLD2 ts:" TS_2025 " m:two");
    fclose(f);
    /* The 2048-slot segment, with one record in it. */
    snprintf(path, sizeof path, "%s/seg_%010u.v2", dir, 4096u);
    f = fopen(path, "w+b");
    if (!f) { CHECK(0, "new segment"); return; }
    struct __attribute__((packed)) { uint32_t m; uint16_t v, slots; } h =
        { 0x32564958u, 2, 2048 };
    fwrite(&h, sizeof h, 1, f);
    uint32_t off = 8 + 2048 * 4;
    fwrite(&off, 4, 1, f);
    for (int i = 1; i < 2048; i++) { uint32_t z = 0; fwrite(&z, 4, 1, f); }
    char junk[300];
    memset(junk, 0x5A, sizeof junk);
    fwrite(junk, sizeof junk, 1, f);
    fclose(f);

    xprsidx_t *st = xprsindex_open2(dir, 2048);
    xprsidx_stats_t ss;
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 2, "held: %u", (unsigned)ss.count);
    xprsidx_rec_t r;
    CHECK(!xprsindex_get(st, 4096, &r), "read a record out of another layout");
    const char *n1 = "t:info f:X1NEW1 ts:" TS_2026 " m:after";
    CHECK(xprsindex_add(st, n1, (int)strlen(n1), 0, false, 0), "new record");
    CHECK(xprsindex_latest_index(st) == 4096, "new record at %u",
          (unsigned)xprsindex_latest_index(st));
    CHECK(xprsindex_get(st, 4096, &r) && strcmp(r.from, "X1NEW1") == 0,
          "the new record did not read back");
    CHECK(xprsindex_get(st, 1, &r) && strcmp(r.from, "X1OLD2") == 0,
          "an old record was lost");
    xprsindex_close(st);
    st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_get(st, 4096, &r) && strcmp(r.from, "X1NEW1") == 0,
          "the new record did not survive a reopen");
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 3, "held after reopen: %u", (unsigned)ss.count);
    xprsindex_close(st);
}

/* The newest segment cut off before its header was down: the slot count
 * comes from an older one, not from what the caller asks. */
static void test_torn_newest_keeps_the_slot_count(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    char wire[128];
    for (int i = 0; i < 300; i++) {
        snprintf(wire, sizeof wire, "t:info f:X1TORN ts:" TS_2026 " m:number %d", i);
        xprsindex_add(st, wire, (int)strlen(wire), 0, false, 0);
    }
    xprsindex_close(st);
    char path[256];
    snprintf(path, sizeof path, "%s/seg_%010u.v3", dir, 256u);
    FILE *f = fopen(path, "w");   /* truncated to nothing */
    if (f) fclose(f);
    st = xprsindex_open2(dir, 2048);
    xprsidx_rec_t r;
    CHECK(xprsindex_get(st, 5, &r) && strstr(r.wire, "number 5 ") == NULL &&
          strstr(r.wire, "number 5") != NULL, "an old record moved");
    const char *n1 = "t:info f:X1TORN ts:" TS_2026 " m:after";
    CHECK(xprsindex_add(st, n1, (int)strlen(n1), 0, false, 0), "new record");
    uint32_t at = xprsindex_latest_index(st);
    CHECK(at == 256 && xprsindex_get(st, at, &r) && strstr(r.wire, "m:after"),
          "the new record went to %u", (unsigned)at);
    xprsindex_close(st);
}

static void test_seg_records_follow_the_budget(void)
{
    CHECK(xprsindex_seg_records(384u * 1024u) == 256, "832 KB flash: %u",
          (unsigned)xprsindex_seg_records(384u * 1024u));
    CHECK(xprsindex_seg_records(3000u * 1024u) == 1024, "Heltec V3: %u",
          (unsigned)xprsindex_seg_records(3000u * 1024u));
    CHECK(xprsindex_seg_records(9000u * 1024u) == 2048, "11 MB flash: %u",
          (unsigned)xprsindex_seg_records(9000u * 1024u));
    CHECK(xprsindex_seg_records(1ull << 30) == 4096, "always-on: %u",
          (unsigned)xprsindex_seg_records(1ull << 30));
    CHECK(xprsindex_seg_records(0) == 256, "no budget: %u",
          (unsigned)xprsindex_seg_records(0));
}

/* A volume that has to be formatted keeps what 12.11 keeps longest: the
 * declarations and the mail, declared mail first; the spool is left. */
static void test_rescue_keeps_the_mail(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, trust_all_verify);
    char w[300];
    snprintf(w, sizeof w, "t:mailbox f:X1DECL ts:" TS_2026 " hold:X3ARC1 sig:aaa");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    snprintf(w, sizeof w, "t:message f:X1QZ3N d:X1HERE ts:" TS_2025 " m:for the regular");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    snprintf(w, sizeof w, "t:message f:X1QZ3N d:X1DECL ts:" TS_2025 " m:for the declarer");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    snprintf(w, sizeof w, "t:message f:X1QZ3N d:X1HERE ts:" TS_2025
             " until:2025-01-02_00:00:00 m:expired");
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    for (int i = 0; i < 50; i++) {
        snprintf(w, sizeof w, "t:info f:X1SP%02d ts:" TS_2026 " m:spool %d", i, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }

    static uint8_t buf[8192];
    uint32_t nrec = 0;
    size_t used = xprsindex_rescue_mail(st, buf, sizeof buf, &nrec);
    CHECK(nrec == 2, "rescued %u mail records, wanted 2", (unsigned)nrec);

    /* Too small for both: the declared one is the one kept. */
    static uint8_t small[90];
    uint32_t nsmall = 0;
    size_t used_small = xprsindex_rescue_mail(st, small, sizeof small, &nsmall);
    xprsindex_close(st);

    rm_rf(dir);
    st = xprsindex_open(dir);
    xprsindex_set_own(st, "X3ARC1");
    CHECK(xprsindex_restore_mail(st, buf, used) == 2, "restore wrote too few");
    CHECK(xprsindex_mail_count(st, "X1DECL", 99, NULL) == 1, "declared mail lost");
    CHECK(xprsindex_mail_count(st, "X1HERE", 99, NULL) == 1,
          "other mail lost, or the expired one came back");
    xprsidx_stats_t ss;
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 2, "the spool came back: %u held", (unsigned)ss.count);
    /* The declaration came across: rescued again, declared mail goes first. */
    uint32_t again = 0;
    xprsindex_rescue_mail(st, small, sizeof small, &again);
    xprsindex_close(st);

    rm_rf(dir);
    st = xprsindex_open(dir);
    CHECK(nsmall == 1 && xprsindex_restore_mail(st, small, used_small) == 1,
          "a small buffer kept %u records", (unsigned)nsmall);
    CHECK(xprsindex_mail_count(st, "X1DECL", 99, NULL) == 1 &&
          xprsindex_mail_count(st, "X1HERE", 99, NULL) == 0,
          "a small buffer kept the wrong mail");
    CHECK(again == 1, "after a restore the declaration was gone");
    xprsindex_close(st);
}

/* A restore that fills several segments: each one's table goes down when the
 * next one starts, and every record reads back. */
static void test_restore_across_segments(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    char w[300];
    for (int i = 0; i < 600; i++) {
        snprintf(w, sizeof w, "t:message f:X1QZ3N d:X1R%03d ts:" TS_2025 " m:mail %d",
                 i % 500, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }
    static uint8_t buf[128 * 1024];
    uint32_t n = 0;
    size_t used = xprsindex_rescue_mail(st, buf, sizeof buf, &n);
    xprsindex_close(st);
    CHECK(n == 600, "rescued %u of 600", (unsigned)n);
    rm_rf(dir);
    st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_restore_mail(st, buf, used) == 600, "restore fell short");
    CHECK(xprsindex_mail_count(st, NULL, 1000, NULL) == 600, "mail count after restore: %d",
          xprsindex_mail_count(st, NULL, 1000, NULL));
    xprsidx_rec_t r;
    CHECK(xprsindex_get(st, 255, &r) && xprsindex_get(st, 256, &r) &&
          xprsindex_get(st, 599, &r) && strstr(r.wire, "mail 599"),
          "a record at a segment edge did not read back");
    xprsindex_close(st);
    st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_get(st, 599, &r) && strstr(r.wire, "mail 599"),
          "the last segment's table did not survive a reopen");
    xprsindex_close(st);
}

/* Mail re-aired every few minutes among a busy channel's beacons is kept
 * once, not once per re-air. */
static void test_mail_is_kept_once(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    const char *m = "t:message f:X1QZ3N d:X1BOA3 ts:" TS_2025 " m:once only";
    char w[200];
    for (int round = 0; round < 20; round++) {
        xprsindex_add(st, m, (int)strlen(m), 0, false, 0);
        for (int i = 0; i < 50; i++) {
            snprintf(w, sizeof w, "t:info f:X1SP%02d ts:" TS_2026 " m:round %d %d",
                     i, round, i);
            xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
        }
    }
    CHECK(xprsindex_mail_count(st, "X1BOA3", 99, NULL) == 1,
          "the same mail was kept %d times", xprsindex_mail_count(st, "X1BOA3", 99, NULL));
    xprsindex_close(st);
    /* And after a restart, when the relays are still airing it. */
    st = xprsindex_open(dir);
    const char *chat = "t:message f:X1QZ3N ts:" TS_2025 " scope:local m:room chat";
    xprsindex_add(st, chat, (int)strlen(chat), 0, false, 0);
    xprsindex_close(st);
    st = xprsindex_open(dir);
    const char *again = "t:message f:X1QZ3N ts:" TS_2025 " scope:local via:X1RLY1 m:room chat";
    CHECK(!xprsindex_add(st, again, (int)strlen(again), 0, false, 0),
          "a relayed copy was stored again after a restart");
    CHECK(xprsindex_mail_count(st, "X1BOA3", 99, NULL) == 1, "mail kept twice after a restart");
    xprsindex_close(st);
}

/* The chat page's question, message+reaction+status newest first, answered
 * from the type tails: the same records, in the same order, as a full walk. */
typedef struct { int n; uint32_t idx[300]; } idxlist_t;
static bool collect_idx(const xprsidx_rec_t *r, void *ctx)
{
    idxlist_t *l = ctx;
    if (l->n < 300) l->idx[l->n++] = r->index;
    return true;
}
static void test_chat_kinds_from_tails(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    char w[200];
    for (int i = 0; i < 900; i++) {
        if (i % 9 == 0)
            snprintf(w, sizeof w, "t:message f:X1QZ3N ts:" TS_2026 " m:chat %d", i);
        else if (i % 31 == 0)
            snprintf(w, sizeof w, "t:status f:X1QZ3N ts:" TS_2026 " m:status %d", i);
        else
            snprintf(w, sizeof w, "t:info f:X1SP%02d ts:" TS_2026 " m:noise %d", i % 40, i);
        xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
    }
    uint32_t mask = xprsidx_type_mask("message,reaction,status");
    xprsidx_query_t fast = { .type = -1, .types = mask, .newest_first = true,
                             .limit = 60, .trusted = true };
    idxlist_t a = { 0 }, b = { 0 };
    xprsindex_query(st, &fast, collect_idx, &a);
    /* The walk: the same question with a time range forces the range path. */
    xprsidx_query_t walk = fast;
    walk.since_ts = 1;
    xprsindex_query(st, &walk, collect_idx, &b);
    bool same = a.n == b.n;
    for (int i = 0; same && i < a.n; i++) same = a.idx[i] == b.idx[i];
    CHECK(a.n == 60 && same, "tails gave %d, the walk %d, same order %d", a.n, b.n, same);
    xprsindex_close(st);
}

/* XPRS.md 9.11: a record heard on a bearer wider than its scope is marked
 * out of range when it is accepted; the LoRa switch moves LoRa into local. */
static void test_out_of_range_is_marked(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    struct { const char *w; int bearer; bool lora_local; bool out; } c[] = {
        { "t:message f:X1AA01 ts:" TS_2026 " scope:local m:a",    XI_B_BLE,  false, false },
        { "t:message f:X1AA02 ts:" TS_2026 " scope:local m:b",    XI_B_RNS,  false, true  },
        { "t:message f:X1AA03 ts:" TS_2026 " scope:local m:c",    XI_B_LORA, false, true  },
        { "t:message f:X1AA04 ts:" TS_2026 " scope:local m:d",    XI_B_LORA, true,  false },
        { "t:message f:X1AA05 ts:" TS_2026 " scope:regional m:e", XI_B_LORA, false, false },
        { "t:message f:X1AA06 ts:" TS_2026 " scope:regional m:f", XI_B_RNS,  false, true  },
        { "t:message f:X1AA07 ts:" TS_2026 " m:g",                XI_B_RNS,  false, false },
        { "t:message f:X1AA08 ts:" TS_2026 " scope:valley m:h",   XI_B_BLE,  false, true  },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        xprsindex_set_lora_local(st, c[i].lora_local);
        CHECK(xprsindex_add2(st, c[i].w, (int)strlen(c[i].w), 0, false, 0, c[i].bearer),
              "add %zu", i);
        xprsidx_rec_t r;
        CHECK(xprsindex_get(st, (uint32_t)i, &r) &&
              !!(r.flags & XI_F_OUTRANGE) == c[i].out,
              "case %zu: out of range should be %d", i, c[i].out);
    }
    xprsindex_close(st);
}

/* What became of a record (xprsindex_add3): a caller that answers somebody
 * "kept" must tell a duplicate (kept) from a full queue (not kept). */
extern bool xprsindex_host_queue_full;
static void test_says_what_became_of_it(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open(dir);
    const char *w = "t:file f:X1SCV9 d:X5FSNH ts:" TS_2026 " r:123456 file:nYxKzGm4vT2pQ8dW5jR7cL0aFbNs9hUe3oXiC6EkM1w.jpg size:3KB";
    const char *w2 = "t:message f:X1SCV9 d:X5FSNH ts:" TS_2026 " r:123456 m:another";
    CHECK(xprsindex_add3(st, w, (int)strlen(w), 0, false, 0, XI_B_LAN) == XI_ADD_STORED, "a new record is stored");
    CHECK(xprsindex_add3(st, w, (int)strlen(w), 0, false, 0, XI_B_LAN) == XI_ADD_DUPLICATE, "the same again is a duplicate, kept");
    xprsindex_host_queue_full = true;
    CHECK(xprsindex_add3(st, w2, (int)strlen(w2), 0, false, 0, XI_B_LAN) == XI_ADD_DROPPED, "a full queue drops it, and says so");
    xprsindex_host_queue_full = false;
    xprsidx_stats_t sx;
    xprsindex_stats(st, &sx);
    CHECK(sx.count == 1, "nothing of the dropped one was counted (%u)", (unsigned)sx.count);
    CHECK(xprsindex_add3(st, w2, (int)strlen(w2), 0, false, 0, XI_B_LAN) == XI_ADD_STORED,
          "asked again once the queue has room, it is stored (not taken for a duplicate)");
    CHECK(xprsindex_add2(st, w2, (int)strlen(w2), 0, false, 0, XI_B_LAN) == false, "add2 keeps its old answer");
    CHECK(xprsindex_add3(st, "hello", 5, 0, false, 0, XI_B_LAN) == XI_ADD_REFUSED, "not a packet: refused");
    xprsindex_close(st);
}

/* ── the owner's view: tally, clear, and what a limit spares ─────────────── */

static bool owner_is(const char *from)
{
    return from && strncasecmp(from, "X1OWN", 5) == 0;
}

static void tally_all(xprsidx_t *st, xprsidx_tally_t *t)
{
    CHECK(xprsindex_kinds(st, t), "kinds not counted");
}

static int count_from(xprsidx_t *st, const char *from)
{
    xprsidx_query_t q = { .type = -1, .from = from, .limit = 5000, .trusted = true };
    collect_t c = { 0 };
    return (int)xprsindex_query(st, &q, collect, &c);
}

static void add_str(xprsidx_t *st, const char *w)
{
    xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
}

static void test_clear_spares_ours_and_mail(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, trust_all_verify);
    xprsindex_set_mine(st, owner_is);

    char w[300];
    add_str(st, "t:message f:X1OWN m:the owner speaks ts:" TS_2026);
    add_str(st, "t:message f:X3ARC1 m:the station speaks ts:" TS_2026);
    add_str(st, "t:message f:X1QZ3N d:X1WHO m:held for someone away ts:" TS_2026);
    add_str(st, "t:identity f:X1SP01 k:npub1abc ts:" TS_2026);
    add_str(st, "t:status f:X3ARC1 m:the station's own beacon ts:" TS_2026);
    for (int i = 0; i < 700; i++) {               /* three segments of spool */
        snprintf(w, sizeof w, "t:info f:X1SP%02d ts:" TS_2026 " m:spool %d", i % 50, i);
        add_str(st, w);
    }
    add_str(st, "t:message f:X1OWN-7 m:the owner again, last ts:" TS_2026);

    xprsidx_tally_t t;
    tally_all(st, &t);
    CHECK(t.mine_n == 3, "mine %u, wanted 3", (unsigned)t.mine_n);
    CHECK(t.mail_n == 1, "mail %u, wanted 1", (unsigned)t.mail_n);
    CHECK(t.others_n == 700, "others %u, wanted 700", (unsigned)t.others_n);
    CHECK(t.mine_b > 3 * 56 && t.others_b > 700u * 56u, "bytes not counted");

    CHECK(!xprsindex_clearing(st), "clearing before asked");
    CHECK(xprsindex_clear_others(st), "clear refused");
    CHECK(!xprsindex_clearing(st), "host clear did not finish");
    tally_all(st, &t);
    CHECK(t.others_n == 0, "others left after a clear: %u", (unsigned)t.others_n);
    CHECK(t.mine_n == 3, "a clear took the owners' records: %u left", (unsigned)t.mine_n);
    CHECK(t.mail_n == 1, "a clear took held mail: %u left", (unsigned)t.mail_n);
    CHECK(count_from(st, "X1SP01") == 1, "a clear took an identity");
    CHECK(count_from(st, "X3ARC1") == 2, "a clear took the station's own records");
    CHECK(count_from(st, "X1SP02") == 0, "spool outlived the clear");

    /* The store goes on: new records are numbered past the clear. */
    add_str(st, "t:info f:X1NEW m:after the clear ts:" TS_2026);
    CHECK(count_from(st, "X1NEW") == 1, "a record after the clear was lost");
    xprsindex_close(st);

    /* And across a reopen, nothing comes back and nothing is lost: once
     * from kinds.txt, once counted again from the records themselves. */
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            char kp[256];
            snprintf(kp, sizeof kp, "%s/kinds.txt", dir);
            CHECK(remove(kp) == 0, "kinds.txt was not saved");
        }
        st = xprsindex_open2(dir, 256);
        xprsindex_set_own(st, "X3ARC1");
        xprsindex_set_mine(st, owner_is);
        tally_all(st, &t);
        CHECK(t.others_n == 1 && t.mine_n == 3 && t.mail_n == 1,
              "after reopen %d: mine %u mail %u others %u", pass, (unsigned)t.mine_n,
              (unsigned)t.mail_n, (unsigned)t.others_n);
        xprsindex_close(st);
    }
}

/* The count kept as records come and go is the count a fresh walk makes. */
static void test_kinds_follow_eviction(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, trust_all_verify);
    xprsindex_set_mine(st, owner_is);
    char w[300];
    for (int i = 0; i < 1200; i++) {
        if (i % 7 == 0)
            snprintf(w, sizeof w, "t:message f:X1QZ%02d d:X1AW%02d m:letter %d ts:" TS_2026,
                     i % 30, i % 11, i);
        else if (i % 50 == 0)
            snprintf(w, sizeof w, "t:message f:X1OWN m:mine %d ts:" TS_2026, i);
        else
            snprintf(w, sizeof w, "t:info f:X1SP%02d m:spool %d ts:" TS_2026, i % 40, i);
        add_str(st, w);
        if (i == 600) xprsindex_set_max_bytes(st, 70u * 1024u);   /* evictions from here */
    }
    xprsidx_tally_t run;
    tally_all(st, &run);
    xprsindex_close(st);
    char kp[256];
    snprintf(kp, sizeof kp, "%s/kinds.txt", dir);
    remove(kp);
    st = xprsindex_open2(dir, 256);
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_mine(st, owner_is);
    xprsidx_tally_t walk;
    tally_all(st, &walk);
    CHECK(run.mine_n == walk.mine_n && run.mail_n == walk.mail_n &&
          run.others_n == walk.others_n && run.mail_b == walk.mail_b &&
          run.others_b == walk.others_b,
          "kept %u/%u/%u, walked %u/%u/%u", (unsigned)run.mine_n, (unsigned)run.mail_n,
          (unsigned)run.others_n, (unsigned)walk.mine_n, (unsigned)walk.mail_n,
          (unsigned)walk.others_n);
    CHECK(walk.others_n < 1000, "nothing was evicted (%u others)", (unsigned)walk.others_n);
    xprsindex_close(st);
}

static void test_limit_spares_the_owners(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_ready(st), "store did not open");
    xprsindex_set_own(st, "X3ARC1");
    xprsindex_set_verifier(st, trust_all_verify);
    xprsindex_set_mine(st, owner_is);
    add_str(st, "t:message f:X1OWN m:oldest thing in the store ts:" TS_2025);
    char w[300];
    for (int i = 0; i < 1500; i++) {
        snprintf(w, sizeof w, "t:info f:X1SP%02d ts:" TS_2026 " m:spool filler number %d",
                 i % 50, i);
        add_str(st, w);
    }
    xprsindex_set_max_bytes(st, 60u * 1024u);
    CHECK(xprsindex_max_bytes(st) == 60u * 1024u, "budget not kept");
    add_str(st, "t:info f:X1LAST m:the drop ts:" TS_2026);
    xprsidx_stats_t xs;
    xprsindex_stats(st, &xs);
    CHECK(xs.used_bytes <= 60u * 1024u, "store did not shrink: %llu",
          (unsigned long long)xs.used_bytes);
    CHECK(count_from(st, "X1OWN") == 1, "a lower limit evicted the owner's message");
    CHECK(count_from(st, "X1SP00") < 30, "the spool was not what paid");
    xprsindex_close(st);
}

/* ── v3: append-only segments (LittleFS) ──────────────────────────────── */

static uint64_t v3_fsize(const char *dir, const char *name)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct stat sb;
    return stat(path, &sb) == 0 ? (uint64_t)sb.st_size : 0;
}
static int v3_exists(const char *dir, uint32_t first, const char *ext)
{
    char path[512];
    snprintf(path, sizeof path, "%s/seg_%010u.%s", dir, (unsigned)first, ext);
    struct stat sb;
    return stat(path, &sb) == 0;
}
/* A query flushes what stdio still holds of the active segment, so a stat()
 * sees what the store counts. */
static void v3_flush(xprsidx_t *st)
{
    collect_t c = { 0 };
    xprsidx_query_t q = { .type = -1, .limit = 1, .trusted = true };
    (void)xprsindex_query(st, &q, collect, &c);
}
/* Every seg_ file's bytes, as the store should count them. */
static uint64_t v3_seg_bytes(const char *dir)
{
    uint64_t sum = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL)
        if (strncmp(de->d_name, "seg_", 4) == 0) sum += v3_fsize(dir, de->d_name);
    closedir(d);
    return sum;
}
static int v3_add_n(xprsidx_t *st, int from, int to, const char *tag)
{
    char w[128];
    int ok = 0;
    for (int i = from; i < to; i++) {
        int n = snprintf(w, sizeof w, "t:info f:X1VTRE ts:" TS_2026 " m:%s %d.", tag, i);
        ok += xprsindex_add(st, w, n, 0, false, 0) ? 1 : 0;
    }
    return ok;
}
static int v3_is(xprsidx_t *st, uint32_t i, const char *tag, int num)
{
    xprsidx_rec_t r;
    char want[64];
    snprintf(want, sizeof want, "m:%s %d.", tag, num);
    return xprsindex_get(st, i, &r) && strstr(r.wire, want) != NULL;
}

/* Written, closed, opened again: the table of the segment being written is
 * rebuilt from its records, the sealed ones have theirs beside them, and
 * nothing of a table is inside a .v3. */
static void test_v3_reopen_rebuilds_the_table(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    CHECK(v3_add_n(st, 0, 600, "r") == 600, "600 records not stored");
    xprsindex_close(st);
    CHECK(v3_exists(dir, 0, "v3") && v3_exists(dir, 0, "t3") &&
          v3_exists(dir, 256, "v3") && v3_exists(dir, 256, "t3") &&
          v3_exists(dir, 512, "v3") && !v3_exists(dir, 512, "t3"),
          "sealed segments need a .t3 beside them, the active one none");
    CHECK(!v3_exists(dir, 0, "v2"), "a .v2 was written");
    char name[64];
    snprintf(name, sizeof name, "seg_%010u.t3", 0u);
    CHECK(v3_fsize(dir, name) == 256u * 8u + 4u, "a .t3 is %llu bytes",
          (unsigned long long)v3_fsize(dir, name));

    st = xprsindex_open2(dir, 256);
    CHECK(xprsindex_latest_index(st) == 599, "latest after reopen %u",
          (unsigned)xprsindex_latest_index(st));
    int bad = 0;
    for (int i = 0; i < 600; i++) if (!v3_is(st, (uint32_t)i, "r", i)) bad++;
    CHECK(bad == 0, "%d of 600 records did not read back after a reopen", bad);
    xprsidx_stats_t ss;
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 600, "held %u", (unsigned)ss.count);
    CHECK(ss.used_bytes == v3_seg_bytes(dir), "counted %llu bytes, the files hold %llu",
          (unsigned long long)ss.used_bytes, (unsigned long long)v3_seg_bytes(dir));
    CHECK(v3_add_n(st, 600, 601, "r") == 1 && xprsindex_latest_index(st) == 600 &&
          v3_is(st, 600, "r", 600), "the next record after a reopen");
    xprsindex_close(st);
}

/* A power cut mid-append: the segment ends in half a record, or longer
 * than what was written into it. Every whole record before stays, the store
 * carries on where the last whole one ends, and the tail is cut off. */
static void test_v3_torn_tail(const char *dir)
{
    char path[512];
    for (int garbage = 0; garbage < 2; garbage++) {
        rm_rf(dir);
        xprsidx_t *st = xprsindex_open2(dir, 256);
        v3_add_n(st, 0, 10, "t");
        xprsindex_close(st);
        snprintf(path, sizeof path, "%s/seg_%010u.v3", dir, 0u);
        struct stat sb;
        stat(path, &sb);
        if (garbage) {
            FILE *f = fopen(path, "ab");
            static const unsigned char g[] = { 0xA7, 0, 0, 0, 9, 0, 0, 0, 1, 2, 3, 4,
                                               0, 0, 0, 0, 0, 0, 0, 0, 0x5A, 0x5A };
            if (f) { fwrite(g, sizeof g, 1, f); fclose(f); }
        } else {
            if (truncate(path, sb.st_size - 20) != 0) CHECK(0, "truncate");
        }
        st = xprsindex_open2(dir, 256);
        int whole = garbage ? 10 : 9;
        int bad = 0;
        for (int i = 0; i < whole; i++) if (!v3_is(st, (uint32_t)i, "t", i)) bad++;
        CHECK(bad == 0, "torn %s: %d whole record(s) lost", garbage ? "garbage" : "cut", bad);
        CHECK(xprsindex_latest_index(st) == (uint32_t)whole - 1, "torn %s: latest %u",
              garbage ? "garbage" : "cut", (unsigned)xprsindex_latest_index(st));
        struct stat after;
        stat(path, &after);
        CHECK(garbage ? after.st_size == sb.st_size : after.st_size < sb.st_size - 20 + 1,
              "torn %s: the tail was not cut off (%lld)", garbage ? "garbage" : "cut",
              (long long)after.st_size);
        CHECK(v3_add_n(st, 100, 105, "t") == 5, "writing after a torn tail");
        xprsindex_close(st);
        st = xprsindex_open2(dir, 256);
        bad = 0;
        for (int i = 0; i < whole; i++) if (!v3_is(st, (uint32_t)i, "t", i)) bad++;
        for (int i = 0; i < 5; i++)
            if (!v3_is(st, (uint32_t)(whole + i), "t", 100 + i)) bad++;
        CHECK(bad == 0, "torn %s: %d record(s) wrong after writing on", 
              garbage ? "garbage" : "cut", bad);
        xprsindex_close(st);
    }
}

/* Sealed, and a power cut before its table went down: the segment is
 * walked again and the table written then. */
static void test_v3_missing_table(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    v3_add_n(st, 0, 300, "m");
    xprsindex_close(st);
    char path[512];
    snprintf(path, sizeof path, "%s/seg_%010u.t3", dir, 0u);
    unlink(path);
    st = xprsindex_open2(dir, 256);
    int bad = 0;
    for (int i = 0; i < 300; i++) if (!v3_is(st, (uint32_t)i, "m", i)) bad++;
    CHECK(bad == 0, "%d record(s) of a segment without its table lost", bad);
    CHECK(v3_exists(dir, 0, "t3"), "the table was not written again");
    xprsidx_stats_t ss;
    xprsindex_stats(st, &ss);
    CHECK(ss.used_bytes == v3_seg_bytes(dir), "counted %llu bytes, the files hold %llu",
          (unsigned long long)ss.used_bytes, (unsigned long long)v3_seg_bytes(dir));
    xprsindex_close(st);
}

/* The v2 layout, mirrored: a store updated in the field has these. */
typedef struct __attribute__((packed)) {
    uint8_t magic, flags, type, bearer;
    uint32_t index, ts;
    int8_t rssi;
    uint8_t len;
    uint16_t crc;
    char id[8], from[16], to[16];
} v2_hdr_t;
static uint16_t v2_crc16(uint16_t crc, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    while (n--) {
        crc ^= (uint16_t)(*p++ << 8);
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}
/* A .v2 segment at [first] holding records first .. first+n-1. */
static void v2_lay(const char *dir, uint32_t first, int n, const char *tag)
{
    char path[512];
    snprintf(path, sizeof path, "%s/seg_%010u.v2", dir, (unsigned)first);
    FILE *f = fopen(path, "w+b");
    if (!f) { CHECK(0, "lay a v2"); return; }
    struct __attribute__((packed)) { uint32_t m; uint16_t v, slots; } h =
        { 0x32564958u, 2, 256 };
    fwrite(&h, sizeof h, 1, f);
    uint32_t tab[256] = { 0 };
    fwrite(tab, 4, 256, f);
    uint32_t at = 8 + 256 * 4;
    for (int i = 0; i < n; i++) {
        char w[128];
        int len = snprintf(w, sizeof w, "t:info f:X1VTWO ts:" TS_2026 " m:%s %d.", tag, i);
        v2_hdr_t r;
        memset(&r, 0, sizeof r);
        r.magic = 0xA7;
        r.type = 9;
        r.index = first + (uint32_t)i;
        r.ts = xi_expect_ts(TS_2026);
        r.len = (uint8_t)len;
        snprintf(r.from, sizeof r.from, "X1VTWO");
        r.crc = v2_crc16(v2_crc16(0xFFFF, &r, sizeof r), w, (size_t)len);
        fseek(f, (long)at, SEEK_SET);
        fwrite(&r, sizeof r, 1, f);
        fwrite(w, (size_t)len, 1, f);
        tab[i] = at;
        at += (uint32_t)(sizeof r + (size_t)len);
    }
    fseek(f, 8, SEEK_SET);
    fwrite(tab, 4, 256, f);
    fclose(f);
}

/* A store of .v2 segments, opened by this code: all of it reads, nothing is
 * written into a .v2 again, the new records start a .v3 at the next
 * boundary, and the slots the newest .v2 never filled are not counted. */
static void test_v2_store_moves_on_to_v3(const char *dir)
{
    rm_rf(dir);
    char sub[600];
    snprintf(sub, sizeof sub, "mkdir -p '%s'", dir);
    if (system(sub) != 0) { CHECK(0, "mkdir"); return; }
    v2_lay(dir, 0, 256, "full");
    v2_lay(dir, 256, 40, "part");
    char name[64];
    snprintf(name, sizeof name, "seg_%010u.v2", 256u);
    uint64_t v2size = v3_fsize(dir, name);

    xprsidx_t *st = xprsindex_open2(dir, 1024);   /* the files say 256 */
    xprsidx_stats_t ss;
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 296, "held %u, wanted 296", (unsigned)ss.count);
    CHECK(v3_is(st, 5, "full", 5) && v3_is(st, 256 + 39, "part", 39),
          "a .v2 record did not read back");
    CHECK(v3_add_n(st, 0, 3, "new") == 3, "new records");
    CHECK(xprsindex_latest_index(st) == 514, "the new records should start at 512, latest %u",
          (unsigned)xprsindex_latest_index(st));
    CHECK(v3_exists(dir, 512, "v3"), "no .v3 at the next boundary");
    CHECK(v3_fsize(dir, name) == v2size, "a .v2 was written into");
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 299, "held %u, wanted 299", (unsigned)ss.count);
    xprsindex_close(st);

    st = xprsindex_open2(dir, 256);
    CHECK(v3_is(st, 512, "new", 0) && v3_is(st, 514, "new", 2) && v3_is(st, 100, "full", 100),
          "lost across a reopen");
    CHECK(v3_add_n(st, 3, 4, "new") == 1 && xprsindex_latest_index(st) == 515,
          "after a reopen the next record goes to %u", (unsigned)xprsindex_latest_index(st));
    xprsindex_stats(st, &ss);
    CHECK(ss.count == 300, "held after a reopen %u", (unsigned)ss.count);
    xprsindex_close(st);
}

/* Eviction takes a .v3's table with it. */
static void test_v3_eviction_takes_the_table(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    v3_add_n(st, 0, 600, "e");
    CHECK(v3_exists(dir, 0, "t3"), "no table to evict");
    v3_flush(st);
    {
        xprsidx_stats_t s0;
        xprsindex_stats(st, &s0);
        CHECK(s0.used_bytes == v3_seg_bytes(dir), "before eviction: counted %llu, files %llu",
              (unsigned long long)s0.used_bytes, (unsigned long long)v3_seg_bytes(dir));
    }
    xprsindex_set_max_bytes(st, v3_seg_bytes(dir) - 1000);
    v3_add_n(st, 600, 602, "e");
    CHECK(!v3_exists(dir, 0, "v3") && !v3_exists(dir, 0, "t3"),
          "the oldest segment or its table is still there");
    v3_flush(st);
    xprsidx_stats_t ss;
    xprsindex_stats(st, &ss);
    CHECK(ss.used_bytes == v3_seg_bytes(dir), "counted %llu bytes, the files hold %llu",
          (unsigned long long)ss.used_bytes, (unsigned long long)v3_seg_bytes(dir));
    xprsindex_close(st);
}

/* Nothing in a .v3 is written anywhere but at its end: the bytes already in
 * it never change, whether the store stays open or is opened again. */
static void test_v3_only_appends(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    v3_add_n(st, 0, 50, "a");
    char path[512];
    snprintf(path, sizeof path, "%s/seg_%010u.v3", dir, 0u);
    static unsigned char before[65536], after[65536];
    FILE *f = fopen(path, "rb");
    size_t nb = f ? fread(before, 1, sizeof before, f) : 0;
    if (f) fclose(f);
    v3_add_n(st, 50, 120, "a");
    xprsindex_close(st);
    st = xprsindex_open2(dir, 256);
    v3_add_n(st, 120, 200, "a");
    xprsindex_close(st);
    f = fopen(path, "rb");
    size_t na = f ? fread(after, 1, sizeof after, f) : 0;
    if (f) fclose(f);
    CHECK(nb > 8 && na > nb, "the segment did not grow (%zu -> %zu)", nb, na);
    CHECK(memcmp(before, after, nb) == 0, "bytes already in a .v3 were written over");
}

/* ── Held ids: a record already held is refused, however long ago ──────── */
extern uint32_t xprsindex_host_idset_max;
extern bool xprsindex_host_idset_nomem;

static bool held_add(xprsidx_t *st, const char *w)
{
    return xprsindex_add(st, w, (int)strlen(w), 0, false, 0);
}
/* [n] undirected messages (people's words: kept by any store), tagged. */
static int held_msgs(xprsidx_t *st, int from, int to, const char *tag)
{
    char w[128];
    int ok = 0;
    for (int i = from; i < to; i++) {
        snprintf(w, sizeof w, "t:message f:X1VTRE ts:" TS_2026 " scope:local m:%s %d.",
                 tag, i);
        ok += held_add(st, w) ? 1 : 0;
    }
    return ok;
}

/* A history answer replays a message after both rings forgot it: refused,
 * counted, and still refused after a restart (a sealed segment's ids from
 * its .t3, the active one's from the walk at open). */
static void test_held_ids_refuse_a_replay(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    const char *old = "t:message f:X1QZ3N ts:" TS_2025 " scope:local m:said once, long ago";
    const char *info = "t:info f:X1QZ3N ts:" TS_2025 " m:a fact, once";
    CHECK(held_add(st, old) && held_add(st, info), "the originals were not stored");
    CHECK(held_msgs(st, 0, 300, "h") == 300, "300 messages not stored");
    const char *recent = "t:info f:X1QZ3N ts:" TS_2026 " m:in the active segment";
    CHECK(held_add(st, recent), "the recent one was not stored");
    CHECK(held_msgs(st, 300, 340, "h") == 40, "40 more not stored");
    xprsidx_stats_t s0;
    xprsindex_stats(st, &s0);
    CHECK(!held_add(st, old), "a held message, replayed after the rings forgot it, stored again");
    CHECK(!held_add(st, info), "a held record, replayed after the rings forgot it, stored again");
    xprsidx_stats_t s1;
    xprsindex_stats(st, &s1);
    CHECK(s1.held_again == 2 && s1.count == s0.count,
          "held_again %u, count %u -> %u", (unsigned)s1.held_again,
          (unsigned)s0.count, (unsigned)s1.count);
    xprsindex_close(st);

    st = xprsindex_open2(dir, 256);
    CHECK(!held_add(st, old), "after a restart: a message from a sealed segment stored again");
    CHECK(!held_add(st, info), "after a restart: a record from a sealed segment stored again");
    CHECK(!held_add(st, recent), "after a restart: a record of the active segment stored again");
    const char *fresh = "t:info f:X1QZ3N ts:" TS_2026 " m:never heard before";
    CHECK(held_add(st, fresh), "a new record refused");
    xprsindex_stats(st, &s1);
    CHECK(s1.held_again == 3 && s1.count == s0.count + 1, "after a restart: held_again %u, count %u",
          (unsigned)s1.held_again, (unsigned)s1.count);
    xprsindex_close(st);
}

/* A retired segment's records are no longer held: a copy that comes back is
 * stored again, once. */
static void test_held_ids_follow_eviction(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    const char *a = "t:message f:X1QZ3N ts:" TS_2025 " scope:local m:first of all";
    CHECK(held_add(st, a), "the first one was not stored");
    CHECK(held_msgs(st, 0, 700, "e") == 700, "700 messages not stored");
    CHECK(!held_add(st, a), "held, and stored again");
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    xprsindex_set_max_bytes(st, s.used_bytes - 1);
    CHECK(held_msgs(st, 700, 701, "e") == 1, "the record that brings the eviction");
    char name[64];
    snprintf(name, sizeof name, "seg_%010u.v3", 0u);
    CHECK(!v3_exists(dir, 0, "v3"), "segment 0 was not retired");
    CHECK(held_add(st, a), "gone with its segment, and still refused when it came back");
    CHECK(!held_add(st, a), "stored twice after it came back");
    xprsindex_close(st);
}

/* A .t3 written before the ids (the offsets alone) still reads, and the
 * open walks its segment once and writes it again with them. */
static void test_held_ids_from_an_old_table(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    const char *a = "t:info f:X1QZ3N ts:" TS_2025 " m:in segment zero";
    CHECK(held_add(st, a), "not stored");
    CHECK(v3_add_n(st, 1, 600, "o") == 599, "599 records not stored");
    xprsindex_close(st);
    char path[512];
    snprintf(path, sizeof path, "%s/seg_%010u.t3", dir, 0u);
    CHECK(truncate(path, 256 * 4) == 0, "could not cut the .t3 back");
    st = xprsindex_open2(dir, 256);
    char name[64];
    snprintf(name, sizeof name, "seg_%010u.t3", 0u);
    CHECK(v3_fsize(dir, name) == 256u * 8u + 4u, "the old .t3 was not written again (%llu bytes)",
          (unsigned long long)v3_fsize(dir, name));
    CHECK(!held_add(st, a), "a record under an old .t3 stored again");
    int bad = 0;
    for (int i = 1; i < 600; i++) if (!v3_is(st, (uint32_t)i, "o", i)) bad++;
    CHECK(bad == 0, "%d records did not read back", bad);
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    CHECK(s.used_bytes == v3_seg_bytes(dir), "counted %llu bytes, the files hold %llu",
          (unsigned long long)s.used_bytes, (unsigned long long)v3_seg_bytes(dir));
    xprsindex_close(st);
}

/* No memory for the set: the store keeps storing (the rings alone, as
 * before). A set at its largest keeps the newest ids and still stores. */
static void test_held_ids_without_room(const char *dir)
{
    rm_rf(dir);
    xprsindex_host_idset_nomem = true;
    xprsidx_t *st = xprsindex_open2(dir, 256);
    const char *a = "t:info f:X1QZ3N ts:" TS_2025 " m:no set";
    CHECK(held_add(st, a), "not stored without a set");
    CHECK(v3_add_n(st, 0, 300, "n") == 300, "300 records not stored without a set");
    CHECK(!held_add(st, "t:info f:X1VTRE ts:" TS_2026 " m:n 299."), "the ring stopped working");
    CHECK(held_add(st, a), "without a set an old replay is stored, as before");
    xprsindex_close(st);
    xprsindex_host_idset_nomem = false;

    rm_rf(dir);
    xprsindex_host_idset_max = 256;           /* 179 ids */
    st = xprsindex_open2(dir, 256);
    const char *b = "t:info f:X1QZ3N ts:" TS_2025 " m:oldest";
    CHECK(held_add(st, b), "not stored");
    CHECK(v3_add_n(st, 0, 600, "f") == 600, "600 records not stored with a small set");
    char w[128];
    snprintf(w, sizeof w, "t:info f:X1VTRE ts:" TS_2026 " m:f %d.", 540);
    CHECK(!held_add(st, w), "a recent replay stored again with a full set");
    CHECK(held_add(st, b), "past what a full set covers, a replay is stored as before");
    CHECK(v3_add_n(st, 600, 700, "f") == 100, "the store stopped storing");
    xprsindex_close(st);
    xprsindex_host_idset_max = 0;
}

/* A C3's room (2026-12-11): group posts to one room, other traffic around
 * them, a small store turning over with its mail carried forward. Whatever
 * the store kept last must be what the room's history answers first, before
 * and after a restart. */
typedef struct { int n; uint32_t prev; int out_of_order; char first[64]; } room_walk_t;
static bool room_collect(const xprsidx_rec_t *r, void *ctx)
{
    room_walk_t *w = ctx;
    if (w->n == 0) {
        const char *m = strstr(r->wire, "m:");
        snprintf(w->first, sizeof w->first, "%.40s", m ? m : r->wire);
    } else if (r->ts > w->prev) {
        w->out_of_order++;
    }
    w->prev = r->ts;
    w->n++;
    return true;
}
/* The room's newest, asked the three ways the page and the chat ask: every
 * kind (the record walk), one type (its tail) and a list of types. Each
 * answer must also run newest first by time. */
static bool room_newest(xprsidx_t *st, const char *room, char *got, size_t cap)
{
    bool ok = true;
    got[0] = '\0';
    for (int shape = 0; shape < 3; shape++) {
        room_walk_t w = {0};
        xprsidx_query_t q = { .type = -1, .newest_first = true, .limit = 200,
                              .trusted = true, .only = room };
        if (shape == 1) q.type = XI_T_MESSAGE;
        if (shape == 2) q.types = (1u << XI_T_MESSAGE) | (1u << XI_T_REACTION);
        xprsindex_query(st, &q, room_collect, &w);
        if (shape == 0) snprintf(got, cap, "%s", w.n ? w.first : "(none)");
        else if (strcmp(w.first, got) != 0) {
            snprintf(got + strlen(got), cap - strlen(got), " | shape %d: %s", shape, w.first);
            ok = false;
        }
        if (w.out_of_order || w.n != 200) {
            snprintf(got + strlen(got), cap - strlen(got), " | shape %d: %d rows, %d out of order",
                     shape, w.n, w.out_of_order);
            ok = false;
        }
    }
    return ok;
}
static void test_room_answers_its_newest(const char *dir)
{
    rm_rf(dir);
    xprsidx_t *st = xprsindex_open2(dir, 256);
    xprsindex_set_max_bytes(st, 384u * 1024u);
    char w[280], want[64], got[300];
    int post = 0, bad = 0, first_bad = -1;
    char first_got[300] = "";
    for (int round = 0; round < 60; round++) {
        for (int i = 0; i < 40; i++, post++) {
            /* Each a second after the last, as people write. */
            int n = snprintf(w, sizeof w, "t:message f:X1ZZZZ d:X5ZZZZ ts:2026-08-13_%02d:%02d:%02d"
                             " r:%06x m:g %d. a post to the group, as long as people write them",
                             10 + post / 3600, post / 60 % 60, post % 60, post, post);
            xprsindex_add(st, w, n, 0, false, 0);
            n = snprintf(w, sizeof w, "t:message f:X1VTRE ts:" TS_2026
                         " scope:local m:around %d.", post);
            xprsindex_add(st, w, n, 0, false, 0);
            n = snprintf(w, sizeof w, "t:message f:X1PEER d:X1MAIL ts:" TS_2026
                         " m:letter %d.", post);
            xprsindex_add(st, w, n, 0, false, 0);
        }
        snprintf(want, sizeof want, "m:g %d.", post - 1);
        bool whole = room_newest(st, "X5ZZZZ", got, sizeof got);
        if (post > 200 && (!whole || strncmp(got, want, strlen(want)) != 0)) { bad++; if (first_bad < 0) { first_bad = round; snprintf(first_got, sizeof first_got, "%s", got); } }
    }
    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    CHECK(bad == 0, "the room's newest was missing in %d of 60 rounds, first at round %d "
          "(%u held, %u segments): got %.160s", bad, first_bad,
          (unsigned)s.count, (unsigned)s.segments, first_got);
    xprsindex_close(st);
    st = xprsindex_open2(dir, 256);
    xprsindex_set_max_bytes(st, 384u * 1024u);
    bool whole = room_newest(st, "X5ZZZZ", got, sizeof got);
    CHECK(whole && strncmp(got, want, strlen(want)) == 0, "after a restart the room's newest is %.160s, wanted %s",
          got, want);
    xprsindex_close(st);
}

int main(void)
{
    const char *dir = "/tmp/xprsidx_test";
    /* Line-buffered: piped into a log or a test runner, stdout is otherwise
     * fully buffered and NOTHING appears until the process exits. A slow run
     * then looks like a hung one, which is exactly how this was misread. */
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("xprsindex host tests\n");
    test_recent_of_a_type(dir);
    test_a_year_ago(dir);
    test_one_room_at_a_time(dir);
    test_mail_is_not_public(dir);
    test_refuses_what_it_should(dir);
    test_reopen(dir);
    test_survives_a_lost_index(dir);
    test_wire_is_kept_verbatim(dir);
    test_torn_tail_still_answers(dir);
    test_a_hole_is_not_a_record(dir);
    test_directory(dir);
    test_directory_tracks_the_store(dir);
    test_evicts_on_real_bytes(dir);
    test_tail_trim_in_slices(dir);
    test_census_in_slices(dir);
    test_evicts_on_a_full_volume(dir);
    test_verifies_what_it_stores(dir);
    test_retention_priorities(dir);
    test_small_store_keeps_people_first(dir);
    test_declared_mail_is_the_last_to_go(dir);
    test_strangers_mail_does_not_fill_the_store(dir);
    test_standing_alerts_are_carried(dir);
    test_a_letter_left_for_a_stranger(dir);
    test_mail_count(dir);
    test_served(dir);
    test_declarations(dir);
    test_epoch_is_anchored(dir);
    test_only_is_a_callsign(dir);
    test_kind_takes_a_list(dir);
    test_says_what_became_of_it(dir);
    test_records_take_only_their_bytes(dir);
    test_segment_size_is_the_stores(dir);
    test_small_volume_keeps_a_thousand(dir);
    test_old_segments_still_read(dir);
    test_seg_records_follow_the_budget();
    test_old_segments_fix_the_slot_count(dir);
    test_torn_newest_keeps_the_slot_count(dir);
    test_v3_reopen_rebuilds_the_table(dir);
    test_held_ids_refuse_a_replay(dir);
    test_held_ids_follow_eviction(dir);
    test_held_ids_from_an_old_table(dir);
    test_held_ids_without_room(dir);
    test_v3_torn_tail(dir);
    test_v3_missing_table(dir);
    test_v2_store_moves_on_to_v3(dir);
    test_v3_eviction_takes_the_table(dir);
    test_v3_only_appends(dir);
    test_rescue_keeps_the_mail(dir);
    test_restore_across_segments(dir);
    test_mail_is_kept_once(dir);
    test_chat_kinds_from_tails(dir);
    test_out_of_range_is_marked(dir);
    test_clear_spares_ours_and_mail(dir);
    test_limit_spares_the_owners(dir);
    test_kinds_follow_eviction(dir);
    test_room_answers_its_newest(dir);
    rm_rf(dir);
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
