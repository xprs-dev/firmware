/*
 * Host test for the station's check-in point (xci.h, XPRS.md 11.9.1): the
 * owner's cmd:set keys, what the result states, what survives a restart,
 * the announcement, and the answer to one ask. Signing and the air are
 * xprs_app.c's; everything decided is here.
 */
#include <stdio.h>
#include <string.h>

#include "xci.h"

static int g_checks, g_fail;
#define CHECK(cond, fmt, ...) do {                                            \
    g_checks++;                                                               \
    if (!(cond)) { g_fail++;                                                  \
        printf("  FAIL %s:%d  " fmt "\n", __func__, __LINE__, ##__VA_ARGS__); } \
} while (0)

/* 2026-11-28_18:00:00 */
#define NOW 1795888800ULL
static const char *BADGE = "qA7dTf2mWx9bK4pZcV0yLuJ3gRhN8sE5iDoQ6vXaB1M.png";

static void test_apply(void)
{
    xci_point_t pt;
    memset(&pt, 0, sizeof pt);
    char why[64];
    xci_set_t s = { .tag = "checkin,park,in-person", .file = BADGE,
                    .m = "Welcome to the north gate" };
    CHECK(xci_set_any(&s), "keys carried");
    CHECK(xci_apply(&pt, &s, NOW, why, sizeof why) == 200, "11.9.1's example: %s", why);
    CHECK(xci_open(&pt) && xci_in_person(&pt), "open, in person");
    CHECK(strcmp(pt.file, BADGE) == 0, "badge kept");

    char st[200];
    xci_state(&pt, NOW, st, sizeof st);
    char want[200];
    snprintf(want, sizeof want, "tag:checkin,park,in-person file:%s", BADGE);
    CHECK(strcmp(st, want) == 0, "result as the spec's: '%s'", st);

    /* A 400 leaves the point as it was, every key. */
    xci_point_t before = pt;
    xci_set_t bad = { .tag = "coffee", .m = "changed" };
    CHECK(xci_apply(&pt, &bad, NOW, why, sizeof why) == 400, "tag without checkin");
    CHECK(memcmp(&pt, &before, sizeof pt) == 0, "untouched after a 400");
    xci_set_t bad2 = { .tag = "checkin,Coffee" };
    CHECK(xci_apply(&pt, &bad2, NOW, why, sizeof why) == 400, "uppercase label");
    xci_set_t bad3 = { .file = "nodot" };
    CHECK(xci_apply(&pt, &bad3, NOW, why, sizeof why) == 400, "file without .ext");
    char longm[XCI_VAL_MAX + 1];
    memset(longm, 'w', XCI_VAL_MAX);
    longm[XCI_VAL_MAX] = 0;
    xci_set_t bad4 = { .m = longm };
    CHECK(xci_apply(&pt, &bad4, NOW, why, sizeof why) == 400, "m: too long");
    xci_set_t bad5 = { .title = "Spring fair" };
    CHECK(xci_apply(&pt, &bad5, NOW, why, sizeof why) == 400, "title without until");
    xci_set_t bad6 = { .title = "fair", .until = "tomorrow" };
    CHECK(xci_apply(&pt, &bad6, NOW, why, sizeof why) == 400, "until not a stamp");
    CHECK(memcmp(&pt, &before, sizeof pt) == 0, "still untouched");

    /* An event: its file: is the event's badge, the station's stays. */
    xci_set_t ev = { .title = "Spring Fair", .until = "2026-11-28_20:00:00",
                     .file = "EVENTdigest.jpg" };
    CHECK(xci_apply(&pt, &ev, NOW, why, sizeof why) == 200, "event: %s", why);
    CHECK(strcmp(pt.title, "spring-fair") == 0, "title folded: %s", pt.title);
    CHECK(strcmp(pt.file, BADGE) == 0 && strcmp(pt.efile, "EVENTdigest.jpg") == 0,
          "event badge apart");
    CHECK(strcmp(xci_badge(&pt, NOW), "EVENTdigest.jpg") == 0, "event's badge now");
    CHECK(strcmp(xci_badge(&pt, NOW + 3 * 3600), BADGE) == 0, "station's after");
    xci_state(&pt, NOW, st, sizeof st);
    CHECK(strstr(st, " title:spring-fair until:2026-11-28_20:00:00") != NULL, "event stated: %s", st);
    CHECK(strstr(st, "file:qA7d") != NULL, "file: is the station's badge: %s", st);
    xci_state(&pt, NOW + 3 * 3600, st, sizeof st);
    CHECK(strstr(st, "title:") == NULL, "no title once it ended: %s", st);

    /* until: in the past ends it. */
    xci_set_t end = { .until = "2026-11-28_17:00:00" };
    CHECK(xci_apply(&pt, &end, NOW, why, sizeof why) == 200, "end");
    CHECK(!pt.title[0] && !pt.efile[0] && !pt.until, "event gone");

    /* m:none clears the welcome; tag:none closes; file:none drops the badge. */
    xci_set_t off = { .tag = "none", .file = "none", .m = "none" };
    CHECK(xci_apply(&pt, &off, NOW, why, sizeof why) == 200, "close");
    CHECK(!xci_open(&pt) && !pt.file[0] && !pt.m[0], "closed and cleared");
    xci_state(&pt, NOW, st, sizeof st);
    CHECK(strcmp(st, "tag:none") == 0, "closed state: %s", st);
}

/* A fake configuration store. */
static struct { char k[16], v[XCI_VAL_MAX]; } g_store[16];
static int g_store_n;
static const char *fget(const char *key, const char *dflt)
{
    for (int i = 0; i < g_store_n; i++) if (!strcmp(g_store[i].k, key)) return g_store[i].v;
    return dflt;
}
static int fput(const char *key, const char *val)
{
    if (strlen(key) > 15) return -1;           /* an NVS key's limit */
    for (int i = 0; i < g_store_n; i++)
        if (!strcmp(g_store[i].k, key)) { snprintf(g_store[i].v, sizeof g_store[i].v, "%s", val); return 0; }
    snprintf(g_store[g_store_n].k, 16, "%s", key);
    snprintf(g_store[g_store_n].v, XCI_VAL_MAX, "%s", val);
    g_store_n++;
    return 0;
}

static void test_persist(void)
{
    xci_point_t a, b;
    memset(&a, 0, sizeof a);
    char why[64];
    xci_set_t s = { .tag = "checkin,coffee", .file = BADGE, .m = "Ola!",
                    .title = "net", .until = "2026-11-28_21:00:00" };
    CHECK(xci_apply(&a, &s, NOW, why, sizeof why) == 200, "set: %s", why);
    xci_save(&a, fput);
    xci_load(&b, fget);
    CHECK(memcmp(&a, &b, sizeof a) == 0, "a restart keeps the point");
    CHECK(b.until == NOW + 3 * 3600, "until: %llu", b.until);
    CHECK(strcmp(b.efile, BADGE) == 0, "the event's badge (file: with title:)");
    for (int i = 0; i < g_store_n; i++) CHECK(strlen(g_store[i].k) <= 15, "key %s", g_store[i].k);
}

static void test_announce(void)
{
    xci_point_t pt;
    memset(&pt, 0, sizeof pt);
    char why[64], w[CI_EVENT_MAX + 1];
    xci_set_t s = { .tag = "checkin,park,in-person", .file = BADGE,
                    .m = "Welcome to the north gate, ask for the key at the kiosk by the fountain" };
    xci_apply(&pt, &s, NOW, why, sizeof why);
    CHECK(xci_announce(w, sizeof w, "X3RLY7", &pt, NOW, "", 0) < 0, "no position, no point");
    int n = xci_announce(w, sizeof w, "X3RLY7", &pt, NOW, "38.7223,-9.1393", 0);
    CHECK(n > 0 && n == (int)strlen(w), "built: %d", n);
    CHECK(n <= CI_WIRE_UNSIGNED, "fits signed: %d", n);
    CHECK(strstr(w, "t:event f:X3RLY7 ts:2026-11-28_18:00:00 title:check-ins-open "
                    "tag:checkin,park,in-person until:2026-11-28_19:00:00") == w,
          "head: %s", w);
    /* 11.9.1's own point is seven bytes too long for its badge as well:
     * the place and the kind of place win, the certificate names the badge. */
    CHECK(strstr(w, " pos:38.7223,-9.1393") && !strstr(w, " file:"), "pos, no room for file: %s", w);
    CHECK(strstr(w, " m:Welcome") != NULL, "welcome, cut to fit: %s", w);
    printf("  %d bytes: %s\n", n, w);

    xci_point_t pk = pt;
    snprintf(pk.tag, sizeof pk.tag, "checkin,park");
    n = xci_announce(w, sizeof w, "X3RLY7", &pk, NOW, "38.7223,-9.1393", 0);
    CHECK(n > 0 && n <= CI_WIRE_UNSIGNED && strstr(w, "tag:checkin,park until:") &&
          strstr(w, " pos:38.7223,-9.1393 file:qA7d"), "the badge when it fits: %s", w);
    printf("  %d bytes: %s\n", n, w);

    n = xci_announce(w, sizeof w, "X3RLY7", &pt, NOW, "38.7223,-9.1393", 1);
    CHECK(n > 0 && strstr(w, "until:2026-11-28_18:01:00") && !strstr(w, " m:"),
          "closing: a minute, no m: %s", w);

    /* A long welcome is cut to fit, never past one packet. */
    memset(pt.m, 'x', sizeof pt.m - 1);
    pt.m[sizeof pt.m - 1] = 0;
    char longpos[] = "-38.72231,-109.13931";
    n = xci_announce(w, sizeof w, "X3RLY7", &pt, NOW, longpos, 0);
    CHECK(n > 0 && n <= CI_WIRE_UNSIGNED, "cut to fit: %d", n);
}

static void test_answer(void)
{
    xci_point_t pt;
    memset(&pt, 0, sizeof pt);
    static xci_book_t bk;
    memset(&bk, 0, sizeof bk);
    char why[64], out[CI_WIRE_MAX + 1];
    int len, again;
    const char *pos = "38.7223,-9.1393";
    xci_heard_t h = { .id = "4c1e0a", .from = "X1QZ3N", .scope = "local",
                      .ts = "2026-11-28_17:59:50", .bearer = "ble", .via = "",
                      .rssi = -61, .sig = XCI_SIG_OK };

    CHECK(xci_answer(&pt, &bk, &h, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) < 0,
          "closed: no answer");
    xci_set_t s = { .tag = "checkin,park", .file = BADGE };
    xci_apply(&pt, &s, NOW, why, sizeof why);

    h.sig = XCI_SIG_UNKNOWN;
    CHECK(xci_answer(&pt, &bk, &h, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) < 0,
          "key not held yet: wait");
    h.sig = XCI_SIG_BAD;
    CHECK(xci_answer(&pt, &bk, &h, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 403,
          "forged: 403");
    h.sig = XCI_SIG_OK;
    CHECK(xci_answer(&pt, &bk, &h, 0, 0, "X3RLY7", pos, out, sizeof out, &len, &again) < 0,
          "no clock: no answer");

    int code = xci_answer(&pt, &bk, &h, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again);
    CHECK(code == 200 && !again, "certificate: %d", code);
    CHECK(strstr(out, "t:result f:X3RLY7 d:X1QZ3N ts:2026-11-28_18:00:00 r:4c1e0a code:200 scope:local link:ble pos:38.7223,-9.1393") == out,
          "certificate head: %s", out);
    CHECK(strstr(out, BADGE) && strstr(out, "rssi:-61dBm"), "badge and signal: %s", out);
    CHECK(len == (int)strlen(out), "len");

    /* Signed by the caller, then remembered. */
    char signed_[CI_WIRE_MAX + 16];
    snprintf(signed_, sizeof signed_, "%s sig:FAKE", out);
    xci_book_note(&bk, h.id, h.from, ci_day(NOW, 0), signed_, (int)strlen(signed_));

    code = xci_answer(&pt, &bk, &h, NOW + 30, 0, "X3RLY7", pos, out, sizeof out, &len, &again);
    CHECK(code == 200 && again && strcmp(out, signed_) == 0, "same ask, same bytes");

    xci_heard_t h2 = h;
    h2.id = "777777";
    h2.ts = "2026-11-28_19:00:00";
    code = xci_answer(&pt, &bk, &h2, NOW + 3600, 0, "X3RLY7", pos, out, sizeof out, &len, &again);
    CHECK(code == 429, "second ask today: %d", code);
    code = xci_answer(&pt, &bk, &h2, NOW + 3600, -24 * 60, "X3RLY7", pos, out, sizeof out, &len, &again);
    CHECK(code == 200, "another day in another zone: %d", code);

    xci_heard_t h3 = { .id = "abcdef", .from = "X1MB7K", .scope = "regional",
                       .ts = "2026-11-28_17:59:00", .bearer = "lora", .via = "", .sig = XCI_SIG_OK };
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 200,
          "regional over LoRa, heard directly");
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", "", out, sizeof out, &len, &again) == 500,
          "no position: 500");
    CHECK(strstr(out, "code:500") && !strstr(out, "pos:"), "500 carries no pos: %s", out);
    h3.via = "X3AAAA";
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 403,
          "carried: 403");
    h3.via = "";
    h3.scope = "local";
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 403,
          "scope:local heard on LoRa: 403");
    h3.scope = "regional";
    h3.bearer = "rns";
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 403,
          "over the internet: 403");
    h3.bearer = "lora";
    h3.ts = "2026-11-28_17:50:00";
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 408,
          "stale: 408");

    /* In person only: a regional ask is refused, a local one taken. */
    xci_set_t ip = { .tag = "checkin,park,in-person" };
    xci_apply(&pt, &ip, NOW, why, sizeof why);
    h3.ts = "2026-11-28_17:59:00";
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 403,
          "in-person: regional refused");
    h3.scope = "local";
    h3.bearer = "espnow";
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 200,
          "in-person: local taken");

    /* The event's title rides on the certificate. */
    xci_set_t ev = { .title = "fair", .until = "2026-11-28_20:00:00" };
    xci_apply(&pt, &ev, NOW, why, sizeof why);
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) == 200 &&
          strstr(out, " title:fair"), "title on the certificate: %s", out);

    /* Our own ask is not one. */
    h3.from = "X3RLY7";
    CHECK(xci_answer(&pt, &bk, &h3, NOW, 0, "X3RLY7", pos, out, sizeof out, &len, &again) < 0,
          "our own");
}

int main(void)
{
    test_apply();
    test_persist();
    test_announce();
    test_answer();
    printf("xci: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
