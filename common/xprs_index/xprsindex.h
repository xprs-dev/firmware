/**
 * @file xprsindex.h
 * @brief Every XPRS packet this station hears, kept on microSD and answerable.
 *
 * docs/XPRS.md section 36: an archiver is handed the packet itself, verbatim and
 * signed, and answers questions about it. This is that store for the T-Dongle.
 *
 * ── Why not msgstore, and why not SQLite ────────────────────────────────────
 *
 * `xprs_msgstore` has the segment discipline this borrows — append-only
 * records in seg_<first>.bin, a monotonic index, an epoch letter so a client
 * detects a wiped card and re-syncs, eviction by deleting the oldest segment.
 * That part is proven and is copied deliberately. What does not fit is its
 * RECORD: an APRS shape (from/to/text, kind derived from the APRS `to`) whose
 * 156-byte text field cannot hold a 250-byte XPRS packet at all, and whose
 * clients depend on the layout. So the iGate keeps its store and this is a
 * second one, in its own directory, with its own index and epoch.
 *
 * SQLite was the first choice and does not fit the hardware: the app binary is
 * 1,848,576 B in a 1,966,080 B partition (6% headroom) and this build has no
 * PSRAM, so a page cache would come out of the SRAM already shared with BLE,
 * WiFi and LVGL. Instead there are two small indexes, below, that answer the
 * questions actually asked in time proportional to the ANSWER rather than to
 * the store.
 *
 * ── What makes the two hard questions fast ──────────────────────────────────
 *
 * "The most recent warnings" — a tail index per type, `t/<code>.idx`, holding
 * 4-byte record numbers with the newest last. Twenty warnings is a seek to the
 * end, an 80-byte read and twenty direct record reads. It never grows with the
 * size of the store.
 *
 * "What was sent last year" — a zone map, `zone.idx`, one 16-byte entry per
 * segment: {first_index, min_ts, max_ts, type_mask}. Segments are written in
 * time order, so a range binary-searches the file by seeking rather than
 * loading it, and then opens only the segments whose window overlaps. The
 * type_mask lets a typed range skip a segment holding none of that type.
 *
 * Both are DERIVED. If either is missing or was truncated by a power cut it is
 * rebuilt by walking the segments; the segments are the source of truth and the
 * store is readable without either index.
 *
 * ── What may be served ──────────────────────────────────────────────────────
 *
 * The station hears everyone, so section 36 draws a line this file enforces:
 *
 *   - no `d:`, and a publication type -> queryable by anybody
 *   - carries `d:` -> MAIL. Stored, held for that station, and never emitted to
 *     a third party. Storing a stranger's sealed message is fine (section 9.2
 *     seals the body); handing it to whoever asks is not.
 *   - ping/pong -> not stored at all; a stale liveness probe answers a question
 *     nobody is still asking.
 */

#ifndef XPRS_INDEX_H
#define XPRS_INDEX_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Longest XPRS packet (docs/XPRS.md section 4). */
#define XPRSIDX_WIRE_MAX  250
/** Identifier: 6 lowercase hex + NUL (section 5). */
#define XPRSIDX_ID_LEN    7
/** Callsign field, long enough for a suffixed one (section 3.1). */
#define XPRSIDX_CALL_LEN  16

/**
 * Packet type codes. The order is the assigned list in section 4, so a code is
 * stable on disk; the mask in a zone entry is a bit per code, which is why the
 * count must stay under 32.
 */
typedef enum {
    XI_T_MESSAGE = 0, XI_T_OBSERVATION, XI_T_RECEIPT, XI_T_REACTION,
    XI_T_REQUEST, XI_T_IDENTITY, XI_T_TRACK, XI_T_SOS,
    XI_T_WARNING, XI_T_INFO, XI_T_CHALLENGE, XI_T_RESPONSE,
    XI_T_BLOG, XI_T_PASSAGE, XI_T_EVENT, XI_T_OFFER,
    XI_T_NEED, XI_T_CHANNEL, XI_T_MAILBOX, XI_T_SERVICE,
    XI_T_COMMAND, XI_T_RESULT, XI_T_MODERATE, XI_T_STATUS,
    XI_T_PLACE, XI_T_POLL, XI_T_FILE, XI_T_REPORT,
    XI_T_PING, XI_T_PONG,
    XI_T_OTHER,            /* a type this build does not know: still stored */
    XI_T__COUNT
} xprsidx_type_t;

/** Name for a code ("warning"), or "other". Never NULL. */
const char *xprsidx_type_name(int code);
/** Code for a name; XI_T_OTHER when unknown. */
int xprsidx_type_code(const char *name);
/**
 * Bitmask (1 << code) for a comma-separated list of type names -- the form
 * `kind:` takes on the wire (XPRS.md 25.2 allows a list). A name this build
 * does not know maps to XI_T_OTHER's bit, exactly as storage maps the packet:
 * asking for an unknown kind finds the packets stored as unknown. 0 for
 * NULL/empty, which a caller treats as "no kind: given".
 */
uint32_t xprsidx_type_mask(const char *csv);

/** Bearer codes: which lane a record was heard on. One byte on disk, in
 *  what used to be an explicit pad -- old records read XI_B_UNKNOWN. */
typedef enum {
    XI_B_UNKNOWN = 0, XI_B_ESPNOW, XI_B_LAN, XI_B_BLE, XI_B_LORA,
    XI_B_RNS, XI_B_TCP,
} xprsidx_bearer_t;

/** Name for a bearer code ("espnow"), or "" for unknown. Never NULL. */
const char *xprsidx_bearer_name(int code);

/** Record flags. */
#define XI_F_MAIL      0x01   /* carries d: — held, never served to others */
#define XI_F_OUTGOING  0x02   /* this station originated or relayed it */
#define XI_F_SIGNED    0x04   /* carried sig: */
#define XI_F_VERIFIED  0x08   /* the signature checked out against a known key */
/* Heard on a bearer wider than its scope (XPRS.md 9.11): kept, never relayed,
 * never served, shown in no room. Decided once, when the record is accepted. */
#define XI_F_OUTRANGE  0x10
/* A message its author left here first-hand, for somebody who may never
 * have been here (the station as a meeting point): kept with declared mail,
 * for XI_LEFT_KEEP_S unless it says until: itself. */
#define XI_F_LEFT      0x20
#define XI_LEFT_KEEP_S (365u * 86400u)
/* Written again by a retirement (XPRS.md 36.11): its index is new, its
 * time is not. A newest-first answer puts it back where its time says, or
 * a turnover of carried group posts hides everything said since behind them
 * (a C3's room, 2026-12-11). */
#define XI_F_CARRIED   0x40

/**
 * How a record's authorship should be presented (XPRS.md section 9.1). Derived
 * from the flags rather than stored twice.
 *
 * There is no FORGED value because a forged record is never written: a
 * signature that fails against a key we hold is the one thing on this bearer
 * that is evidence of a lie, and keeping it would mean serving it to somebody
 * later under the author's name.
 */
typedef enum {
    XI_SIG_UNSIGNED = 0,   /* no sig: — common and legitimate */
    XI_SIG_UNVERIFIED,     /* signed, but we hold no key for the author */
    XI_SIG_VERIFIED,       /* signed, and it checks out */
} xprsidx_sig_t;

static inline xprsidx_sig_t xprsidx_sig_of(uint8_t flags)
{
    if (!(flags & XI_F_SIGNED)) return XI_SIG_UNSIGNED;
    return (flags & XI_F_VERIFIED) ? XI_SIG_VERIFIED : XI_SIG_UNVERIFIED;
}

/**
 * Check one packet's `sig:` (XPRS.md section 9.1).
 *
 * @return >0 verified, 0 cannot tell (no key for this author), <0 forged.
 *
 * The store calls this on its OWN writer task, never on the thread that heard
 * the packet: a verify is a secp256k1 point multiplication, and this board has
 * a long history of what happens when work like that lands on the processor the
 * radios are using. Anything the callback needs must therefore be safe to touch
 * from that task.
 */
typedef int (*xprsidx_verify_cb_t)(const char *wire, int len, const char *from);


/** One record as a query hands it back. */
typedef struct {
    uint32_t index;
    uint32_t ts;                        /* sender's ts: as epoch, 0 if unstated */
    int8_t   rssi;                      /* dBm, 0 if unknown */
    uint8_t  flags;
    uint8_t  type;                      /* xprsidx_type_t */
    uint8_t  bearer;                    /* xprsidx_bearer_t */
    uint16_t len;                       /* bytes of wire */
    char     id[XPRSIDX_ID_LEN];        /* section 5 identifier */
    char     from[XPRSIDX_CALL_LEN];    /* f: */
    char     to[XPRSIDX_CALL_LEN];      /* d:, empty when a publication */
    char     wire[XPRSIDX_WIRE_MAX + 1];/* the packet, verbatim */
} xprsidx_rec_t;

/** Query parameters. All filters are AND-ed; a zero field means "any". */
typedef struct {
    uint32_t since_ts;      /* 0 = any; else ts >= since_ts */
    uint32_t until_ts;      /* 0 = any; else ts <= until_ts */
    int      type;          /* -1 = any; else an xprsidx_type_t */
    /**
     * 0 = ignored; else a bit per accepted code (1 << xprsidx_type_t), from
     * @ref xprsidx_type_mask. This is `kind:info,warning,event` on the wire:
     * one ask, several types. When set it REPLACES @ref type and
     * @ref talk_only -- the caller said exactly what it wants.
     */
    uint32_t types;
    const char *from;       /* NULL/"" = any author */
    /**
     * The addressee: NULL/"" = any; else a record whose `d:` names this
     * callsign (base form; X1BOA3-7's mail is X1BOA3's). What `q:mail` and
     * the beacon's `mail:` count by: `only` also matched the author and the
     * list fields, so a station's own `mail:` once counted every message
     * it had ever heard mention anybody.
     */
    const char *to;
    /**
     * XPRS.md 36.6 `only:` -- a CALLSIGN, matched as author or addressee.
     * NULL/"" = any. This is not a type filter: `kind:` names a type and maps
     * to @ref type above. Reading `only:` as a type made `only:message` appear
     * to work while the spec's own `only:X5A3F2` matched nothing.
     */
    const char *only;
    /**
     * Serve conversation only -- what a person catching up actually wants.
     * Set when a `cmd:history` named no `kind:`: an archiver keeps everything
     * it hears, and on any real channel presence beacons outnumber talk, so an
     * unfiltered page of twelve is twelve beacons. Ignored when @ref type
     * names one type explicitly.
     */
    bool     talk_only;
    /**
     * Who is asking. Mail (a record with d:) is emitted ONLY when this matches
     * its `to` or its `from` — the section 36 rule, enforced here rather than
     * left to the caller, because the caller is a radio protocol and forgetting
     * it would publish other people's mail.
     */
    const char *asker;
    uint32_t limit;         /* 0 = a sensible default */
    bool     newest_first;  /* the "most recent N" shape */
    /**
     * TRUE only for a caller that already owns the station -- the operator's
     * own HTTP API on their own LAN (spec/API-HTTP.md). It bypasses the
     * section 36 mail rule; anything answering the RADIO leaves it false.
     */
    bool     trusted;
    /**
     * One chat room (XPRS.md 9.11), for the web chat's `room=`: 0 any, else
     * XPRS_REACH_LOCAL/REGIONAL/GLOBAL plus one. Matches an undirected record
     * (no `d:`, or a `#` channel) heard in range, by the scope its author
     * wrote. Asked a room at a time, one busy room cannot fill the page.
     */
    uint8_t  room;
} xprsidx_query_t;

typedef struct {
    uint32_t count;         /* records on disk */
    uint32_t latest_index;
    uint32_t segments;
    uint64_t total_bytes;   /* card */
    uint64_t free_bytes;
    char     epoch;
    /* Authorship, since boot. `forged` counts records refused, not stored. */
    uint32_t verified, unverified, forged;
    uint64_t used_bytes;    /* what the store's segments occupy */
    /* Not kept since boot because a small store keeps what people wrote and
     * its regulars' traffic only (xi_rank): visitors' beacons, other
     * stations' commands and results. */
    uint32_t skipped;
    /* Not stored again since boot: a record whose id the store already
     * holds, heard after both dedup rings had forgotten it (a history
     * answer's replay, the first catch-up after a restart). */
    uint32_t held_again;
} xprsidx_stats_t;

/** Return false to stop the query early. */
typedef bool (*xprsidx_emit_cb_t)(const xprsidx_rec_t *rec, void *ctx);

typedef struct xprsidx_s xprsidx_t;

/**
 * Open (create + scan) the index rooted at @p dir on the mounted card. Recovers
 * the next index and epoch, and rebuilds either derived index if it is missing
 * or short. NULL when there is no card or no memory.
 */
xprsidx_t *xprsindex_open(const char *dir);

/**
 * xprsindex_open with the number of records a segment holds. Eviction deletes
 * a whole segment and the one being written is never deleted, so this is what
 * a store on a small volume turns down: 4096 (the default, and what 0 means)
 * suits a volume of megabytes, a few hundred one of under a megabyte.
 *
 * A store already on the volume keeps the size it was made with; this only
 * applies to a new one.
 */
xprsidx_t *xprsindex_open2(const char *dir, uint32_t records_per_segment);

/**
 * The records per segment for a store of @p budget bytes: the most, up to
 * 4096, for which a segment of full-size packets is no more than an eighth of
 * the budget, and never fewer than 256. Eviction then frees at most an eighth
 * at a time, and the segment being written, which cannot be evicted, never
 * holds a large share of the volume. 832 KB of flash gets 256, a 3.8 MB
 * volume 1024, an 11 MB one 2048.
 */
uint32_t xprsindex_seg_records(uint64_t budget);

/**
 * Copy what XPRS.md 12.11 keeps longest out of the store, for a volume that is
 * about to be formatted: the mailbox declarations, then declared mail, then
 * other mail, oldest first within each. The spool is left behind. What does
 * not fit in @p cap is what the section drops first. Records past their
 * until: are not copied.
 *
 * Reads every segment, so it belongs on the task that owns the storage.
 *
 * @return bytes used in @p buf; @p out_records gets the mail records copied.
 */
size_t xprsindex_rescue_mail(xprsidx_t *st, uint8_t *buf, size_t cap,
                             uint32_t *out_records);

/** Put back what xprsindex_rescue_mail copied out. @return records written. */
uint32_t xprsindex_restore_mail(xprsidx_t *st, const uint8_t *buf, size_t len);

/**
 * @brief How much mail this station holds for @p call (XPRS.md 9.12.3).
 *
 * Mail only (a record with `d:`), addressed TO @p call (or, with NULL, to
 * anybody but this station: the beacon's `mail:`, 15.6.5), never written by
 * this station itself, and not a record @p skip says was acknowledged (a
 * receipt is what releases held mail, 12.8.2; a count that ignored them
 * said "3 waiting" for ever). @p skip may be NULL.
 *
 * The answer to `q:mail`: how many `t:message` records carry `d:` naming
 * that callsign and would be handed over if asked. Counting stops at
 * @p cap, because the question is "is there any, roughly how much" and a
 * station with two hundred waiting does not need them counted exactly --
 * the beacon field this feeds (10.6.5) is a hint, not a promise.
 *
 * Costs a query, so it belongs on the task that owns the card.
 *
 * @param call  the recipient; NULL or empty counts mail for everybody.
 * @return records found, at most @p cap.
 */
int xprsindex_mail_count(xprsidx_t *st, const char *call, int cap,
                         bool (*skip)(const char *id));


/**
 * Install the verifier. NULL (the default) means every signed record is stored
 * unverified, which is what a station with no keys can honestly say.
 */
void xprsindex_set_verifier(xprsidx_t *st, xprsidx_verify_cb_t cb);
void       xprsindex_close(xprsidx_t *st);
bool       xprsindex_ready(const xprsidx_t *st);

/**
 * Offer one heard packet. Parses it, refuses what must not be stored (not XPRS,
 * ping/pong, a duplicate within the recent window), and otherwise appends it
 * verbatim and updates both indexes.
 *
 * @param ts_now  wall clock if this station has one, else 0 — used only when
 *                the packet states no ts: of its own.
 * @return true when a record was written.
 */
/** Whether this station's LoRa also counts as a local bearer (the
 *  operator's `[lora] local`, XPRS.md 9.11.1); it decides which records
 *  heard on LoRa are out of range. Default no. */
void xprsindex_set_lora_local(xprsidx_t *st, bool local);

/** The reach class (xprs_reach_t) of a bearer code: ESP-NOW, LAN and BLE
 *  local, LoRa regional (local when @p lora_local), Reticulum and TCP
 *  global. XI_B_UNKNOWN is local: a record whose bearer is not known is one
 *  this station wrote or was handed, never one heard from afar. */
int xprsidx_bearer_reach(int bearer, bool lora_local);

bool xprsindex_add(xprsidx_t *st, const char *wire, int len,
                   int rssi, bool outgoing, uint32_t ts_now);

/** xprsindex_add with the bearer recorded (xprsidx_bearer_t). */
bool xprsindex_add2(xprsidx_t *st, const char *wire, int len,
                    int rssi, bool outgoing, uint32_t ts_now, int bearer);

/** What became of a record handed to the index (xprsindex_add3). A caller
 *  that answers somebody "kept" needs to tell these apart: a duplicate IS
 *  kept (heard before), a dropped one is not, and only the second is worth
 *  asking again. */
enum {
    XI_ADD_STORED = 0,      /* on its way to the card */
    XI_ADD_DUPLICATE,       /* already kept: heard again */
    XI_ADD_DROPPED,         /* the write queue is full (the card is slower than the air) */
    XI_ADD_REFUSED,         /* not a packet the index keeps, or no store */
};

/** What people wrote, or the key that opens it (xi_rank's rank 0 by type):
 *  what a full queue before the store keeps in preference to station talk.
 *  Pure: no store, no lock. */
bool xprsindex_wire_is_human(const char *wire, int len);

/** xprsindex_add2, saying which of the above happened. */
int xprsindex_add3(xprsidx_t *st, const char *wire, int len,
                   int rssi, bool outgoing, uint32_t ts_now, int bearer);

/**
 * Stream matching records. Ascending index unless @p q asks for newest_first.
 * @return how many were emitted.
 */
size_t xprsindex_query(xprsidx_t *st, const xprsidx_query_t *q,
                       xprsidx_emit_cb_t cb, void *ctx);

void xprsindex_stats(xprsidx_t *st, xprsidx_stats_t *out);

/* ── Retention (XPRS.md 36.11) ──────────────────────────────────────────── */

/** This station's callsign: what a `t:mailbox hold:` must name for its
 * declarer to reach class 3. Set it before traffic flows. */
void xprsindex_set_own(xprsidx_t *st, const char *call);

/**
 * Who holds mail for @p call (XPRS.md 9.12.1, 12.8.1): the `hold:` list of
 * the verified declaration whose window contains now (the narrowest one
 * when several do; open-ended applies always), in its order of preference,
 * with this station first when it serves the visitor (xprsindex_serve_note)
 * and is not already named. Comma-joined into @p out. @return the count.
 */
int xprsindex_holders_for(xprsidx_t *st, const char *call, uint32_t now,
                          char *out, size_t cap);

/* ── The visitors this station serves (XPRS.md 12.8.3 step zero) ────────
 *
 * A browser user who chats through this station's page and has no mailbox
 * of their own is offered this station as one; the station remembers that
 * it serves them from the moment it offers, so their mail is class 3 (kept
 * longest, 12.11) before the visitor's signed declaration is filed, and
 * `holders` on /api/session can name it. A small table: the page nominates
 * the station in a signed t:mailbox, which is what other archivers learn
 * from; this is only the station's own memory of whom it took in.
 */
/** Remember that this station serves @p call (now = epoch seconds, 0 when
 * the clock is unknown). When the table is full the visitor seen longest
 * ago is let go. @return false only when the store is not open. */
bool xprsindex_serve_note(xprsidx_t *st, const char *call, uint32_t now);
/** Refresh "last seen" for a served visitor; nothing for a stranger. */
void xprsindex_serve_touch(xprsidx_t *st, const char *call, uint32_t now);
/** Whether this station serves @p call (base callsign). */
bool xprsindex_serves(xprsidx_t *st, const char *call);
/** How many visitors are served, and the table's capacity: `room:` (13.0.2). */
int  xprsindex_served_count(xprsidx_t *st);
int  xprsindex_served_max(void);

/**
 * The letter most recently filed as left here first-hand by an author on the
 * air (XI_F_LEFT), once: its identifier, its author and the bearer it came
 * on. What the station tells that author (XPRS.md 12.7.1). False when there
 * is none since the last call.
 */
bool xprsindex_left_take(xprsidx_t *st, char *id, int id_cap, char *from, int from_cap,
                         int *bearer);

/** Storage budget in bytes; 0 (the default) = no cap. Over it, the writer
 * deletes the oldest segment, carrying mail forward: class 3 (declared)
 * and class 2 (custody) survive, the spool goes first, and nothing
 * outlives its own `until:`. */
void xprsindex_set_max_bytes(xprsidx_t *st, uint64_t bytes);
/** The budget set above (0 = none). */
uint64_t xprsindex_max_bytes(const xprsidx_t *st);

/* ── The owner's view of the store (docs/station-api.md, cmd:zstore) ──────
 *
 * Three kinds of record, as the owner sees them:
 *   mine    what the station itself or one of its owners wrote, of a kind a
 *           person writes (a message, a post, an event, a place...);
 *   mail    a record with `d:`: held for somebody who is away;
 *   others  everything else somebody else wrote that the station keeps for
 *           the network, except identities and standing alerts.
 * Records that are none of these (identities, alerts, the station's own
 * beacons and answers) are counted nowhere and never cleared.
 */

/** Who the owners are: true when @p from (any form of the callsign) is one
 *  of them. Called on the writer task with the store locked, so it must be
 *  RAM only. The station's own callsign (xprsindex_set_own) is mine without
 *  asking. With none set, only the station's own records are mine.
 *
 *  Mine is never evicted to make room: the oldest segment carries it
 *  forward, like declared mail. */
void xprsindex_set_mine(xprsidx_t *st, bool (*mine)(const char *from));

/** Rows and bytes of each kind. */
typedef struct {
    uint32_t mine_n, mail_n, others_n;
    uint64_t mine_b, mail_b, others_b;
} xprsidx_tally_t;

/**
 * The kinds as the store holds them now, from memory: counted on every
 * write and every eviction. The records already on the volume at open are
 * counted once by the writer task, a few at a time, unless kinds.txt (saved
 * on the writer's tick and at close) still describes the store; that first
 * count starts once xprsindex_set_mine has said who the owners are.
 * @return false while that first count is still going (then @p out is
 * what has been counted so far).
 *
 * A record is counted by the owners as they were when it was counted.
 */
bool xprsindex_kinds(xprsidx_t *st, xprsidx_tally_t *out);

/**
 * Delete the `others` kind (above), everything heard up to now: the writer
 * task retires every segment that holds records older than this call,
 * carrying mine, mail, identities and alerts forward, the same way
 * eviction carries mail, a few records per writer pass so nothing heard
 * meanwhile is dropped. The segment being written is closed first, so it
 * is retired too. @return false when there is no store or a clear is
 * already running.
 */
bool xprsindex_clear_others(xprsidx_t *st);

/** True while a clear asked for above is still retiring segments. */
bool xprsindex_clearing(const xprsidx_t *st);

/** The newest stored packet's own ts: (epoch seconds), 0 when empty. */
uint32_t xprsindex_newest_ts(const xprsidx_t *st);

/** newest_ts as it was when the store OPENED -- the `since:` a catch-up
 * ask carries (XPRS.md 36.10). The live figure is useless for this: by
 * the time a peer is sighted, fresh traffic has pushed it past the very
 * hole the absence made. */
uint32_t xprsindex_boot_newest_ts(const xprsidx_t *st);

/**
 * `ts:` (`YYYY-MM-DD_hh:mm:ss`, section 4.3) as epoch seconds, or 0 when it is
 * not one. Public because a `cmd:history` carries `since:`/`until:` in exactly
 * that form and has to turn them into the same numbers this index stores —
 * a second parser would be a second set of off-by-one bugs.
 */
uint32_t xprsindex_ts_to_epoch(const char *ts, int len);

/**
 * Read one record by its index.
 *
 * For a caller that has already chosen what it wants and only needs the bytes
 * back later — a paced `cmd:history` replay holds a page of INDEXES (four bytes
 * each) rather than a page of wires (a quarter of a kilobyte each), which on a
 * board with about thirteen kilobytes of free heap is the difference between
 * working and quietly failing to create a task.
 *
 * @return false when the index was never written or the record is unreadable.
 */
bool xprsindex_get(xprsidx_t *st, uint32_t index, xprsidx_rec_t *out);

/**
 * @brief Ask the owner whether the card may be touched right now.
 * @return true when the radio is idle and a burst of SD traffic is harmless.
 */
typedef bool (*xprsidx_gate_fn)(void);

/**
 * @brief Hold SD writes while the radio is busy.
 *
 * The SDMMC bus desensitises the 2.4 GHz radio — measured on the T-Dongle as a
 * WiFi station that stays associated and cannot get a frame out (1 of 96 pings
 * answered with the card in use, 159 of 162 without). Records are decided
 * immediately and wait in RAM; this decides when they are allowed to go down.
 * Without a gate the writer drains on its own timer.
 */
void xprsindex_set_gate(xprsidx_t *st, xprsidx_gate_fn gate);

/**
 * @brief Stop the writer touching the card, and wait until it is out.
 *
 * For a reader that is about to do its own SD work — an HTTP request, a GATT
 * query — and does not want to queue behind a batch of writes. Returns once the
 * writer is out of the card, so the caller owns it. Always pair it:
 *
 *     xprsindex_pause_writes(st, true);
 *     ... read, build the answer ...
 *     xprsindex_pause_writes(st, false);
 *
 * Records keep being accepted into RAM while paused; only the card is idle.
 */
void xprsindex_pause_writes(xprsidx_t *st, bool paused);

/* ── The directory an archiver publishes (XPRS.md §36.9) ─────────────────── */

/** One archived station: its callsign and when this archiver last heard it. */
typedef struct {
    char     call[XPRSIDX_CALL_LEN];
    uint32_t last_ts;                 /* the packet's own ts:, epoch seconds */
} xprsidx_dir_entry_t;

/**
 * @brief Who this archiver archives, for the XDIR1 listing of §36.9.
 *
 * Sorted by callsign, one entry per station, with the most recent time it was
 * heard — which is exactly what a peer archiver needs to decide whether to ask
 * us about a callsign, and nothing more. **Content never travels between
 * archivers; only this does.**
 *
 * Walks the store, so it is not free: an archiver publishes a directory on a
 * cadence, it does not rebuild one per question.
 *
 * @return entries written (<= @p max).
 */
int xprsindex_directory(xprsidx_t *st, xprsidx_dir_entry_t *out, int max);

/** Deepest archive an always-on archiver will keep, whatever the volume holds.
 *  ~3.3 million records; see xprsindex_budget for why there is a ceiling at
 *  all -- it is the cost of rebuilding the directory, not the space. */
#define XPRSIDX_BUDGET_MAX  (1024ull * 1024ull * 1024ull)

/**
 * @brief The archive budget for this station, in bytes.
 *
 * @p base is what the board keeps when it is an ordinary archiver -- a figure
 * its own flash or card justifies. A station configured as an always-on archiver
 * (XPRS.md 36.9.4) is expected to keep what others cannot, so it sizes to the
 * VOLUME instead, less headroom for the logs and capped at
 * XPRSIDX_BUDGET_MAX.
 *
 * @param mount  the volume the store lives on, e.g. "/idx" or "/sdcard".
 * @param base   the ordinary-archiver budget for this board.
 * @param always_on  whether this station runs at always-on scale (12.9.4);
 *                   a local budget decision, never a word on the wire.
 */
uint64_t xprsindex_budget(const char *mount, uint64_t base, bool always_on);

/**
 * How big a volume is and how much of it is free, for the budget and the
 * stats. The default asks FatFs (esp_vfs_fat_info), which knows nothing of
 * a volume on another filesystem: a board whose store lives on LittleFS
 * sets its own once, before the store opens. NULL puts the default back.
 */
typedef bool (*xprsindex_volinfo_fn)(const char *mount, uint64_t *total,
                                     uint64_t *free_bytes);
void xprsindex_set_volinfo(xprsindex_volinfo_fn fn);

/**
 * @brief Render entries as the XDIR1 text of §36.9 — a header line, then
 *        `call ts` per station, sorted.
 * @return bytes written, excluding the NUL, or -1 if it would not fit.
 */
int xprsindex_dir_render(const xprsidx_dir_entry_t *entries, int n,
                         char *out, size_t cap);

/** Records waiting in RAM, and how many were dropped because it filled. */
void xprsindex_queue_stats(xprsidx_t *st, uint32_t *out_waiting,
                           uint32_t *out_dropped);

#ifdef XPRSIDX_BENCH
/**
 * Fill the store with @p n synthetic packets spread over two years and log how
 * long the write and the two headline queries take ON THE DEVICE.
 *
 * Compiled only under -DXPRSIDX_BENCH — the shipped firmware does not contain
 * it. Build it with:
 *     PLATFORMIO_BUILD_FLAGS=-DXPRSIDX_BENCH pio run -e tdongle_s3 -t upload
 * and note that it WRITES to the card: run it on a store you can discard.
 */
void xprsindex_bench(xprsidx_t *st, uint32_t n);
#endif
uint32_t xprsindex_latest_index(const xprsidx_t *st);
char xprsindex_epoch(const xprsidx_t *st);

#ifdef __cplusplus
}
#endif
#endif /* XPRS_INDEX_H */
