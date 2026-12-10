/* xprs_station.c -- see the header. The logic is the m5stack firmware's,
 * moved verbatim where possible; the one addition is the spinlock, which
 * the single-board original never needed. */
#include "xprs_station.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <stdlib.h>

#ifdef XST_HOST_TEST
/* The ranking and the ladder are arithmetic over a small array, which is
 * exactly the kind of thing that should not need two boards and a serial
 * cable to check. On the host there is no timer, no log and no other task,
 * so the clock becomes a variable the test advances and the lock goes away.
 * Everything below this point is the firmware's own code, unaltered. */
uint32_t xst_test_now_ms;
#define esp_timer_get_time() ((int64_t)xst_test_now_ms * 1000)
#define ESP_LOGI(...)        ((void)0)
#define ESP_LOGW(...)        ((void)0)
#define ESP_LOGE(...)        ((void)0)
#define XPRS_PSRAM_BSS
#define xprs_big_calloc(n, size) calloc((n), (size))
#define LOCK()               ((void)0)
#define UNLOCK()             ((void)0)
static const char *TAG __attribute__((unused)) = "xst";
#else
#include <stdlib.h>
#include <sys/time.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "xprs_psram.h"

static const char *TAG = "xst";

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
#define LOCK()   portENTER_CRITICAL(&s_mux)
#define UNLOCK() portEXIT_CRITICAL(&s_mux)
#endif

static char s_call[XPRS_CALL_LEN];
static int  s_tz_off;
static bool s_tz_known;     /* false: nobody has said, and s_tz_off is 0 */

/* ── Who we have heard, by name ─────────────────────────────────────── */
static xst_dev_t *s_seen;        /* [XST_SEEN_MAX], big_calloc'd off the .bss (RF-bank ceiling) */

/* What the neighbours said they hear (xst_far_note): the far leg of a relayed
 * distance. Same allocation story as s_seen. */
typedef struct {
    char     obs[XPRS_CALL_LEN];
    char     call[XPRS_CALL_LEN];
    uint8_t  q;
    uint32_t ms;
} far_t;
static far_t *s_far;             /* [XST_FAR_MAX] */

/* ── The chat ring ──────────────────────────────────────────────────── */
/* Was an XPRS_PSRAM_BSS static; xprs_big_calloc'd in xst_init (same PSRAM
 * preference) so .bss stays clear of the RF sample banks on xwifi boards. */
static xst_chat_t *s_chat;
static int s_chat_n;              /* total ever; ring pos = n % MAX */
static bool s_chat_dirty;         /* something to write to storage */
static uint32_t s_chat_seq;       /* arrival counter, survives eviction */

/* ── Statistics on the wall clock ───────────────────────────────────── */
#define STAT_DEVS 12
typedef struct {
    uint32_t rx, tx;
    uint16_t dev, pad;
} sbucket_t;
static sbucket_t *s_sb10;        /* [XST_SB10_N] */
static uint32_t  *s_sb10_id;     /* [XST_SB10_N] */
static sbucket_t *s_sbday;       /* [XST_SBDAY_N] */
static uint32_t  *s_sbday_id;    /* [XST_SBDAY_N] */

/* Distinct devices in the LIVE 10-minute bucket only. */
static uint32_t s_cur_devh[STAT_DEVS];
static int      s_cur_devn;
static uint32_t s_cur_slot;

/* TX primed delta (was static locals in the m5 ui_render). */
static uint32_t s_tx_prev;
static bool     s_tx_primed;

uint32_t xst_epoch_now(void)
{
    time_t t = time(NULL);
    return t > 1700000000 ? (uint32_t)t : 0;   /* 0 until NTP has spoken */
}

static sbucket_t *stat10(uint32_t ep)
{
    uint32_t slot = ep / 600;
    int i = (int)(slot % XST_SB10_N);
    if (s_sb10_id[i] != slot) {
        memset(&s_sb10[i], 0, sizeof s_sb10[i]);
        s_sb10_id[i] = slot;
    }
    if (s_cur_slot != slot) { s_cur_slot = slot; s_cur_devn = 0; }
    return &s_sb10[i];
}

static sbucket_t *statday(uint32_t ep)
{
    uint32_t slot = (uint32_t)((int64_t)ep + s_tz_off) / 86400;
    int i = (int)(slot % XST_SBDAY_N);
    if (s_sbday_id[i] != slot) {
        memset(&s_sbday[i], 0, sizeof s_sbday[i]);
        s_sbday_id[i] = slot;
    }
    return &s_sbday[i];
}

/* The ring is allocated on first touch, not in xst_init: chat.bin loads at
 * storage mount, which on some boards runs before xst_init. */
static void chat_ensure(void)
{
    if (!s_chat) {
        s_chat = xprs_big_calloc(XST_CHAT_MAX, sizeof *s_chat);
        assert(s_chat);   /* a board that cannot afford the ring at boot
                             could not afford it as a static either */
    }
    if (!s_seen) {
        /* The device table and the signal-bucket rings: were XPRS_PSRAM_BSS
         * statics, which is inert without PSRAM, so on the C3 they sat in the
         * .bss the RF sample bank caps. big_calloc keeps the PSRAM-first
         * placement where there is PSRAM and moves them off the bank where
         * there is not. */
        s_seen     = xprs_big_calloc(XST_SEEN_MAX, sizeof *s_seen);
        s_far      = xprs_big_calloc(XST_FAR_MAX,  sizeof *s_far);
        s_sb10     = xprs_big_calloc(XST_SB10_N,  sizeof *s_sb10);
        s_sb10_id  = xprs_big_calloc(XST_SB10_N,  sizeof *s_sb10_id);
        s_sbday    = xprs_big_calloc(XST_SBDAY_N, sizeof *s_sbday);
        s_sbday_id = xprs_big_calloc(XST_SBDAY_N, sizeof *s_sbday_id);
        assert(s_seen && s_far && s_sb10 && s_sb10_id && s_sbday && s_sbday_id);
    }
}

void xst_init(const char *own_call, int tz_off_sec)
{
    chat_ensure();
    xst_set_call(own_call ? own_call : "");
    s_tz_off = tz_off_sec;
}

void xst_set_tz(int off_sec, bool known)
{
    LOCK();
    s_tz_off = known ? off_sec : 0;
    s_tz_known = known;
    UNLOCK();
}

int xst_tz(bool *known)
{
    LOCK();
    int off = s_tz_off;
    if (known) *known = s_tz_known;
    UNLOCK();
    return off;
}

/* ── The clock ──────────────────────────────────────────────────────── */

#define XST_CLK_MIN 1700000000u   /* 2023-11-14: nothing earlier is a clock */
#define XST_CLK_MAX 2208988800u   /* 2040-01-01: nothing later is believed */
static xst_clock_src_t s_clk_src;
static const char *const k_clk_name[] = { "none", "hint", "owner", "ntp" };

#ifdef XST_HOST_TEST
uint32_t xst_test_clock;                   /* what settimeofday would have set */
static void     clock_write(uint32_t e) { xst_test_clock = e; }
static uint32_t clock_read(void)        { return xst_test_clock; }
#else
static void clock_write(uint32_t e)
{
    struct timeval tv = { .tv_sec = (time_t)e, .tv_usec = 0 };
    settimeofday(&tv, NULL);
}
static uint32_t clock_read(void) { return xst_epoch_now(); }
#endif

bool xst_clock_set(xst_clock_src_t src, uint32_t epoch, const char *who)
{
    (void)who;
    if (src <= XST_CLK_NONE || src > XST_CLK_NTP ||
        epoch < XST_CLK_MIN || epoch >= XST_CLK_MAX) {
        ESP_LOGW(TAG, "clock: %lu from %s refused, out of range",
                 (unsigned long)epoch, who ? who : "?");
        return false;
    }
    LOCK();
    xst_clock_src_t cur = s_clk_src;
    UNLOCK();
    if (src < cur) {
        ESP_LOGW(TAG, "clock: %s's %lu from %s refused, %s set it",
                 k_clk_name[src], (unsigned long)epoch, who ? who : "?",
                 k_clk_name[cur]);
        return false;
    }
    /* Nothing but NTP turns a valid clock back -- not a better source
     * either. The chip keeps its clock across a reset, so a station can
     * hold a good, unattributed time ("kept", below) that an owner's
     * command must not wind back to its own ts:. */
    if (src != XST_CLK_NTP && clock_read() && epoch < clock_read()) {
        ESP_LOGW(TAG, "clock: %s's %lu from %s refused, it is %lu and never "
                      "goes back", k_clk_name[src], (unsigned long)epoch,
                 who ? who : "?", (unsigned long)clock_read());
        return false;
    }
    clock_write(epoch);
    LOCK();
    s_clk_src = src;
    UNLOCK();
    ESP_LOGW(TAG, "clock: %s set %lu UTC (%s)", k_clk_name[src],
             (unsigned long)epoch, who ? who : "?");
    return true;
}

void xst_clock_from_ntp(void)
{
    LOCK();
    s_clk_src = XST_CLK_NTP;
    UNLOCK();
}

xst_clock_src_t xst_clock_src(void)
{
    LOCK();
    xst_clock_src_t s = s_clk_src;
    UNLOCK();
    return s;
}

/* "kept": a valid clock nobody set this boot -- the chip carried it across
 * a reset. As good as it was, and never turned back but by NTP. */
const char *xst_clock_src_name(void)
{
    xst_clock_src_t s = xst_clock_src();
    if (s == XST_CLK_NONE && clock_read()) return "kept";
    return k_clk_name[s];
}

void xst_set_call(const char *own_call)
{
    snprintf(s_call, sizeof s_call, "%s", own_call ? own_call : "");
}

/* Devices row upsert. Caller holds no lock. */
static void dev_upsert(const char *call, const char *bearer, int rssi,
                       uint8_t hops, const char *via)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (!s_seen) return;         /* a sighting before xst_init (the C3's
                                  * boot order): nothing to keep it in yet */
    LOCK();
    int slot = -1, oldest = 0;
    bool same = false;
    for (int i = 0; i < XST_SEEN_MAX; i++) {
        /* (callsign, bearer) is the key. Matching on the callsign alone made
         * a station that moved between radios overwrite its own row, so the
         * table could say "X is on lan" or "X is on ble" but never both --
         * and both is exactly what a path across two bearers is made of.
         * xst_hears_render() already filters by bearer, so it now finds the
         * row it was always asking for instead of whichever arrived last. */
        if (s_seen[i].call[0] && strcasecmp(s_seen[i].call, call) == 0 &&
            strcasecmp(s_seen[i].bearer, bearer) == 0) {
            slot = i;
            same = true;
            break;
        }
        if (!s_seen[i].call[0]) { if (slot < 0) slot = i; }
        else if (s_seen[i].last_ms < s_seen[oldest].last_ms) oldest = i;
    }
    if (slot < 0) slot = oldest;
    /* A new occupant inherits nothing: the bucket is hysteretic against what
     * was last said about THIS station, and the previous tenant's answer is
     * not that. */
    if (!same) s_seen[slot].q = 0xff;
    snprintf(s_seen[slot].call, sizeof s_seen[slot].call, "%s", call);
    snprintf(s_seen[slot].bearer, sizeof s_seen[slot].bearer, "%s", bearer);
    s_seen[slot].rssi = rssi;
    s_seen[slot].hops = hops;
    snprintf(s_seen[slot].via, sizeof s_seen[slot].via, "%s", via ? via : "");
    s_seen[slot].last_ms = now;
    s_seen[slot].api = false;    /* the freshest hearing is this one, off the
                                  * bearer; xst_dev_mark_api says otherwise */
    UNLOCK();
}

void xst_dev_mark_api(const char *call, const char *bearer)
{
    if (!s_seen || !call || !call[0] || !bearer) return;
    LOCK();
    for (int i = 0; i < XST_SEEN_MAX; i++)
        if (s_seen[i].call[0] && strcasecmp(s_seen[i].call, call) == 0 &&
            strcasecmp(s_seen[i].bearer, bearer) == 0) {
            s_seen[i].api = true;
            break;
        }
    UNLOCK();
}

bool xst_dev_is_api(const char *call, const char *bearer)
{
    if (!s_seen || !call || !call[0] || !bearer) return false;
    bool api = false;
    LOCK();
    for (int i = 0; i < XST_SEEN_MAX; i++)
        if (s_seen[i].call[0] && strcasecmp(s_seen[i].call, call) == 0 &&
            strcasecmp(s_seen[i].bearer, bearer) == 0) {
            api = s_seen[i].api;
            break;
        }
    UNLOCK();
    return api;
}

void xst_dev_note(const char *call, const char *bearer, int rssi)
{
    if (!call || !call[0]) return;
    if (s_call[0] && strcasecmp(call, s_call) == 0) return;
    dev_upsert(call, bearer ? bearer : "", rssi, 0, "");
}

void xst_dev_note_hops(const char *call, const char *bearer, int rssi,
                       int hops, const char *relay)
{
    if (!call || !call[0]) return;
    if (s_call[0] && strcasecmp(call, s_call) == 0) return;
    if (hops < 0) hops = 0;
    dev_upsert(call, bearer ? bearer : "", rssi,
               hops > 255 ? 255 : (uint8_t)hops,
               hops && relay ? relay : "");
}

/* The hops a packet took and who took them, for its devices row.
 *
 * Counts the via: entries that are not this station -- a gateway's
 * translation of a Meshtastic frame names the gateway (XPRS.md 9.11.5), and
 * on the gateway that node was heard directly -- and writes the chain's tail
 * into [out] (cap XST_VIA_LEN), oldest first, nearest last, dropping the
 * farthest entries when the chain is longer than the room. */
static int via_tail(const xprs_t *p, char *out, int cap)
{
    out[0] = 0;
    char v[128];
    if (!xprs_get_str(p, "via", v, sizeof v)) return 0;
    const char *ent[16];
    int n = 0;
    for (char *t = v; t && *t && n < 16; ) {
        char *c = strchr(t, ',');
        if (c) *c = 0;
        if (*t && !(s_call[0] && strcasecmp(t, s_call) == 0)) ent[n++] = t;
        t = c ? c + 1 : NULL;
    }
    /* The longest tail that fits. */
    int first = n, len = 0;
    while (first > 0) {
        int l = (int)strlen(ent[first - 1]) + (len ? 1 : 0);
        if (len + l >= cap) break;
        len += l;
        first--;
    }
    int w = 0;
    for (int i = first; i < n; i++)
        w += snprintf(out + w, (size_t)(cap - w), "%s%s", w ? "," : "", ent[i]);
    return n;
}

/* `ts:` (XPRS 4, UTC "YYYY-MM-DD_HH:MM:SS") as seconds since 1970, or 0. */
static uint32_t chat_ts_epoch(const xprs_t *p)
{
    char ts[24];
    int y, mo, d, h, mi, se;
    if (!xprs_get_str(p, "ts", ts, sizeof ts)) return 0;
    if (sscanf(ts, "%4d-%2d-%2d_%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se) != 6)
        return 0;
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    /* Days from the civil date (Howard Hinnant's algorithm). */
    y -= mo <= 2;
    int era = y / 400, yoe = y - era * 400;
    int doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097 + doe - 719468;
    return (uint32_t)(days * 86400L + h * 3600L + mi * 60L + se);
}

/* Is a newer than b? By when it was SAID where both say, by arrival
 * otherwise. */
static bool chat_newer(const xst_chat_t *a, const xst_chat_t *b)
{
    if (a->ep && b->ep && a->ep != b->ep) return a->ep > b->ep;
    return a->seq > b->seq;
}

void xst_chat_note(const xprs_t *p)
{
    chat_ensure();
    char from[XPRS_CALL_LEN], text[120];
    char type[16];
    xprs_type(p, type, sizeof type);
    /* A status (section 27) is a published saying rather than a
     * conversation, and it is kept for the same reason a message is: a
     * reader wants to see it. It gets its own kind so a room can tell the
     * two apart. */
    bool status = strcmp(type, "status") == 0;
    if (!status && strcmp(type, "message") != 0) return;
    if (!xprs_get_str(p, "f", from, sizeof from)) return;
    if (!xprs_get_str(p, "m", text, sizeof text) || !text[0]) return;

    xst_chat_t row;
    memset(&row, 0, sizeof row);
    snprintf(row.from, sizeof row.from, "%s", from);
    snprintf(row.text, sizeof row.text, "%s", text);
    xprs_id(p, row.id);
    if (!xprs_get_str(p, "r", row.r, sizeof row.r)) row.r[0] = 0;
    char sc[12], dst[16];
    bool direct = xprs_get_str(p, "d", dst, sizeof dst) && dst[0] != '#';
    if (direct) snprintf(row.to, sizeof row.to, "%.11s", dst);
    if (status)
        row.kind = 3;                                  /* a publication */
    else if (direct)
        row.kind = 2;                                  /* a 1:1 */
    else if (xprs_scope_reach(p) == XPRS_REACH_LOCAL)
        row.kind = 1;                                  /* the local room */
    else if (xprs_scope_reach(p) == XPRS_REACH_REGIONAL)
        row.kind = 4;                                  /* the regional room */
    else
        row.kind = 0;                                  /* global, default */
    (void)sc;
    /* When it was SAID, not when it came past. The mesh replays: archivers
     * answer history asks, stations re-air, and a message from an hour ago
     * arrives again all day. Dated on arrival, every replay entered the ring
     * as the newest saying, pushed real new ones out, and showed "31s" on a
     * screen for something said fourteen minutes before (X3MEAV, X3WWAJ and
     * X333SM, 2026-10-07). The arrival time stays the fallback for a packet
     * with no ts:. A ts: in the future is clamped to now. */
    {
        uint32_t now = xst_epoch_now();
        uint32_t said = chat_ts_epoch(p);
        row.ep = said ? (now && said > now ? now : said) : now;
    }
    {   /* XPRS 13.5: what a carrier sorts by when the store is full. */
        char u[XPRS_CALL_LEN];
        row.urg = 1;                                   /* normal by default */
        if (xprs_get_str(p, "urg", u, sizeof u)) {
            if (strcmp(u, "low") == 0) row.urg = 0;
            else if (strcmp(u, "high") == 0) row.urg = 2;
            else if (strcmp(u, "urgent") == 0) row.urg = 3;
        }
    }

    LOCK();
    /* The same message arrives more than once -- our own send plus the
     * relay's re-air, or both bearers. One line per saying. */
    for (int i = 0; i < XST_CHAT_MAX; i++) {
        if (s_chat[i].from[0] && strcmp(s_chat[i].from, row.from) == 0 &&
            strcmp(s_chat[i].text, row.text) == 0) {
            UNLOCK();
            return;
        }
    }
    /* Which slot this saying takes when the ring is full.
     *
     * Arrival order alone would drop a warning to make room for chatter,
     * which is the choice urg: exists to prevent (13.5). So the victim is
     * the LEAST urgent among what is here, and the oldest of those -- a
     * `low` goes before a `normal`, and `urgent` only goes when the whole
     * ring is urgent. It is a request, not an instruction: a station that
     * marked everything urgent would simply lose the benefit of ordering,
     * which is its own answer. */
    int slot;
    if (s_chat_n < XST_CHAT_MAX) {
        slot = s_chat_n;
    } else {
        slot = 0;
        for (int i = 1; i < XST_CHAT_MAX; i++) {
            if (s_chat[i].urg < s_chat[slot].urg ||
                (s_chat[i].urg == s_chat[slot].urg &&
                 s_chat[i].ep < s_chat[slot].ep)) {
                slot = i;
            }
        }
        /* Everything already here outranks the newcomer: it takes the
         * least-urgent slot anyway rather than being silently dropped --
         * the ring is a window on the conversation, not an archive. But a
         * window on the NEWEST of it: a saying older than the one it would
         * replace, at the same urgency, is a replay and stays out. */
        if (row.urg == s_chat[slot].urg && row.ep && s_chat[slot].ep &&
            row.ep < s_chat[slot].ep) {
            UNLOCK();
            return;
        }
    }
    row.seq = (uint32_t)++s_chat_seq;
    s_chat[slot] = row;
    s_chat_n++;
    s_chat_dirty = true;
    UNLOCK();
}

static bool s_lora_local;

void xst_set_lora_local(bool local)
{
    s_lora_local = local;
}

bool xst_ingest_parsed(const xprs_t *p, const char *bearer, int rssi)
{
    return xst_ingest_parsed_ex(p, bearer, rssi, 0, "");
}

bool xst_ingest_parsed_ex(const xprs_t *p, const char *bearer, int rssi,
                          int hops_more, const char *relay)
{
    char call[XPRS_CALL_LEN];
    if (!xprs_get_str(p, "f", call, sizeof call)) return false;
    if (s_call[0] && strcasecmp(call, s_call) == 0) return false;

    /* 9.11: a room shows what was said in its range. A packet heard on a
     * bearer wider than its scope (scope:local off Reticulum) did not come
     * from there, and one with an unknown scope word is in no room. */
    xprs_reach_t heard = !bearer ? XPRS_REACH_LOCAL
        : !strcmp(bearer, "lora") ? (s_lora_local ? XPRS_REACH_LOCAL : XPRS_REACH_REGIONAL)
        : (!strcmp(bearer, "rns") || !strcmp(bearer, "tcp")) ? XPRS_REACH_GLOBAL
        : XPRS_REACH_LOCAL;
    if (xprs_reach_admits(xprs_scope_reach(p), heard)) xst_chat_note(p);

    uint32_t ep = xst_epoch_now();
    chat_ensure();
    if (ep) {
        LOCK();
        sbucket_t *b = stat10(ep);
        sbucket_t *d = statday(ep);
        b->rx++;
        d->rx++;
        uint32_t chh = 5381;
        for (const char *c = call; *c; c++) chh = chh * 33 + (uint8_t)*c;
        bool known = false;
        for (int i = 0; i < s_cur_devn; i++)
            if (s_cur_devh[i] == chh) { known = true; break; }
        if (!known && s_cur_devn < STAT_DEVS) {
            s_cur_devh[s_cur_devn++] = chh;
            b->dev = (uint16_t)s_cur_devn;
            if (b->dev > d->dev) d->dev = b->dev;
        }
        UNLOCK();
    }

    /* How many stations carried this here. A via: chain means the sender
     * is NOT a neighbour -- it is reachable only through somebody; the
     * chain's tail is kept so the distance can be added up (xst_dev_path). */
    char via[XST_VIA_LEN];
    int hops = via_tail(p, via, sizeof via) + (hops_more > 0 ? hops_more : 0);
    /* An unmarked packet composed more than ten minutes ago is a replay (an
     * older build re-airs its archive without via:): it says what its author
     * said, not that its author is here (XPRS.md, "Being told about a packet
     * is not hearing its author"). No row, so it is in neither hears: nor
     * the in-range count. Only with a clock on both ends. */
    int vlen = 0;
    if (hops == 0 && !xprs_get(p, "via", &vlen) && ep) {
        uint32_t said = chat_ts_epoch(p);
        if (said && (ep > said ? ep - said : said - ep) > 600) return true;
    }
    /* A repeater of the other network, named by the bridge, is the relay
     * the wire could not write. */
    if (hops_more > 0 && !via[0] && relay && relay[0])
        snprintf(via, sizeof via, "%s", relay);
    dev_upsert(call, bearer ? bearer : "", rssi,
               hops > 255 ? 255 : (uint8_t)hops, via);
    return true;
}

bool xst_ingest(const char *wire, int len, const char *bearer, int rssi)
{
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return false;
    return xst_ingest_parsed(&p, bearer, rssi);
}

void xst_tx_total(uint32_t tx_total_now)
{
    chat_ensure();
    uint32_t ep = xst_epoch_now();
    LOCK();
    if (s_tx_primed && tx_total_now > s_tx_prev && ep) {
        stat10(ep)->tx += tx_total_now - s_tx_prev;
        statday(ep)->tx += tx_total_now - s_tx_prev;
    }
    if (ep || !s_tx_primed) s_tx_prev = tx_total_now;
    s_tx_primed = true;
    UNLOCK();
}

/* The fresh rows, copied out under the lock, freshest first. Both public
 * listings start here; the difference between them is only whether a
 * station heard on two bearers is two rows or one. */
static int fresh_rows(xst_dev_t *rows, int in_range_sec)
{
    /* The HTTP API is up before xst_init on the C3; the first /api/status
     * must not read a table that is not there yet. */
    chat_ensure();
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    int n = 0;
    LOCK();
    for (int i = 0; i < XST_SEEN_MAX; i++) {
        if (!s_seen[i].call[0]) continue;
        if ((now - s_seen[i].last_ms) / 1000 >= (uint32_t)in_range_sec)
            continue;
        rows[n++] = s_seen[i];
    }
    UNLOCK();
    /* Freshest first (insertion sort; n <= 24). */
    for (int i = 1; i < n; i++) {
        xst_dev_t v = rows[i];
        int j = i - 1;
        while (j >= 0 && rows[j].last_ms < v.last_ms) {
            rows[j + 1] = rows[j];
            j--;
        }
        rows[j + 1] = v;
    }
    return n;
}

int xst_devices_links(xst_dev_t *out, int max, int in_range_sec)
{
    /* A caller with room for the whole table gets it written straight in:
     * a second copy here was 1.4 KB more on the status task's 6 KB stack,
     * which overflowed on the T-Deck (2026-11-07). */
    if (max >= XST_SEEN_MAX) return fresh_rows(out, in_range_sec);
    xst_dev_t rows[XST_SEEN_MAX];
    int n = fresh_rows(rows, in_range_sec);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = rows[i];
    return n;
}

int xst_devices(xst_dev_t *out, int max, int in_range_sec)
{
    xst_dev_t rows[XST_SEEN_MAX];
    int n = fresh_rows(rows, in_range_sec);
    /* ONE ROW PER STATION. The table underneath keys on (callsign, bearer)
     * because the `hears:` of an observation is a claim about one radio
     * (10.6.1) -- but a person looking at the radar, the Reachable panel or
     * /api/xprs/devices is asking who is out there, and a phone heard over
     * Bluetooth, the LAN and LoRa is one phone. Bench 2026-09-04: three
     * stations, nine blips.
     *
     * The rows arrive freshest first, so the first row seen for a callsign
     * is the survivor: its bearer, hops and age are the station's latest
     * contact, literally. What it may lack is a signal -- the LAN has none
     * -- so the distance is borrowed from the strongest radio reading the
     * station has inside the same window. A blip without a distance because
     * the last packet happened to come over WiFi would be the radar
     * forgetting what it measured a moment ago. */
    /* Hops and via: are the SHORTEST fresh path, not the latest: a neighbour
     * whose packet also came back round through a relay on another bearer is
     * still a neighbour, and "how far" is answered by the nearest path. The
     * borrowed signal is then the strongest reading on a row of THAT hop
     * count -- a relayed copy's rssi is the relay's transmission and must
     * not stand in for a direct reading that happens to be weaker. */
    int m = 0;
    for (int i = 0; i < n; i++) {
        int k = -1;
        for (int j = 0; j < m; j++) {
            if (strcasecmp(rows[j].call, rows[i].call) == 0) { k = j; break; }
        }
        if (k < 0) {
            rows[m++] = rows[i];              /* m <= i: in place is safe */
            continue;
        }
        if (rows[i].hops < rows[k].hops) {
            rows[k].hops = rows[i].hops;
            memcpy(rows[k].via, rows[i].via, sizeof rows[k].via);
            rows[k].rssi = rows[i].rssi;
        } else if (rows[i].hops == rows[k].hops && rows[i].rssi &&
                   (!rows[k].rssi || rows[i].rssi > rows[k].rssi)) {
            rows[k].rssi = rows[i].rssi;
        }
    }
    if (m > max) m = max;
    for (int i = 0; i < m; i++) out[i] = rows[i];
    return m;
}

int xst_signal_bucket(int rssi, uint8_t was)
{
    int b = (rssi + 100) * 10 / 70;      /* 7 dB a step, from -100 dBm */
    if (b < 0) b = 0;
    if (b > 9) b = 9;
    if (was > 9) return b;               /* nothing to be sticky against */
    if (b == (int)was) return b;
    /* Half a step of stickiness. A neighbour parked on a boundary would
     * otherwise retype the beacon every minute, and a beacon that differs
     * every minute is a new archive record every minute (xi_presence_hash),
     * which is the flood the whole bucket exists to avoid. */
    int edge = -100 + 7 * (b > (int)was ? (int)was + 1 : (int)was);
    if (b > (int)was && rssi < edge + 3) return (int)was;
    if (b < (int)was && rssi > edge - 3) return (int)was;
    return b;
}

/* Remember what we just said about a neighbour, so the next answer can be
 * sticky against it. Silent when the row has since been evicted. */
static void dev_set_q(const char *call, uint8_t q)
{
    chat_ensure();
    LOCK();
    for (int i = 0; i < XST_SEEN_MAX; i++) {
        if (s_seen[i].call[0] && strcasecmp(s_seen[i].call, call) == 0) {
            s_seen[i].q = q;
            break;
        }
    }
    UNLOCK();
}

/* Section 2: `X3` is a station, relay or unattended equipment, `X4` a device
 * under a controller, `X1` a person, `X5` a group. When the list is cut, the
 * relays are what a reader planning a route actually needed. */
static int class_rank(const char *call)
{
    if (call[0] != 'X' && call[0] != 'x') return 4;
    switch (call[1]) {
    case '3': return 0;
    case '4': return 1;
    case '1': return 2;
    default:  return 3;
    }
}

int xst_hears_render(const char *bearer, int ttl_sec, int budget,
                     char *calls, int calls_cap, int *total,
                     char *q, int q_cap)
{
    if (total) *total = 0;
    if (q && q_cap > 0) q[0] = 0;
    if (!calls || calls_cap <= 0) return 0;
    calls[0] = 0;

    xst_dev_t rows[XST_SEEN_MAX];
    /* Per link, not per station: the filter below is BY bearer. */
    int n = xst_devices_links(rows, XST_SEEN_MAX, ttl_sec);

    /* Direct, and on this bearer: a claim about one radio proven on another
     * is the lie 10.6.1 discards a packet for. Compacted in place (a row
     * only ever moves to its own slot or an earlier one): a second table
     * here was another 1.4 KB of the status task's stack. */
    xst_dev_t *cand = rows;
    uint8_t   dig[XST_SEEN_MAX];
    int  m = 0;
    bool all_signal = true;
    for (int i = 0; i < n; i++) {
        if (rows[i].hops != 0) continue;
        if (bearer && bearer[0] && strcmp(rows[i].bearer, bearer) != 0)
            continue;
        if (!rows[i].rssi) all_signal = false;   /* the LAN has none */
        if (m != i) cand[m] = rows[i];
        m++;
    }
    if (total) *total = m;      /* 10.6.4: the true count, cut list or not */
    ESP_LOGI(TAG, "hears(%s): %d of %d fresh, signal=%s",
             bearer ? bearer : "*", m, n, all_signal ? "yes" : "no");
    if (m == 0) return 0;

    /* The bucket is computed for every candidate even when it will not be
     * said, so the hysteresis keeps settling while the list is too long to
     * carry digits -- otherwise tier 2 would leave it frozen. */
    for (int i = 0; i < m; i++) {
        int b = cand[i].rssi ? xst_signal_bucket(cand[i].rssi, cand[i].q) : 0;
        dig[i] = (uint8_t)b;
        if (cand[i].rssi) dev_set_q(cand[i].call, (uint8_t)b);
    }

    /* Most useful first (10.6.3 leaves the criterion to the sender): class,
     * then loudest, then freshest. Insertion sort; m <= 16. */
    for (int i = 1; i < m; i++) {
        xst_dev_t v = cand[i];
        uint8_t   d = dig[i];
        int vr = class_rank(v.call);
        int j = i - 1;
        while (j >= 0) {
            int jr = class_rank(cand[j].call);
            bool after = (jr > vr) ||
                         (jr == vr && dig[j] < d) ||
                         (jr == vr && dig[j] == d && cand[j].last_ms < v.last_ms);
            if (!after) break;
            cand[j + 1] = cand[j];
            dig[j + 1]  = dig[j];
            j--;
        }
        cand[j + 1] = v;
        dig[j + 1]  = d;
    }

    /* Comma-joined length of the first k callsigns. */
    int len[XST_SEEN_MAX + 1];
    len[0] = 0;
    for (int k = 1; k <= m; k++)
        len[k] = len[k - 1] + (int)strlen(cand[k - 1].call) + (k > 1 ? 1 : 0);

    /* The ladder. ` hears:` costs 7 and ` zhq:` costs 5; a digit costs 1. */
    bool want_q = all_signal && q && q_cap > m;
    int  k = m;
    bool with_q = want_q &&
                  7 + len[m] + 5 + m <= budget &&
                  len[m] < calls_cap;
    if (!with_q) {
        /* Signal is what gives way first, and only then callsigns. */
        while (k > 0 && (7 + len[k] > budget || len[k] >= calls_cap)) k--;
    }
    if (k == 0) return 0;

    int w = 0;
    for (int i = 0; i < k; i++) {
        if (w) calls[w++] = ',';
        w += snprintf(calls + w, (size_t)(calls_cap - w), "%s", cand[i].call);
    }
    if (with_q) {
        for (int i = 0; i < k; i++) q[i] = (char)('0' + dig[i]);
        q[k] = 0;
    }
    return w;
}

int xst_devices_in_range(int in_range_sec)
{
    /* Stations, not rows: the screen's "in reach", /api/status and the
     * beacon pacing all read this, and each was counting a station once per
     * bearer it had been heard on. */
    xst_dev_t rows[XST_SEEN_MAX];
    return xst_devices(rows, XST_SEEN_MAX, in_range_sec);
}

/* First `-` ends the base callsign: X1A67X-2 and X1A67X are one person. */
static void xst_base(const char *in, char *out, int cap)
{
    int i = 0;
    for (; in && in[i] && in[i] != '-' && i < cap - 1; i++) out[i] = in[i];
    out[i] = 0;
}

int xst_chat_peers(const char *self, char out[][XPRS_CALL_LEN], int max)
{
    if (!out || max <= 0) return 0;
    chat_ensure();
    char me[XPRS_CALL_LEN];
    xst_base(self, me, sizeof me);
    int n = 0;
    /* Newest exchange first: walk the ring by seq (xst_chat already does),
     * add each base peer once, until full. Then sort alphabetically so a
     * later beacon cannot reorder the rail under a selection.
     *
     * The ring copy is 6.7 KB -- too much for the UI task's stack, so it is
     * taken from the heap (PSRAM first) the first time a chat rail asks,
     * like xprs_app's render scratch: only a screen with a keyboard ever
     * calls this, and a board without one (the ESP32-C3) never pays for
     * it. Called only from the single UI task, so one is enough. */
#ifdef XST_HOST_TEST
    static xst_chat_t rows_host[XST_CHAT_MAX];
    xst_chat_t *rows = rows_host;
#else
    static xst_chat_t *rows;
    if (!rows) {
        rows = heap_caps_malloc(sizeof(xst_chat_t) * XST_CHAT_MAX,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!rows) rows = malloc(sizeof(xst_chat_t) * XST_CHAT_MAX);
        if (!rows) return 0;
    }
#endif
    int cn = xst_chat(rows, XST_CHAT_MAX);
    for (int i = 0; i < cn && n < max; i++) {
        if (rows[i].kind != 2) continue;
        char f[XPRS_CALL_LEN], t[XPRS_CALL_LEN];
        xst_base(rows[i].from, f, sizeof f);
        xst_base(rows[i].to, t, sizeof t);
        const char *peer = strcasecmp(t, me) == 0 ? f
                         : strcasecmp(f, me) == 0 ? t : NULL;
        if (!peer || !peer[0]) continue;
        bool seen = false;
        for (int j = 0; j < n; j++)
            if (strcasecmp(out[j], peer) == 0) { seen = true; break; }
        if (!seen) snprintf(out[n++], XPRS_CALL_LEN, "%s", peer);
    }
    /* Insertion sort, case-insensitive; n <= max <= a handful. memmove, not
     * snprintf, because the slots overlap and -Werror=restrict rejects a
     * copy between them. */
    for (int i = 1; i < n; i++) {
        char v[XPRS_CALL_LEN];
        memcpy(v, out[i], XPRS_CALL_LEN);
        int j = i - 1;
        while (j >= 0 && strcasecmp(out[j], v) > 0) {
            memmove(out[j + 1], out[j], XPRS_CALL_LEN);
            j--;
        }
        memcpy(out[j + 1], v, XPRS_CALL_LEN);
    }
    return n;
}

bool xst_heard(const char *call, int in_range_sec)
{
    if (!call || !call[0]) return false;
    chat_ensure();
    char want[XPRS_CALL_LEN];
    xst_base(call, want, sizeof want);
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    bool fresh = false;
    LOCK();
    for (int i = 0; i < XST_SEEN_MAX; i++) {
        if (!s_seen[i].call[0]) continue;
        char b[XPRS_CALL_LEN];
        xst_base(s_seen[i].call, b, sizeof b);
        if (strcasecmp(b, want) != 0) continue;
        if ((now - s_seen[i].last_ms) / 1000 < (uint32_t)in_range_sec) {
            fresh = true;
            break;
        }
    }
    UNLOCK();
    return fresh;
}

static bool heard_on(const char *call, const char *bearer, int in_range_sec,
                     bool direct)
{
    if (!call || !call[0] || !bearer) return false;
    chat_ensure();
    char want[XPRS_CALL_LEN];
    xst_base(call, want, sizeof want);
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    bool fresh = false;
    LOCK();
    for (int i = 0; i < XST_SEEN_MAX; i++) {
        if (!s_seen[i].call[0] || (direct && s_seen[i].hops)) continue;
        if (strcmp(s_seen[i].bearer, bearer) != 0) continue;
        char b[XPRS_CALL_LEN];
        xst_base(s_seen[i].call, b, sizeof b);
        if (strcasecmp(b, want) != 0) continue;
        if ((now - s_seen[i].last_ms) / 1000 < (uint32_t)in_range_sec) {
            fresh = true;
            break;
        }
    }
    UNLOCK();
    return fresh;
}

bool xst_heard_direct(const char *call, const char *bearer, int in_range_sec)
{
    return heard_on(call, bearer, in_range_sec, true);
}

bool xst_heard_on(const char *call, const char *bearer, int in_range_sec)
{
    return heard_on(call, bearer, in_range_sec, false);
}

int xst_chat(xst_chat_t *out, int max)
{
    chat_ensure();
    int n = 0;
    LOCK();
    /* Newest first, by when it was said (chat_newer), not by slot: a full
     * ring gives up its least urgent row wherever that sits, and a replay
     * arrives long after the saying. Insertion sort over 40 rows, once per
     * render. */
    for (int i = 0; i < XST_CHAT_MAX; i++) {
        if (!s_chat[i].from[0]) continue;
        int at = n;
        while (at > 0 && chat_newer(&s_chat[i], &out[at - 1])) at--;
        if (at >= max) continue;
        if (n < max) n++;
        for (int k = n - 1; k > at; k--) out[k] = out[k - 1];
        out[at] = s_chat[i];
    }
    UNLOCK();
    return n;
}

/* ── The conversation on storage ─────────────────────────────────────── */

bool xst_chat_dirty(void)
{
    LOCK();
    bool d = s_chat_dirty;
    s_chat_dirty = false;
    UNLOCK();
    return d;
}

/* One blob: a magic, then the live rows. Small enough (a few KB) that
 * rewriting the whole thing beats any append-and-compact scheme, and rare
 * enough -- only when somebody says something -- that the flash does not
 * care. */
#define XST_CHAT_MAGIC 0x43485431u   /* "CHT1" */

void xst_chat_save(const char *path)
{
    chat_ensure();
    if (!path || !*path) return;

    /* Streamed, one row at a time. A 40-row array is nearly 7 KB whichever
     * memory it comes from: on the stack it overflowed the task, and as a
     * static it took the same 7 KB out of the heap the LVGL draw buffer
     * needs -- which on the smaller board meant the screen never came up.
     * Only the ORDER needs collecting up front, and that is 40 bytes. */
    uint8_t order[XST_CHAT_MAX];
    int n = 0;
    LOCK();
    for (int i = 0; i < XST_CHAT_MAX; i++) {
        if (!s_chat[i].from[0]) continue;
        int at = n;
        while (at > 0 && s_chat[order[at - 1]].seq < s_chat[i].seq) at--;
        for (int k = n; k > at; k--) order[k] = order[k - 1];
        order[at] = (uint8_t)i;
        n++;
    }
    UNLOCK();

    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGW(TAG, "chat: cannot write %s", path);
        return;
    }
    uint32_t magic = XST_CHAT_MAGIC;
    fwrite(&magic, sizeof magic, 1, f);
    fwrite(&n, sizeof n, 1, f);
    for (int k = 0; k < n; k++) {
        xst_chat_t row;
        LOCK();
        row = s_chat[order[k]];          /* one row, 168 bytes */
        UNLOCK();
        fwrite(&row, sizeof row, 1, f);
    }
    fclose(f);
    ESP_LOGI(TAG, "chat: %d saying%s saved", n, n == 1 ? "" : "s");
}

void xst_chat_load(const char *path)
{
    chat_ensure();
    /* A boot that could not place the ring (seen on a T-Deck after a USB
     * reset: three StoreProhibited panics in a row, then a clean boot) runs
     * without the saved conversation rather than falling over here. */
    if (!s_chat) { ESP_LOGW(TAG, "chat: no ring this boot; %s not loaded", path ? path : "-"); return; }
    if (!path || !*path) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint32_t magic = 0;
    int n = 0;
    if (fread(&magic, sizeof magic, 1, f) != 1 || magic != XST_CHAT_MAGIC ||
        fread(&n, sizeof n, 1, f) != 1 || n < 0 || n > XST_CHAT_MAX) {
        fclose(f);
        ESP_LOGW(TAG, "chat: %s is not a conversation this version wrote",
                 path);
        return;
    }
    /* Read from the back of the file forward: it holds them newest first
     * and the ring wants oldest first, so the sequence numbers come out in
     * the order the sayings were said. One row in flight, never forty. */
    int got = 0;
    for (int i = n - 1; i >= 0; i--) {
        xst_chat_t row;
        long off = (long)(sizeof(uint32_t) + sizeof(int)) +
                   (long)i * (long)sizeof row;
        if (fseek(f, off, SEEK_SET) != 0) break;
        if (fread(&row, sizeof row, 1, f) != 1) break;
        LOCK();
        row.seq = (uint32_t)++s_chat_seq;
        s_chat[s_chat_n % XST_CHAT_MAX] = row;
        s_chat_n++;
        UNLOCK();
        got++;
    }
    fclose(f);
    LOCK();
    s_chat_dirty = false;      /* just read it; nothing new to write */
    UNLOCK();
    ESP_LOGI(TAG, "chat: %d saying%s read back", got, got == 1 ? "" : "s");
}

int xst_chat_find(const char *id, xst_chat_t *out)
{
    chat_ensure();
    if (!id || !id[0]) return 0;
    int found = 0;
    LOCK();
    for (int i = 0; i < XST_CHAT_MAX; i++) {
        if (s_chat[i].from[0] && strcmp(s_chat[i].id, id) == 0) {
            *out = s_chat[i];
            found = 1;
            break;
        }
    }
    UNLOCK();
    return found;
}

int xst_stats_series(int view, uint16_t *dev, uint16_t *rx, uint16_t *tx,
                     int max)
{
    uint32_t ep = xst_epoch_now();
    if (!ep) return 0;
    int np = 0;
    LOCK();
    if (view == 0) {
        /* Last 24 ten-minute buckets: four hours. */
        uint32_t slot = ep / 600;
        np = 24 > max ? max : 24;
        for (int k = 0; k < np; k++) {
            uint32_t sl = slot - (np - 1 - k);
            int i = (int)(sl % XST_SB10_N);
            bool live = s_sb10_id[i] == sl;
            dev[k] = live ? s_sb10[i].dev : 0;
            rx[k] = live ? (uint16_t)s_sb10[i].rx : 0;
            tx[k] = live ? (uint16_t)s_sb10[i].tx : 0;
        }
    } else if (view == 1) {
        /* Last 24 hours, each the sum of its six buckets. */
        uint32_t hour = ep / 3600;
        np = 24 > max ? max : 24;
        for (int k = 0; k < np; k++) {
            uint32_t hk = hour - (np - 1 - k);
            uint32_t rxs = 0, txs = 0;
            uint16_t dv = 0;
            for (int j = 0; j < 6; j++) {
                uint32_t sl = hk * 6 + j;
                int i = (int)(sl % XST_SB10_N);
                if (s_sb10_id[i] != sl) continue;
                rxs += s_sb10[i].rx;
                txs += s_sb10[i].tx;
                if (s_sb10[i].dev > dv) dv = s_sb10[i].dev;
            }
            dev[k] = dv;
            rx[k] = (uint16_t)(rxs > 65535 ? 65535 : rxs);
            tx[k] = (uint16_t)(txs > 65535 ? 65535 : txs);
        }
    } else {
        /* Last 30 days. */
        uint32_t dslot = (uint32_t)((int64_t)ep + s_tz_off) / 86400;
        np = 30 > max ? max : 30;
        for (int k = 0; k < np; k++) {
            uint32_t sl = dslot - (np - 1 - k);
            int i = (int)(sl % XST_SBDAY_N);
            bool live = s_sbday_id[i] == sl;
            dev[k] = live ? s_sbday[i].dev : 0;
            rx[k] = live ? (uint16_t)(s_sbday[i].rx > 65535 ? 65535
                                      : s_sbday[i].rx) : 0;
            tx[k] = live ? (uint16_t)(s_sbday[i].tx > 65535 ? 65535
                                      : s_sbday[i].tx) : 0;
        }
    }
    UNLOCK();
    return np;
}

/* 36.10: one ask per peer per absence. The last-heard side lives in the
 * devices ring; this adds only "when did we last ask". */
#define XST_ASK_MAX 8
static struct { char call[XPRS_CALL_LEN]; uint32_t asked_ms; } s_ask[XST_ASK_MAX];

bool xst_catchup_due(const char *call, int absent_sec)
{
    if (!call || !call[0]) return false;
    if (s_call[0] && strcasecmp(call, s_call) == 0) return false;
    chat_ensure();
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);

    /* "Back in radio range, or just powered on" (36.10): during the first
     * minutes after our own boot everything looks freshly heard, yet the
     * hole in the archive is OURS -- so a young station treats every
     * archiver as worth one ask. The cooldown below still bounds it. */
    bool young = now < 15u * 60u * 1000u;

    bool absent = true;
    LOCK();
    for (int i = 0; i < XST_SEEN_MAX; i++) {
        if (s_seen[i].call[0] && strcasecmp(s_seen[i].call, call) == 0) {
            absent = (now - s_seen[i].last_ms) / 1000 >=
                     (uint32_t)absent_sec;
            break;
        }
    }
    UNLOCK();
    if (!absent && !young) return false;

    /* Asked recently? The cooldown is the same absence window. */
    int slot = -1, oldest = 0;
    for (int i = 0; i < XST_ASK_MAX; i++) {
        if (s_ask[i].call[0] && strcasecmp(s_ask[i].call, call) == 0) {
            if ((now - s_ask[i].asked_ms) / 1000 < (uint32_t)absent_sec)
                return false;
            slot = i;
            break;
        }
        if (!s_ask[i].call[0]) { if (slot < 0) slot = i; }
        else if (s_ask[i].asked_ms < s_ask[oldest].asked_ms) oldest = i;
    }
    if (slot < 0) slot = oldest;
    snprintf(s_ask[slot].call, sizeof s_ask[slot].call, "%s", call);
    s_ask[slot].asked_ms = now;
    return true;
}

float xst_est_distance_m(int rssi)
{
    if (!rssi) return -1.0f;
    return powf(10.0f, ((-40.0f - (float)rssi) / 27.0f));
}

static int est_m(int rssi)
{
    return rssi ? (int)(xst_est_distance_m(rssi) + 0.5f) : -1;
}

void xst_far_note(const char *observer, const char *call, int q)
{
    if (!s_far || !observer || !observer[0] || !call || !call[0]) return;
    if (q < 0) q = 0;
    if (q > 9) q = 9;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    LOCK();
    int slot = -1, oldest = 0;
    for (int i = 0; i < XST_FAR_MAX; i++) {
        if (s_far[i].obs[0] && strcasecmp(s_far[i].obs, observer) == 0 &&
            strcasecmp(s_far[i].call, call) == 0) { slot = i; break; }
        if (!s_far[i].obs[0]) { if (slot < 0) slot = i; }
        else if (s_far[i].ms < s_far[oldest].ms) oldest = i;
    }
    if (slot < 0) slot = oldest;
    snprintf(s_far[slot].obs, sizeof s_far[slot].obs, "%s", observer);
    snprintf(s_far[slot].call, sizeof s_far[slot].call, "%s", call);
    s_far[slot].q = (uint8_t)q;
    s_far[slot].ms = now ? now : 1;
    UNLOCK();
}

int xst_far_rssi(const char *observer, const char *call, int ttl_sec)
{
    if (!s_far || !observer || !call) return 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    int r = 0;
    LOCK();
    for (int i = 0; i < XST_FAR_MAX; i++) {
        if (!s_far[i].obs[0] || strcasecmp(s_far[i].obs, observer) != 0 ||
            strcasecmp(s_far[i].call, call) != 0) continue;
        if ((now - s_far[i].ms) / 1000 < (uint32_t)ttl_sec)
            /* The middle of the digit's step: xst_signal_bucket puts
             * -100 dBm at 0 and 7 dB a step. */
            r = -97 + 7 * (int)s_far[i].q;
        break;
    }
    UNLOCK();
    return r;
}

void xst_dev_path(const xst_dev_t *d, int in_range_sec, xst_path_t *out)
{
    memset(out, 0, sizeof *out);
    out->total_m = out->near_m = out->far_m = out->floor_m = -1;
    if (!d) return;
    if (d->hops == 0 || !d->via[0]) {
        /* A neighbour -- or a node behind repeaters of another network
         * that the bridge could not name: then the signal is the last
         * repeater's, the near leg is the measured distance to it, and
         * that is the floor; the rest nobody can say. */
        out->near_m = est_m(d->rssi);
        out->far_m = d->hops ? -1 : 0;
        out->total_m = d->hops ? -1 : out->near_m;
        out->floor_m = out->near_m;
        return;
    }
    char chain[XST_VIA_LEN];
    memcpy(chain, d->via, sizeof chain);
    const char *rel[4];
    int n = 0;
    for (char *t = chain; t && *t && n < 4; ) {
        char *c = strchr(t, ',');
        if (c) *c = 0;
        rel[n++] = t;
        t = c ? c + 1 : NULL;
    }
    snprintf(out->relay, sizeof out->relay, "%s", rel[n - 1]);

    /* The near leg: us to the relay that handed the packet over. Its own
     * fresh direct row is a reading of the same transmitter, usually a
     * better one than the single packet; failing that, the packet's. */
    int rssi = 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    LOCK();
    if (s_seen) for (int i = 0; i < XST_SEEN_MAX; i++) {
        if (!s_seen[i].call[0] || s_seen[i].hops || !s_seen[i].rssi) continue;
        if (strcasecmp(s_seen[i].call, out->relay) != 0) continue;
        if ((now - s_seen[i].last_ms) / 1000 >= (uint32_t)in_range_sec) continue;
        if (!rssi || s_seen[i].rssi > rssi) rssi = s_seen[i].rssi;
    }
    UNLOCK();
    if (!rssi) rssi = d->rssi;
    out->near_m = est_m(rssi);

    /* The far legs, farthest first: rel[0] heard the sender, rel[1] heard
     * rel[0], and so on up to the nearest relay. Each is that relay's own
     * saying; one missing, or a chain longer than the tail kept, and the
     * total is unknown -- but every leg that IS known still bounds the
     * distance from below, and that bound is the floor. */
    bool known = d->hops <= n;
    int far = 0, floor = out->near_m >= 0 ? out->near_m : -1;
    for (int i = 0; i < n; i++) {
        int r = xst_far_rssi(rel[i], i ? rel[i - 1] : d->call, 3 * in_range_sec);
        if (!r) { known = false; continue; }
        far += est_m(r);
        floor = (floor < 0 ? 0 : floor) + est_m(r);
    }
    out->far_m = known ? far : -1;
    out->floor_m = floor;
    out->total_m = (known && out->near_m >= 0) ? out->near_m + far : -1;
}

/* ── Persistence: the whole rings, serialised (magic XST1) ──────────── */
#define STATS_MAGIC 0x31545358u   /* "XST1" */
typedef struct {
    uint32_t  magic;
    sbucket_t sb10[XST_SB10_N];
    uint32_t  sb10_id[XST_SB10_N];
    sbucket_t sbday[XST_SBDAY_N];
    uint32_t  sbday_id[XST_SBDAY_N];
} stats_blob_t;

/* The blob is a copy taken under the lock so that the file work happens
 * outside it, so it only has to exist while a save or a load runs. It used to
 * be two statics, one per direction: 5.6 KB held for the life of the station
 * on a board whose static data, stacks and heap share one SRAM (the C3),
 * for work done once at boot and once every ten minutes. Borrowed instead,
 * from PSRAM where the board has it. */
static stats_blob_t *blob_borrow(void)
{
#ifdef XST_HOST_TEST
    return malloc(sizeof(stats_blob_t));
#else
    return heap_caps_malloc_prefer(sizeof(stats_blob_t), 2,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
}

void xst_stats_load(const char *path)
{
    /* Same first-touch rule as the chat ring: the storage task loads
     * stats.bin at mount, and on the C3 that beats xst_init to it (a Store
     * access fault in idx at boot, every boot once stats.bin existed). */
    chat_ensure();
    if (!s_sb10) return;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    stats_blob_t *bl = blob_borrow();
    if (!bl) {
        fclose(f);
        ESP_LOGE(TAG, "stats: no memory to reload %s", path);
        return;
    }
    bool ok = fread(bl, sizeof *bl, 1, f) == 1 && bl->magic == STATS_MAGIC;
    fclose(f);
    if (ok) {
        LOCK();
        memcpy(s_sb10, bl->sb10, sizeof bl->sb10);
        memcpy(s_sb10_id, bl->sb10_id, sizeof bl->sb10_id);
        memcpy(s_sbday, bl->sbday, sizeof bl->sbday);
        memcpy(s_sbday_id, bl->sbday_id, sizeof bl->sbday_id);
        UNLOCK();
        ESP_LOGI(TAG, "stats reloaded from %s", path);
    }
    free(bl);
}

void xst_stats_save(const char *path)
{
    if (!s_sb10) return;              /* nothing gathered yet */
    stats_blob_t *bl = blob_borrow();
    if (!bl) {
        /* Skipped, not lost: the rings are still in RAM and the next round
         * ten minutes on writes them all. Said, because a save that never
         * happens is otherwise invisible. */
        ESP_LOGW(TAG, "stats: no memory to save, next round");
        return;
    }
    bl->magic = STATS_MAGIC;
    LOCK();
    memcpy(bl->sb10, s_sb10, sizeof bl->sb10);
    memcpy(bl->sb10_id, s_sb10_id, sizeof bl->sb10_id);
    memcpy(bl->sbday, s_sbday, sizeof bl->sbday);
    memcpy(bl->sbday_id, s_sbday_id, sizeof bl->sbday_id);
    UNLOCK();
    FILE *f = fopen(path, "wb");
    if (!f) {
        /* Silent until now, and it fires on a ten-minute timer, so the whole
         * statistics history could stop persisting without a single line of
         * evidence beyond vfs_fat's own complaint. */
        ESP_LOGE(TAG, "stats: cannot write %s", path);
        free(bl);
        return;
    }
    fwrite(bl, sizeof *bl, 1, f);
    fclose(f);
    free(bl);
}

#ifdef XST_HOST_TEST
/* Boot is once on a station and the rings start zeroed with it; a test runs
 * a dozen stations in one process and needs that zero back between them. */
void xst_test_reset(void)
{
    chat_ensure();
    memset(s_seen, 0, XST_SEEN_MAX * sizeof *s_seen);
    memset(s_far, 0, XST_FAR_MAX * sizeof *s_far);
    memset(s_chat, 0, XST_CHAT_MAX * sizeof *s_chat);
}
#endif
