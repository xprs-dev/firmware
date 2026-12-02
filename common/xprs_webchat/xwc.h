/*
 * xwc -- the engine behind the web chat's station API (spec/API-HTTP.md
 * /api/session, /api/admin, /api/rooms, and the rules /api/xprs/history and
 * /api/xprs/send apply), XPRS.md 10.10, 10.10.1 and 10.10.2.
 *
 * The web chat page is one page for every platform; a board, a phone or a
 * server is the engine behind the same API. This is that engine for the
 * ESP32 boards, the C counterpart of the Dart core's WebChatApi, and the
 * portal repo's conformance suite (contract/conformance.py) is what says
 * the two agree.
 *
 * Plain C, no IDF: time, storage, the peer-key table and the transmitter
 * come in through xwc_cb_t, so test_xwc_host.sh runs the whole thing on a
 * laptop. xwc_http.c is the httpd glue.
 *
 * The station is the group of its own rooms: `d:` is its callsign, its key
 * signs the administrator's acts, moderators sign theirs in the browser. A
 * hosted room is a closed group whose key this station holds; its traffic is
 * filed here and never aired. Every act is a signed `t:moderate`, kept in a
 * file and replayed (10.4) into rosters; the answers the API needs are then
 * table lookups.
 */
#ifndef XWC_H
#define XWC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XWC_CALL_LEN     12
#define XWC_ID_LEN       7
#define XWC_TOKEN_LEN    33      /* 32 hex + NUL */
#define XWC_NONCE_LEN    17      /* 16 hex + NUL */
/* On a board without PSRAM (the C3, the T-Dongle) the store is a third the
 * size: at 8 rooms it held 21 KB, and the C3's hotspot and the T-Dongle's
 * screen with Bluetooth on no longer fit (2026-11-07). */
#if defined(ESP_PLATFORM) && __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#if defined(ESP_PLATFORM) && !(defined(CONFIG_SPIRAM) && CONFIG_SPIRAM)
#define XWC_ROOMS        3
#else
#define XWC_ROOMS        8
#endif
#define XWC_ROOM_NAME    33
#define XWC_ROOM_ABOUT   81

/* What filing a wire came to (xwc_cb_t.file). */
enum { XWC_FILED = 0, XWC_FILE_HELD, XWC_FILE_BUSY };

/* What the host supplies. Every pointer must outlive xwc. */
typedef struct {
    uint32_t (*now)(void);                              /* epoch seconds, 0 if unknown */
    uint32_t (*uptime)(void);                           /* seconds since boot: nonces and sessions
                                                           age by this, not by a clock that may
                                                           jump when NTP sets it */
    const uint8_t *(*peer_key)(const char *call);       /* x-only key, or NULL */
    void (*random_bytes)(uint8_t *buf, size_t n);
    /* Small strings by key. kv_get returns NULL when absent. */
    const char *(*kv_get)(const char *key);
    bool (*kv_set)(const char *key, const char *val);
    /* Put a wire on the air (the station's own acts, and what the rules
     * let through) -- the API's ordinary send path. */
    bool (*air)(const char *wire, int len);
    /* File a wire without airing it (a hosted room's traffic and acts):
     * XWC_FILED, XWC_FILE_HELD (kept already: heard before) or
     * XWC_FILE_BUSY (not kept: the archive could not take it now). */
    int (*file)(const char *wire, int len);
    /* Where the acts are kept, one wire per line. NULL: memory only. */
    const char *acts_path;
    /* A hosted room took [wire]: the files it names are that room's, served
     * to whoever may read it (XPRS.md 11.2, xwcf_acl_bind). NULL: none. */
    void (*bind)(const char *wire, int len, const char *room);
    /* Ask the station's owners' phones in reach where they are (XPRS.md 8,
     * `t:request d:<owner> q:pos`); the answer comes back later through
     * xwc_pos_found. Returns how many were asked; 0 when none is in reach.
     * NULL: this station has no way to ask (the page offers no button). */
    int (*locate)(void);
} xwc_cb_t;

/** Start. [station_priv] is the station's secp256k1 scalar (32 bytes). */
void xwc_init(const xwc_cb_t *cb, const char *station_call,
              const uint8_t *station_priv);
/** Replay the acts file. Call once after xwc_init. Returns acts replayed. */
int xwc_load(void);

/* ---- sessions (/api/session) ------------------------------------------- */

/** A one-time nonce for the asker. */
void xwc_nonce(char out[XWC_NONCE_LEN]);
/** `t:session f:<call> ts: m:<nonce>` signed by the key this station holds
 *  for the callsign. Returns the HTTP status; 200 fills [token] and [call]. */
int xwc_prove(const char *wire, int len, char token[XWC_TOKEN_LEN],
              char call[XWC_CALL_LEN], char *why, size_t why_cap);
/** The callsign a session proves, or NULL. */
const char *xwc_session_call(const char *token);

/* ---- the administrator and settings (/api/admin) ------------------------ */

/** GET /api/admin: the state for [token], as JSON. */
int xwc_admin_json(char *buf, size_t cap, const char *token, bool local);
/** POST /api/admin with [body]; the HTTP status, and the answer in [buf]. */
int xwc_admin_post(const char *body, bool local, char *buf, size_t cap);

/** The settings as the rules read them. */
bool        xwc_local_private(void);
const char *xwc_who_may_post(void);    /* everyone | local | nobody */
const char *xwc_who_may_alert(void);   /* moderators | everyone */
/** Where the station says it is, as the beacon and the identity carry it:
 *  the square its administrator chose to share (XPRS.md 15.1, 6.2.1;
 *  `pos_share`, `pos_at`, `pos_range`, the app's own choice), the digits
 *  past the range barred, with the range in metres as `acc`. False when it
 *  is not shared or no point is set. */
bool        xwc_station_pos(char *pos, size_t pcap, uint32_t *acc_m);
/** An owner's phone said where it is ("lat,lon"), answering the station's
 *  ask: kept as the station's point. Sharing stays as the administrator
 *  chose. False when it is not a position. */
bool        xwc_pos_found(const char *latlon);
/** An owner's cmd:set pos:/acc: (the station's place from the owner's
 *  phone, XPRS.md 15.1/15.2): "lat,lon" kept as the point and shared to
 *  @p range_m (one of xprs_pos_ranges_m, the nearest wider one otherwise),
 *  or "-" to stop sharing it. False when it is neither. */
bool        xwc_pos_set(const char *latlon, uint32_t range_m);
const char *xwc_admin_call(void);      /* or NULL */

/* ---- hosted rooms (/api/rooms) ------------------------------------------- */

/** The hosted room [v] names (an X5 callsign this station holds), or NULL. */
const char *xwc_room_of(const char *v);
/** [v] when it names a group the station may serve by name: an open group
 *  (XPRS.md 7.3) or a closed X5 group it does not host (10), copied to
 *  [out]; else NULL. Lower-case room names (local, ...) are never groups. */
const char *xwc_group_of(const char *v, char *out, size_t cap);
/** The public key of a hosted room, for the host's verifier. */
const uint8_t *xwc_room_pub(const char *call);
bool xwc_may_read_room(const char *room, const char *token);
/** 1 when a row in [room] by [from] dated [ts] is a request to join
 *  (XPRS.md 10.3): its author was no member then. Shown to staff only. */
int  xwc_row_request(const char *room, const char *from, uint32_t ts);
/** Whether [token] proves the administrator, a station moderator, or a
 *  moderator or the admin of [room]. */
bool xwc_room_staff(const char *room, const char *token);
int  xwc_rooms_json(char *buf, size_t cap, const char *token);
int  xwc_rooms_post(const char *body, char *buf, size_t cap);
bool xwc_has_rooms(void);
/** Whether [token] proves the station's staff: its administrator, a
 *  station moderator, or a moderator (or the admin) of any hosted room.
 *  What they store over /api/xprs/file is the station's own (no cap but the
 *  card, never evicted). */
bool xwc_is_uploader(const char *token);

/* ---- the index of a forum or gallery room (/api/rooms?topics=) ----------
 * The room's newest topics (a gallery's events) by last activity, folded
 * from its `t:blog` rows (XPRS.md 18.1, 18.5): a titled post is a topic, a
 * later one of the same title from the same author its new edition, an
 * untitled one with `r:` (and `root:`) a comment on it. The host owns the
 * archive, so the fold is fed: begin, every row, end.
 *
 * xwc_topics_begin answers 200 when [call] is a forum or gallery room the
 * session may read (else the status, with the answer in [buf]); the host
 * then hands it the room's `t:blog` rows, newest first, at most
 * XWC_TOPICS_WINDOW, and xwc_topics_end writes the answer and lets go. A
 * split post's parts (7.6) are not joined here: this engine holds none. */
#if defined(ESP_PLATFORM) && !(defined(CONFIG_SPIRAM) && CONFIG_SPIRAM)
#define XWC_TOPICS_MAX    24
#define XWC_TOPICS_WINDOW 160
#else
#define XWC_TOPICS_MAX    100
#define XWC_TOPICS_WINDOW 500
#endif
int  xwc_topics_begin(const char *call, const char *token, char *buf, size_t cap);
void xwc_topics_row(const char *wire, int len, uint32_t ts);
int  xwc_topics_end(char *buf, size_t cap);

/* ---- the rules on what visitors read and send -------------------------- */

/** True when a history row must be left out: removed by a moderator, by an
 *  author sent away (safety traffic excepted), or Local kept from outside. */
bool xwc_hide_row(const char *group, const char *id, const char *from,
                  const char *type, bool scope_local, bool local_peer);
/** `"moderation":{...}` for [group] (the station, or a hosted room). */
int  xwc_moderation_json(char *buf, size_t cap, const char *group);

/* ---- the public rooms' moderators (XPRS.md 10.10.3) -------------------- */

/* Regional and Global belong to no station. Their moderators are the keys
 * published at https://xprs.dev/moderators.json; the host reads that list
 * (and keeps the last copy read) and hands it over key by key. A listed key
 * signs `t:moderate ... r:<id> remove:message` addressed to nobody, and this
 * station then leaves that message out of what it shows. Removal only. No
 * key is compiled in: until a list was handed over, nobody moderates. */
#define XWC_PMODS        8       /* listed keys a board keeps */
#define XWC_NPUB_LEN     64

/** Forget the list (before handing over a newer one). */
void xwc_public_mods_clear(void);
/** One listed key: [since]/[until] in epoch seconds, 0 for no bound. False
 *  when the table is full or the npub is not one. */
bool xwc_public_mods_add(const char *npub, const uint8_t key[32],
                         uint32_t since, uint32_t until);
int  xwc_public_mods_count(void);
/** The operator's switch (kv `wc_pmh`, "0" for off): false and no act is
 *  honoured, none is listed. */
bool xwc_public_mods_honoured(void);
/** A packet heard on any bearer. True when it is a listed moderator's
 *  removal: its target is remembered (and kept across a restart). Cheap for
 *  everything else: a packet of another shape costs two string compares. */
bool xwc_public_heard(const char *wire, int len);
/** True when [id] was removed from the public rooms by a listed moderator.
 *  The caller applies it only to an undirected `t:message` not said in the
 *  Local room: nothing else is in a public moderator's reach. */
bool xwc_public_removed(const char *id);

/** The gate on POST /api/xprs/send, before the ordinary send path.
 *   0   let the ordinary path air it
 *   1   handled here (filed, or aired as an act); [id] is set
 *  <0   refuse: the negated HTTP status, [why] says why (-503: the
 *       archive is busy, nothing was kept: ask again) */
int xwc_gate(const char *wire, int len, bool local_peer,
             char id[XWC_ID_LEN], char *why, size_t why_cap);

/** The fragment /api/services adds: `"station":..,"page":{..}` (no braces).
 *  [storage]: the station has room for collections (a memory card), so it
 *  offers gallery, music and library rooms (`page.gallery`, `page.storage`,
 *  spec/API-HTTP.md). */
int xwc_services_json(char *buf, size_t cap, const char *tabs_csv, bool storage);

/* ---- the station proving itself (/xprs/prove over a Reticulum link) -- */

/** `t:session f:<station> ts:<now> m:<m>` signed with the station's key into
 *  [out] (spec/API-HTTP.md "/xprs/prove": [m] is the link id in hex, a dot
 *  and the client's nonce). Returns its length, or 0 when the station cannot
 *  sign. */
int xwc_station_session(const char *m, char *out, size_t cap);

/* ---- for the host test ----------------------------------------------- */
void xwc_reset(void);
const char *xwc_role_of(const char *group, const char *call);  /* none|invited|member|mod|admin */

#ifdef __cplusplus
}
#endif
#endif /* XWC_H */
