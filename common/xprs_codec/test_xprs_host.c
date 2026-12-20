/*
 * Host-side test for xprs.c — the C twin of aurora's test/xprs_packet_test.dart.
 *
 * Replays test/xprs_corpus.json (every example in docs/XPRS.md, identifiers
 * cross-checked against an independent Python implementation): every wire must
 * parse, re-encode byte-exact, byte-count exact, and derive the corpus
 * identifier. Then the transport vocabulary: the section-13 via: ladder keeps
 * one identity across hops, loops and spent budgets refuse, urgency, scope and
 * station tests match the Dart.
 *
 * Run: ./test_xprs_host.sh   (converts the corpus and gcc-compiles this file;
 * never built into the firmware — see CMakeLists.txt).
 */
#include "xprs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- minimal SHA-256 (public-domain style, host only) -------------------- */
static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
    0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
    0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
    0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
    0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
    0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
#define ROR(x,n) (((x) >> (n)) | ((x) << (32 - (n))))
void xprs_sha256(const uint8_t *in, size_t len, uint8_t out[32])
{
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                      0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    size_t total = len + 9;                 /* 0x80 + 8-byte length */
    size_t blocks = (total + 63) / 64;
    for (size_t b = 0; b < blocks; b++) {
        uint8_t chunk[64];
        for (int i = 0; i < 64; i++) {
            size_t pos = b * 64 + i;
            if (pos < len) chunk[i] = in[pos];
            else if (pos == len) chunk[i] = 0x80;
            else if (pos >= blocks * 64 - 8) {
                uint64_t bits = (uint64_t)len * 8;
                chunk[i] = (uint8_t)(bits >> (8 * (blocks * 64 - 1 - pos)));
            } else chunk[i] = 0;
        }
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)chunk[i*4] << 24 | (uint32_t)chunk[i*4+1] << 16 |
                   (uint32_t)chunk[i*4+2] << 8 | chunk[i*4+3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ROR(w[i-15],7) ^ ROR(w[i-15],18) ^ (w[i-15] >> 3);
            uint32_t s1 = ROR(w[i-2],17) ^ ROR(w[i-2],19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = ROR(e,6) ^ ROR(e,11) ^ ROR(e,25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = ROR(a,2) ^ ROR(a,13) ^ ROR(a,22);
            uint32_t mj = (a & bb) ^ (a & c) ^ (bb & c);
            uint32_t t2 = S0 + mj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(h[i] >> 24);
        out[i*4+1] = (uint8_t)(h[i] >> 16);
        out[i*4+2] = (uint8_t)(h[i] >> 8);
        out[i*4+3] = (uint8_t)h[i];
    }
}

/* Generated from aurora/test/xprs_corpus.json by test_xprs_host.sh. */
typedef struct { const char *wire; int bytes; const char *id; } corpus_t;
#include "xprs_corpus_inc.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); } } while (0)

int main(void)
{
    /* 1. The corpus: parse, round-trip, byte count, identifier. */
    int n_corpus = (int)(sizeof(g_corpus) / sizeof(g_corpus[0]));
    for (int i = 0; i < n_corpus; i++) {
        const corpus_t *c = &g_corpus[i];
        int len = (int)strlen(c->wire);
        xprs_t p;
        CHECK(xprs_parse(c->wire, len, &p), "[%d] does not parse: %.60s", i, c->wire);
        if (p.n == 0) continue;
        char out[XPRS_MAX_WIRE + 1];
        int el = xprs_encode(&p, out, sizeof out);
        CHECK(el == len && memcmp(out, c->wire, len) == 0,
              "[%d] round-trip differs:\n  in  %s\n  out %s", i, c->wire, out);
        if (c->bytes > 0)
            CHECK(el == c->bytes, "[%d] bytes %d != corpus %d", i, el, c->bytes);
        char id[XPRS_ID_LEN];
        xprs_id(&p, id);
        CHECK(strcmp(id, c->id) == 0, "[%d] id %s != corpus %s: %.60s",
              i, id, c->id, c->wire);
    }
    printf("corpus: %d wires replayed\n", n_corpus);

    /* 2. The section-13 via: ladder — identity survives every hop. */
    const char *hop0 = "t:message f:X1QZ3N d:X1RD89 ts:2026-08-08_14:26:40 q:ack m:meet at the bridge at six";
    char hop1[XPRS_MAX_WIRE + 1], hop2[XPRS_MAX_WIRE + 1], hop3[XPRS_MAX_WIRE + 1];
    int l1 = xprs_append_via(hop0, (int)strlen(hop0), "X32DVA", hop1, sizeof hop1);
    CHECK(l1 > 0, "hop1 append failed");
    /* via: goes at the very end, after the message and any sig: (section
     * 4), so the doc's ladder wires differ in field order but not in
     * identity, which is the property the ladder loop asserts. */
    CHECK(strcmp(hop1, "t:message f:X1QZ3N d:X1RD89 ts:2026-08-08_14:26:40 q:ack m:meet at the bridge at six via:X32DVA") == 0,
          "hop1 wire: %s", hop1);
    {
        /* Section 4: m:, then sig:, then via:, read off the end; the old
         * order still reads; a message that only mentions them stays whole. */
        const char *sigv = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz01234567";
        char nw[XPRS_MAX_WIRE + 1], ow[XPRS_MAX_WIRE + 1], buf[XPRS_MAX_WIRE + 1];
        snprintf(nw, sizeof nw, "t:message f:X1QZ3N ts:2026-12-08_10:00:00 m:hi there: all sig:%s via:X3AAAA,X3BBBB", sigv);
        snprintf(ow, sizeof ow, "t:message f:X1QZ3N ts:2026-12-08_10:00:00 sig:%s via:X3AAAA,X3BBBB m:hi there: all", sigv);
        xprs_t pn, po;
        CHECK(xprs_parse(nw, (int)strlen(nw), &pn) && xprs_parse(ow, (int)strlen(ow), &po), "both orders parse");
        char m1[64], s1[80], v1[64];
        xprs_get_str(&pn, "m", m1, sizeof m1); xprs_get_str(&pn, "sig", s1, sizeof s1); xprs_get_str(&pn, "via", v1, sizeof v1);
        CHECK(strcmp(m1, "hi there: all") == 0 && strcmp(s1, sigv) == 0 && strcmp(v1, "X3AAAA,X3BBBB") == 0,
              "new order: m='%s' sig='%s' via='%s'", m1, s1, v1);
        char id1[XPRS_ID_LEN], id2[XPRS_ID_LEN];
        xprs_id(&pn, id1); xprs_id(&po, id2);
        CHECK(strcmp(id1, id2) == 0, "both orders: one identifier");
        CHECK(po.old_order && !pn.old_order, "the old order is told apart");
        CHECK(xprs_encode(&po, buf, sizeof buf) > 0 && strcmp(buf, ow) == 0,
              "the old order is written back as it came, for stable readers: %s", buf);
        {
            /* Relayed again: via: where a stable relay puts it, before m:. */
            char sw[XPRS_MAX_WIRE + 1];
            snprintf(sw, sizeof sw, "t:message f:X1QZ3N ts:2026-12-08_10:00:00 sig:%s m:hi there: all", sigv);
            int rl = xprs_append_via(sw, (int)strlen(sw), "X3CCCC", buf, sizeof buf);
            char want[XPRS_MAX_WIRE + 1];
            snprintf(want, sizeof want, "t:message f:X1QZ3N ts:2026-12-08_10:00:00 sig:%s via:X3CCCC m:hi there: all", sigv);
            CHECK(rl > 0 && strcmp(buf, want) == 0, "a stable packet relayed: %s", buf);
            char id3[XPRS_ID_LEN];
            CHECK(xprs_id_of(buf, rl, id3) && strcmp(id3, id1) == 0, "relayed, same id");
        }
        CHECK(xprs_encode(&pn, buf, sizeof buf) > 0 && strcmp(buf, nw) == 0, "the new order round-trips");
        const char *talk = "t:message f:X1QZ3N m:meet me via: the bridge";
        xprs_t pt;
        CHECK(xprs_parse(talk, (int)strlen(talk), &pt), "talk parses");
        xprs_get_str(&pt, "m", m1, sizeof m1);
        CHECK(strcmp(m1, "meet me via: the bridge") == 0 && !xprs_get(&pt, "via", NULL),
              "a mention of via: is message text: '%s'", m1);
    }
    {
        /* Global, 2026-12-20: a Bluetooth hop sent an earlier copy's tail
         * after the real end. The words stay the words, sig: and via: are
         * their own fields, and the identifier is the clean copy's. */
        const char *rs = "VT(J,>%l@j=%dDWfZk&mN$?kY<E^uYJCu?*Ng=42(ryI^o6oQ,ob4n3-mN6_";
        char clean[XPRS_MAX_WIRE + 1], bad[XPRS_MAX_WIRE + 1];
        snprintf(clean, sizeof clean, "t:message f:X1MCHJ ts:2026-12-20_04:28:03 r:7f69b2 "
                 "m:i mean donating even a bit of storage / network is great sig:%s", rs);
        char idc[XPRS_ID_LEN];
        CHECK(xprs_id_of(clean, (int)strlen(clean), idc), "clean copy id");
        const char *junks[] = { " via:X3PTZM,X3K9Y4,X333SM K9Y4,X333SM",
                                " via:X3PTZM,X3K9Y4,X333SM K9Y4,X333SM via:X1V7L6",
                                " via:X3PTZM,X3K9Y4,X333SM ,X1V7L6,X333SM",
                                " via:X3PTZM,X3K9Y4,X333SM v" };
        for (int k = 0; k < 4; k++) {
            snprintf(bad, sizeof bad, "%s%s", clean, junks[k]);
            xprs_t pb;
            char m[96], sg[80], v[64], idb[XPRS_ID_LEN];
            CHECK(xprs_parse(bad, (int)strlen(bad), &pb), "damaged copy parses");
            xprs_get_str(&pb, "m", m, sizeof m); xprs_get_str(&pb, "sig", sg, sizeof sg);
            xprs_get_str(&pb, "via", v, sizeof v);
            CHECK(strcmp(m, "i mean donating even a bit of storage / network is great") == 0 &&
                  strcmp(sg, rs) == 0 && strcmp(v, "X3PTZM,X3K9Y4,X333SM") == 0,
                  "junk %d: m='%s' sig='%s' via='%s'", k, m, sg, v);
            xprs_id(&pb, idb);
            CHECK(strcmp(idb, idc) == 0, "junk %d: id %s, clean %s", k, idb, idc);
            int vl = 0;
            const char *pv = xprs_peek(bad, (int)strlen(bad), "sig", &vl);
            CHECK(pv && vl == (int)strlen(rs), "junk %d: peek sig", k);
        }
        const char *part = "t:message f:X1MCHJ ts:2026-12-20_04:27:18 n:1/2 m:another bug (when "
                           "the cursor stops via:X3PTZM,X3K9Y4,X333SM ,X1V7L6,X333SM";
        xprs_t pp; char m[96], v[64];
        CHECK(xprs_parse(part, (int)strlen(part), &pp), "damaged part parses");
        xprs_get_str(&pp, "m", m, sizeof m); xprs_get_str(&pp, "via", v, sizeof v);
        CHECK(strcmp(m, "another bug (when the cursor stops") == 0 &&
              strcmp(v, "X3PTZM,X3K9Y4,X333SM") == 0 && !xprs_get(&pp, "sig", NULL),
              "damaged part: m='%s' via='%s'", m, v);
        {
            /* A NUL ends the wire: the old copy after it is gone. */
            char nb[XPRS_MAX_WIRE + 1];
            int nl = snprintf(nb, sizeof nb, "%s via:X3PTZM,X3K9Y4,X333SM", clean);
            int tl = snprintf(nb + nl + 1, sizeof nb - (size_t)nl - 1, "K9Y4,X333SM via:X3K9Y4");
            int total = nl + 1 + tl;
            char idn[XPRS_ID_LEN], vv[64];
            xprs_t pn;
            CHECK(xprs_parse(nb, total, &pn), "NUL copy parses");
            xprs_id(&pn, idn);
            xprs_get_str(&pn, "via", vv, sizeof vv);
            CHECK(strcmp(idn, idc) == 0 && strcmp(vv, "X3PTZM,X3K9Y4,X333SM") == 0,
                  "a NUL ends the wire: id %s via '%s'", idn, vv);
            char cb[XPRS_MAX_WIRE + 1];
            int cl = xprs_carry(nb, total, "X3AAAA", cb, sizeof cb);
            CHECK(cl == nl && memchr(cb, 0, (size_t)cl) == NULL, "carried without the old tail (%d)", cl);
        }
        {
            const char *vi = "t:message f:X1A ts:T n:1/4 m:received both normally, as soon vi via:X1V7L6";
            xprs_t pv; char mv[80];
            CHECK(xprs_parse(vi, (int)strlen(vi), &pv), "vi parses");
            xprs_get_str(&pv, "m", mv, sizeof mv);
            CHECK(strcmp(mv, "received both normally, as soon") == 0, "a cut via: before the next: '%s'", mv);
        }
        const char *caps = "t:message f:X1A m:CQ CQ DE X3AAAA K";
        CHECK(xprs_parse(caps, (int)strlen(caps), &pp), "caps parses");
        xprs_get_str(&pp, "m", m, sizeof m);
        CHECK(strcmp(m, "CQ CQ DE X3AAAA K") == 0, "capitals stay words: '%s'", m);
    }
    int l2 = xprs_append_via(hop1, l1, "CT1ABC-9", hop2, sizeof hop2);
    CHECK(l2 > 0, "hop2 append failed");
    int l3 = xprs_append_via(hop2, l2, "X3RLY7", hop3, sizeof hop3);
    CHECK(l3 > 0, "hop3 append failed");
    char id[XPRS_ID_LEN];
    for (const char *w = hop0;;) {
        CHECK(xprs_id_of(w, (int)strlen(w), id) && strcmp(id, "de9780") == 0,
              "ladder id drifted to %s on: %.60s", id, w);
        if (w == hop0) w = hop1; else if (w == hop1) w = hop2;
        else if (w == hop2) w = hop3; else break;
    }

    /* 3. Refusals: loop, budget, and the sos/warning budget of 9. */
    char tmp[XPRS_MAX_WIRE + 1];
    CHECK(xprs_append_via(hop1, l1, "x32dva", tmp, sizeof tmp) == -1,
          "loop not refused (case-insensitive)");
    /* The author is in the path before via: says so. Heard back from a
     * neighbour, its own packet is not something a station repeats. */
    CHECK(xprs_append_via(hop1, l1, "X1QZ3N", tmp, sizeof tmp) == -1,
          "the author must not relay its own packet");
    CHECK(xprs_append_via(hop1, l1, "x1qz3n-7", tmp, sizeof tmp) == -1,
          "nor under an SSID");
    /* The budget is nine for every type now (13.1, and the note in
     * xprs_relay_limit): three hops of BLE5 is a corridor. */
    CHECK(xprs_append_via(hop3, l3, "X1AAAA", tmp, sizeof tmp) > 0,
          "a message must still relay at three hops");
    /* 3b. xprs_carry: a replay, an echo, a deposit or a release of somebody
     * else's packet says who passed it on (11.2.1); our own and already
     * marked packets leave as they are; no relay budget applies. */
    {
        char out[XPRS_MAX_WIRE + 1];
        const char *theirs = "t:identity f:X1FAR1 ts:2026-12-07_20:00:00 k:npub1x";
        int n = xprs_carry(theirs, (int)strlen(theirs), "X3SQS6", out, sizeof out);
        CHECK(n > 0 && strstr(out, " via:X3SQS6") != NULL,
              "a replay of somebody else's packet must carry via:");
        char id1[XPRS_ID_LEN], id2[XPRS_ID_LEN];
        xprs_t pa, pb;
        CHECK(xprs_parse(theirs, (int)strlen(theirs), &pa) && xprs_parse(out, n, &pb),
              "carried copy must parse");
        xprs_id(&pa, id1); xprs_id(&pb, id2);
        CHECK(strcmp(id1, id2) == 0, "carrying must not change the identifier");
        const char *mine = "t:observation f:X3SQS6 ts:2026-12-07_20:00:00 m:hi";
        n = xprs_carry(mine, (int)strlen(mine), "x3sqs6", out, sizeof out);
        CHECK(n == (int)strlen(mine) && strcmp(out, mine) == 0,
              "our own packet leaves as it is");
        const char *marked = "t:message f:X1FAR1 via:A1,B2,C3,D4,E5,F6,G7,H8,I9 m:x";
        n = xprs_carry(marked, (int)strlen(marked), "X3SQS6", out, sizeof out);
        CHECK(n == (int)strlen(marked) && strcmp(out, marked) == 0,
              "an already marked packet leaves as it is, budget or not");
    }
    const char *spent = "t:message f:X1QZ3N via:A1,B2,C3,D4,E5,F6,G7,H8,I9 m:x";
    CHECK(xprs_append_via(spent, (int)strlen(spent), "J1", tmp, sizeof tmp) == -1,
          "nine-hop budget not refused");
    const char *sos = "t:sos f:X1QZ3N pos:38.7,-9.1 via:A1,B2,C3 m:need water";
    CHECK(xprs_append_via(sos, (int)strlen(sos), "D4", tmp, sizeof tmp) > 0,
          "sos budget must be 9");

    /* 4. Vocabulary. */
    xprs_t p;
    const char *w1 = "t:message f:X1QZ3N d:X1RD89 scope:local urg:urgent m:x";
    CHECK(xprs_parse(w1, (int)strlen(w1), &p), "w1 parse");
    CHECK(xprs_scope_local(&p), "scope:local not seen");
    /* 9.11: the classes and the rule that binds them. */
    CHECK(xprs_scope_reach(&p) == XPRS_REACH_LOCAL, "local class");
    struct { const char *w; xprs_reach_t want; } rc[] = {
        { "t:message f:A m:x", XPRS_REACH_GLOBAL },
        { "t:message f:A scope:global m:x", XPRS_REACH_GLOBAL },
        { "t:message f:A scope:regional m:x", XPRS_REACH_REGIONAL },
        { "t:message f:A scope:local m:x", XPRS_REACH_LOCAL },
        { "t:warning f:A scope:PT,ES m:x", XPRS_REACH_GLOBAL },
        { "t:message f:A scope:valley m:x", XPRS_REACH_UNKNOWN },
        { "t:message f:A scope:local,PT m:x", XPRS_REACH_UNKNOWN },
        { "t:message f:A m:say scope:local here", XPRS_REACH_GLOBAL },
    };
    for (size_t i = 0; i < sizeof rc / sizeof rc[0]; i++) {
        int l = (int)strlen(rc[i].w);
        CHECK(xprs_scope_reach_wire(rc[i].w, l) == rc[i].want,
              "wire reach of '%s'", rc[i].w);
        xprs_t q;
        CHECK(xprs_parse(rc[i].w, l, &q) && xprs_scope_reach(&q) == rc[i].want,
              "parsed reach of '%s'", rc[i].w);
    }
    CHECK(xprs_reach_admits(XPRS_REACH_REGIONAL, XPRS_REACH_LOCAL), "regional on ble");
    CHECK(xprs_reach_admits(XPRS_REACH_REGIONAL, XPRS_REACH_REGIONAL), "regional on lora");
    CHECK(!xprs_reach_admits(XPRS_REACH_REGIONAL, XPRS_REACH_GLOBAL), "regional on the internet");
    CHECK(!xprs_reach_admits(XPRS_REACH_LOCAL, XPRS_REACH_REGIONAL), "local on lora");
    CHECK(xprs_reach_admits(XPRS_REACH_GLOBAL, XPRS_REACH_GLOBAL), "global anywhere");
    CHECK(!xprs_reach_admits(XPRS_REACH_UNKNOWN, XPRS_REACH_LOCAL), "unknown goes nowhere");
    CHECK(xprs_urg(&p) == XPRS_URG_URGENT, "urg:urgent");
    const char *w2 = "t:message f:A d:B urg:sideways m:x";
    CHECK(xprs_parse(w2, (int)strlen(w2), &p) && xprs_urg(&p) == XPRS_URG_NORMAL,
          "unknown urg word must read NORMAL");
    CHECK(xprs_is_station("X1RD89", 6), "X1RD89 is a station");
    CHECK(!xprs_is_station("LISBOA", 6), "LISBOA is a group");
    CHECK(!xprs_is_station("X5A3F2", 6), "X5 is a group");
    CHECK(xprs_is_station("CT1ABC-9", 8), "CT1ABC-9 is a station");

    /* 4a. Section 6.4.1: only an issued callsign may go on licensed spectrum. */
    CHECK(xprs_is_self_generated("X1QZ3N", 6), "X1QZ3N is self-generated");
    CHECK(xprs_is_self_generated("X3RLY7-9", 8), "a suffix does not issue it");
    CHECK(xprs_is_self_generated("x4ab", 4), "case does not issue it");
    CHECK(xprs_is_self_generated("X5A3F2", 6), "X5, a group, is self-generated");
    CHECK(!xprs_is_self_generated("CT1ABC", 6), "CT1ABC is not");
    CHECK(!xprs_is_self_generated("XE1ABC", 6), "XE1ABC (Mexico) is not");
    CHECK(!xprs_is_self_generated("X6ABC", 5), "X6 is not an XPRS prefix");
    CHECK(!xprs_is_self_generated("X", 1), "one character is not a callsign");
    CHECK(xprs_is_foreign_call("MT0C39F654", 10), "a Meshtastic node");
    CHECK(xprs_is_foreign_call("MCA1B2C3D4", 10), "a MeshCore node");
    CHECK(!xprs_is_foreign_call("MT0c39f654", 10), "lowercase hex is not one");
    CHECK(!xprs_is_foreign_call("MT0C39F65", 9), "matched whole: nine digits");
    CHECK(!xprs_is_foreign_call("MT0C39F6541", 11), "matched whole: eleven");
    CHECK(!xprs_is_foreign_call("M0XYZ", 5), "a UK callsign is not one");
    CHECK(xprs_is_unissued("MT0C39F654", 10) && xprs_is_unissued("X1QZ3N", 6) &&
          !xprs_is_unissued("CT1ABC-9", 8), "unissued: foreign or X1 to X5");
    CHECK(xprs_is_station("MT0C39F654", 10), "a foreign node is a station, not a group");

    /* 4b. uptime:/lifetime: are ordinary qty fields — parse, survive a
     * round-trip, and never disturb the identifier derivation. */
    const char *wu = "t:observation f:X3RLY7 link:ble peers:4 mail:3 uptime:26h lifetime:38day";
    CHECK(xprs_parse(wu, (int)strlen(wu), &p), "uptime beacon parse");
    char uv[16];
    CHECK(xprs_get_str(&p, "uptime", uv, sizeof uv) && strcmp(uv, "26h") == 0,
          "uptime value, got '%s'", uv);
    CHECK(xprs_get_str(&p, "lifetime", uv, sizeof uv) && strcmp(uv, "38day") == 0,
          "lifetime value, got '%s'", uv);

    /* 5. Parser tolerance (design rule 8): malformed tokens skip, m: swallows. */
    const char *w3 = "t:message :bad UPPER:no f:X1QZ3N m:a b:c https://x";
    CHECK(xprs_parse(w3, (int)strlen(w3), &p), "tolerant parse");
    char v[64];
    CHECK(xprs_get_str(&p, "m", v, sizeof v) && strcmp(v, "a b:c https://x") == 0,
          "m: must swallow the rest, got '%s'", v);
    CHECK(p.n == 3, "skips must leave t,f,m only (got %d)", p.n);
    CHECK(!xprs_parse("x:message f:A m:y", 17, &p), "no t: must not parse");

    CHECK(xprs_is_type("t:moderate f:A", 14, "moderate") && xprs_is_type("t:info", 6, "info") &&
          !xprs_is_type("t:moderated f:A", 15, "moderate") && !xprs_is_type("x:info", 6, "info"),
          "xprs_is_type");

    {
        char pv[16];
        const char *pw = "t:command f:X1A d:X3SQS6 cmd:ping m:d:X9 sig:abc";
        int pl = (int)strlen(pw);
        CHECK(xprs_peek_str(pw, pl, "d", pv, sizeof pv) && strcmp(pv, "X3SQS6") == 0, "peek d: '%s'", pv);
        CHECK(xprs_peek_str(pw, pl, "cmd", pv, sizeof pv) && strcmp(pv, "ping") == 0, "peek cmd");
        CHECK(!xprs_peek_str(pw, pl, "m", pv, sizeof pv) && !xprs_peek_str(pw, pl, "sig", pv, sizeof pv),
              "peek: no m:, and sig:abc is too short to be a signature");
        char sw[XPRS_MAX_WIRE + 1], sv[80];
        const char *sigv = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz01234567";
        snprintf(sw, sizeof sw, "t:identity f:X1A k:npub1x m:hi sig:%s via:X3B,X3C", sigv);
        int sl = (int)strlen(sw);
        CHECK(xprs_peek_str(sw, sl, "sig", sv, sizeof sv) && strcmp(sv, sigv) == 0, "peek sig after m:");
        CHECK(xprs_peek_str(sw, sl, "via", sv, sizeof sv) && strcmp(sv, "X3B,X3C") == 0, "peek via after m:");
        snprintf(sw, sizeof sw, "t:identity f:X1A k:npub1x sig:%s", sigv);
        CHECK(xprs_peek_str(sw, (int)strlen(sw), "sig", NULL, 0), "peek sig, no m:");
        CHECK(!xprs_peek_str(pw, pl, "c", pv, sizeof pv), "peek matches whole keys");
    }

    /* 5b. The builder: the one way C makes a packet. */
    {
        char b[XPRS_MAX_WIRE + 1];
        const char *sigv = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz01234567";
        xprs_t q, r;
        xprs_init(&q);
        CHECK(xprs_put(&q, "t", "message") && xprs_put(&q, "f", "X1QZ3N"), "put t, f");
        CHECK(xprs_put(&q, "via", "X3AAAA"), "put via");
        CHECK(xprs_put(&q, "sig", sigv), "put sig");
        CHECK(xprs_put(&q, "m", "meet me: at six"), "put m (spaces allowed)");
        CHECK(xprs_put(&q, "d", "X1RD89"), "put d");
        CHECK(xprs_put(&q, "q", "") && xprs_put(&q, "urg", NULL), "empty and NULL are skipped");
        CHECK(xprs_put_n(&q, "ts", "2026-12-08_10:00:00xyz", 19), "put_n");
        int n = xprs_encode(&q, b, sizeof b);
        char want[XPRS_MAX_WIRE + 1];
        snprintf(want, sizeof want, "t:message f:X1QZ3N d:X1RD89 ts:2026-12-08_10:00:00 "
                 "m:meet me: at six sig:%s via:X3AAAA", sigv);
        CHECK(n == (int)strlen(want) && strcmp(b, want) == 0,
              "put order, then m:, sig:, via:\n  got  %s\n  want %s", b, want);
        CHECK(xprs_parse(b, n, &r) && r.n == 7, "the built wire parses back (%d fields)", r.n);
        char v[64];
        CHECK(xprs_get_str(&r, "m", v, sizeof v) && strcmp(v, "meet me: at six") == 0, "m round trip");
        CHECK(xprs_get_str(&r, "ts", v, sizeof v) && strcmp(v, "2026-12-08_10:00:00") == 0, "ts round trip");
        CHECK(!xprs_get(&r, "q", NULL) && !xprs_get(&r, "urg", NULL), "skipped fields stay out");
        char i1[XPRS_ID_LEN], i2[XPRS_ID_LEN];
        xprs_id(&q, i1); xprs_id(&r, i2);
        CHECK(strcmp(i1, i2) == 0, "built and parsed: one identifier");

        xprs_init(&q);
        xprs_put(&q, "t", "message");
        CHECK(!xprs_put(&q, "nick", "two words"), "a space outside m: is refused");
        xprs_put(&q, "m", "x");
        CHECK(xprs_encode(&q, b, sizeof b) == -1, "and the packet does not encode");
        xprs_init(&q);
        xprs_put(&q, "t", "message");
        CHECK(!xprs_put(&q, "Bad", "x") && xprs_encode(&q, b, sizeof b) == -1, "a bad key is refused");
        xprs_init(&q);
        xprs_put(&q, "t", "message");
        bool all = true;
        for (int i = 1; i < XPRS_MAX_FIELDS; i++) all = all && xprs_put(&q, "a", "1");
        CHECK(all && !xprs_put(&q, "a", "1") && xprs_encode(&q, b, sizeof b) == -1,
              "one field too many is refused");
        xprs_init(&q);
        xprs_put(&q, "t", "result");
        CHECK(xprs_put_fields(&q, " ts:2026-12-08_10:00:00 wifi:up  ap:off"), "put_fields");
        xprs_put(&q, "code", "200");
        CHECK(xprs_put_fields(&q, "m:all is well"), "put_fields m:");
        CHECK(xprs_encode(&q, b, sizeof b) > 0 &&
              strcmp(b, "t:result ts:2026-12-08_10:00:00 wifi:up ap:off code:200 m:all is well") == 0,
              "put_fields: %s", b);
        xprs_init(&q);
        xprs_put(&q, "t", "result");
        CHECK(!xprs_put_fields(&q, "wifi:up junk") && xprs_encode(&q, b, sizeof b) == -1,
              "a token that is no field is refused");

        xprs_init(&q);
        xprs_put(&q, "t", "message");
        xprs_put(&q, "m", "hello");
        CHECK(xprs_encode(&q, b, 8) == -1, "too small a buffer");
        CHECK(xprs_encode(&q, b, sizeof b) == 17 && strcmp(b, "t:message m:hello") == 0, "fits: %s", b);
    }

    /* 6. Where a station is: the core's worked values
     *    (core/test/xprs_shared_position_test.dart). */
    {
        char b[64];
#define BAR "\xE2\x96\x88"
        CHECK(xprs_pos_barred(38.70771234, -9.13654321, 100000, b, sizeof b) &&
              strcmp(b, "38" BAR BAR BAR BAR BAR ",-9" BAR BAR BAR BAR BAR) == 0, "100 km: '%s'", b);
        CHECK(xprs_pos_barred(38.7077, -9.1365, 10000, b, sizeof b) &&
              strcmp(b, "38.7" BAR BAR BAR ",-9.1" BAR BAR BAR) == 0, "10 km: '%s'", b);
        CHECK(xprs_pos_barred(38.7077, -9.1365, 1000, b, sizeof b) &&
              strcmp(b, "38.70" BAR BAR ",-9.13" BAR BAR) == 0, "1 km: '%s'", b);
        CHECK(xprs_pos_barred(38.7077, -9.1365, 100, b, sizeof b) &&
              strcmp(b, "38.707" BAR ",-9.136" BAR) == 0, "100 m: '%s'", b);
        CHECK(xprs_pos_barred(38.7077, -9.1365, 10, b, sizeof b) &&
              strcmp(b, "38.7077,-9.1365") == 0, "10 m: nothing hidden: '%s'", b);
        CHECK(xprs_pos_barred(-0.25, 0.5, 100000, b, sizeof b) &&
              strcmp(b, "-0" BAR BAR BAR BAR BAR ",0" BAR BAR BAR BAR BAR) == 0, "south of the equator keeps its sign: '%s'", b);
        CHECK(!xprs_pos_barred(91, 0, 100000, b, sizeof b), "out of range");
        CHECK(!xprs_pos_barred(38.7, -9.1, 100000, b, 10), "too small a buffer");
        CHECK(xprs_pos_range_for(25000) == 100000 && xprs_pos_range_for(5000) == 10000 &&
              xprs_pos_range_for(0) == 10 && xprs_pos_range_for(171000) == 100000,
              "an older radius goes to the next range up");
#undef BAR
    }

    if (g_fail) { printf("FAILED: %d check(s)\n", g_fail); return 1; }
    printf("OK: all checks passed\n");
    return 0;
}
