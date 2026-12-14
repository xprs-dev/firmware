/**
 * @file xprs_api.h
 * @brief The station's HTTP API (spec/API-HTTP.md), board-agnostic.
 *
 * One httpd instance on port 80, worker pinned to core 1 (docs/esp32.md:
 * every handler may touch the flash and httpd has ONE worker task). The
 * board supplies what only it knows -- its callsign, its index, how to air
 * a wire, what its switches say -- through the config struct; everything
 * about HTTP lives here and is identical on every board that starts it.
 *
 * Other modules (the config share) register their extra URIs on the same
 * server via xprs_api_httpd().
 */
#ifndef XPRS_API_H
#define XPRS_API_H

#include "esp_err.h"
#include "esp_http_server.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xprsidx_s;   /* xprs_index; NULL when the board has no store */

/* How the API asks the board for a screenshot. The HTTP task cannot drive
 * LVGL, so the board (xprs_app's UI task) serves the request: capture()
 * repaints and calls `cb` with each slice, from the UI task, and returns
 * when the frame is done. NULL on a board with no screen. */
typedef void (*xapi_slice_fn)(int x1, int y1, int x2, int y2,
                              const uint16_t *px, void *ctx);

typedef struct {
    const char *app;              /* "xprs-esp32" */
    const char *board;            /* "m5stack-core", "tdongle-s3", ... */
    const char *callsign;
    struct xprsidx_s *index;      /* may be NULL */

    /** Air one validated wire. @p bearer NULL = every bearer the board has;
     *  a name from XAPI_BEARER_NAMES (xapi_send.h) = that one only. Write the
     *  names of those that took it into @p took, comma-separated. Cheap:
     *  called on the httpd task. Return true when at least one took it. */
    bool (*send_wire)(const char *wire, int len, const char *bearer,
                      char *took, size_t took_cap);
    /** The x-only key this station holds for a callsign, or NULL: the web
     *  chat engine checks visitors' signatures with it (xapi_wc.c). */
    const uint8_t *(*peer_key)(const char *call);
    /* A visitor just proved their key on /api/session: the station has
     * heard them, through the API, as surely as a packet on the LAN would
     * say (the page sends nothing else on a quiet return). Optional. */
    void (*visitor_heard)(const char *call);
    /* Whether @p call is this station's owner or administrator: the one
     * session that reads everybody's mail over HTTP (spec/API-HTTP.md).
     * Optional; without it only a message's two parties see it. */
    bool (*is_owner)(const char *call);
    /* A visitor read a group by name (`/api/xprs/history?room=<group>`,
     * XPRS.md 7.3, 10) that is not one of this station's hosted rooms. The
     * station may fetch it from those who hold it, as an app does for a
     * group it opens; the page shows what arrives at its next ask. Called
     * at every such read: the station decides how often to act. Cheap, on
     * the httpd task. Optional. */
    void (*group_read)(const char *group);
    /* More for the /api/session reply, after `call`: a JSON fragment that
     * starts with a comma (`,"holders":[...],"offer":"X3..","mail":2`), or
     * nothing. The engine knows the keys; the station knows whose mailbox
     * it is and what it holds (spec/API-HTTP.md). Optional. */
    int (*session_extra)(const char *call, char *buf, size_t cap);
    /* Whether the station's storage is a memory card (its archive on the
     * card, `storage: card`): files by reference get a card's room, and the
     * page is offered gallery rooms (`page.gallery`). Optional; NULL is
     * the board's own flash. */
    bool (*on_card)(void);

    /** JSON fragments the board owns, written into @p buf: the serve list
     *  (e.g. `"index","history","mailbox"` -- no brackets) and the feature
     *  object body (e.g. `"digipeater":false,...` -- no braces). Either may
     *  be NULL. Return bytes written. */
    int (*serve_json)(char *buf, size_t cap);
    int (*features_json)(char *buf, size_t cap);

    /** Repaint the screen and hand every slice to @p cb. Runs the capture
     *  on whatever task owns LVGL (the board arranges that), fills *w and
     *  *h, and returns when the frame is complete. NULL on a headless
     *  board, and then GET /api/screen answers 404. */
    esp_err_t (*capture_screen)(xapi_slice_fn cb, void *ctx, int *w, int *h);

    /** Extra members for /api/status, e.g. `"battery":{...}` -- written
     *  AFTER a leading comma is emitted, so just the members. NULL for
     *  nothing extra. Must not block: it runs on the HTTP task. */
    int (*status_json)(char *buf, size_t cap);

    /** The whole body of /api/xprs/peers -- catch-up cadence, gossip
     *  counters, the Reticulum bearer's addressed traffic. Written WITHOUT
     *  the enclosing braces, exactly like status_json.
     *
     *  It exists because the alternative was a serial cable, and opening one
     *  reboots the board: a cadence that is supposed to settle over hours,
     *  and a paging chain that is supposed to walk backwards over minutes,
     *  cannot be watched through something that restarts the thing being
     *  watched. NULL on a board that keeps none of this. */
    int (*peers_json)(char *buf, size_t cap);

    /** The whole body of /api/xprs/devices: every station heard lately --
     *  the list the Reachable panel lists and the radar plots. Written
     *  WITHOUT the enclosing braces, like status_json.
     *
     *  A visitor on the hotspot can read the screen only while holding the
     *  board; this is the same list for the phone in their hand. */
    int (*devices_json)(char *buf, size_t cap);

    /** The whole body of /api/stats: the three series behind the Stats
     *  panel (devices heard, packets in, packets out). @p view picks the
     *  bucket width the panel's arrows pick -- 0 ten-minute, 1 hourly,
     *  2 daily. Braces excluded, as above. */
    int (*stats_json)(char *buf, size_t cap, int view);

    /** The station's internet WiFi, for GET /api/wifi: the network, the
     *  last join asked for from the page, and the remembered names (never a
     *  password). Braces excluded. NULL: the endpoint answers 404. */
    int (*wifi_json)(char *buf, size_t cap);

    /** POST /api/wifi: join @p ssid (with @p pass, "" for an open network).
     *  Runs on the HTTP task, so it checks and parks the request and returns
     *  at once: 0 when taken, else the HTTP status with @p why filled. */
    int (*wifi_join)(const char *ssid, const char *pass, char *why, size_t why_cap);

    /** Whether the station reaches the internet now. While it does, only the
     *  administrator (or an owner) may change its network over POST
     *  /api/wifi; while it does not, any visitor may add one so the station
     *  gets back online. NULL: anyone may, always. */
    bool (*internet_up)(void);

    /** POST /api/wifi/scan starts a search for networks in range (0, or the
     *  HTTP status with @p why); GET /api/wifi/scan reports it. Both run on
     *  the HTTP task and only ask or read; the board scans elsewhere. */
    int (*wifi_scan_start)(char *why, size_t why_cap);
    int (*wifi_scan_json)(char *buf, size_t cap);

    /** The rotating log files (newest lines at the END of cur). NULL when
     *  the board keeps no log. */
    const char *log_cur, *log_prev;

    /** The timezone string for /api/status, e.g. "+00:00". */
    const char *tz;

    /** Ask the station's owners' phones in reach where they are (XPRS.md
     *  8, `t:request d:<owner> q:pos`), for the web chat's Location card:
     *  how many were asked, 0 when none is in reach. The answer comes back
     *  through xwc_pos_found. Optional; NULL offers no such button. */
    int (*locate)(void);

    /** Why the store was last formatted or emptied, one line, or "" (the
     *  station's own note, /idx/formatted). /api/diag store.formatted. */
    const char *store_note;
} xprs_api_cfg_t;

/** Start the server. The cfg (and everything it points at) must outlive it. */
esp_err_t xprs_api_start(const xprs_api_cfg_t *cfg);

/* The send door moved to xapi_send.h -- see the note there. */

/** The shared server handle, for modules adding their own URIs.
 *  NULL before xprs_api_start(). */
httpd_handle_t xprs_api_httpd(void);

#ifdef __cplusplus
}
#endif

#endif /* XPRS_API_H */
