/*
 * mt_mesh on the host: two bridges and one Meshtastic node on a fake radio
 * that everybody hears. Driven from test_mt_host.c's main().
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mt.h"
#include "mt_mesh.h"
#include "xlc.h"
#include "xprs.h"

void mt_test_fail(const char *file, int line, const char *what);
#define CHECK(c) do { if (!(c)) mt_test_fail(__FILE__, __LINE__, #c); } while (0)

static uint32_t g_now = 1000;
static uint32_t g_seed = 12345;
static uint32_t t_now(void) { return g_now; }
static uint32_t t_rand(void) { g_seed = g_seed * 1103515245u + 12345u; return g_seed >> 8; }

#define NB 2
static mt_mesh_t g_b[NB];

typedef struct { char wire[300]; int len; bool sign; int who; } dl_t;
static dl_t g_dl[64];
static int g_ndl;

/* What the Meshtastic node N heard: decoded LongFast frames. */
typedef struct { mt_hdr_t h; uint32_t port; char text[256]; uint32_t request_id,
                 reply_id, emoji, bitfield; mt_user_t user; int err;
                 mt_position_t pos; } heard_t;
static heard_t g_heard[64];
static int g_nheard;
static int g_aired[NB];
static bool g_radio_busy;       /* air() refuses while set */

static void t_deliver(void *ctx, const char *wire, int len, bool sign,
                      int rssi, int hops, const char *relay)
{
    (void)rssi; (void)hops; (void)relay;
    int who = (int)(intptr_t)ctx;
    if (g_ndl >= 64) return;
    memcpy(g_dl[g_ndl].wire, wire, (size_t)len);
    g_dl[g_ndl].wire[len] = 0;
    g_dl[g_ndl].len = len;
    g_dl[g_ndl].sign = sign;
    g_dl[g_ndl].who = who;
    g_ndl++;
}

static int t_stamp(void *ctx, char *out, int cap, bool to_minute)
{
    (void)ctx; (void)to_minute;
    return snprintf(out, (size_t)cap, "ts:2026-09-19_12:04:00");
}

static uint8_t g_keystore[2][2048];
static int g_keystore_len[2];
static int t_keys_load(void *ctx, void *buf, int cap)
{
    int who = (int)(intptr_t)ctx;
    int n = g_keystore_len[who] < cap ? g_keystore_len[who] : cap;
    memcpy(buf, g_keystore[who], (size_t)n);
    return n;
}
static void t_keys_save(void *ctx, const void *buf, int len)
{
    int who = (int)(intptr_t)ctx;
    if (len > (int)sizeof g_keystore[0]) len = (int)sizeof g_keystore[0];
    memcpy(g_keystore[who], buf, (size_t)len);
    g_keystore_len[who] = len;
}

static char g_vstore[2][512];
static int g_vstore_len[2];
static int t_vnodes_load(void *ctx, void *buf, int cap)
{
    int who = (int)(intptr_t)ctx;
    int n = g_vstore_len[who] < cap ? g_vstore_len[who] : cap;
    memcpy(buf, g_vstore[who], (size_t)n);
    return n;
}
static void t_vnodes_save(void *ctx, const void *buf, int len)
{
    int who = (int)(intptr_t)ctx;
    if (len > (int)sizeof g_vstore[0]) len = (int)sizeof g_vstore[0];
    memcpy(g_vstore[who], buf, (size_t)len);
    g_vstore_len[who] = len;
}

/* The clock the tests run under: 2026-09-19_12:04:00, the stamp above. The
 * case that has no clock sets 0 and puts it back. */
static uint32_t g_utc = 1789819440u;
static uint32_t t_utc(void *ctx) { (void)ctx; return g_utc; }
static bool g_tz_known;
static int32_t g_tz_off;
static int32_t t_tz(void *ctx, bool *known)
{
    (void)ctx;
    if (known) *known = g_tz_known;
    return g_tz_known ? g_tz_off : 0;
}

/* Bridge 0's station shares this position (its page), bridge 1 none. */
static const char *g_selfpos;
static uint32_t g_selfacc;
static bool t_self_pos(void *ctx, char *pos, int cap, uint32_t *acc_m)
{
    if ((int)(intptr_t)ctx != 0 || !g_selfpos) return false;
    snprintf(pos, (size_t)cap, "%s", g_selfpos);
    *acc_m = g_selfacc;
    return true;
}

static bool t_nick(void *ctx, const char *call, char *out, int cap)
{
    (void)ctx;
    if (strcmp(call, "X1QZ3N") == 0) { snprintf(out, (size_t)cap, "joao"); return true; }
    return false;
}

/* The node N: a key pair of its own, as a real Meshtastic node has. */
static const uint32_t N = 0x12345678;
static uint8_t g_npriv[32], g_npub[32];
static int g_nodeinfo_asks;      /* NodeInfo sent to N with want_response */

/* N decodes whatever is on LongFast, and PKI DMs addressed to it (from the
 * XPRS callsigns this test uses, whose keys are derived). */
static void node_hears(const uint8_t *frame, int len)
{
    mt_hdr_t h;
    if (!mt_hdr_parse(frame, len, &h)) return;
    uint8_t buf[256];
    int n = len - 16;
    if (h.channel == mt_longfast_hash()) {
        memcpy(buf, frame + 16, (size_t)n);
        mt_crypt(mt_default_key, 16, h.from, h.id, buf, n);
    } else if (h.channel == 0 && h.to == N) {
        static const char *calls[] = { "X1QZ3N", "X3AAAA", "X3BBBB", "X1NEWW" };
        n = -1;
        for (int i = 0; i < 4 && n < 0; i++) {
            if (mt_node_of_call(calls[i], (int)strlen(calls[i])) != h.from) continue;
            uint8_t spriv[32], spub[32];
            mt_node_keys(calls[i], (int)strlen(calls[i]), spriv, spub);
            n = mt_pki_decrypt(g_npriv, spub, h.from, h.id, frame + 16, len - 16, buf);
        }
        if (n < 0) return;
    } else {
        return;
    }
    mt_data_t d;
    if (!mt_data_decode(buf, n, &d) || g_nheard >= 64) return;
    heard_t *e = &g_heard[g_nheard++];
    memset(e, 0, sizeof *e);
    e->h = h;
    e->port = d.portnum;
    e->request_id = d.request_id;
    e->reply_id = d.reply_id;
    e->emoji = d.emoji;
    e->bitfield = d.has_bitfield ? d.bitfield : 0;
    if (d.portnum == MT_PORT_TEXT) {
        memcpy(e->text, d.payload, (size_t)d.payload_len);
        e->text[d.payload_len] = 0;
    }
    if (d.portnum == MT_PORT_ROUTING) mt_routing_decode(d.payload, d.payload_len, &e->err);
    if (d.portnum == MT_PORT_POSITION) mt_position_decode(d.payload, d.payload_len, &e->pos);
    if (d.portnum == MT_PORT_NODEINFO) {
        mt_user_decode(d.payload, d.payload_len, &e->user);
        if (h.to == N && d.want_response) g_nodeinfo_asks++;
    }
}

static bool t_air(void *ctx, const uint8_t *frame, int len, int prio)
{
    (void)prio;
    if (g_radio_busy) return false;
    int who = (int)(intptr_t)ctx;
    g_aired[who]++;
    node_hears(frame, len);
    for (int i = 0; i < NB; i++)
        if (i != who) mt_mesh_on_frame(&g_b[i], frame, len, -90, 5);
    return true;
}

/* A case that starts a fresh hour: the bridge's budget and every sender's share. */
static void budget_reset(mt_mesh_t *b)
{
    memset(b->bcast_min, 0, sizeof b->bcast_min);
    for (int i = 0; i < MT_VNODES; i++) memset(b->vnodes[i].sent_ms, 0, sizeof b->vnodes[i].sent_ms);
}

static void tick_all(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 50) {
        g_now += 50;
        for (int i = 0; i < NB; i++) mt_mesh_tick(&g_b[i], g_now);
    }
}

/* N transmits a LongFast frame; both bridges hear it. */
static uint32_t g_nid = 0x5000;
static uint32_t n_send(uint32_t to, uint32_t port, const void *pl, int pn,
                       bool want_ack, uint32_t request_id, uint32_t reply_id,
                       uint32_t emoji, bool ok_mqtt)
{
    mt_data_t d = { 0 };
    d.portnum = port;
    d.payload = pl;
    d.payload_len = pn;
    d.request_id = request_id;
    d.reply_id = reply_id;
    d.emoji = emoji;
    d.has_bitfield = true;
    d.bitfield = ok_mqtt ? 1 : 0;
    uint8_t f[256];
    mt_hdr_t h = { .to = to, .from = N, .id = ++g_nid, .hop_limit = 3,
                   .hop_start = 3, .want_ack = want_ack,
                   .channel = mt_longfast_hash(), .relay_node = 0x78 };
    mt_hdr_build(&h, f);
    int n = mt_data_encode(&d, f + 16, 239);
    mt_crypt(mt_default_key, 16, N, h.id, f + 16, n);
    for (int i = 0; i < NB; i++) mt_mesh_on_frame(&g_b[i], f, 16 + n, -100, -3);
    return h.id;
}

/* N announces itself, key included. */
static void n_nodeinfo(void)
{
    mt_user_t u = { 0 };
    mt_user_id_of(N, u.id);
    strcpy(u.long_name, "Node N");
    strcpy(u.short_name, "NN");
    u.has_public_key = true;
    memcpy(u.public_key, g_npub, 32);
    uint8_t pl[128];
    int pn = mt_user_encode(&u, pl, sizeof pl);
    n_send(MT_BROADCAST, MT_PORT_NODEINFO, pl, pn, false, 0, 0, 0, true);
}

/* N DMs an XPRS callsign's node, sealed to its derived key. */
static uint32_t n_dm(const char *call, const char *text, bool want_ack)
{
    uint32_t to = mt_node_of_call(call, (int)strlen(call));
    uint8_t xpriv[32], xpub[32];
    mt_node_keys(call, (int)strlen(call), xpriv, xpub);
    mt_data_t d = { 0 };
    d.portnum = MT_PORT_TEXT;
    d.payload = (const uint8_t *)text;
    d.payload_len = (int)strlen(text);
    uint8_t plain[240], f[256];
    int pn = mt_data_encode(&d, plain, sizeof plain);
    mt_hdr_t h = { .to = to, .from = N, .id = ++g_nid, .hop_limit = 3,
                   .hop_start = 3, .want_ack = want_ack, .channel = 0,
                   .relay_node = 0x78 };
    mt_hdr_build(&h, f);
    int n = mt_pki_encrypt(g_npriv, xpub, N, h.id, 0xabcdef01u, plain, pn,
                           f + 16, 239);
    for (int i = 0; i < NB; i++) mt_mesh_on_frame(&g_b[i], f, 16 + n, -100, -3);
    return h.id;
}

static int find_dl(const char *needle, int who)
{
    for (int i = 0; i < g_ndl; i++)
        if (strstr(g_dl[i].wire, needle) && (who < 0 || g_dl[i].who == who))
            return i;
    return -1;
}

static int count_dl(const char *needle)
{
    int n = 0;
    for (int i = 0; i < g_ndl; i++) if (strstr(g_dl[i].wire, needle)) n++;
    return n;
}

static int find_heard_text(const char *t)
{
    for (int i = 0; i < g_nheard; i++)
        if (g_heard[i].port == MT_PORT_TEXT && strcmp(g_heard[i].text, t) == 0)
            return i;
    return -1;
}


/* ── Position and Telemetry, encoded by hand from the field numbers ── */

typedef struct { uint8_t b[220]; int n; } pbw_t;
static void pw_var(pbw_t *w, uint64_t v)
{
    do { uint8_t c = v & 0x7F; v >>= 7; w->b[w->n++] = (uint8_t)(c | (v ? 0x80 : 0)); } while (v);
}
static void pw_u(pbw_t *w, uint32_t f, uint64_t v) { pw_var(w, (uint64_t)f << 3); pw_var(w, v); }
static void pw_x(pbw_t *w, uint32_t f, uint32_t v)
{
    pw_var(w, ((uint64_t)f << 3) | 5);
    for (int i = 0; i < 4; i++) w->b[w->n++] = (uint8_t)(v >> (8 * i));
}
static void pw_f(pbw_t *w, uint32_t f, float x) { uint32_t v; memcpy(&v, &x, 4); pw_x(w, f, v); }
static void pw_sub(pbw_t *w, uint32_t f, const pbw_t *sub)
{
    pw_var(w, ((uint64_t)f << 3) | 2);
    pw_var(w, (uint64_t)sub->n);
    memcpy(w->b + w->n, sub->b, (size_t)sub->n);
    w->n += sub->n;
}

/* A Position: sfixed32 lat/lon (1, 2), int32 altitude (3), ground_speed
 * (15), ground_track (16), sats_in_view (19), precision_bits (23). */
static pbw_t pos_pl(int32_t lat, int32_t lon, int32_t alt, int speed, int track,
                    uint32_t bits)
{
    pbw_t w = { .n = 0 };
    pw_x(&w, 1, (uint32_t)lat);
    pw_x(&w, 2, (uint32_t)lon);
    pw_u(&w, 3, (uint64_t)(int64_t)alt);
    if (speed >= 0) pw_u(&w, 15, (uint64_t)speed);
    if (track >= 0) pw_u(&w, 16, (uint64_t)track);
    pw_u(&w, 19, 7);
    if (bits) pw_u(&w, 23, bits);
    return w;
}

/* Telemetry with device_metrics (2): battery 1, voltage 2, channel
 * utilization 3, air_util_tx 4, uptime 5; time is field 1. */
static pbw_t dev_pl(uint32_t time, int batt, float volt, float chu, float atx,
                    uint32_t up)
{
    pbw_t d = { .n = 0 }, w = { .n = 0 };
    pw_u(&d, 1, (uint64_t)batt);
    pw_f(&d, 2, volt);
    pw_f(&d, 3, chu);
    pw_f(&d, 4, atx);
    pw_u(&d, 5, up);
    if (time) pw_x(&w, 1, time);
    pw_sub(&w, 2, &d);
    return w;
}

/* Telemetry with environment_metrics (3): temperature 1, humidity 2,
 * pressure 3, wind direction 13, wind speed 14, rain 1 h 19, 24 h 20. */
static pbw_t env_pl(float t, float hum, float press)
{
    pbw_t e = { .n = 0 }, w = { .n = 0 };
    pw_f(&e, 1, t);
    pw_f(&e, 2, hum);
    pw_f(&e, 3, press);
    pw_u(&e, 13, 270);
    pw_f(&e, 14, 3.4f);
    pw_f(&e, 19, 0.4f);
    pw_f(&e, 20, 12.0f);
    pw_u(&e, 9, 5);                  /* a field the bridge does not read */
    pw_sub(&w, 3, &e);
    return w;
}

/* Some node [from] broadcasts on LongFast; both bridges hear it. */
static uint32_t o_send(uint32_t from, uint32_t to, uint32_t port, const uint8_t *pl,
                       int pn, bool mqtt)
{
    mt_data_t d = { 0 };
    d.portnum = port;
    d.payload = pl;
    d.payload_len = pn;
    uint8_t f[256];
    mt_hdr_t h = { .to = to, .from = from, .id = ++g_nid, .hop_limit = 3,
                   .hop_start = 3, .via_mqtt = mqtt,
                   .channel = mt_longfast_hash() };
    mt_hdr_build(&h, f);
    int n = mt_data_encode(&d, f + 16, 239);
    mt_crypt(mt_default_key, 16, from, h.id, f + 16, n);
    for (int i = 0; i < NB; i++) mt_mesh_on_frame(&g_b[i], f, 16 + n, -95, 2);
    return h.id;
}

static void o_role(uint32_t from, const char *name, uint32_t role)
{
    mt_user_t u = { 0 };
    mt_user_id_of(from, u.id);
    snprintf(u.long_name, sizeof u.long_name, "%s", name);
    u.role = role;
    uint8_t pl[128];
    int pn = mt_user_encode(&u, pl, sizeof pl);
    o_send(from, MT_BROADCAST, MT_PORT_NODEINFO, pl, pn, false);
}

static const char *last_obs(int who)
{
    for (int i = g_ndl - 1; i >= 0; i--)
        if (g_dl[i].who == who && strncmp(g_dl[i].wire, "t:observation ", 14) == 0)
            return g_dl[i].wire;
    return NULL;
}

static void test_obs(void)
{
    /* The decoders alone: unknown fields skipped, truncation refused. */
    {
        pbw_t w = pos_pl(387223456, -91393000, -12, 30, 27500, 0);
        pw_u(&w, 5, 1);                              /* location_source */
        pbw_t junk = { .n = 0 };
        pw_u(&junk, 1, 1);
        pw_sub(&w, 99, &junk);                       /* a field from the future */
        mt_position_t p;
        CHECK(mt_position_decode(w.b, w.n, &p));
        CHECK(p.has == (MT_POS_LATLON | MT_POS_ALT | MT_POS_SPEED | MT_POS_TRACK));
        CHECK(p.lat_i == 387223456 && p.lon_i == -91393000 && p.alt_m == -12);
        CHECK(p.speed_kmh == 30 && mt_track_deg(p.track) == 275 && p.sats == 7);
        CHECK(mt_track_deg(27500000u) == 275);       /* the 1e-5 degree firmware */
        for (int cut = 1; cut < 10; cut++)
            CHECK(!mt_position_decode(w.b, cut, &p) || cut == 5 || cut == 10);
        pbw_t t = dev_pl(1789819000u, 87, 3.98f, 12.25f, 1.5f, 94340);
        mt_telemetry_t tl;
        CHECK(mt_telemetry_decode(t.b, t.n, &tl));
        CHECK(tl.kind == MT_TEL_DEVICE && tl.battery == 87 && tl.uptime_s == 94340);
        CHECK(tl.time == 1789819000u && tl.has == 0x1F);
        for (int cut = 1; cut < t.n; cut++) CHECK(!mt_telemetry_decode(t.b, cut, &tl) || cut == 5);
        pbw_t aq = { .n = 0 }, aqw = { .n = 0 };
        pw_u(&aq, 1, 12);
        pw_sub(&aqw, 4, &aq);                        /* air_quality: not ours */
        CHECK(mt_telemetry_decode(aqw.b, aqw.n, &tl) && tl.kind == MT_TEL_NONE);
        /* The same messages as Meshtastic's Python package writes them
         * (location_source, PDOP, gas resistance and lux among them, which
         * the bridge skips), checked once against it by hand. */
        static const uint8_t ref_pos[] = { 0x0d, 0xa0, 0x8f, 0x14, 0x17, 0x15, 0x18, 0x74, 0x8d, 0xfa, 0x18, 0xf4, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01, 0x25, 0x78, 0x78, 0xae, 0x6a, 0x28, 0x01, 0x58, 0x96, 0x01, 0x78, 0x1e, 0x80, 0x01, 0xec, 0xd6, 0x01, 0x98, 0x01, 0x07, 0xb8, 0x01, 0x0d };
        static const uint8_t ref_dev[] = { 0x0d, 0x78, 0x78, 0xae, 0x6a, 0x12, 0x15, 0x08, 0x65, 0x15, 0x0a, 0xd7, 0x93, 0x40, 0x1d, 0x00, 0x00, 0x44, 0x41, 0x25, 0x00, 0x00, 0xc0, 0x3f, 0x28, 0x84, 0xe1, 0x05 };
        static const uint8_t ref_env[] = { 0x0d, 0x78, 0x78, 0xae, 0x6a, 0x1a, 0x2d, 0x0d, 0x33, 0x33, 0x63, 0x41, 0x15, 0xcd, 0xcc, 0x9c, 0x42, 0x1d, 0x00, 0x50, 0x7d, 0x44, 0x25, 0x00, 0x00, 0xa0, 0x40, 0x4d, 0x00, 0x00, 0x96, 0x43, 0x68, 0x8e, 0x02, 0x75, 0x9a, 0x99, 0x59, 0x40, 0x9d, 0x01, 0xcd, 0xcc, 0xcc, 0x3e, 0xa5, 0x01, 0x00, 0x00, 0x40, 0x41 };
        static const uint8_t ref_aq[] = { 0x0d, 0x78, 0x78, 0xae, 0x6a, 0x22, 0x02, 0x08, 0x0c };
        CHECK(mt_position_decode(ref_pos, sizeof ref_pos, &p));
        CHECK(p.lat_i == 387223456 && p.lon_i == -91393000 && p.alt_m == -12 &&
              p.time == 1789819000u && p.speed_kmh == 30 && p.track == 27500 &&
              p.sats == 7 && p.precision_bits == 13 && p.has == 0x0F);
        CHECK(mt_telemetry_decode(ref_dev, sizeof ref_dev, &tl));
        CHECK(tl.kind == MT_TEL_DEVICE && tl.battery == 101 && tl.uptime_s == 94340 &&
              tl.voltage > 4.619f && tl.voltage < 4.621f && tl.ch_util == 12.25f &&
              tl.air_tx == 1.5f && tl.time == 1789819000u);
        CHECK(mt_telemetry_decode(ref_env, sizeof ref_env, &tl));
        CHECK(tl.kind == MT_TEL_ENV && tl.has == 0x7F && tl.wind_dir == 270 &&
              tl.temp_c > 14.19f && tl.temp_c < 14.21f && tl.press_hpa == 1013.25f &&
              tl.rain24_mm == 12.0f);
        CHECK(mt_telemetry_decode(ref_aq, sizeof ref_aq, &tl) && tl.kind == MT_TEL_NONE);
        const uint8_t garbage[] = { 0x0F, 0xFF, 0xFF, 0x01 };
        CHECK(!mt_telemetry_decode(garbage, sizeof garbage, &tl));
        CHECK(!mt_position_decode(garbage, sizeof garbage, &p));
    }

    const uint32_t A = 0xAB000001, B = 0xAB000002, C = 0xAB000003,
                   D = 0xAB000004, E = 0xAB000005;
    g_ndl = 0;
    uint32_t ob0 = g_b[0].st.obs;

    /* 1. A whole fix: four decimals, no acc:, both bridges the same packet. */
    {
        pbw_t w = pos_pl(387223456, -91393000, 120, 0, -1, 32);
        uint32_t id = o_send(A, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        const char *a = last_obs(0), *b = last_obs(1);
        CHECK(a && b);
        char want[200];
        snprintf(want, sizeof want, "t:observation f:MTAB000001 ts:2026-09-19_12:04:00 "
                 "scope:regional pos:38.7223,-9.1393 alt:120m spd:0km/h zmid:ab000001%08x via:X3AAAA",
                 (unsigned)id);
        if (a) { CHECK(strcmp(a, want) == 0); if (strcmp(a, want)) printf("got  %s\nwant %s\n", a, want); }
        char ia[7], ib[7];
        if (a && b) CHECK(xprs_id_of(a, (int)strlen(a), ia) && xprs_id_of(b, (int)strlen(b), ib) &&
                          strcmp(ia, ib) == 0);
        if (a) { xprs_t x; CHECK(xprs_parse(a, (int)strlen(a), &x)); }
        CHECK(g_b[0].st.obs == ob0 + 1);
    }

    /* 2. Its telemetry seconds later is held (the rate), and merged into
     *    the next one fifteen minutes on, with the position still fresh. */
    {
        uint32_t cap0 = g_b[0].st.obs_capped;
        pbw_t t = dev_pl(0, 87, 3.98f, 12.25f, 1.5f, 94340);
        o_send(A, MT_BROADCAST, MT_PORT_TELEMETRY, t.b, t.n, false);
        CHECK(g_b[0].st.obs_capped == cap0 + 1);
        g_now += MT_OBS_EVERY_MS;
        pbw_t e = env_pl(14.2f, 78.4f, 1013.25f);
        int nd0 = g_ndl;
        o_send(A, MT_BROADCAST, MT_PORT_TELEMETRY, e.b, e.n, false);
        CHECK(g_ndl == nd0 + 2);
        const char *a = last_obs(0);
        CHECK(a);
        if (a) {
            printf("merged: %s (%d bytes)\n", a, (int)strlen(a));
            /* 250 bytes hold all but the uptime and the channel. */
            CHECK(strstr(a, " pos:38.7223,-9.1393 alt:120m spd:0km/h batt:87% temp:14.2C hum:78% "
                            "press:1013.3hPa wind:3.4m/s wdir:270deg rain1:0.4mm rain24:12.0mm "
                            "volt:3.98V zmid:"));
            CHECK(!strstr(a, "type:"));
            xprs_t x;
            CHECK(xprs_parse(a, (int)strlen(a), &x) && (int)strlen(a) <= XPRS_MAX_WIRE);
        }
    }

    /* 3. Reduced precision: never sharper than the sender kept. 13 bits is
     *    a 5.8 km step: one decimal, and acc: says how far that is. */
    {
        pbw_t w = pos_pl(387223456, -91393000, 50, -1, -1, 13);
        o_send(B, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        const char *a = last_obs(0);
        CHECK(a && strstr(a, " pos:38.7,-9.1 acc:8.5km alt:50m zmid:"));
        w = pos_pl(387223456, -91393000, 50, -1, -1, 16);
        o_send(C, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        a = last_obs(0);
        CHECK(a && strstr(a, "f:MTAB000003") && strstr(a, " pos:38.72,-9.14 acc:930m "));
        /* Within its 8.5 km a move is no news; past it, it is. */
        uint32_t cap0 = g_b[0].st.obs_capped, ob = g_b[0].st.obs;
        w = pos_pl(387723456, -91393000, 50, -1, -1, 13);    /* 5.6 km north */
        o_send(B, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        CHECK(g_b[0].st.obs_capped == cap0 + 1 && g_b[0].st.obs == ob);
        w = pos_pl(397223456, -91393000, 50, -1, -1, 13);    /* 111 km north */
        o_send(B, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        CHECK(g_b[0].st.obs == ob + 1);
        a = last_obs(0);
        CHECK(a && strstr(a, " pos:39.7,-9.1 "));
    }

    /* 4. A whole fix that moves 20 m is held; 3 km, said at once. A course
     *    goes with a speed. */
    {
        uint32_t ob = g_b[0].st.obs, cap0 = g_b[0].st.obs_capped;
        pbw_t w = pos_pl(387225256, -91393000, 120, 0, -1, 0);
        o_send(A, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        CHECK(g_b[0].st.obs == ob && g_b[0].st.obs_capped == cap0 + 1);
        w = pos_pl(387493456, -91393000, 120, 48, 1200, 0);
        o_send(A, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        CHECK(g_b[0].st.obs == ob + 1);
        const char *a = last_obs(0);
        CHECK(a && strstr(a, " pos:38.7493,-9.1393 alt:120m spd:48km/h dir:12deg batt:87% temp:14.2C"));
    }

    /* 5. External power: no batt:, the voltage still says something. */
    {
        o_role(D, "Hill Router", MT_ROLE_ROUTER);
        pbw_t t = dev_pl(0, 101, 4.62f, 3.0f, 0.4f, 600);
        o_send(D, MT_BROADCAST, MT_PORT_TELEMETRY, t.b, t.n, false);
        const char *a = last_obs(0);
        CHECK(a && strstr(a, "f:MTAB000004") && !strstr(a, "batt:") &&
              strstr(a, " volt:4.62V uptime:10min link:lora busy:3.0% txtime:0.4% type:digi zmid:"));
    }

    /* 6. A SENSOR is wx once it has reported weather, not before. */
    {
        o_role(E, "Garden", MT_ROLE_SENSOR);
        pbw_t w = pos_pl(387000000, -91000000, 10, -1, -1, 32);
        o_send(E, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        const char *a = last_obs(0);
        CHECK(a && strstr(a, "f:MTAB000005") && !strstr(a, "type:"));
        g_now += MT_OBS_EVERY_MS;
        pbw_t e = env_pl(-3.5f, 91.0f, 998.0f);
        o_send(E, MT_BROADCAST, MT_PORT_TELEMETRY, e.b, e.n, false);
        a = last_obs(0);
        CHECK(a && strstr(a, " temp:-3.5C hum:91% press:998.0hPa") && strstr(a, " type:wx zmid:"));
    }

    /* 7. Never: from the internet, garbage, truncated, old news, sent to
     *    one node, without a clock. Each one counted. */
    {
        g_now += MT_OBS_EVERY_MS;
        mt_mesh_stats_t s0 = g_b[0].st;
        int nd0 = g_ndl;
        pbw_t w = pos_pl(387223456, -91393000, 120, 0, -1, 32);
        o_send(A, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, true);
        CHECK(g_b[0].st.obs_mqtt == s0.obs_mqtt + 1);
        const uint8_t garbage[] = { 0x0F, 0xFF, 0xFF, 0x01 };
        o_send(A, MT_BROADCAST, MT_PORT_TELEMETRY, garbage, sizeof garbage, false);
        o_send(A, MT_BROADCAST, MT_PORT_POSITION, w.b, 7, false);   /* cut short */
        CHECK(g_b[0].st.obs_bad == s0.obs_bad + 2);
        pbw_t t = dev_pl(g_utc - 3600, 50, 3.7f, 1, 1, 60);
        o_send(A, MT_BROADCAST, MT_PORT_TELEMETRY, t.b, t.n, false);
        CHECK(g_b[0].st.obs_stale == s0.obs_stale + 1);
        o_send(A, 0x12345678, MT_PORT_POSITION, w.b, w.n, false);
        g_utc = 0;
        o_send(A, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        CHECK(g_b[0].st.obs_no_clock == s0.obs_no_clock + 1);
        g_utc = 1789819440u;
        CHECK(g_ndl == nd0 && g_b[0].st.obs == s0.obs);
        /* And the next good one still goes. */
        o_send(A, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        CHECK(g_b[0].st.obs == s0.obs + 1);
    }

    /* 9. Heard on the air at the bench (2026-11-30, a stock Heltec V3 on
     *    LongFast): device metrics on USB power, then the local_stats arm
     *    the same node sends right after, which XPRS does not carry. */
    {
        static const uint8_t air_dev[] = { 0x0d, 0x79, 0xfa, 0x0d, 0x6b, 0x12, 0x15, 0x08, 0x65, 0x15, 0xcb, 0xa1, 0x89, 0x40, 0x1d, 0xb4, 0x81, 0xce, 0x40, 0x25, 0xf5, 0xbb, 0xf6, 0x3f, 0x28, 0xbc, 0xf0, 0x07 };
        static const uint8_t air_stats[] = { 0x0d, 0x79, 0xfa, 0x0d, 0x6b, 0x32, 0x37, 0x08, 0xbc, 0xf0, 0x07, 0x15, 0xb4, 0x81, 0xce, 0x40, 0x1d, 0xf5, 0xbb, 0xf6, 0x3f, 0x20, 0x9a, 0x14, 0x28, 0xf2, 0x29, 0x30, 0x17, 0x38, 0x2e, 0x40, 0xc8, 0x01, 0x48, 0x8b, 0x07, 0x50, 0x8e, 0x14, 0x58, 0xe4, 0x03, 0x60, 0x90, 0x98, 0x0f, 0x68, 0x84, 0xf4, 0x03, 0x78, 0x9b, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01 };
        const uint32_t F = 0x02ee0510;
        uint32_t bad0 = g_b[0].st.obs_bad, ob = g_b[0].st.obs;
        o_send(F, MT_BROADCAST, MT_PORT_TELEMETRY, air_dev, sizeof air_dev, false);
        const char *a = last_obs(0);
        CHECK(a && strstr(a, "f:MT02EE0510 ") && !strstr(a, "batt:") &&
              strstr(a, " scope:regional volt:4.30V uptime:35h link:lora busy:6.5% txtime:1.9% zmid:02ee0510"));
        if (a) printf("air: %s\n", a);
        g_now += MT_OBS_EVERY_MS;
        o_send(F, MT_BROADCAST, MT_PORT_TELEMETRY, air_stats, sizeof air_stats, false);
        CHECK(g_b[0].st.obs == ob + 1 && g_b[0].st.obs_bad == bad0);
    }

    /* 10. More from the air, 2026-12-01, captured through the bench
     *     Heltec's serial API with the values its CLI showed: a stock
     *     node's Position at 13 bits (lat 50.1481472, lon 8.5721088, alt
     *     66, speed 0, track 0, LOC_MANUAL), the Heltec's own device
     *     metrics (101 = USB, 4.301 V, 7.29 %, 1.446 %, 133109 s) and a
     *     stock node's on battery (100, 4.14 V, 14.17 %, 0.028 %, 543453 s). */
    {
        static const uint8_t air_pos[] = { 0x0d, 0x00, 0x00, 0xe4, 0x1d, 0x15, 0x00, 0x00, 0x1c, 0x05, 0x18, 0x42, 0x25, 0x11, 0x09, 0x0e, 0x6b, 0x28, 0x01, 0x78, 0x00, 0x80, 0x01, 0x00, 0xb8, 0x01, 0x0d };
        static const uint8_t air_own[] = { 0x0d, 0x32, 0x0a, 0x0e, 0x6b, 0x12, 0x15, 0x08, 0x65, 0x15, 0xcb, 0xa1, 0x89, 0x40, 0x1d, 0x55, 0x55, 0xe9, 0x40, 0x25, 0xe3, 0x12, 0xb9, 0x3f, 0x28, 0xf5, 0x8f, 0x08 };
        static const uint8_t air_batt[] = { 0x0d, 0x51, 0x0a, 0x0e, 0x6b, 0x12, 0x15, 0x08, 0x64, 0x15, 0xe1, 0x7a, 0x84, 0x40, 0x1d, 0x52, 0xb8, 0x62, 0x41, 0x25, 0xc3, 0xd4, 0xe5, 0x3c, 0x28, 0xdd, 0x95, 0x21 };
        mt_position_t p;
        CHECK(mt_position_decode(air_pos, sizeof air_pos, &p));
        CHECK(p.lat_i == 501481472 && p.lon_i == 85721088 && p.alt_m == 66 &&
              p.precision_bits == 13 && p.speed_kmh == 0 && p.track == 0 &&
              p.time == 1796081937u);
        uint32_t idp = o_send(0x1309dfa0, MT_BROADCAST, MT_PORT_POSITION, air_pos, sizeof air_pos, false);
        const char *a = last_obs(0);
        char want[200];
        snprintf(want, sizeof want, "t:observation f:MT1309DFA0 ts:2026-09-19_12:04:00 "
                 "scope:regional pos:50.1,8.6 acc:8.5km alt:66m spd:0km/h zmid:1309dfa0%08x via:X3AAAA",
                 (unsigned)idp);
        CHECK(a && strcmp(a, want) == 0);
        if (a) printf("air: %s\n", a);
        /* As a fresh node: case 9 already spoke for 02EE0510 this quarter. */
        o_send(0x02ee0510 + 1, MT_BROADCAST, MT_PORT_TELEMETRY, air_own, sizeof air_own, false);
        a = last_obs(0);
        CHECK(a && strstr(a, " scope:regional volt:4.30V uptime:36h link:lora busy:7.3% txtime:1.4% zmid:"));
        if (a) printf("air: %s\n", a);
        o_send(0xcd1c9b59, MT_BROADCAST, MT_PORT_TELEMETRY, air_batt, sizeof air_batt, false);
        a = last_obs(0);
        CHECK(a && strstr(a, " scope:regional batt:100% volt:4.14V uptime:6day link:lora busy:14.2% txtime:0.0% zmid:"));
        if (a) printf("air: %s\n", a);
    }

    /* 8. A bridge's own virtual node says nothing as Meshtastic. */
    {
        uint32_t ob = g_b[0].st.obs;
        pbw_t w = pos_pl(387223456, -91393000, 120, 0, -1, 32);
        /* One this bridge speaks for (learned from its XPRS packets)... */
        o_send(mt_node_of_call("X1QZ3N", 6), MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        CHECK(g_b[0].st.obs == ob);
        /* ...and one another bridge announced (its long name says so). */
        uint32_t other = mt_node_of_call("X3CCCC", 6);
        o_role(other, "hill X3CCCC", 0);
        o_send(other, MT_BROADCAST, MT_PORT_POSITION, w.b, w.n, false);
        CHECK(g_b[0].st.obs == ob);
    }
}

/* ── Positions out (XPRS.md 9.11.5) ───────────────────────────────────── */

#define BAR "\xE2\x96\x88"

/* Positions N heard from node [from] since g_nheard was reset: distinct
 * frames, as Meshtastic counts them (the other bridge repeats each one,
 * same from and id, as any router would). */
static int pos_heard(uint32_t from, int *last)
{
    int n = 0;
    for (int i = 0; i < g_nheard; i++) {
        if (g_heard[i].port != MT_PORT_POSITION || g_heard[i].h.from != from) continue;
        bool again = false;
        for (int k = 0; k < i; k++)
            if (g_heard[k].port == MT_PORT_POSITION && g_heard[k].h.from == from &&
                g_heard[k].h.id == g_heard[i].h.id) again = true;
        if (again) continue;
        n++;
        if (last) *last = i;
    }
    return n;
}

static mt_vnode_t *vn(int b, uint32_t num)
{
    for (int i = 0; i < MT_VNODES; i++)
        if (g_b[b].vnodes[i].seen_ms && g_b[b].vnodes[i].num == num)
            return &g_b[b].vnodes[i];
    return NULL;
}

static void offer(int b, const char *w, int origin)
{
    mt_mesh_on_xprs(&g_b[b], w, (int)strlen(w), origin);
}

/* A message from X1QZ3N that crosses onto LongFast at bridge [b]: its
 * words went through here, so its position may follow. */
static void cross(int b, int k)
{
    char w[120];
    snprintf(w, sizeof w, "t:message f:X1QZ3N ts:2026-09-19_12:05:%02d "
             "scope:regional m:where am I %d", k % 60, k);
    budget_reset(&g_b[b]);
    offer(b, w, MT_XPRS_HEARD);
}

static void test_pos(void)
{
    /* The precision table, and that the step always covers the square the
     * digits name (never sharper than what was said publicly). */
    {
        CHECK(mt_pos_bits(0, 0) == 8 && mt_pos_bits(1, 0) == 12);
        CHECK(mt_pos_bits(2, 0) == 15 && mt_pos_bits(3, 0) == 18);
        CHECK(mt_pos_bits(4, 0) == 22 && mt_pos_bits(6, 0) == 22);
        for (int d = 0; d <= 4; d++) {
            double sq = 111320.0;
            for (int i = 0; i < d; i++) sq /= 10;
            uint32_t b = mt_pos_bits(d, 0);
            double step = (double)(1ull << (32 - b)) * 1e-7 * 111320.0;
            CHECK(step >= sq);
        }
        /* acc: coarser than the digits wins: 1.1 km on four decimals. */
        CHECK(mt_pos_bits(4, 1100) == 15);
        CHECK(mt_pos_bits(3, 50000) == 9);
        CHECK(mt_pos_bits(0, 400000) >= 1 && mt_pos_bits(0, 400000) < 8);
        CHECK(mt_pos_bits(0, 4000000000u) == 1);       /* never 0 */
    }
    /* Encode, decode: the same point and precision; the middle of the box. */
    {
        int32_t la, lo;
        uint32_t b;
        CHECK(mt_pos_from_xprs("38.72,-9.14", 11, 0, &la, &lo, &b));
        CHECK(b == 15);
        uint8_t pl[40];
        int n = mt_position_encode(la, lo, b, pl, sizeof pl);
        CHECK(n > 0 && n < 20);
        mt_position_t p;
        CHECK(mt_position_decode(pl, n, &p));
        CHECK((p.has & MT_POS_LATLON) && p.lat_i == la && p.lon_i == lo);
        CHECK(p.precision_bits == 15 && !(p.has & MT_POS_ALT) && p.time == 0);
        /* Within one box of the square's middle (38.725, -9.145). */
        int32_t box = 1 << (32 - 15);
        CHECK(abs(la - 387250000) <= box && abs(lo - (-91450000)) <= box);
        CHECK(((uint32_t)la & (uint32_t)(box - 1)) == (uint32_t)(box / 2));
        CHECK(mt_position_encode(la, lo, b, pl, 8) == -1);   /* short buffer */
        /* Hidden digits are never read: the bars say the same as nothing. */
        int32_t la2, lo2;
        uint32_t b2;
        const char *barred = "38.7" BAR BAR BAR ",-9.1" BAR BAR BAR;
        CHECK(mt_pos_from_xprs(barred, (int)strlen(barred), 0, &la2, &lo2, &b2));
        CHECK(mt_pos_from_xprs("38.7,-9.1", 9, 0, &la, &lo, &b));
        CHECK(la == la2 && lo == lo2 && b == b2 && b == 12);
        const char *whole = "41" BAR BAR BAR BAR ",-8" BAR BAR BAR BAR;
        CHECK(mt_pos_from_xprs(whole, (int)strlen(whole), 100000, &la, &lo, &b));
        CHECK(b == 8);
        CHECK(abs(la - 415000000) <= (1 << 24) && abs(lo - (-85000000)) <= (1 << 24));
        CHECK(!mt_pos_from_xprs("north", 5, 0, &la, &lo, &b));
        CHECK(!mt_pos_from_xprs("95.1,8.4", 8, 0, &la, &lo, &b));
        CHECK(!mt_pos_from_xprs("38.72", 5, 0, &la, &lo, &b));
    }

    uint32_t me = mt_node_of_call("X3AAAA", 6);
    uint32_t qz = mt_node_of_call("X1QZ3N", 6);
    tick_all(MT_POS_GAP_MS + 1000);        /* whatever earlier cases queued */

    /* The station's own position, from the page (ops.self_pos), from its
     * own node, at the precision its owner chose. */
    {
        g_nheard = 0;
        budget_reset(&g_b[0]);
        g_selfpos = "49.48" BAR BAR ",8.46" BAR BAR;
        g_selfacc = 1000;
        tick_all(MT_POS_LOOK_MS + 6000);
        int at = -1;
        for (int i = 0; i < g_nheard; i++) fprintf(stderr, "DBG  port=%u from=%08x\n", g_heard[i].port, g_heard[i].h.from);
        CHECK(pos_heard(me, &at) == 1);
        if (at >= 0) {
            CHECK(g_heard[at].pos.precision_bits == 15);
            CHECK(abs(g_heard[at].pos.lat_i - 494850000) <= (1 << 17));
            CHECK(g_heard[at].h.to == MT_BROADCAST);
        }
        /* Not again inside the hour while it stands still... */
        tick_all(10 * 60000);
        CHECK(pos_heard(me, NULL) == 1);
        /* ...and again once the hour is up. */
        budget_reset(&g_b[0]);
        g_utc += 3600;                    /* (the test's clock stands still) */
        tick_all(51 * 60000);
        CHECK(pos_heard(me, NULL) == 2);
        g_utc -= 3600;
        g_selfpos = NULL;                 /* sharing off: withdrawn */
        tick_all(MT_POS_LOOK_MS + 1000);
        CHECK(vn(0, me) && vn(0, me)->pos_bits == 0);
    }

    /* A person's position: only from a packet that verified, published by
     * them, undirected and not local; and only while their words cross
     * here. */
    {
        uint32_t out0 = g_b[0].st.pos_out;
        g_nheard = 0;
        cross(0, 1);
        const char *w1 = "t:observation f:X1QZ3N ts:2026-09-19_12:05:10 pos:49.41,8.69 acc:1100m";
        offer(0, w1, MT_XPRS_HEARD);                      /* not checked: nothing */
        const char *w2 = "t:observation f:X1QZ3N ts:2026-09-19_12:05:11 scope:local pos:49.41,8.69";
        offer(0, w2, MT_XPRS_VERIFIED);                   /* local: nothing */
        const char *w3 = "t:message f:X1QZ3N d:X1ABCD ts:2026-09-19_12:05:12 pos:49.41,8.69 m:hi";
        offer(0, w3, MT_XPRS_VERIFIED);                   /* to one: nothing */
        const char *w4 = "t:observation f:MT0BADCAFE ts:2026-09-19_12:05:13 pos:49.41,8.69";
        offer(0, w4, MT_XPRS_VERIFIED);                   /* from Meshtastic: never back */
        tick_all(MT_POS_LOOK_MS * 3);
        CHECK(pos_heard(qz, NULL) == 0);
        CHECK(g_b[0].st.pos_out == out0);

        offer(0, w1 + 0, MT_XPRS_VERIFIED);
        tick_all(MT_POS_LOOK_MS + 6000);
        int at = -1;
        CHECK(pos_heard(qz, &at) == 1);
        if (at >= 0) {
            CHECK(g_heard[at].pos.precision_bits == 15);   /* two decimals, 1.1 km */
            CHECK(!(g_heard[at].bitfield & MT_BITFIELD_OK_TO_MQTT));
        }
        /* It moved to another square: aired again, but not twice inside
         * five minutes. */
        tick_all(6 * 60000);
        const char *w5 = "t:observation f:X1QZ3N ts:2026-09-19_12:11:00 pos:49.52,8.69 acc:1100m";
        offer(0, w5, MT_XPRS_VERIFIED);
        budget_reset(&g_b[0]);
        tick_all(MT_POS_LOOK_MS + 6000);
        CHECK(pos_heard(qz, NULL) == 2);
        const char *w6 = "t:observation f:X1QZ3N ts:2026-09-19_12:12:00 pos:49.61,8.69 acc:1100m";
        offer(0, w6, MT_XPRS_VERIFIED);
        tick_all(2 * 60000);
        CHECK(pos_heard(qz, NULL) == 2);
        budget_reset(&g_b[0]);
        tick_all(4 * 60000);
        CHECK(pos_heard(qz, NULL) == 3);

        /* Quiet for over an hour: nothing more, whatever it says. */
        tick_all(61 * 60000);
        budget_reset(&g_b[0]);
        const char *w7 = "t:observation f:X1QZ3N ts:2026-09-19_13:20:00 pos:49.71,8.69 acc:1100m";
        offer(0, w7, MT_XPRS_VERIFIED);
        tick_all(MT_POS_LOOK_MS * 3);
        CHECK(pos_heard(qz, NULL) == 3);
        /* It speaks again: its position follows. */
        cross(0, 2);
        tick_all(MT_POS_LOOK_MS + 6000);
        CHECK(pos_heard(qz, NULL) == 4);

        /* pos:- withdraws it, and so does a beacon without one. */
        uint32_t cl = g_b[0].st.pos_cleared;
        const char *w8 = "t:observation f:X1QZ3N ts:2026-09-19_13:30:00 pos:-";
        offer(0, w8, MT_XPRS_VERIFIED);
        CHECK(g_b[0].st.pos_cleared == cl + 1);
        tick_all(6 * 60000);
        cross(0, 3);
        tick_all(MT_POS_LOOK_MS * 3);
        CHECK(pos_heard(qz, NULL) == 4);
        offer(0, w7, MT_XPRS_VERIFIED);
        const char *w9 = "t:service f:X1QZ3N ts:2026-09-19_13:31:00 link:ble";
        offer(0, w9, MT_XPRS_VERIFIED);
        CHECK(g_b[0].st.pos_cleared == cl + 2);
    }

    /* Two bridges carry the same person in the same hour: one frame on the
     * air, the second cancelled on hearing the first (the id is the
     * content and the hour). */
    {
        tick_all(MT_POS_GAP_MS + 1000);
        g_nheard = 0;
        int c0 = g_aired[0], c1 = g_aired[1];
        const char *w = "t:observation f:X1QZ3N ts:2026-09-19_13:40:00 pos:49.31,8.59 acc:1100m";
        for (int b = 0; b < NB; b++) {
            cross(b, 10 + b);
            offer(b, w, MT_XPRS_VERIFIED);
        }
        tick_all(MT_POS_LOOK_MS * 3);
        CHECK(pos_heard(qz, NULL) == 1);
        CHECK(g_aired[0] + g_aired[1] > c0 + c1);
    }

    /* No clock: a person's position waits; the station's own does not. */
    {
        tick_all(MT_POS_GAP_MS + 1000);
        uint32_t utc = g_utc;
        g_utc = 0;
        g_nheard = 0;
        budget_reset(&g_b[0]);
        const char *w = "t:observation f:X1QZ3N ts:2026-09-19_13:50:00 pos:49.11,8.59 acc:1100m";
        offer(0, w, MT_XPRS_VERIFIED);
        vn(0, qz)->crossed_ms = g_now;         /* as if its words had crossed */
        tick_all(MT_POS_LOOK_MS * 3);
        CHECK(pos_heard(qz, NULL) == 0);
        g_selfpos = "49.48" BAR BAR ",8.46" BAR BAR;
        tick_all(MT_POS_LOOK_MS * 3);
        CHECK(pos_heard(me, NULL) == 1);
        g_selfpos = NULL;
        g_utc = utc;
    }
    printf("mt_mesh positions: %u out, %u held by the hour, %u withdrawn\n",
           (unsigned)(g_b[0].st.pos_out + g_b[1].st.pos_out),
           (unsigned)(g_b[0].st.pos_capped + g_b[1].st.pos_capped),
           (unsigned)(g_b[0].st.pos_cleared + g_b[1].st.pos_cleared));
}

/* The MQTT copy (app docs/plan-mqtt.md): one LongFast text to the inbox,
 * what a stock gateway uploads; the budget, the rooms that stay home, and a
 * station with an uplink of its own airing none. */
static bool g_uplink;
static bool t_uplink(void *ctx) { (void)ctx; return g_uplink; }

static void test_mqtt(void)
{
    /* The same node the core's listener derives (meshtastic_inbox.dart). */
    CHECK(mt_inbox_node() == 0x36e28c32u);

    mt_mesh_t *b = &g_b[0];
    b->cfg.mqtt = true;
    b->ops.uplink = t_uplink;
    g_uplink = false;
    b->mqtt_hour_ms = 0;
    tick_all(20000);                          /* an empty queue to start */

    const char *w = "t:message f:X1QZ3N d:X1FARR ts:2026-09-19_12:04:00 m:hello from the field";
    int wl = (int)strlen(w);
    g_nheard = 0;
    g_ndl = 0;
    uint32_t out0 = b->st.mqtt_out;
    CHECK(mt_mesh_mqtt_offer(b, w, wl, false));
    CHECK(!mt_mesh_mqtt_offer(b, w, wl, false));     /* once per packet */
    tick_all(3000);
    int hi = -1;
    for (int i = 0; i < g_nheard; i++)
        if (g_heard[i].h.to == mt_inbox_node()) hi = i;
    CHECK(hi >= 0);
    if (hi >= 0) {
        heard_t *e = &g_heard[hi];
        CHECK(e->port == MT_PORT_TEXT);
        CHECK(strcmp(e->text, w) == 0);
        CHECK(e->bitfield & MT_BITFIELD_OK_TO_MQTT);
        CHECK(e->h.from == mt_node_of_call("X1QZ3N", 6));
        CHECK(e->h.hop_start == MT_MQTT_HOPS && !e->h.want_ack);
        CHECK(e->h.channel == mt_longfast_hash());
        mt_hdr_t xh;
        CHECK(mt_xprs_hdr_of(w, wl, b->self, &xh) && xh.id != e->h.id);
    }
    CHECK(b->st.mqtt_out == out0 + 1);
    CHECK(find_dl("hello from the field", 1) < 0);   /* nobody translates it */

    /* Rooms that stay off the internet, types nobody waits for, too long. */
    uint32_t sk = b->st.mqtt_skipped;
    CHECK(!mt_mesh_mqtt_offer(b, "t:message f:X1QZ3N scope:regional m:valley", 42, false));
    CHECK(!mt_mesh_mqtt_offer(b, "t:message f:X1QZ3N scope:local m:room", 37, false));
    CHECK(!mt_mesh_mqtt_offer(b, "t:observation f:X1QZ3N batt:80", 30, false));
    CHECK(!mt_mesh_mqtt_offer(b, "t:message f:MT12345678 m:from the mesh", 38, false));
    char longw[300];
    int ln = snprintf(longw, sizeof longw, "t:message f:X1QZ3N d:X1FARR m:");
    while (ln < MT_MQTT_ONE_FRAME + 5) longw[ln++] = 'x';
    longw[ln] = 0;
    CHECK(!mt_mesh_mqtt_offer(b, longw, ln, false));
    CHECK(!mt_mesh_mqtt_offer(b, "t:message f:X1QZ3N d:X1FARR via:X3CCCC m:carried", 50, true));
    CHECK(b->st.mqtt_skipped == sk + 6);

    /* An uplink of its own: no copy. */
    g_uplink = true;
    CHECK(!mt_mesh_mqtt_offer(b, "t:message f:X1QZ3N d:X1FARR m:have wifi", 40, false));
    g_uplink = false;

    /* Six an hour, then refused until the hour turns. */
    char m2[96];
    int ok = 0;
    for (int i = 0; i < 10; i++) {
        int n = snprintf(m2, sizeof m2, "t:message f:X1QZ3N d:X1FARR m:note %d", i);
        if (mt_mesh_mqtt_offer(b, m2, n, false)) ok++;
        tick_all(3000);
    }
    CHECK(ok == MT_MQTT_PER_HOUR - 1);         /* one went out above */
    CHECK(b->st.mqtt_capped >= 5);
    g_now += 3600000;
    int n = snprintf(m2, sizeof m2, "t:message f:X1QZ3N d:X1FARR m:next hour");
    CHECK(mt_mesh_mqtt_offer(b, m2, n, false));
    tick_all(3000);

    /* Off unless the station asked for it. */
    b->cfg.mqtt = false;
    n = snprintf(m2, sizeof m2, "t:message f:X1QZ3N d:X1FARR m:switched off");
    CHECK(!mt_mesh_mqtt_offer(b, m2, n, false));
    b->ops.uplink = NULL;
}

void test_mesh(void)
{
    for (int i = 0; i < 32; i++) g_npriv[i] = (uint8_t)(i + 1);
    xlc_x25519_base(g_npub, g_npriv);
    static const char *calls[NB] = { "X3AAAA", "X3BBBB" };
    for (int i = 0; i < NB; i++) {
        mt_mesh_ops_t ops = { .air = t_air, .now_ms = t_now, .random = t_rand,
                              .deliver = t_deliver, .stamp = t_stamp,
                              .nick_of = t_nick, .keys_load = t_keys_load,
                              .keys_save = t_keys_save, .utc_now = t_utc,
                              .tz_offset = t_tz,
                              .vnodes_load = t_vnodes_load,
                              .vnodes_save = t_vnodes_save,
                              .self_pos = t_self_pos,
                              .ctx = (void *)(intptr_t)i };
        mt_mesh_cfg_t cfg = { .repeat = true, .bridge = true,
                              .bcast_per_hour = 3, .nodeinfo_min = 180 };
        mt_mesh_init(&g_b[i], &ops, &cfg, calls[i], i == 0 ? "roof" : NULL);
    }

    /* 1. Each bridge announces its own node soon after boot, and the other
     *    recognises it as a virtual node, not a Meshtastic user. */
    tick_all(25000);
    int ni = -1;
    for (int i = 0; i < g_nheard; i++)
        if (g_heard[i].port == MT_PORT_NODEINFO &&
            g_heard[i].h.from == mt_node_of_call("X3AAAA", 6)) ni = i;
    CHECK(ni >= 0);
    if (ni >= 0) {
        CHECK(strcmp(g_heard[ni].user.long_name, "roof X3AAAA") == 0);
        CHECK(strcmp(g_heard[ni].user.short_name, "AAAA") == 0);
        CHECK(g_heard[ni].user.hw_model == MT_HW_PRIVATE && g_heard[ni].user.has_public_key);
        uint8_t kpriv[32], kpub[32];
        mt_node_keys("X3AAAA", 6, kpriv, kpub);
        CHECK(memcmp(g_heard[ni].user.public_key, kpub, 32) == 0);
    }
    CHECK(count_dl("t:identity") == 0);     /* bridges' own nodes: no identity */

    /* 2. N says hello on LongFast, OK to MQTT. Both bridges translate it to
     *    the same packet (same identifier), and relay once between them. */
    g_ndl = 0;
    uint32_t r0 = g_b[0].st.relayed + g_b[1].st.relayed;
    uint32_t c0 = g_b[0].st.relay_cancelled + g_b[1].st.relay_cancelled;
    const char *hello = "hello xprs";
    uint32_t hid = n_send(MT_BROADCAST, MT_PORT_TEXT, hello, (int)strlen(hello),
                          false, 0, 0, 0, true);
    CHECK(g_ndl == 2);
    int a = find_dl("m:hello xprs", 0), b = find_dl("m:hello xprs", 1);
    CHECK(a >= 0 && b >= 0);
    if (a >= 0 && b >= 0) {
        CHECK(strstr(g_dl[a].wire, "t:message f:MT12345678 ts:2026-09-19_12:04:00") == g_dl[a].wire);
        CHECK(strstr(g_dl[a].wire, " scope:regional "));
        CHECK(strstr(g_dl[a].wire, "via:X3AAAA") && strstr(g_dl[b].wire, "via:X3BBBB"));
        CHECK(!g_dl[a].sign);
        char ia[7], ib[7];
        CHECK(xprs_id_of(g_dl[a].wire, g_dl[a].len, ia) &&
              xprs_id_of(g_dl[b].wire, g_dl[b].len, ib) && strcmp(ia, ib) == 0);
    }
    int before = g_aired[0] + g_aired[1];
    tick_all(12000);
    CHECK(g_aired[0] + g_aired[1] - before == 1);   /* one relay; the other cancelled */
    CHECK(g_b[0].st.relayed + g_b[1].st.relayed - r0 == 2);
    CHECK(g_b[0].st.relay_cancelled + g_b[1].st.relay_cancelled - c0 == 1);
    (void)hid;

    /* 3. With or without OK to MQTT, the channel's talk is the Regional
     *    room's: regional never reaches the internet, so the consent is
     *    honoured either way (9.11.5). */
    g_ndl = 0;
    n_send(MT_BROADCAST, MT_PORT_TEXT, "private", 7, false, 0, 0, 0, false);
    CHECK(find_dl("scope:regional", 0) >= 0 && find_dl("m:private", 0) >= 0);
    tick_all(12000);

    /* 4. An XPRS broadcast reaches both bridges; one frame goes out, from
     *    the author's virtual node, preceded by that node's NodeInfo. */
    g_nheard = 0;
    const char *xb = "t:message f:X1QZ3N ts:2026-09-19_12:05:00 scope:regional m:hi from xprs";
    for (int i = 0; i < NB; i++) mt_mesh_on_xprs(&g_b[i], xb, (int)strlen(xb), MT_XPRS_HEARD);
    tick_all(6000);
    int ht = find_heard_text("hi from xprs");
    CHECK(ht >= 0);
    int texts = 0, infos = 0;
    for (int i = 0; i < g_nheard; i++) {
        if (g_heard[i].port == MT_PORT_TEXT) texts++;
        if (g_heard[i].port == MT_PORT_NODEINFO &&
            strcmp(g_heard[i].user.long_name, "joao X1QZ3N") == 0) infos++;
    }
    CHECK(texts == 1 && infos == 1);
    uint32_t vq = mt_node_of_call("X1QZ3N", 6);
    uint32_t mirror_id = ht >= 0 ? g_heard[ht].h.id : 0;
    if (ht >= 0) CHECK(g_heard[ht].h.from == vq && g_heard[ht].h.to == MT_BROADCAST);

    /* ...and a copy of the XPRS packet heard again is not mirrored twice. */
    g_nheard = 0;
    mt_mesh_on_xprs(&g_b[0], xb, (int)strlen(xb), MT_XPRS_HEARD);
    tick_all(3000);
    CHECK(find_heard_text("hi from xprs") < 0);

    /* 5. N taps a thumb on it: an XPRS like of the right packet. */
    g_ndl = 0;
    static const uint8_t thumb[] = { 0xF0, 0x9F, 0x91, 0x8D };
    n_send(MT_BROADCAST, MT_PORT_TEXT, thumb, 4, false, 0, mirror_id, 1, true);
    char xid[7];
    xprs_id_of(xb, (int)strlen(xb), xid);
    char want[96];
    snprintf(want, sizeof want, "t:reaction f:MT12345678 ts:2026-09-19_12:04:00 scope:regional r:%s", xid);
    CHECK(find_dl(want, 0) >= 0);
    CHECK(find_dl("add:like", 0) >= 0);
    tick_all(12000);

    /* 6. N DMs X1QZ3N's virtual node, sealed to its derived key. The bridges
     *    have not heard N's key yet: they ask for it, and read the retry. */
    g_ndl = 0;
    g_nheard = 0;
    g_nodeinfo_asks = 0;
    uint32_t dm = n_dm("X1QZ3N", "are you there", true);
    CHECK(find_dl("t:message f:MT12345678 d:X1QZ3N", 0) < 0);
    tick_all(3000);
    int naks = 0;
    for (int i = 0; i < g_nheard; i++)
        if (g_heard[i].port == MT_PORT_ROUTING && g_heard[i].request_id == dm &&
            g_heard[i].err == MT_ERR_PKI_UNKNOWN_PUBKEY) naks++;
    CHECK(naks == 1);                    /* one, though both bridges saw it */
    n_nodeinfo();
    g_ndl = 0;
    g_nheard = 0;
    dm = n_dm("X1QZ3N", "are you there", true);
    CHECK(find_dl("t:message f:MT12345678 d:X1QZ3N", 0) >= 0);
    CHECK(find_dl("m:are you there", 1) >= 0);
    CHECK(g_b[0].st.pki_in >= 1);
    tick_all(6000);
    int acks = 0;
    for (int i = 0; i < g_nheard; i++)
        if (g_heard[i].port == MT_PORT_ROUTING && g_heard[i].request_id == dm &&
            g_heard[i].h.to == N && g_heard[i].h.from == vq) acks++;
    CHECK(acks == 1);

    /* 7. X1QZ3N answers N; N's ack comes back as a signed gateway receipt. */
    g_ndl = 0;
    g_nheard = 0;
    const char *xd = "t:message f:X1QZ3N d:MT12345678 ts:2026-09-19_12:06:00 m:yes, here";
    mt_mesh_on_xprs(&g_b[0], xd, (int)strlen(xd), MT_XPRS_OWN);
    tick_all(4000);
    int dh = find_heard_text("yes, here");
    CHECK(dh >= 0);
    if (dh >= 0) {
        CHECK(g_heard[dh].h.to == N && g_heard[dh].h.want_ack);
        /* A DM's ack wants an ack itself, as the firmware sends it. */
        uint8_t ack[2] = { 0x18, 0x00 };
        g_nheard = 0;
        uint32_t aid = n_send(vq, MT_PORT_ROUTING, ack, 2, true, g_heard[dh].h.id,
                              0, 0, false);
        tick_all(3000);
        int ackack = 0;
        for (int i = 0; i < g_nheard; i++)
            if (g_heard[i].port == MT_PORT_ROUTING && g_heard[i].request_id == aid &&
                g_heard[i].h.to == N && g_heard[i].h.hop_limit == 0) ackack++;
        CHECK(ackack == 1);
        char dxid[7];
        xprs_id_of(xd, (int)strlen(xd), dxid);
        char rw[96];
        snprintf(rw, sizeof rw, "t:receipt f:X3AAAA d:X1QZ3N ts:2026-09-19_12:04:00 r:%s s:ack", dxid);
        int r = find_dl(rw, 0);
        CHECK(r >= 0 && g_dl[r].sign);
    }

    /* 8. A DM never acked is tried three times, then waits for N. */
    g_ndl = 0;
    g_nheard = 0;
    const char *xd2 = "t:message f:X1QZ3N d:MT12345678 ts:2026-09-19_12:07:00 m:ping";
    mt_mesh_on_xprs(&g_b[0], xd2, (int)strlen(xd2), MT_XPRS_OWN);
    tick_all(130000);
    /* Counted by who aired it: bridge B, a flood node like any other,
     * relays A's DM once as well, and that is correct. */
    int tries = 0;
    for (int i = 0; i < g_nheard; i++)
        if (strcmp(g_heard[i].text, "ping") == 0 &&
            g_heard[i].h.relay_node == (uint8_t)g_b[0].self) tries++;
    CHECK(tries == 3);
    g_nheard = 0;
    n_send(MT_BROADCAST, MT_PORT_TEXT, "back", 4, false, 0, 0, 0, true);  /* N is heard */
    tick_all(4000);
    CHECK(find_heard_text("ping") >= 0);

    /* 9. Sealed to MT: refused out loud, signed, and nothing aired. */
    g_ndl = 0;
    g_nheard = 0;
    const char *xs = "t:message f:X1QZ3N d:MT12345678 ts:2026-09-19_12:08:00 x:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    mt_mesh_on_xprs(&g_b[0], xs, (int)strlen(xs), MT_XPRS_OWN);
    int rs = find_dl("s:no m:sealed", 0);
    CHECK(rs >= 0 && g_dl[rs].sign);
    tick_all(3000);
    CHECK(g_nheard == 0);

    /* 10. scope:local never goes onto the radio; the cap holds. */
    const char *xl = "t:message f:X1QZ3N ts:2026-09-19_12:09:00 scope:local m:just here";
    mt_mesh_on_xprs(&g_b[0], xl, (int)strlen(xl), MT_XPRS_HEARD);
    tick_all(3000);
    CHECK(find_heard_text("just here") < 0);
    uint32_t capped = g_b[0].st.bcast_capped;
    const char *c1 = "t:message f:X1QZ3N ts:2026-09-19_12:10:01 scope:regional m:one";
    const char *c2 = "t:message f:X1QZ3N ts:2026-09-19_12:10:02 scope:regional m:two";
    const char *c3 = "t:message f:X1QZ3N ts:2026-09-19_12:10:03 scope:regional m:three";
    mt_mesh_on_xprs(&g_b[0], c1, (int)strlen(c1), MT_XPRS_HEARD);
    mt_mesh_on_xprs(&g_b[0], c2, (int)strlen(c2), MT_XPRS_HEARD);
    mt_mesh_on_xprs(&g_b[0], c3, (int)strlen(c3), MT_XPRS_HEARD);
    CHECK(g_b[0].st.bcast_capped > capped);   /* 3 an hour: hi, one, two */
    tick_all(6000);

    /* 11. What came from the mesh is never sent back to it. */
    g_nheard = 0;
    const char *back = "t:message f:MT12345678 ts:2026-09-19_12:04:00 zmid:1234567800005001 via:X3BBBB m:echo";
    mt_mesh_on_xprs(&g_b[0], back, (int)strlen(back), MT_XPRS_HEARD);
    tick_all(3000);
    CHECK(g_nheard == 0);

    /* 12. A long Meshtastic text splits into parts, every one a packet. */
    g_ndl = 0;
    char longt[230];
    memset(longt, 'w', sizeof longt);
    for (int i = 9; i < (int)sizeof longt; i += 10) longt[i] = ' ';
    n_send(MT_BROADCAST, MT_PORT_TEXT, longt, (int)sizeof longt, false, 0, 0, 0, true);
    CHECK(count_dl(" n:1/2") == 2 && count_dl(" n:2/2") == 2);
    for (int i = 0; i < g_ndl; i++) CHECK(g_dl[i].len <= XPRS_MAX_WIRE);

    /* 13. The radio refusing (CAD busy, budget spent) delays, never loses. */
    g_nheard = 0;
    g_radio_busy = true;
    const char *xw = "t:message f:X1QZ3N d:MT12345678 ts:2026-09-19_12:11:00 m:wait";
    mt_mesh_on_xprs(&g_b[1], xw, (int)strlen(xw), MT_XPRS_OWN);
    tick_all(3000);
    CHECK(find_heard_text("wait") < 0);
    g_radio_busy = false;
    tick_all(3000);
    CHECK(find_heard_text("wait") >= 0);

    /* 15. A restarted bridge still knows N's key (saved, then loaded). */
    tick_all(61000);
    CHECK(g_keystore_len[1] > 0);
    {
        mt_mesh_ops_t ops = g_b[1].ops;
        mt_mesh_cfg_t cfg = g_b[1].cfg;
        mt_mesh_init(&g_b[1], &ops, &cfg, "X3BBBB", NULL);
        mt_vnode_t *keep = NULL;
        (void)keep;
        const char *xr = "t:message f:X1QZ3N ts:2026-09-19_12:13:00 scope:local m:hi";
        mt_mesh_on_xprs(&g_b[1], xr, (int)strlen(xr), MT_XPRS_HEARD);  /* learns X1QZ3N */
        g_ndl = 0;
        n_dm("X1QZ3N", "after a restart", true);
        CHECK(find_dl("m:after a restart", 1) >= 0);
    }

    /* 16. N's NodeInfo sent reliably to one of our nodes (what the firmware
     *     does after a PKI_UNKNOWN_PUBKEY) is acknowledged. */
    {
        g_nheard = 0;
        mt_user_t u = { 0 };
        mt_user_id_of(N, u.id);
        strcpy(u.long_name, "Node N");
        u.has_public_key = true;
        memcpy(u.public_key, g_npub, 32);
        uint8_t pl[128];
        int pn = mt_user_encode(&u, pl, sizeof pl);
        uint32_t nid = n_send(vq, MT_PORT_NODEINFO, pl, pn, true, 0, 0, 0, false);
        tick_all(4000);
        int acked = 0;
        for (int i = 0; i < g_nheard; i++)
            if (g_heard[i].port == MT_PORT_ROUTING && g_heard[i].request_id == nid &&
                g_heard[i].err == 0) acked++;
        CHECK(acked == 1);
    }

    /* 17. Old news does not cross: a broadcast an hour old is not mirrored,
     *     one a minute old is. 2026-09-19_12:04:00 is 1789819440. */
    {
        g_utc = 1789819440u + 3600u;
        budget_reset(&g_b[0]);   /* cap: case 10 */
        g_nheard = 0;
        uint32_t stale0 = g_b[0].st.stale;
        const char *old1 = "t:message f:X1QZ3N ts:2026-09-19_12:04:00 scope:regional m:an hour ago";
        const char *new1 = "t:message f:X1QZ3N ts:2026-09-19_13:03:00 scope:regional m:a minute ago";
        mt_mesh_on_xprs(&g_b[0], old1, (int)strlen(old1), MT_XPRS_HEARD);
        mt_mesh_on_xprs(&g_b[0], new1, (int)strlen(new1), MT_XPRS_HEARD);
        tick_all(6000);
        CHECK(find_heard_text("an hour ago") < 0);
        CHECK(find_heard_text("a minute ago") >= 0);
        CHECK(g_b[0].st.stale == stale0 + 1);
        g_utc = 1789819440u;
    }

    /* 18. No clock, nothing heard crosses: the bearers replay old packets
     *     and the bridge could not tell them from news. The station's own
     *     user's words still go: they are new by definition. */
    {
        g_utc = 0;
        budget_reset(&g_b[0]);
        g_nheard = 0;
        uint32_t nc = g_b[0].st.no_clock;
        const char *h1 = "t:message f:X1QZ3N ts:2026-09-19_13:05:00 scope:regional m:heard without a clock";
        const char *o1 = "t:message f:X1QZ3N ts:2026-09-19_13:05:30 scope:regional m:typed without a clock";
        mt_mesh_on_xprs(&g_b[0], h1, (int)strlen(h1), MT_XPRS_HEARD);
        mt_mesh_on_xprs(&g_b[0], o1, (int)strlen(o1), MT_XPRS_OWN);
        tick_all(6000);
        CHECK(find_heard_text("heard without a clock") < 0);
        CHECK(find_heard_text("typed without a clock") >= 0);
        CHECK(g_b[0].st.no_clock == nc + 1);
        g_utc = 1789819440u;
    }

    /* 19. Just after boot nothing heard crosses either, for the same
     *     reason; twenty seconds later it does. */
    {
        budget_reset(&g_b[0]);
        g_nheard = 0;
        g_b[0].boot_ms = g_now;                  /* as if it had just started */
        g_utc = 1789819440u + 3660u;             /* 13:05:00 */
        uint32_t st = g_b[0].st.settling;
        const char *s1 = "t:message f:X1QZ3N ts:2026-09-19_13:05:00 scope:regional m:too soon";
        mt_mesh_on_xprs(&g_b[0], s1, (int)strlen(s1), MT_XPRS_HEARD);
        CHECK(g_b[0].st.settling == st + 1);
        tick_all(21000);
        const char *s2 = "t:message f:X1QZ3N ts:2026-09-19_13:05:10 scope:regional m:settled";
        mt_mesh_on_xprs(&g_b[0], s2, (int)strlen(s2), MT_XPRS_HEARD);
        tick_all(6000);
        CHECK(find_heard_text("too soon") < 0);
        CHECK(find_heard_text("settled") >= 0);
        g_utc = 1789819440u;
    }

    /* 20. A text that travelled says when it was written, because the
     *     Meshtastic frame cannot: ten minutes old crosses with its time in
     *     front -- UTC when the station knows no zone, local when it does,
     *     and with the day when that is not the reader's today. */
    {
        budget_reset(&g_b[0]);
        g_nheard = 0;
        g_utc = 1789819440u + 3600u;             /* 13:04:00 UTC */
        g_tz_known = false;
        uint32_t dated0 = g_b[0].st.dated;
        const char *t1 = "t:message f:X1QZ3N ts:2026-09-19_12:54:00 scope:regional m:ten minutes ago";
        mt_mesh_on_xprs(&g_b[0], t1, (int)strlen(t1), MT_XPRS_HEARD);
        tick_all(6000);
        CHECK(find_heard_text("[12:54Z] ten minutes ago") >= 0);
        g_tz_known = true;
        g_tz_off = 3600;                         /* +01:00 */
        budget_reset(&g_b[0]);
        const char *t2 = "t:message f:X1QZ3N ts:2026-09-19_12:55:00 scope:regional m:nine minutes ago";
        mt_mesh_on_xprs(&g_b[0], t2, (int)strlen(t2), MT_XPRS_HEARD);
        tick_all(6000);
        CHECK(find_heard_text("[13:55] nine minutes ago") >= 0);
        /* 23:10 UTC is ten past midnight in the station's zone: a text
         * from 22:55 UTC was written yesterday, local time. */
        g_utc = 1789819440u + 39960u;            /* 23:10:00 UTC */
        budget_reset(&g_b[0]);
        const char *t3 = "t:message f:X1QZ3N ts:2026-09-19_22:55:00 scope:regional m:before midnight";
        mt_mesh_on_xprs(&g_b[0], t3, (int)strlen(t3), MT_XPRS_HEARD);
        tick_all(6000);
        CHECK(find_heard_text("[09-19 23:55] before midnight") >= 0);
        CHECK(g_b[0].st.dated == dated0 + 3);
        /* A minute old carries nothing. */
        budget_reset(&g_b[0]);
        const char *t4 = "t:message f:X1QZ3N ts:2026-09-19_23:09:00 scope:regional m:just now";
        mt_mesh_on_xprs(&g_b[0], t4, (int)strlen(t4), MT_XPRS_HEARD);
        tick_all(6000);
        CHECK(find_heard_text("just now") >= 0);
        CHECK(g_b[0].st.dated == dated0 + 3);
        g_utc = 1789819440u;
        g_tz_known = false;
    }

    /* 14. A DM to a node whose key nobody has heard: asked for, and held. */
    g_nheard = 0;
    uint32_t asks = g_b[0].st.key_asks;
    const char *xu = "t:message f:X1QZ3N d:MT0BADCAFE ts:2026-09-19_12:12:00 m:who are you";
    mt_mesh_on_xprs(&g_b[0], xu, (int)strlen(xu), MT_XPRS_OWN);
    tick_all(3000);
    CHECK(g_b[0].st.key_asks == asks + 1);
    CHECK(find_heard_text("who are you") < 0);

    /* 18. A DM from a node never announced goes out AFTER that node's
     *     NodeInfo: a DM that overtakes its key cannot be opened, and the
     *     recipient then drops every repeat of its id (2026-09-19). And when
     *     the recipient says PKI_UNKNOWN_PUBKEY anyway, it is told the key
     *     and the DM goes again under a new id; its ack is the receipt. */
    {
        uint32_t vn = mt_node_of_call("X1NEWW", 6);
        g_nheard = 0;
        g_ndl = 0;
        const char *xn = "t:message f:X1NEWW d:MT12345678 ts:2026-09-19_12:14:00 m:first words";
        mt_mesh_on_xprs(&g_b[0], xn, (int)strlen(xn), MT_XPRS_OWN);
        tick_all(12000);
        int info = -1, text = -1;
        for (int i = 0; i < g_nheard; i++) {
            if (g_heard[i].h.from != vn) continue;
            if (g_heard[i].port == MT_PORT_NODEINFO && info < 0) info = i;
            if (g_heard[i].port == MT_PORT_TEXT && text < 0) text = i;
        }
        CHECK(info >= 0 && text >= 0 && info < text);

        g_nheard = 0;
        g_ndl = 0;
        const char *xk = "t:message f:X1NEWW d:MT12345678 ts:2026-09-19_12:15:00 m:rekey me";
        mt_mesh_on_xprs(&g_b[0], xk, (int)strlen(xk), MT_XPRS_OWN);
        tick_all(4000);
        int first = find_heard_text("rekey me");
        CHECK(first >= 0);
        uint32_t old_id = first >= 0 ? g_heard[first].h.id : 0;
        uint8_t nak[8];
        int nn = mt_routing_encode(nak, sizeof nak, MT_ERR_PKI_UNKNOWN_PUBKEY);
        g_nheard = 0;
        n_send(vn, MT_PORT_ROUTING, nak, nn, false, old_id, 0, 0, false);
        tick_all(12000);
        int told = 0, again = -1;
        for (int i = 0; i < g_nheard; i++) {
            if (g_heard[i].h.from != vn) continue;
            if (g_heard[i].port == MT_PORT_NODEINFO && g_heard[i].h.to == N &&
                g_heard[i].h.relay_node == (uint8_t)g_b[0].self) told++;   /* B relays it too */
            if (g_heard[i].port == MT_PORT_TEXT && !strcmp(g_heard[i].text, "rekey me") &&
                again < 0) again = i;
        }
        CHECK(told == 1);
        CHECK(again >= 0 && g_heard[again].h.id != old_id);
        CHECK(find_dl("s:no", 0) < 0);            /* not a failure yet */
        CHECK(g_b[0].st.dm_rekeyed == 1);
        if (again >= 0) {
            uint8_t ack[2] = { 0x18, 0x00 };
            n_send(vn, MT_PORT_ROUTING, ack, 2, false, g_heard[again].h.id, 0, 0, false);
            char kxid[7];
            xprs_id_of(xk, (int)strlen(xk), kxid);
            char rw[48];
            snprintf(rw, sizeof rw, "r:%s s:ack", kxid);
            CHECK(find_dl(rw, 0) >= 0);
        }
    }

    /* 19. A bridge that restarts still speaks for the XPRS callsigns it
     *     spoke for: a Meshtastic user's DM to one is translated at once,
     *     not flooded past until that station happens to speak again
     *     (2026-09-19, the phone app's DM to the desktop after a reflash). */
    {
        tick_all(61000);                       /* X1NEWW, case 18, saved */
        CHECK(g_vstore_len[0] >= MT_CALL_LEN);
        mt_mesh_ops_t ops = g_b[0].ops;
        mt_mesh_cfg_t cfg = g_b[0].cfg;
        mt_mesh_init(&g_b[0], &ops, &cfg, "X3AAAA", "roof");
        g_ndl = 0;
        n_dm("X1NEWW", "still there after a restart?", true);
        CHECK(find_dl("d:X1NEWW", 0) >= 0);
        CHECK(find_dl("m:still there after a restart?", 0) >= 0);

        /* Only what was announced on Meshtastic is written: a station merely
         * heard (a beacon) costs no flash write, however many there are. */
        const char *bz = "t:observation f:X3ZZZZ link:ble peers:1";
        mt_mesh_on_xprs(&g_b[0], bz, (int)strlen(bz), MT_XPRS_HEARD);
        tick_all(61000);
        bool saved_z = false;
        for (int i = 0; i + MT_CALL_LEN <= g_vstore_len[0]; i += MT_CALL_LEN)
            if (!strcmp(g_vstore[0] + i, "X3ZZZZ")) saved_z = true;
        CHECK(!saved_z);
        CHECK(!g_b[0].vnodes_dirty);
    }

    /* 20. A DM heard from elsewhere (a reply that came over the internet)
     *     goes onto this radio only for a node this bridge has heard: the
     *     bridge near the node delivers, every other one stays quiet. One
     *     handed over by the station's own user may still ask for a key. */
    {
        uint32_t asks = g_b[1].st.key_asks, left = g_b[1].st.dm_not_here;
        g_nheard = 0;
        const char *far = "t:message f:X1QZ3N d:MT0BADCAFE ts:2026-09-19_12:16:00 m:from far away";
        mt_mesh_on_xprs(&g_b[1], far, (int)strlen(far), MT_XPRS_HEARD);
        tick_all(4000);
        CHECK(g_b[1].st.dm_not_here == left + 1);
        CHECK(g_b[1].st.key_asks == asks);        /* no NodeInfo request aired */
        CHECK(g_nheard == 0);

        const char *near = "t:message f:X1QZ3N d:MT12345678 ts:2026-09-19_12:16:30 m:to a node we hear";
        mt_mesh_on_xprs(&g_b[1], near, (int)strlen(near), MT_XPRS_HEARD);
        tick_all(15000);                    /* behind its NodeInfo */
        CHECK(find_heard_text("to a node we hear") >= 0);
        CHECK(g_b[1].st.dm_not_here == left + 1);
    }

    /* 21. Only the Regional room goes onto the channel (9.11.3): a global
     *     broadcast (the default) and a country-scoped one stay off it,
     *     counted; a regional one crosses, and never marked OK to MQTT. */
    {
        budget_reset(&g_b[0]);
        g_nheard = 0;
        uint32_t nr = g_b[0].st.not_regional;
        const char *gl = "t:message f:X1QZ3N ts:2026-09-19_12:04:30 m:to the whole world";
        const char *pt = "t:message f:X1QZ3N ts:2026-09-19_12:04:31 scope:PT m:to the country";
        const char *rg = "t:message f:X1QZ3N ts:2026-09-19_12:04:32 scope:regional m:to the valley";
        mt_mesh_on_xprs(&g_b[0], gl, (int)strlen(gl), MT_XPRS_HEARD);
        mt_mesh_on_xprs(&g_b[0], pt, (int)strlen(pt), MT_XPRS_HEARD);
        mt_mesh_on_xprs(&g_b[0], rg, (int)strlen(rg), MT_XPRS_HEARD);
        tick_all(6000);
        CHECK(find_heard_text("to the whole world") < 0);
        CHECK(find_heard_text("to the country") < 0);
        int rv = find_heard_text("to the valley");
        CHECK(rv >= 0);
        if (rv >= 0) CHECK(!(g_heard[rv].bitfield & MT_BITFIELD_OK_TO_MQTT));
        CHECK(g_b[0].st.not_regional == nr + 2);
    }

    /* 22. One sender's share: four an hour, the fifth waits for the hour
     *     to turn, while the bridge's own budget still has room. */
    {
        uint16_t hour = g_b[0].cfg.bcast_per_hour;
        g_b[0].cfg.bcast_per_hour = 12;
        budget_reset(&g_b[0]);
        g_nheard = 0;
        uint32_t sc0 = g_b[0].st.sender_capped;
        char w[120];
        for (int i = 1; i <= 5; i++) {
            snprintf(w, sizeof w, "t:message f:X1QZ3N ts:2026-09-19_12:04:%02d scope:regional m:share %d", 40 + i, i);
            mt_mesh_on_xprs(&g_b[0], w, (int)strlen(w), MT_XPRS_HEARD);
        }
        tick_all(12000);
        CHECK(find_heard_text("share 4") >= 0);
        CHECK(find_heard_text("share 5") < 0);
        CHECK(g_b[0].st.sender_capped == sc0 + 1);
        g_b[0].cfg.bcast_per_hour = hour;
    }

    /* 23. A reply stays a reply on a busy channel. N answers its own text
     *     after forty others (more than the id map once held), and an XPRS
     *     reply to that text reaches N carrying Meshtastic's reply_id. A
     *     reply to something no bridge carried crosses as words, counted. */
    {
        g_ndl = 0;
        uint32_t first = n_send(MT_BROADCAST, MT_PORT_TEXT, "first words", 11,
                                false, 0, 0, 0, false);
        tick_all(3000);
        int fi = find_dl("m:first words", 0);
        CHECK(fi >= 0);
        char fx[XPRS_ID_LEN] = "";
        if (fi >= 0) xprs_id_of(g_dl[fi].wire, g_dl[fi].len, fx);
        char t[24];
        for (int i = 0; i < 40; i++) {
            g_ndl = 0;
            snprintf(t, sizeof t, "chatter %d", i);
            n_send(MT_BROADCAST, MT_PORT_TEXT, t, (int)strlen(t), false, 0, 0, 0, false);
            tick_all(3000);
        }
        g_ndl = 0;
        uint32_t lost0 = g_b[0].st.reply_unmapped;
        n_send(MT_BROADCAST, MT_PORT_TEXT, "an answer", 9, false, 0, first, 0, false);
        tick_all(3000);
        char want[24];
        snprintf(want, sizeof want, " r:%s", fx);
        int ai = find_dl("m:an answer", 0);
        CHECK(ai >= 0 && strstr(g_dl[ai].wire, want) != NULL);
        CHECK(g_b[0].st.reply_unmapped == lost0);

        for (int i = 0; i < NB; i++) budget_reset(&g_b[i]);
        g_nheard = 0;
        char w[160];
        snprintf(w, sizeof w, "t:message f:X1RPLY ts:2026-09-19_12:06:00 scope:regional r:%s m:replying late", fx);
        for (int i = 0; i < NB; i++) mt_mesh_on_xprs(&g_b[i], w, (int)strlen(w), MT_XPRS_HEARD);
        tick_all(12000);
        int hi = find_heard_text("replying late");
        CHECK(hi >= 0 && g_heard[hi].reply_id == first);

        g_nheard = 0;
        uint32_t l0 = g_b[0].st.reply_unmapped, l1 = g_b[1].st.reply_unmapped;
        snprintf(w, sizeof w, "t:message f:X1RPLY ts:2026-09-19_12:07:00 scope:regional r:ZZZZZZ m:to an xprs message");
        for (int i = 0; i < NB; i++) mt_mesh_on_xprs(&g_b[i], w, (int)strlen(w), MT_XPRS_HEARD);
        tick_all(12000);
        hi = find_heard_text("to an xprs message");
        CHECK(hi >= 0 && g_heard[hi].reply_id == 0);
        /* each bridge counts what it took on, as text_out */
        CHECK(g_b[0].st.reply_unmapped == l0 + 1 && g_b[1].st.reply_unmapped == l1 + 1);

        g_ndl = 0;
        uint32_t b0 = g_b[0].st.reply_unmapped;
        n_send(MT_BROADCAST, MT_PORT_TEXT, "to the unknown", 14, false, 0, 0x7777, 0, false);
        tick_all(3000);
        ai = find_dl("m:to the unknown", 0);
        CHECK(ai >= 0 && strstr(g_dl[ai].wire, " r:") == NULL);
        CHECK(g_b[0].st.reply_unmapped == b0 + 1);
    }

    test_obs();
    test_pos();
    test_mqtt();

    printf("mt_mesh: %u frames heard, %u relayed, %u cancelled, %u texts in, %u out\n",
           (unsigned)(g_b[0].st.rx_frames + g_b[1].st.rx_frames),
           (unsigned)(g_b[0].st.relayed + g_b[1].st.relayed),
           (unsigned)(g_b[0].st.relay_cancelled + g_b[1].st.relay_cancelled),
           (unsigned)(g_b[0].st.text_in + g_b[1].st.text_in),
           (unsigned)(g_b[0].st.text_out + g_b[1].st.text_out));
}
