/* What crosses between short-range bearers (xb_worth.h). */
#include "xb_worth.h"
#include "xprs.h"

#include <stdio.h>
#include <string.h>

static xw_hooks_t s_h;
static uint32_t s_count[XW_WHY_N];

#define XW_BEACON_MAX 64
static struct {
    char to[8];
    char from[16];
    char type[12];
    uint32_t at_s;
    bool used;
} s_beacon[XW_BEACON_MAX];

void xw_init(const xw_hooks_t *hooks)
{
    if (hooks) s_h = *hooks;
}

void xw_reset(void)
{
    memset(s_count, 0, sizeof s_count);
    memset(s_beacon, 0, sizeof s_beacon);
}

uint32_t xw_count(xw_why_t why)
{
    return why < XW_WHY_N ? s_count[why] : 0;
}

uint32_t xw_beacon_every(const char *to)
{
    /* Toward the LAN often enough that a Bluetooth-only board stays on the
     * map; toward a radio as rarely as a stranger's key is needed. */
    return to && strcmp(to, "lan") == 0 ? 600 : 1800;
}

xw_kind_t xw_kind(const char *wire, int len)
{
    static const char *const beacon[] = { "identity", "service", "mailbox" };
    static const char *const machine[] = {
        "command", "result", "request", "ping", "pong", "challenge",
        "response",
    };
    for (size_t i = 0; i < sizeof beacon / sizeof beacon[0]; i++)
        if (xprs_is_type(wire, len, beacon[i])) return XW_BEACON;
    for (size_t i = 0; i < sizeof machine / sizeof machine[0]; i++)
        if (xprs_is_type(wire, len, machine[i])) return XW_MACHINE;
    /* A piece of a file, or the map of the pieces somebody lacks. */
    if (xprs_is_type(wire, len, "file") &&
        (xprs_peek(wire, len, "off", NULL) || xprs_peek(wire, len, "have", NULL)))
        return XW_MACHINE;
    return XW_SAID;
}

/* "YYYY-MM-DD_HH:MM:SS" to seconds since 1970, 0 when it is not that. */
static uint32_t ts_epoch(const char *s)
{
    int y, mo, d, h, mi, se;
    if (sscanf(s, "%4d-%2d-%2d_%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se) != 6)
        return 0;
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    /* Days from the civil date (Howard Hinnant's algorithm). */
    y -= mo <= 2;
    const int era = y / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (unsigned)(mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const long days = (long)era * 146097L + (long)doe - 719468L;
    return (uint32_t)(days * 86400L + h * 3600L + mi * 60L + se);
}

static xw_why_t counted(xw_why_t why)
{
    s_count[why]++;
    return why;
}

static bool heard(const char *call, const char *bearer)
{
    return s_h.heard_direct && s_h.heard_direct(call, bearer, XW_HEARD_S);
}

static bool reached(const char *call, const char *bearer)
{
    if (!s_h.heard_on) return heard(call, bearer);
    return s_h.heard_on(call, bearer, XW_HEARD_S);
}

xw_why_t xw_worth(const char *wire, int len, const char *from, const char *to)
{
    const xw_kind_t kind = xw_kind(wire, len);
    if (kind == XW_SAID) return counted(XW_OK);

    if (s_h.epoch) {
        char ts[24];
        const uint32_t now = s_h.epoch();
        if (now && xprs_peek_str(wire, len, "ts", ts, sizeof ts)) {
            const uint32_t at = ts_epoch(ts);
            if (at && now > at && now - at > XW_STALE_S) return counted(XW_STALE);
        }
    }

    char d[24];
    if (xprs_peek_str(wire, len, "d", d, sizeof d) && d[0] &&
        xprs_is_station(d, (int)strlen(d))) {
        if (heard(d, from)) return counted(XW_HAD_IT);
        if (kind == XW_MACHINE && !reached(d, to)) return counted(XW_NOT_THERE);
        return counted(XW_OK);
    }
    if (kind == XW_MACHINE) return counted(XW_NOT_THERE);

    if (kind == XW_BEACON) {
        char f[16] = "", t[12] = "";
        xprs_peek_str(wire, len, "f", f, sizeof f);
        xprs_peek_str(wire, len, "t", t, sizeof t);
        const uint32_t now = s_h.now_s ? s_h.now_s() : 0;
        int slot = -1, oldest = 0;
        for (int i = 0; i < XW_BEACON_MAX; i++) {
            if (!s_beacon[i].used) { if (slot < 0) slot = i; continue; }
            if (strcmp(s_beacon[i].to, to) == 0 &&
                strcmp(s_beacon[i].from, f) == 0 &&
                strcmp(s_beacon[i].type, t) == 0) {
                if (now - s_beacon[i].at_s < xw_beacon_every(to))
                    return counted(XW_TOO_SOON);
                slot = i;
                break;
            }
            if (s_beacon[i].at_s < s_beacon[oldest].at_s) oldest = i;
        }
        if (slot < 0) slot = oldest;
        snprintf(s_beacon[slot].to, sizeof s_beacon[slot].to, "%s", to);
        snprintf(s_beacon[slot].from, sizeof s_beacon[slot].from, "%s", f);
        snprintf(s_beacon[slot].type, sizeof s_beacon[slot].type, "%s", t);
        s_beacon[slot].at_s = now;
        s_beacon[slot].used = true;
    }
    return counted(XW_OK);
}
