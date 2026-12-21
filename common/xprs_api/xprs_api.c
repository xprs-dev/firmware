/**
 * @file xprs_api.c
 * @brief The station's HTTP API (spec/API-HTTP.md).
 */

#include "xprs_wifi_busy.h"
#include "xprs_api.h"
#include "xprs_station.h"
#include "xapi_send.h"
#include "xwc.h"
#include "xprs_auth.h"
#include "xprs_ota.h"
#include "xprs_diag.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_core_dump.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "xprsindex.h"
#include "xprs.h"
#include "xprs_core.h"
#include "bech32.h"
#include <time.h>

/* The API server's stack (the hotspot page rides it too). A board overrides
 * it with -DXPRS_STACK_API=<bytes> in its build_flags, sized from `cfg
 * tasks` (stack_unused under load) with a quarter left over; every other
 * board keeps this default. */
#ifndef XPRS_STACK_API
#define XPRS_STACK_API 6144
#endif

#include "xapi_wc.h"
#include "xwc.h"

static const char *TAG = "xprs_api";

static const xprs_api_cfg_t *s_cfg;
static httpd_handle_t s_httpd;

httpd_handle_t xprs_api_httpd(void) { return s_httpd; }

/* ---- small helpers ------------------------------------------------------ */

/* The one response buffer this server ever uses.
 *
 * Every handler here used to own a private static, or malloc per request:
 * eight buffers, 4,592 bytes of internal DRAM held whether or not anything
 * ever called the endpoint, on boards where the steady-state largest free
 * block is a couple of kilobytes. docs/esp32.md settled this once already
 * for the T-Dongle's own server ("One response buffer, claimed at boot and
 * shared") and this file did not follow it.
 *
 * Claimed before httpd_start, and if it cannot be had the server does not
 * start: a server that accepts a connection and then says nothing is the
 * hardest failure on this board to read from outside. esp_http_server runs
 * its handlers on ONE task, so one buffer is all there can ever be in use.
 */
#define API_BUF_SIZE 2048
static char *s_api_buf;

#define resp_json(req)              xapi_resp_json(req)
#define resp_error(req, st, why)    xapi_resp_error((req), (st), (why))
#define jesc(o, c, i, l)            xapi_jesc((o), (c), (i), (l))

static bool time_synced(void) { return time(NULL) > 1700000000; }

/* since/until: epoch seconds, or the packet's own YYYY-MM-DD_hh:mm:ss. */
static uint32_t parse_when(const char *v)
{
    if (!v || !v[0]) return 0;
    bool digits = true;
    for (const char *c = v; *c; c++)
        if (!isdigit((unsigned char)*c)) { digits = false; break; }
    if (digits) return (uint32_t)strtoul(v, NULL, 10);
    return xprsindex_ts_to_epoch(v, (int)strlen(v));
}

/* Base-callsign compare: "X1RD89-7" matches "X1RD89" (section 3.1). */
static bool call_matches(const char *want, const char *have)
{
    size_t n = 0;
    while (want[n] && want[n] != '-') n++;
    if (strncasecmp(want, have, n) != 0) return false;
    return have[n] == 0 || have[n] == '-';
}

/* ---- /api/status --------------------------------------------------------- */

static esp_err_t h_status(httpd_req_t *req)
{
    char *buf = s_api_buf;              /* shared; see API_BUF_SIZE */
    const size_t cap = API_BUF_SIZE;
    int n = snprintf(buf, cap,
        "{\"ok\":true,\"app\":\"%s\",\"board\":\"%s\",\"callsign\":\"%s\","
        "\"uptime_s\":%lu,\"heap_free\":%u,"
        "\"time\":{\"synced\":%s,\"epoch\":%lu,\"tz\":\"%s\",\"source\":\"%s\"}",
        s_cfg->app, s_cfg->board, s_cfg->callsign,
        (unsigned long)(esp_timer_get_time() / 1000000),
        /* Internal: see the note in the diag handler. */
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        time_synced() ? "true" : "false",
        time_synced() ? (unsigned long)time(NULL) : 0,
        s_cfg->tz ? s_cfg->tz : "+00:00", xst_clock_src_name());
    /* snprintf returns what it WOULD have written, so n can run past cap and
     * cap-n then underflows into a huge size_t. Guarded at every step, as
     * the diag handler already guards: the fields below grow with each
     * bearer a board gains, and the buffer does not. */
    if (s_cfg->status_json && n > 0 && n < (int)cap) {
        n += snprintf(buf + n, cap - n, ",");
        if (n > 0 && n < (int)cap)
            n += s_cfg->status_json(buf + n, cap - n);
    }
    if (s_cfg->index && n > 0 && n < (int)cap) {
        xprsidx_stats_t st;
        xprsindex_stats(s_cfg->index, &st);
        n += snprintf(buf + n, cap - n,
                      ",\"archiver\":{\"enabled\":true,\"count\":%lu,"
                      "\"epoch\":\"%c\"}",
                      (unsigned long)st.count, st.epoch);
    }
    if (n > 0 && n < (int)cap)
        n += snprintf(buf + n, cap - n, "}");
    if (n < 0) return httpd_resp_send_500(req);
    if (n > (int)cap - 1) n = (int)cap - 1;   /* truncated, never overrun */
    resp_json(req);
    return httpd_resp_send(req, buf, n);
}

/* ---- /api/xprs/devices --------------------------------------------------- */
/*
 * Who is in reach: the rows the Reachable panel lists and the radar plots.
 * The board owns the list; this wraps it and nothing more.
 */
static esp_err_t h_devices(httpd_req_t *req)
{
    char *buf = s_api_buf;
    const size_t cap = API_BUF_SIZE;
    resp_json(req);
    if (!s_cfg->devices_json)
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"no station\"}",
                               HTTPD_RESP_USE_STRLEN);
    int n = snprintf(buf, cap, "{\"ok\":true");
    if (n > 0 && n < (int)cap)
        n += s_cfg->devices_json(buf + n, cap - n);
    if (n > 0 && n < (int)cap)
        n += snprintf(buf + n, cap - n, "}");
    if (n < 0) return httpd_resp_send_500(req);
    if (n > (int)cap - 1) n = (int)cap - 1;
    return httpd_resp_send(req, buf, n);
}

/* ---- /api/stats ---------------------------------------------------------- */
/*
 * The three series behind the Stats panel. `view` picks the bucket width the
 * panel's own arrows pick: 0 ten-minute, 1 hourly, 2 daily.
 */
static esp_err_t h_stats(httpd_req_t *req)
{
    char *buf = s_api_buf;
    const size_t cap = API_BUF_SIZE;
    resp_json(req);
    if (!s_cfg->stats_json)
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"no station\"}",
                               HTTPD_RESP_USE_STRLEN);
    int view = 0;
    char q[32], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
        httpd_query_key_value(q, "view", v, sizeof v) == ESP_OK) {
        view = atoi(v);
        if (view < 0 || view > 2) view = 0;
    }
    int n = snprintf(buf, cap, "{\"ok\":true,\"view\":%d", view);
    if (n > 0 && n < (int)cap)
        n += s_cfg->stats_json(buf + n, cap - n, view);
    if (n > 0 && n < (int)cap)
        n += snprintf(buf + n, cap - n, "}");
    if (n < 0) return httpd_resp_send_500(req);
    if (n > (int)cap - 1) n = (int)cap - 1;
    return httpd_resp_send(req, buf, n);
}

/* ---- /api/services ------------------------------------------------------- */

/* What the archiver is doing right now, for a laptop rather than a console. */
static esp_err_t h_peers(httpd_req_t *req)
{
    char *buf = s_api_buf;
    const size_t cap = API_BUF_SIZE;
    int n = snprintf(buf, cap, "{\"ok\":true");
    if (s_cfg->peers_json && n < (int)cap)
        n += s_cfg->peers_json(buf + n, cap - n);
    if (n < (int)cap) n += snprintf(buf + n, cap - n, "}");
    resp_json(req);
    return httpd_resp_send(req, buf, n);
}

/* GET /api/xprs/dir: the XDIR1 directory (XPRS.md 12.9) -- which callsigns
 * this archiver holds packets from and when it last heard each, one line a
 * station. A T-Dongle cannot answer cmd:file on the radio, so its t:service
 * carries no file: reference (12.9.4 allows it) and the ask-form carries the
 * load; this is the same listing over HTTP for a peer on the LAN and for the
 * bench. Text, not JSON: the format is the spec's. */
static esp_err_t h_dir(httpd_req_t *req)
{
    if (!s_cfg->index) return resp_error(req, "404 Not Found", "no index");
    xprsidx_dir_entry_t ent[32];
    int n = xprsindex_directory(s_cfg->index, ent, 32);
    int len = xprsindex_dir_render(ent, n, s_api_buf, API_BUF_SIZE);
    if (len < 0) return resp_error(req, "500 Internal Server Error", "directory too large");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, s_api_buf, len);
}

static esp_err_t h_services(httpd_req_t *req)
{
    /* The board writes its two fragments straight into the answer where
     * they belong, the way status_json already does. Composing them in
     * separate slices of this same buffer and then printing one into the
     * other is what -Wrestrict objects to, and it needs the slices. */
    char *buf = s_api_buf;
    const size_t cap = API_BUF_SIZE;
    int n = snprintf(buf, cap, "{\"ok\":true,\"serve\":[");
    if (s_cfg->serve_json && n < (int)cap)
        n += s_cfg->serve_json(buf + n, cap - n);
    if (n < (int)cap) n += snprintf(buf + n, cap - n, "],\"features\":{");
    if (s_cfg->features_json && n < (int)cap)
        n += s_cfg->features_json(buf + n, cap - n);
    if (n < (int)cap)
        n += snprintf(buf + n, cap - n,
            "},\"api\":[\"status\",\"services\",\"history\",\"mail\","
            "\"peers\",\"devices\",\"stats\",\"diag\","
            "\"send\",\"log\",\"session\",\"admin\",\"rooms\"],");
    /* The station's name and what the page may offer here (XPRS.md 10.10). */
    if (n < (int)cap) n += xapi_wc_services(buf + n, cap - n);
    if (n < (int)cap) n += snprintf(buf + n, cap - n, "}");
    resp_json(req);
    return httpd_resp_send(req, buf, n);
}

/* ---- /api/xprs/history and /api/xprs/mail -------------------------------- */

typedef struct {
    httpd_req_t *req;
    int emitted;
    int dir;              /* 0 any, 1 in, 2 out */
    const char *mail_for; /* non-NULL: only mail held for this callsign */
    const char *group;    /* the hosted room asked for, or the station */
    const char *room;     /* non-NULL: only rows addressed to this room */
    bool local;           /* the asker is on the station's network */
    bool keep_local;      /* Local rows are served to this asker */
    size_t fit;           /* non-zero: the bytes the rows may take (xapi_wc_room) */
    size_t bytes;         /* the rows so far */
    bool staff;           /* the asker moderates the hosted room asked for */
    const char *asker;    /* the session's callsign, or NULL */
    bool has_after;       /* after=: only records filed after this one */
    uint32_t after;
    uint32_t *picked;     /* the records the answer is made of, in order */
    size_t picked_n, picked_cap;
} hist_ctx_t;

/* XPRS.md 6.4.2: an identity whose k: is not the key this station holds for
 * its callsign is an impostor's binding and is not handed on. Found without
 * a parse (this runs on the httpd task, see the scope check below). */
static bool hist_impostor(const xprsidx_rec_t *rec)
{
    if (!s_cfg->peer_key || strcmp(xprsidx_type_name(rec->type), "identity") != 0)
        return false;
    const uint8_t *held = s_cfg->peer_key(rec->from);
    if (!held) return false;
    const char *w = rec->wire, *end = rec->wire + rec->len;
    for (const char *s = w; s + 8 < end; s++) {
        if (s[0] != ' ' || s[1] != 'k' || s[2] != ':') continue;
        char npub[80];
        size_t n = 0;
        for (s += 3; s < end && *s != ' ' && n + 1 < sizeof npub; s++) npub[n++] = *s;
        npub[n] = 0;
        char hrp[8];
        uint8_t data[64];
        size_t dlen = sizeof data;
        if (bech32_decode(npub, hrp, data, &dlen) != ESP_OK || dlen != 32) return false;
        return memcmp(held, data, 32) != 0;
    }
    return false;
}

/* One row of the answer into s_api_buf: its length, or -1 when this asker
 * is not served the record. */
/* %XX and + in a query value, in place (httpd_query_key_value hands the
 * value over as sent). A broken escape is kept as written. */
static void pct_decode(char *s)
{
    char *o = s;
    for (const char *i = s; *i; i++) {
        if (*i == '%' && isxdigit((unsigned char)i[1]) && isxdigit((unsigned char)i[2])) {
            char h[3] = { i[1], i[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            i += 2;
        } else {
            *o++ = *i == '+' ? ' ' : *i;
        }
    }
    *o = 0;
}

static int hist_row(const xprsidx_rec_t *rec, hist_ctx_t *c)
{
    bool own = rec->flags & XI_F_OUTGOING;
    if (hist_impostor(rec)) return -1;
    /* Told at an earlier ask (spec/API-HTTP.md, `after`): records are
     * numbered as they are filed. */
    if (c->has_after && rec->index <= c->after) return -1;
    if (c->dir == 1 && own) return -1;
    if (c->dir == 2 && !own) return -1;
    if (c->mail_for) {
        if (!(rec->flags & XI_F_MAIL)) return -1;
        if (!call_matches(c->mail_for, rec->to)) return -1;
    }
    if (c->room && strcasecmp(rec->to, c->room) != 0) return -1;
    /* A hosted room's traffic stays in its room (XPRS.md 10.10.1): the
     * open listing leaves out what is addressed to one of this station's
     * X5 groups, as the Dart core's WebChatApi does. */
    if (!c->room && rec->to[0] && xwc_room_of(rec->to)) return -1;
    /* The web chat's rules (XPRS.md 10.10): removed by a moderator, sent
     * away, or Local kept from outside the station's network. */
    {
        /* `scope:local` in the header, found without a parse: this runs
         * inside the index's query on the httpd task, where a packet
         * struct on the stack is what overflowed it. */
        bool scope_local = !c->keep_local &&
            xprs_scope_reach_wire(rec->wire, rec->len) == XPRS_REACH_LOCAL;
        if (xwc_hide_row(c->group, rec->id, rec->from, xprsidx_type_name(rec->type),
                         scope_local, c->local || c->keep_local))
            return -1;
        /* 10.10.3: removed from the public rooms by a listed moderator. In
         * its reach: a message to nobody, not said in the Local room. */
        if (!rec->to[0] && xwc_public_removed(rec->id) &&
            strcmp(xprsidx_type_name(rec->type), "message") == 0) {
            if (xprs_scope_reach_wire(rec->wire, rec->len) != XPRS_REACH_LOCAL) return -1;
        }
    }
    /* A request to join (XPRS.md 10.3): a post by somebody who was no
     * member then, shown to the room's staff only and marked so. */
    bool request = c->room && xwc_row_request(c->room, rec->from, rec->ts);
    if (request && ((!c->staff && !(c->asker && call_matches(c->asker, rec->from))) ||
                    strcmp(xprsidx_type_name(rec->type), "message") != 0))
        return -1;
    const char *sig = !(rec->flags & XI_F_SIGNED)   ? "none"
                      : (rec->flags & XI_F_VERIFIED) ? "verified"
                                                      : "unverified";
    /* A callsign field is escaped and bounded by its own array, never
     * printed with a bare %s.
     *
     * Measured on a T-Deck: one record in the store held a newline and an
     * ESP log fragment where the callsign belongs, so `%s` walked off the
     * end of rec->from into whatever followed it and the reply carried a
     * raw control character. Browsers reject the whole batch for that, and
     * the chat page's JSON.parse is inside a try/catch, so every message in
     * the page vanished with no error anywhere. Whatever wrote that record
     * is a separate fault; a reader that can be broken by one bad row is
     * this one. */
    char from_e[XPRSIDX_CALL_LEN * 6 + 1], to_e[XPRSIDX_CALL_LEN * 6 + 1];
    jesc(from_e, sizeof from_e, rec->from, (int)sizeof rec->from);
    jesc(to_e, sizeof to_e, rec->to, (int)sizeof rec->to);

    /* One record at a time out of the shared buffer: the escaped packet in
     * the head, the row built after it. */
    char *row = s_api_buf;
    const size_t ROW = API_BUF_SIZE;
    int n = snprintf(row, ROW,
        "%s{\"ts\":%lu,\"bearer\":\"%s\",\"rssi\":%d,\"from\":\"%s\","
        "\"to\":\"%s\",\"type\":\"%s\",\"sig\":\"%s\",\"own\":%s,"
        "\"out\":%s,%s\"wire\":\"",
        c->emitted ? "," : "", (unsigned long)rec->ts,
        xprsidx_bearer_name(rec->bearer), (int)rec->rssi,
        from_e, to_e, xprsidx_type_name(rec->type), sig,
        own ? "true" : "false",
        /* Heard on a bearer wider than its scope (XPRS.md 9.11): kept,
         * shown in no room. */
        (rec->flags & XI_F_OUTRANGE) ? "true" : "false",
        request ? "\"request\":true," : "");
    if (n < 0 || n >= (int)ROW) return -1;
    /* As in log_emit: the closing quote and brace are not optional. A
     * heavily escaped wire (every byte over 0x7e becomes six characters)
     * can reach the end of the row, and a row that ends mid-string takes
     * the whole listing with it. */
    n += jesc(row + n, ROW - (size_t)n - 2, rec->wire, rec->len);
    row[n++] = '"';
    row[n++] = '}';
    row[n] = 0;
    /* The answer has a size it must fit (a visitor on a Reticulum link to
     * a board with little RAM): the newest rows that fit are the answer, as
     * with `limit`. */
    return n;
}

/* Under the store's lock: which records the answer is made of, nothing
 * sent. The rows used to go out from here, one chunk each, and a phone on a
 * weak link took up to 5 s a chunk: the lock was held 11 to 13 s at a time,
 * and the writer, the Bluetooth and LAN history answers and the page's next
 * request all waited behind one visitor's download (C3, 2026-12-19). */
static bool hist_pick(const xprsidx_rec_t *rec, void *arg)
{
    hist_ctx_t *c = (hist_ctx_t *)arg;
    int n = hist_row(rec, c);
    if (n < 0) return true;
    /* The answer has a size it must fit (a visitor on a Reticulum link to
     * a board with little RAM): the newest rows that fit are the answer, as
     * with `limit`. */
    if (c->fit && c->bytes + (size_t)n > c->fit) return false;
    c->bytes += (size_t)n;
    c->emitted++;
    c->picked[c->picked_n++] = rec->index;
    return c->picked_n < c->picked_cap;
}

static esp_err_t history_common(httpd_req_t *req, bool mail_only)
{
    if (!s_cfg->index) return resp_error(req, "404 Not Found", "no index");
    /* The page asks this every few seconds on a connection it keeps open,
     * so the hold taken when the connection opened (api_session_open) ran
     * out five seconds into a visit and Bluetooth came back a minute later
     * with the reader still there (C3, 2026-11-23: 9 to 21 KB free and two
     * pings in five lost, against 48 KB and none with Bluetooth back). */
    xprs_wifi_busy(5000);
    xapi_wc_public_poll();

    char query[256] = {0}, p[48], call[48] = {0}, session[XWC_TOKEN_LEN + 8] = {0};
    char room[40] = {0};   /* an open group: up to 32 bytes of UTF-8 (7.3) */
    hist_ctx_t ctx = { .req = req, .group = s_cfg->callsign };
    ctx.local = xapi_wc_local(req);
    ctx.keep_local = ctx.local || !xwc_local_private();
    xprsidx_query_t q = { .type = -1, .newest_first = true, .limit = 30 };
    httpd_req_get_url_query_str(req, query, sizeof query);
    if (httpd_query_key_value(query, "since", p, sizeof p) == ESP_OK)
        q.since_ts = parse_when(p);
    if (httpd_query_key_value(query, "until", p, sizeof p) == ESP_OK)
        q.until_ts = parse_when(p);
    /* cursor / after (spec/API-HTTP.md): a page asking again is told only
     * what was filed since its last ask. The sender's timestamp cannot say
     * that (a packet arrives late), the record's number can. Read before
     * the rows: a record filed meanwhile is told twice, never missed. A
     * mark ahead of the store (it was wiped) is no mark. */
    uint32_t mark = xprsindex_latest_index(s_cfg->index);
    if (httpd_query_key_value(query, "after", p, sizeof p) == ESP_OK &&
        p[0] >= '0' && p[0] <= '9') {
        uint32_t a = (uint32_t)strtoul(p, NULL, 10);
        if (a <= mark) { ctx.has_after = true; ctx.after = a; }
    }
    if (httpd_query_key_value(query, "only", p, sizeof p) == ESP_OK)
        q.type = xprsidx_type_code(p);
    /* Several types at once (comma-separated), e.g. the chat page's
     * message,reaction,status: asking for the newest N of everything gave
     * it N beacons and no conversation once a busy hour had passed. */
    if (httpd_query_key_value(query, "kind", p, sizeof p) == ESP_OK)
        q.types = xprsidx_type_mask(p);     /* literal commas, not %2C */
    if (httpd_query_key_value(query, "limit", p, sizeof p) == ESP_OK)
        q.limit = (uint32_t)strtoul(p, NULL, 10);
    if (q.limit == 0 || q.limit > 200) q.limit = 200;
    if (httpd_query_key_value(query, "call", p, sizeof p) == ESP_OK) {
        snprintf(call, sizeof call, "%s", p);
        q.from = call;
    }
    if (httpd_query_key_value(query, "dir", p, sizeof p) == ESP_OK)
        ctx.dir = p[0] == 'i' ? 1 : p[0] == 'o' ? 2 : 0;
    /* room=local|regional|global: one chat room at a time (spec/API-HTTP.md).
     * The page asked for the newest 200 messages and filed them itself, and a
     * bridged Meshtastic channel filled all 200: Local and Global stayed empty
     * while the station held their conversations. An unknown room asks for
     * nothing rather than for everything. */
    httpd_query_key_value(query, "session", session, sizeof session);
    /* Mail belongs to its two parties (XPRS.md 12.7, 36). This API used to
     * hand every held message to whoever reached it, on the reasoning that
     * the operator's LAN is the operator's; a hotspot full of strangers is
     * not. A session (/api/session) proves a key: the visitor reads their
     * own mail both ways, the owner or administrator reads all of it, and
     * everybody else gets the public rows. */
    const char *who = session[0] ? xwc_session_call(session) : NULL;
    bool owner = who && s_cfg->is_owner && s_cfg->is_owner(who);
    q.asker = who;
    q.trusted = owner;
    /* A room this station hosts (XPRS.md 10.10.1): its rows are the ones
     * addressed to it; a private one is served to its members only. */
    /* The room as written, %-decoded: an open group may be named in any
     * script (`room=%D0%A0...` is РУССКИЙ, XPRS.md 7.3). */
    char rq[112] = {0};
    bool has_room = httpd_query_key_value(query, "room", rq, sizeof rq) == ESP_OK;
    if (has_room) pct_decode(rq);
    const char *hosted = has_room ? xwc_room_of(rq) : NULL;
    if (hosted) {
        if (!xwc_may_read_room(hosted, session))
            return resp_error(req, "404 Not Found", "no such room");
        snprintf(room, sizeof room, "%s", hosted);
        /* Readable, judged just above: the room's rows are mail to the
         * room, which the index's section 36 rule would otherwise serve
         * only to their authors. */
        q.trusted = true;
        q.only = room;
        ctx.room = room;
        ctx.group = room;
        ctx.staff = xwc_room_staff(room, session[0] ? session : NULL);
        ctx.asker = who;
    } else if (has_room && xwc_group_of(rq, room, sizeof room)) {
        /* A group by name (XPRS.md 7.3, 10): its rows are the ones addressed
         * to it. An open group is anybody's; a closed one this board does
         * not host it cannot verify, so it fails open (10.7). Group traffic
         * is no mail, so the section 36 rule does not hold it back. */
        q.trusted = true;
        q.only = room;
        ctx.room = room;
        ctx.group = room;
        if (s_cfg->group_read) s_cfg->group_read(room);
    } else if (has_room) {
        q.room = !strcmp(rq, "local")    ? XPRS_REACH_LOCAL + 1
                 : !strcmp(rq, "regional") ? XPRS_REACH_REGIONAL + 1
                 : !strcmp(rq, "global")   ? XPRS_REACH_GLOBAL + 1
                                          : 0xFF;   /* matches nothing */
    }
    char mailcall[48] = {0};
    if (mail_only) {
        if (httpd_query_key_value(query, "call", mailcall,
                                  sizeof mailcall) != ESP_OK || !mailcall[0])
            return resp_error(req, "400 Bad Request", "mail needs call=");
        if (!owner && !(who && call_matches(mailcall, who)))
            return resp_error(req, "403 Forbidden",
                              "mail needs a session for that callsign");
        ctx.mail_for = mailcall;
        q.from = NULL;               /* call names the RECIPIENT here */
    }

    xprsidx_stats_t st;
    xprsindex_stats(s_cfg->index, &st);
    char head[160];
    int n = snprintf(head, sizeof head,
                     "{\"ok\":true,\"held\":%lu,\"time\":\"%s\","
                     "\"cursor\":\"%lu\",\"rows\":[",
                     (unsigned long)st.count,
                     time_synced() ? "synced" : "unsynced",
                     (unsigned long)mark);
    /* What follows the rows, made first: an answer with a size to fit
     * (xapi_wc_room) gives the rows what the head and this leave. */
    char tail[512];
    int mn = xwc_moderation_json(tail, sizeof tail - 40, ctx.group);
    size_t fit = xapi_wc_room(req);
    if (fit) {
        size_t fixed = (size_t)n + (size_t)mn + 24;      /* "],\"count\":NNN," and "}" */
        ctx.fit = fit > fixed ? fit - fixed : 1;
    }
    resp_json(req);
    /* A send that failed ends the answer: each one waits out the send
     * timeout (5 s) on a peer that stopped reading, and four in a row held
     * the server's one worker for 20 s while every other visitor's request
     * queued (C3, 2026-12-19). */
    if (httpd_resp_send_chunk(req, head, n) != ESP_OK) return ESP_FAIL;

    /* Take the store for the read and hand it straight back -- the writer
     * keeps accepting into RAM meanwhile (docs/esp32.md). The records are
     * picked under the lock and sent after it, each read again on its own
     * (a record evicted in between is left out). */
    /* Rows go out gathered, about one TCP segment a send: a chunk per row
     * met the phone's delayed acknowledgement, and 120 rows took 13 s. */
    enum { HIST_OUT = 3 * 536 };   /* three segments at this MSS */
    xprsidx_rec_t *rec = malloc(sizeof *rec + HIST_OUT + q.limit * sizeof(uint32_t));
    if (rec) {
        char *out = (char *)(rec + 1);
        size_t out_n = 0;
        bool sent_ok = true;
        ctx.picked = (uint32_t *)(out + HIST_OUT);
        ctx.picked_cap = q.limit;
        xprsindex_pause_writes(s_cfg->index, true);
        xprsindex_query(s_cfg->index, &q, hist_pick, &ctx);
        xprsindex_pause_writes(s_cfg->index, false);
        ctx.emitted = 0;
        for (size_t i = 0; i < ctx.picked_n && sent_ok; i++) {
            if (!xprsindex_get(s_cfg->index, ctx.picked[i], rec)) continue;
            int rn = hist_row(rec, &ctx);
            if (rn < 0) continue;
            ctx.emitted++;
            if (out_n + (size_t)rn > HIST_OUT && out_n) {
                sent_ok = httpd_resp_send_chunk(req, out, out_n) == ESP_OK;
                out_n = 0;
            }
            if (!sent_ok) break;
            if ((size_t)rn > HIST_OUT)
                sent_ok = httpd_resp_send_chunk(req, s_api_buf, rn) == ESP_OK;
            else { memcpy(out + out_n, s_api_buf, rn); out_n += (size_t)rn; }
        }
        if (sent_ok && out_n)
            sent_ok = httpd_resp_send_chunk(req, out, out_n) == ESP_OK;
        free(rec);
        if (!sent_ok) return ESP_FAIL;
    }

    char cnt[32];
    n = snprintf(cnt, sizeof cnt, "],\"count\":%d,", ctx.emitted);
    if (httpd_resp_send_chunk(req, cnt, n) != ESP_OK) return ESP_FAIL;
    if (mn < 0) mn = 0;
    tail[mn++] = '}';
    if (httpd_resp_send_chunk(req, tail, mn) != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_history(httpd_req_t *req)
{
    return history_common(req, false);
}
static esp_err_t h_mail(httpd_req_t *req)
{
    return history_common(req, true);
}

/* ---- /api/xprs/send ------------------------------------------------------ */

/* The door lives in xapi_send.c so a board with its own server can take
 * just that object (see the note there). Here it borrows this server's
 * one buffer, like every other handler. */
static esp_err_t h_send(httpd_req_t *req)
{
    return xprs_api_send_handler(req, s_api_buf, API_BUF_SIZE,
                                 s_cfg->send_wire, xapi_wc_gate);
}

/* ---- /api/log ------------------------------------------------------------ */

/* Emit one log line as JSON. The stored line starts with the timestamp the
 * hook stamped: epoch digits, or +ms-since-boot. */
static bool log_emit(httpd_req_t *req, const char *line, int len, bool first)
{
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) len--;
    if (len <= 0) return true;

    char tbuf[20] = "0";
    int i = 0;
    if (line[0] == '+' || isdigit((unsigned char)line[0])) {
        int o = 0;
        while (i < len && o < (int)sizeof tbuf - 1 && line[i] != ' ')
            tbuf[o++] = line[i++];
        tbuf[o] = 0;
        while (i < len && line[i] == ' ') i++;
    }
    /* The httpd task's stack is 6 KB here and 5 KB on the dongle, and
     * docs/esp32.md is explicit that a couple of 600-byte buffers on it
     * take the server down. These two live in the shared buffer's tail;
     * log_reversed owns the head while it walks. */
    char *row = s_api_buf + API_BUF_SIZE - 800;
    const size_t ROW = 800;
    int n = tbuf[0] == '+'
          ? snprintf(row, ROW, "%s{\"t\":\"%s\",\"m\":\"", first ? "" : ",", tbuf)
          : snprintf(row, ROW, "%s{\"t\":%s,\"m\":\"", first ? "" : ",", tbuf);
    if (n < 0 || n >= (int)ROW) return true;
    /* Two bytes held back for the closing quote and brace, and they are
     * written unconditionally. The guard here used to be `if (n + 3 < ROW)`,
     * so a line long enough to fill the row was sent with its string and its
     * object both left open -- and one such line makes the whole reply
     * unparseable, which is how a station with plenty to say answered
     * /api/log with something no JSON reader would take. Truncating the text
     * is fine; truncating the syntax is not. */
    n += jesc(row + n, ROW - (size_t)n - 2, line + i, len - i);
    row[n++] = '"';
    row[n++] = '}';
    row[n] = 0;
    return httpd_resp_send_chunk(req, row, n) == ESP_OK;
}

/* Walk one file backwards in fixed blocks, newest line first. */
static int log_reversed(httpd_req_t *req, const char *path, int budget,
                        bool *first)
{
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long pos = ftell(f);

    /* Head of the shared buffer: 512-byte block plus the carry, while
     * log_emit uses the tail. 1,248 bytes total, no stack, no malloc. */
    char *carry = s_api_buf;
    char *blk = s_api_buf + 200;
    const int CARRY = 200;
    int carry_n = 0, sent = 0;
    while (pos > 0 && budget > 0) {
        int n = pos > 512 ? 512 : (int)pos;
        pos -= n;
        if (fseek(f, pos, SEEK_SET) != 0) break;
        if (fread(blk, 1, n, f) != (size_t)n) break;
        memcpy(blk + n, carry, carry_n);
        int total = n + carry_n;

        int end = total, i = total;
        while (i > 0 && budget > 0) {
            i--;
            if (blk[i] != '\n') continue;
            if (end > i + 1) {
                if (!log_emit(req, blk + i + 1, end - i - 1, *first)) budget = 0;
                else { *first = false; sent++; budget--; }
            }
            end = i;
        }
        if (pos == 0) {
            if (end > 0 && budget > 0 &&
                log_emit(req, blk, end, *first)) {
                *first = false; sent++; budget--;
            }
        } else {
            carry_n = end > CARRY ? CARRY : end;
            memcpy(carry, blk + end - carry_n, carry_n);
        }
    }
    fclose(f);
    return sent;
}

static esp_err_t h_log(httpd_req_t *req)
{
    char query[64] = {0}, p[16];
    int limit = 50;
    httpd_req_get_url_query_str(req, query, sizeof query);
    if (httpd_query_key_value(query, "limit", p, sizeof p) == ESP_OK)
        limit = atoi(p);
    if (limit <= 0 || limit > 500) limit = 500;

    resp_json(req);
    char head[80];
    int n = snprintf(head, sizeof head,
                     "{\"ok\":true,\"time\":\"%s\",\"lines\":[",
                     time_synced() ? "synced" : "unsynced");
    httpd_resp_send_chunk(req, head, n);
    bool first = true;
    int sent = log_reversed(req, s_cfg->log_cur, limit, &first);
    if (sent < limit)
        log_reversed(req, s_cfg->log_prev, limit - sent, &first);
    httpd_resp_send_chunk(req, "]}", 2);
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* ---- start ---------------------------------------------------------------- */

/* Everything a person on a ladder would have gone up to read (25.8, and
 * docs/device.md): what is running, whether it is on probation, why it
 * last restarted, what the heap has been down to, and where an install
 * got to. Read-only, so no gate -- a station's health is not a secret. */
static esp_err_t h_diag(httpd_req_t *req)
{
    resp_json(req);
    /* The shared buffer, like every handler here. This was a malloc and a
     * free per request on the endpoint everything polls -- and then, worse,
     * a private static of its own, which is 1.1 KB of DRAM held for ever on
     * the board least able to spare it. */
    char *out = s_api_buf;
    const size_t cap = API_BUF_SIZE;
    esp_core_dump_summary_t cd_buf;     /* ~212 B, and only while asked */
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (run) esp_ota_get_state_partition(run, &st);

    esp_core_dump_summary_t *cd = &cd_buf;
    bool have_cd = esp_core_dump_get_summary(cd) == ESP_OK;

    int n = snprintf(out, cap,
        "{\"ok\":true,"
        /* Who and what, first: the push tooling reads these from every board
         * with an updater, and the dongle's diag already had them. */
        "\"callsign\":\"%s\",\"board\":\"%s\","
        "\"fw\":{\"version\":\"%s\",\"project\":\"%s\",\"idf\":\"%s\","
        "\"built\":\"%s %s\"},"
        "\"boot\":{\"reason\":%d,\"uptime_s\":%u},"
        "\"heap\":{\"free\":%u,\"largest\":%u,\"min_ever\":%u},"
        "\"part\":{\"running\":\"%s\",\"state\":%d,\"rollback\":%s},"
        "\"ota\":{\"busy\":%s,\"pct\":%d},"
        "\"psram\":%u",
        s_cfg->callsign ? s_cfg->callsign : "", s_cfg->board ? s_cfg->board : "",
        d ? d->version : "?", d ? d->project_name : "?",
        d ? d->idf_ver : "?", d ? d->date : "?", d ? d->time : "?",
        (int)esp_reset_reason(),
        (unsigned)(esp_timer_get_time() / 1000000ULL),
        /* INTERNAL, all three. They used to be free=total, largest=internal,
         * min_ever=total, which on a PSRAM board reads as 8.3 MB free with a
         * 17 KB largest block -- three numbers about two different memories
         * in one object. Internal is the one that decides whether a task
         * stack, a DMA buffer or a response buffer can be had; the PSRAM
         * total is reported separately below where it cannot be mistaken for
         * headroom. Same values as before on a board without PSRAM. */
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                   MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        run ? run->label : "?", (int)st,
        esp_ota_check_rollback_is_possible() ? "true" : "false",
        xota_busy() ? "true" : "false", xota_progress(),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (have_cd && n > 0 && n < (int)cap)
        n += snprintf(out + n, cap - n,
                      ",\"crash\":{\"task\":\"%s\",\"pc\":\"0x%08lx\"}",
                      cd->exc_task, (unsigned long)cd->exc_pc);
    /* `crash.task` is where the CPU WAS; this is who stopped feeding the
     * watchdog. They are routinely different and reading one as the other
     * cost two wrong diagnoses (xprs_diag.h, xdiag_twdt_starved). */
    {
        uint32_t cores = 0;
        const char *starved = xdiag_twdt_starved(&cores);
        if (starved && n > 0 && n < (int)cap)
            n += snprintf(out + n, cap - n,
                          ",\"starved\":{\"who\":\"%s\",\"cores\":%lu}",
                          starved, (unsigned long)cores);
    }
    if (s_cfg->store_note && s_cfg->store_note[0] && n > 0 && n < (int)cap)
        n += snprintf(out + n, cap - n, ",\"store\":{\"formatted\":\"%s\"}",
                      s_cfg->store_note);
    if (n > 0 && n < (int)cap)
        n += snprintf(out + n, cap - n, "}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out, n);
}

/* /api/update lives in common/xprs_ota/xota_http.c -- one door for every
 * board, registered on this server in xprs_api_start(). */

/* The crash itself, not the one-line summary: whatever the panic wrote,
 * streamed out as the ELF espcoredump.py wants. Read in 1 KB pieces --
 * a 64 KB allocation on a board with this much free heap is how the
 * diagnosis tool becomes the second crash.
 *
 * Pair it with the .elf CI publishes beside the .bin, or the addresses
 * mean nothing:
 *   espcoredump.py info_corefile -t elf -c cd.elf xprs-<board>-<ver>.elf
 */
/*
 * GET /api/screen -- what the panel is showing, as a BMP.
 *
 * A screenshot has to leave this board without a cable: the UART framedump
 * needs a lead and a script, and half the fleet's consoles do not read
 * stdin at all. BMP because it is the one format a browser opens and a
 * microcontroller can write with no library: a 54-byte header and the
 * pixels, top-down (a negative height), 24-bit BGR.
 *
 * It is streamed. The rows are converted a slice at a time as LVGL paints
 * them and pushed as chunks, so the cost here is one row of scratch, not a
 * framebuffer -- on the Heltec V3 the whole free heap is 15 KB and its
 * screen would be 24 KB as 24-bit pixels.
 */
typedef struct {
    httpd_req_t *req;
    int w;
    bool failed;
    /* Rows are staged and sent a segment at a time. One row of a 128-wide
     * panel is 384 bytes, and a chunk that small costs a round trip each:
     * the first draft took eight seconds a row on a station whose TCP send
     * buffer is 1,440 bytes. */
    uint8_t buf[1440];
    size_t  n;
} screen_ctx_t;

static bool screen_push(screen_ctx_t *sc, const uint8_t *p, size_t n)
{
    while (n) {
        size_t room = sizeof sc->buf - sc->n;
        size_t take = n < room ? n : room;
        memcpy(sc->buf + sc->n, p, take);
        sc->n += take;
        p += take;
        n -= take;
        if (sc->n == sizeof sc->buf) {
            if (httpd_resp_send_chunk(sc->req, (const char *)sc->buf,
                                      sc->n) != ESP_OK) {
                sc->failed = true;
                return false;
            }
            sc->n = 0;
        }
    }
    return true;
}

static void screen_slice(int x1, int y1, int x2, int y2,
                         const uint16_t *px, void *ctx)
{
    screen_ctx_t *sc = (screen_ctx_t *)ctx;
    if (sc->failed) return;
    /* Full-width bands only. LVGL draws in horizontal strips with the draw
     * buffers every board here uses; anything else would need the rows held
     * out of order, which is the framebuffer this door exists to avoid. */
    if (x1 != 0 || x2 != sc->w - 1) { sc->failed = true; return; }

    /* Lazy off the .bss (RF-bank ceiling on the xwifi boards); a headless
     * board never captures a framebuffer row and pays only the pointer. */
    enum { ROW_N = 320 * 3 };
    static uint8_t *row;
    if (!row) { row = malloc(ROW_N); if (!row) { sc->failed = true; return; } }
    if ((size_t)sc->w * 3 > ROW_N) { sc->failed = true; return; }

    for (int y = y1; y <= y2; y++) {
        uint8_t *o = row;
        for (int x = 0; x < sc->w; x++) {
            uint16_t be = *px++;
            uint16_t c = (uint16_t)((be >> 8) | (be << 8));  /* to native */
            *o++ = (uint8_t)((c & 0x1f) << 3);               /* B */
            *o++ = (uint8_t)(((c >> 5) & 0x3f) << 2);        /* G */
            *o++ = (uint8_t)(((c >> 11) & 0x1f) << 3);       /* R */
        }
        static const uint8_t zero[3] = {0, 0, 0};
        size_t pad = (4 - ((size_t)sc->w * 3) % 4) % 4;   /* rows pad to 4 */
        if (!screen_push(sc, row, (size_t)sc->w * 3)) return;
        if (pad && !screen_push(sc, zero, pad)) return;
    }
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff; p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

static esp_err_t h_screen(httpd_req_t *req)
{
    if (!s_cfg->capture_screen)
        return resp_error(req, "404 Not Found", "this board has no screen");

    /* The size is wanted for the header, and only a capture knows it, so
     * ask for one with a callback that does nothing but record it. */
    /* Two calls: the first with no callback is a size query and repaints
     * nothing, because the BMP header has to carry the dimensions and the
     * pixels are streamed straight after it. */
    int w = 0, h = 0;
    screen_ctx_t sc = { .req = req, .w = 0, .failed = false };
    esp_err_t err = s_cfg->capture_screen(NULL, NULL, &w, &h);
    if (err != ESP_OK || w <= 0 || h <= 0)
        return resp_error(req, "503 Service Unavailable", "no frame");

    size_t row_bytes = ((size_t)w * 3 + 3) & ~(size_t)3;
    uint32_t data = (uint32_t)(row_bytes * (size_t)h);
    uint8_t hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    put32(hdr + 2, 54 + data);
    put32(hdr + 10, 54);
    put32(hdr + 14, 40);
    put32(hdr + 18, (uint32_t)w);
    put32(hdr + 22, (uint32_t)(-h));      /* negative: rows top-down */
    hdr[26] = 1; hdr[28] = 24;            /* one plane, 24 bits */
    put32(hdr + 34, data);

    char disp[96];
    snprintf(disp, sizeof disp, "inline; filename=\"%s-screen.bmp\"",
             s_cfg->board ? s_cfg->board : "xprs");
    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (httpd_resp_send_chunk(req, (const char *)hdr, sizeof hdr) != ESP_OK)
        return ESP_FAIL;

    sc.w = w;
    err = s_cfg->capture_screen(screen_slice, &sc, NULL, NULL);
    if (!sc.failed && sc.n)
        httpd_resp_send_chunk(req, (const char *)sc.buf, sc.n);
    httpd_resp_send_chunk(req, NULL, 0);
    if (err != ESP_OK || sc.failed)
        ESP_LOGW(TAG, "screen: capture ended early");
    return ESP_OK;
}

static esp_err_t h_coredump(httpd_req_t *req)
{
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || !size)
        return resp_error(req, "404 Not Found", "no crash recorded");

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (!part) return resp_error(req, "404 Not Found", "no coredump partition");

    char disp[96];
    snprintf(disp, sizeof disp, "attachment; filename=\"coredump-%s-%s.elf\"",
             s_cfg->board ? s_cfg->board : "esp32", xota_version());
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char *buf = s_api_buf;              /* the shared buffer as the chunk */
    size_t off = 0;
    while (off < size) {
        size_t want = size - off > 1024 ? 1024 : size - off;
        if (esp_partition_read(part, off, buf, want) != ESP_OK) break;
        if (httpd_resp_send_chunk(req, buf, want) != ESP_OK) return ESP_FAIL;
        off += want;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* ---- /api/wifi ----------------------------------------------------------- */

static esp_err_t h_wifi_get(httpd_req_t *req)
{
    if (!s_cfg->wifi_json) return xapi_resp_error(req, "404 Not Found", "no wifi");
    char *buf = s_api_buf;
    int n = snprintf(buf, API_BUF_SIZE, "{\"ok\":true,");
    n += s_cfg->wifi_json(buf + n, API_BUF_SIZE - n - 2);
    if (n < 0 || n > API_BUF_SIZE - 2) return xapi_resp_error(req, "500 Internal Server Error", "too long");
    buf[n++] = '}';
    xapi_resp_json(req);
    return httpd_resp_send(req, buf, n);
}

static esp_err_t h_wifi_scan_get(httpd_req_t *req)
{
    if (!s_cfg->wifi_scan_json) return xapi_resp_error(req, "404 Not Found", "no wifi");
    char *buf = s_api_buf;
    int n = snprintf(buf, API_BUF_SIZE, "{\"ok\":true,");
    n += s_cfg->wifi_scan_json(buf + n, API_BUF_SIZE - n - 2);
    if (n < 0 || n > API_BUF_SIZE - 2) return xapi_resp_error(req, "500 Internal Server Error", "too long");
    buf[n++] = '}';
    xapi_resp_json(req);
    return httpd_resp_send(req, buf, n);
}

static esp_err_t h_wifi_scan_post(httpd_req_t *req)
{
    if (!s_cfg->wifi_scan_start) return xapi_resp_error(req, "404 Not Found", "no wifi");
    char why[48] = "";
    if (s_cfg->wifi_scan_start(why, sizeof why))
        return xapi_resp_error(req, "409 Conflict", why);
    xapi_resp_json(req);
    return httpd_resp_sendstr(req, "{\"ok\":true,\"state\":\"scanning\"}");
}

/* %XX and '+' in a form value, in place. */
static void form_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') { *o++ = ' '; continue; }
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
            continue;
        }
        *o++ = *s;
    }
    *o = 0;
}

/* application/x-www-form-urlencoded: ssid=...&pass=... */
static esp_err_t h_wifi_post(httpd_req_t *req)
{
    if (!s_cfg->wifi_join) return xapi_resp_error(req, "404 Not Found", "no wifi");
    char *body = s_api_buf;
    if (req->content_len <= 0 || req->content_len > 400)
        return xapi_resp_error(req, "400 Bad Request", "ssid= and pass=, form encoded");
    int got = 0;
    while (got < (int)req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) return xapi_resp_error(req, "400 Bad Request", "short body");
        got += r;
    }
    body[got] = 0;
    char *ssid = s_api_buf + 512, *pass = s_api_buf + 640;
    ssid[0] = pass[0] = 0;
    httpd_query_key_value(body, "ssid", ssid, 128);
    httpd_query_key_value(body, "pass", pass, 200);
    /* A visitor keeps a station online, never takes it off a working
     * network: with the internet up, only the administrator may change it. */
    if (s_cfg->internet_up && s_cfg->internet_up()) {
        char tok[XWC_TOKEN_LEN + 8] = "";
        httpd_query_key_value(body, "session", tok, sizeof tok);
        const char *call = tok[0] ? xwc_session_call(tok) : NULL;
        const char *adm = xwc_admin_call();
        bool admin = call && ((adm && !strcmp(call, adm)) ||
                              (s_cfg->is_owner && s_cfg->is_owner(call)));
        if (!admin) {
            memset(body, 0, (size_t)got);
            return xapi_resp_error(req, "403 Forbidden",
                "the station is online: only its administrator changes its network");
        }
    }
    form_decode(ssid);
    form_decode(pass);
    char why[64] = "";
    int code = s_cfg->wifi_join(ssid, pass, why, sizeof why);
    memset(pass, 0, 200);
    memset(body, 0, (size_t)got);
    if (code == 409) return xapi_resp_error(req, "409 Conflict", why);
    if (code) return xapi_resp_error(req, "400 Bad Request", why);
    xapi_resp_json(req);
    return httpd_resp_sendstr(req, "{\"ok\":true,\"join\":\"joining\"}");
}

/* A connection to the web server is somebody using this station over WiFi
 * (the page, its API, a file): the radios that share WiFi's step back while
 * it is served (xprs_wifi_busy.h). */
static esp_err_t api_session_open(httpd_handle_t hd, int sockfd)
{
    (void)hd; (void)sockfd;
    xprs_wifi_busy(5000);
    return ESP_OK;
}

esp_err_t xprs_api_start(const xprs_api_cfg_t *cfg)
{
    if (s_httpd) return ESP_OK;
    if (!cfg || !cfg->app || !cfg->callsign) return ESP_ERR_INVALID_ARG;
    s_cfg = cfg;

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.server_port = 80;
    hc.open_fn = api_session_open;
    hc.core_id = XPRS_WORK_CORE; /* handlers read flash; keep off the radio core */
    hc.stack_size = XPRS_STACK_API;
    /* A firmware push is well over a megabyte arriving while this same
     * task erases and writes flash, and an erase stops the cache for both
     * cores. The default five-second socket wait is sized for a JSON
     * request; on the T-Dongle two pushes died mid-transfer with recv=-3
     * before this was raised. Thirty seconds still reaps a dead client. */
    hc.recv_wait_timeout = 30;
    /* Sending is the other way round. A client that stops reading is gone:
     * a phone that wandered back to its own network with a page half
     * served, or a WebView that gave up on a request. The server has one
     * task, so every second it waits on that socket is a second nobody else
     * is answered; at thirty seconds a T-Dongle's hotspot logged
     * "error in send : 11" every half minute and answered nothing for ten
     * minutes after one phone left. Five seconds, the default, is plenty for
     * a live reader of the 73 KB page; no handler sends anything long
     * while flash is being erased. */
    hc.send_wait_timeout = 5;
    /* 18 here + OTA + 3 from the hotspot + 4 from the config share, and
     * room: a handler past the cap is refused without a word. */
    hc.max_uri_handlers = 39;   /* + the web chat engine's nine (xapi_wc.c) */
    /* A file by its reference ends its URI in a wildcard (xapi_wc.c);
     * every other URI is written out whole and matches exactly as before. */
    hc.uri_match_fn = httpd_uri_match_wildcard;
    hc.lru_purge_enable = true;
    /* Claimed here, while the heap is still one large block, and never
     * released. A server that cannot answer is worse than one that never
     * started, so this failing is fatal to the server rather than to the
     * first request that needs it. */
    if (!s_api_buf) s_api_buf = malloc(API_BUF_SIZE);
    if (!s_api_buf) {
        ESP_LOGE(TAG, "no room for the %d-byte response buffer; not starting",
                 API_BUF_SIZE);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = httpd_start(&s_httpd, &hc);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "API failed to start: %s", esp_err_to_name(ret));
        return ret;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/api/status", .method = HTTP_GET, .handler = h_status },
        { .uri = "/api/services", .method = HTTP_GET, .handler = h_services },
        { .uri = "/api/xprs/history", .method = HTTP_GET, .handler = h_history },
        { .uri = "/api/xprs/peers", .method = HTTP_GET, .handler = h_peers },
        { .uri = "/api/xprs/devices", .method = HTTP_GET, .handler = h_devices },
        { .uri = "/api/stats", .method = HTTP_GET, .handler = h_stats },
        { .uri = "/api/xprs/mail", .method = HTTP_GET, .handler = h_mail },
        { .uri = "/api/xprs/dir", .method = HTTP_GET, .handler = h_dir },
        { .uri = "/api/xprs/send", .method = HTTP_POST, .handler = h_send },
        { .uri = "/api/xprs/send", .method = HTTP_GET, .handler = h_send },
        { .uri = "/api/log", .method = HTTP_GET, .handler = h_log },
        { .uri = "/api/diag", .method = HTTP_GET, .handler = h_diag },
        { .uri = "/api/screen", .method = HTTP_GET, .handler = h_screen },
        { .uri = "/api/coredump", .method = HTTP_GET, .handler = h_coredump },
        { .uri = "/api/wifi", .method = HTTP_GET, .handler = h_wifi_get },
        { .uri = "/api/wifi", .method = HTTP_POST, .handler = h_wifi_post },
        { .uri = "/api/wifi/scan", .method = HTTP_GET, .handler = h_wifi_scan_get },
        { .uri = "/api/wifi/scan", .method = HTTP_POST, .handler = h_wifi_scan_post },
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++)
        httpd_register_uri_handler(s_httpd, &uris[i]);
    ESP_LOGI(TAG, "HTTP API up on port 80 (spec/API-HTTP.md)");
    xota_http_register(s_httpd, s_cfg->callsign);
    xapi_wc_start(s_httpd, s_cfg);
    return ESP_OK;
}
