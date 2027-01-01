/*
 * The XPRS index — see xprsindex.h for what it is and why it is not SQLite.
 *
 * On disk, under <dir>:
 *   seg_%010u.v2    a segment: a header, one 4-byte offset per slot, then the
 *                   records, each a 56-byte header and only the bytes its
 *                   packet has (see "On-disk shapes")
 *   seg_%010u.bin   a segment from before that: fixed 320-byte records. Read,
 *                   never written, and gone once eviction reaches it
 *   zone.idx        one 16-byte entry per segment, in segment order
 *   t/%02d.idx      per type: 4-byte record numbers, newest last
 *
 * Only the active segment keeps a file handle open. Everything else is opened,
 * used and closed — a FAT mount has a small open-file budget and this component
 * shares it with the rest of the firmware.
 */

#include "xprsindex.h"

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>

#include "xprs.h"
#include <time.h>
#ifndef XPRSIDX_HOST_TEST
#include "esp_vfs_fat.h"
#endif

#ifdef XPRSIDX_HOST_TEST
#define XI_LOGI(fmt, ...) ((void)0)
#define XI_LOGW(fmt, ...) ((void)0)
#define XI_LOGE(fmt, ...) ((void)0)
/* The volume a host test pretends to have; 0 = unknown, as before. */
uint64_t xprsindex_host_total, xprsindex_host_free;
static uint64_t xi_card_total(const char *d) { (void)d; return xprsindex_host_total; }
static uint64_t xi_card_free(const char *d) { (void)d; return xprsindex_host_free; }
#else
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "xprs_core.h"
static const char *TAG = "xprsidx";
#define XI_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define XI_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#define XI_LOGE(fmt, ...) ESP_LOGE(TAG, fmt, ##__VA_ARGS__)
static uint64_t xi_card_total(const char *d);
static uint64_t xi_card_free(const char *d);
#endif
/* What makes written bytes survive a power cut; see the note at
 * xi_tails_trim. The host test has nothing to sync. */
#ifdef XPRSIDX_HOST_TEST
#define XI_FSYNC(fp) ((void)0)
#else
#define XI_FSYNC(fp) fsync(fileno(fp))
#endif


/* One store, several tasks. The BLE task and the LAN bearer both add records,
 * and the HTTP server and the GATT server both read — all through the same
 * FILE* for the active segment, which FatFs does not make thread-safe. Without
 * this, a query issued while a packet is being written reads a record that is
 * half somebody else's seek. */
#ifdef XPRSIDX_HOST_TEST
#define XI_LOCK(st)    ((void)(st))
#define XI_UNLOCK(st)  ((void)(st))
#else
/* Who holds the store, and since when: a holder of a second or more is
 * named when it lets go. The web server has one task, and a reader that
 * waits here is every page on the station waiting (a history request took
 * 34 and 47 s on a C3 with the radio answering pings, 2026-11-23). */
#define XI_LOCK(st)    do { if ((st)->lock) { \
        xSemaphoreTake((st)->lock, portMAX_DELAY); \
        (st)->lock_by = __func__; (st)->lock_at = esp_timer_get_time(); } } while (0)
#define XI_UNLOCK(st)  do { if ((st)->lock) { \
        const char *xi_by_ = (st)->lock_by; \
        int64_t xi_held_ = esp_timer_get_time() - (st)->lock_at; \
        xSemaphoreGive((st)->lock); \
        if (xi_held_ >= 1000000) \
            XI_LOGW("store held %d ms by %s; heap %u free, %u at least", (int)(xi_held_ / 1000), \
                    xi_by_ ? xi_by_ : "?", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), \
                    (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)); \
    } } while (0)
#endif

/* Slots per segment, unless the store already on the volume says otherwise
 * (xprsindex_open2). Segments of the old fixed format always hold this many. */
#define XI_RECS_PER_SEG   4096u

/* More than a day ahead of this station's clock, when it has one. */
static bool xi_ts_future(uint32_t ts)
{
    const uint32_t now = (uint32_t)time(NULL);
    return now > 1700000000u && ts > now + 86400u;
}
#define XI_RECS_MIN       64u
/* Directory entries kept in the store. Matches XPRS_DIR_MAX, what the only
 * caller asks for; an ask for more than this is served by a full walk. */
#define XI_DIR_MAX        32
#define XPRSIDX_DECL_MAX  16
/* Visitors this station took in as their mailbox (xprsindex_serve_note):
 * 24 bytes a row. A board without PSRAM keeps sixteen, a hotspot's worth of
 * regulars; one with it keeps sixty-four. */
#ifdef CONFIG_SPIRAM
#define XPRSIDX_SERVED_MAX 64
#else
#define XPRSIDX_SERVED_MAX 16
#endif
/*
 * REGULARS: callsigns this station has heard on many distinct days. Mail for
 * one is kept as long as mail for a station that explicitly declared this one
 * (36.11 class 3) -- somebody here every day has chosen this station just as
 * surely, they simply never said so in a packet. Ranked by days heard, so a
 * passer-by never displaces a resident. 16 entries is ~200 bytes on a board
 * that reports 11 kB free.
 */
#define XPRSIDX_REG_MAX   16
#define XI_ANCHOR_MAX     16   /* 10.7 epoch anchors */
/*
 * How many recent presence announcements are remembered well enough to know
 * one is a repeat. Small: it only has to span the neighbours in earshot, and
 * a miss costs one duplicate record rather than anything breaking.
 */
#define XI_PRESENCE_RING  12
#define XI_DEDUP_RING     32
/*
 * Mail and chat get a longer memory than the rest. Mail is re-aired for its recipient
 * every few minutes (36.8.1) and replayed by every catch-up, while a busy
 * channel turns the ring above over in under a minute: a T-Deck's archive,
 * 2026-10-12, held 49 messages of which 7 were distinct, one of them 17
 * times. 128 ids are 512 bytes.
 */
#define XI_MAIL_RING      128
/*
 * ...and both rings forget. A history answer replays messages a station has
 * held for days, long after their ids left the rings, and every one of them
 * was stored again: X3SEP2's LISBOA read back 189 rows for 97 messages,
 * 2026-12-11. So the store also keeps the id of every record it holds (the
 * id set, xi_idset_*): 32-bit hashes, open addressing, at most 70% full.
 * Where there is no PSRAM it is at most 1,024 slots (4 KB, the newest
 * ~716 records); with PSRAM 131,072 (512 KB). Past that it covers the
 * newest records and the rings the rest, as before.
 */
#define XI_IDSET_MIN      256u
/* 1024 slots (4 KB, ~716 ids) without PSRAM: at 3,072 (12 KB) a C3 with a
 * full store had 9.5 KB of heap left after boot instead of 25 KB, and its
 * history answers took it to 780 bytes (X3SQS6, 2026-12-11). The repeats
 * this set catches are recent posts asked for again, which the newest ~700
 * cover; older ones fall back to the rings. */
#define XI_IDSET_MAX_RAM  1024u
#define XI_IDSET_MAX_PS   131072u
/* A sealed segment's .t3 carries its records' id hashes after the offsets,
 * behind this word; a .t3 without it (written before 2026-12-11) is the
 * offsets alone, and is walked and written again when the set is filled. */
#define XI_T3_IDS_MAGIC   0x53444958u   /* "XIDS" */
#define XI_AUTH_MAX     64   /* authors of held mail whose identity is kept */
#define XI_LEFT_RATE_N   16   /* authors whose deposits today are counted */
#define XI_LEFT_PER_DAY  20   /* first-hand messages one author leaves a day */
#define XI_DEFAULT_LIMIT  64
/* Recent segments cached in RAM. The zone file is the real map — an index that
 * kept every segment in memory would cost 384 KB on a full card, which is the
 * whole SRAM budget. */
#define XI_SEG_CACHE      8

/* ── Getting off the radio's back ───────────────────────────────────────── */

/*
 * The card is not allowed on the receive path.
 *
 * A record is 320 bytes and an fsync, and this firmware's own notes say why
 * that matters: "the SDMMC bus desensitises the 2.4 GHz radio". Writing one per
 * heard packet, from the NimBLE host task, cost the WiFi station its ability to
 * transmit — associated, but `wifi:m f null`, DNS timing out, 0 of 90 pings
 * answered. With the writes removed the same firmware never dropped one.
 *
 * So xprsindex_add() still does all the DECIDING on the caller's thread — parse,
 * type, identifier, duplicate — and then hands the finished 320-byte record to a
 * ring that a low-priority task drains. The radio path touches no card, and the
 * writer syncs once per batch instead of once per packet.
 */
/* Records buffered before the writer runs. 8 x 320 B where the board has no
 * PSRAM, because the HTTP handlers need that allocation more. Where it does,
 * the store is allocated there and the queue is deeper: a T-Deck's writer can
 * be seconds into one flash sync, and eight slots dropped 141 records in
 * three and a half minutes on X3HW9U while the bench talked. */
#if defined(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY) && \
    CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
#define XI_QUEUE_LEN  32
#else
#define XI_QUEUE_LEN  8
#endif

/*
 * How often the card is allowed to be busy at all.
 *
 * Measured on the T-Dongle: with the SD store active the WiFi station stays
 * associated and cannot transmit — `wifi:m f null`, DNS timing out, 1 of 95
 * pings answered. The same firmware with FEATURE_SDCARD=0 and BLE still running
 * answered 159 of 162. The SDMMC bus desensitises the 2.4 GHz radio, which this
 * firmware already knew (see the mount in main.cpp) and which the index made
 * continuous by writing a record per heard packet.
 *
 * A burst every few seconds is fine; a trickle is not. Records wait in RAM and
 * go down together, leaving the bus quiet in between.
 */
/*
 * How often the writer is allowed to touch the card.
 *
 * Two separate things go wrong when it is too eager. It used to write a record
 * per heard packet from the receive path, on core 0 where the radios live, and
 * the WiFi station could not transmit at all (1 of 96 pings). Moving the writes
 * to a task pinned to core 1 fixed that (178 of 182) — but a writer that then
 * wakes ten times a second keeps the FATFS layer busy, and every other reader of
 * the card, including the unrelated APRS archive endpoints, waits behind it.
 *
 * So: records wait in RAM and go down in one burst every couple of seconds,
 * leaving the card free the rest of the time.
 */
#define XI_DRAIN_EVERY_MS  2000
/* Type-tail entries held before they are written (xi_tail_close): a writer
 * pass is rarely more than the queue. */
#define XI_TPEND_N  64
/* The longest a written record that is not mail waits for xi_sync_card. */
#define XI_SYNC_EVERY_US  (15 * 1000 * 1000)
/* ...except while there is housekeeping under way (a retirement, a clear,
 * the first count of the kinds): then slice after slice, the queue drained
 * before each. */
#define XI_BUSY_EVERY_MS   20
#define XI_CALM_EVERY_MS   200   /* between slices of a retirement that can wait */

/* ── On-disk shapes ─────────────────────────────────────────────────────── */

/* A record as the store handles it in RAM (the write queue, a read), and the
 * layout of the old fixed segments, which held exactly this: 320 bytes
 * whatever the packet's length. An XPRS packet is at most 250 bytes and most
 * are much shorter, so most of every slot was padding. */
typedef struct __attribute__((packed)) {
    uint32_t index;
    uint32_t ts;
    int8_t   rssi;
    uint8_t  flags;
    uint8_t  type;
    uint8_t  bearer;   /* xprsidx_bearer_t; 0 in records from before it */
    uint16_t len;
    char     id[8];
    char     from[XPRSIDX_CALL_LEN];
    char     to[XPRSIDX_CALL_LEN];
    char     wire[XPRSIDX_WIRE_MAX + 1];
    uint8_t  _pad2[15];
} xi_rec_t;
_Static_assert(sizeof(xi_rec_t) == 320, "record must be 320 bytes");

/*
 * The segment format records are written in now: v3, append-only.
 *
 *   seg_<first>.v3   [0, 8)   xi_seghdr_t, version 3
 *                    [8, ...) records, appended in the order they are written
 *   seg_<first>.t3   slots x uint32: where each slot's record starts, 0 = none
 *                    then XI_T3_IDS_MAGIC and slots x uint32: each slot's id
 *                    hash, 0 = none (the id set's; absent before 2026-12-11)
 *
 * Nothing in a .v3 is ever written anywhere but at its end. LittleFS keeps a
 * file as a chain whose blocks point back at the ones before, so a write near
 * the front rewrites every block after it: v2's table at the front of the
 * file, rewritten for each record, would have cost the whole segment per
 * packet. The table lives in RAM while the segment is written (st->atab), is
 * rebuilt from the records themselves when the store opens (each names its
 * index and carries a CRC, so a power cut leaves a tail that is simply not
 * read), and goes down beside the segment, whole, once, when it is sealed.
 * A sealed segment whose .t3 is missing or short is walked again the same
 * way and its .t3 written then.
 *
 * Segments of the older formats below stay readable and are never written:
 *
 * v2 (.v2):
 *   [0, 8)                 xi_seghdr_t: magic, version, slots in this segment
 *   [8, 8 + 4 * slots)     one uint32 per slot: where its record starts, 0 = none
 *   [8 + 4 * slots, ...)   records, appended in the order they are written
 *
 * A record is xi_vhdr_t followed by `len` bytes of wire, no padding and no
 * terminator: the same metadata as before, and only the bytes the packet has.
 *
 * The offset table is written out in full, zeroed, when the segment is
 * created. A slot that was never written then reads as 0 rather than as
 * whatever the cluster held before (docs/esp32.md, "a slot that was never
 * written is not zeroes"), and every later write lands inside the file or at
 * its end, never past it.
 *
 * Which bytes are a record is decided by the record, not by the table: magic,
 * its own index, a length in range and a CRC over header and wire. A table
 * entry that a power cut left pointing at nothing, or at bytes the next
 * append wrote over, fails that test and reads as a hole.
 */
#define XI_SEG_MAGIC   0x32564958u   /* "XIV2" */
#define XI_REC_MAGIC   0xA7u

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;     /* 2 */
    uint16_t slots;       /* records this segment numbers */
} xi_seghdr_t;
_Static_assert(sizeof(xi_seghdr_t) == 8, "segment header must be 8 bytes");

typedef struct __attribute__((packed)) {
    uint8_t  magic;
    uint8_t  flags;
    uint8_t  type;
    uint8_t  bearer;
    uint32_t index;
    uint32_t ts;
    int8_t   rssi;
    uint8_t  len;         /* bytes of wire that follow; at most 250 */
    uint16_t crc;         /* CRC-16/CCITT over this header (crc 0) and the wire */
    char     id[8];
    char     from[XPRSIDX_CALL_LEN];
    char     to[XPRSIDX_CALL_LEN];
} xi_vhdr_t;
_Static_assert(sizeof(xi_vhdr_t) == 56, "record header must be 56 bytes");
_Static_assert(XPRSIDX_WIRE_MAX <= 255, "a record length is one byte");

typedef struct __attribute__((packed)) {
    uint32_t first_index;
    uint32_t min_ts;
    uint32_t max_ts;
    uint32_t type_mask;
} xi_zone_t;
_Static_assert(sizeof(xi_zone_t) == 16, "zone entry must be 16 bytes");

struct xprsidx_s {
    /* Shutdown handshake: close() raises `closing`, the writer task sees it,
     * marks `writer_gone` and deletes itself; only then may the store be
     * freed. Without this a close was a use-after-free the moment the writer
     * woke -- a PANIC the M5Stack's archive wipe found. */
    volatile bool closing;
    volatile bool writer_gone;
    char     dir[64];
    bool     ready;
    char     epoch;
    uint32_t next_index;      /* index the next record will take */
    uint32_t written_end;     /* one past the highest index ON THE CARD */
    uint32_t count;
    uint32_t nseg;
    /* Slots per segment. Fixed for the life of a store: a record's segment
     * is index / recs, so it is read from the segments already on the volume
     * and only a new store takes what the board asked for. */
    uint32_t recs;
    /* Indices below this live in old fixed-format (.bin) segments; 0 when
     * there are none. Everything at or above it is the current format. */
    uint32_t legacy_end;
    uint32_t legacy_holes;    /* unfilled indices below legacy_end */
    /* Indices from legacy_end below this live in .v2 segments, whose table
     * sits at the front of the file; read, never written again (0: none). */
    uint32_t v2_end;
    uint32_t v2_holes;        /* unfilled indices of the newest .v2 */
    bool     lora_local;      /* [lora] local: LoRa counts as local too */
    /* The active .v3 segment's slot -> offset table. Only ever in RAM: the
     * segment is append-only, and the table is rebuilt from its records at
     * open and written beside it (.t3) once, when the segment is sealed. */
    uint32_t *atab;
    /* The read cursor's table, for the sealed .v3 segment it holds open. */
    uint32_t *rtab;
    /* The active segment's slot -> id hash (0 = none), beside atab: what the
     * id set is refilled from, and what its .t3 carries once sealed. */
    uint32_t *aids;
    /* Every id held (see XI_IDSET_MAX_RAM); NULL: the rings alone. */
    uint32_t *idset;
    uint32_t idset_cap, idset_n;
    bool     idset_full;      /* at its largest and full: refilled by the writer */
    bool     idset_said;      /* said once that it could not grow */
    uint32_t held_again;      /* refused: already held, past both rings */
    uint64_t used_bytes;      /* every segment file, as the volume counts it */
    FILE    *active_fp;
    uint32_t active_first;
    uint32_t active_end;      /* where the active segment's next record goes */
    FILE    *read_fp;         /* scan cursor: one closed segment, held open */
    uint32_t read_first;
    uint32_t read_size;       /* that segment's size when it was opened */
    bool     read_missing;    /* read_first would not open: do not ask again */
    /* Type-tail entries not yet on the card, in the order written (see
     * xi_tail_close). */
    uint32_t tpend_idx[XI_TPEND_N];
    uint8_t  tpend_type[XI_TPEND_N];
    uint16_t tpend_n;
    uint32_t unsynced;        /* records written since the last xi_sync_card */
    int64_t  synced_us;       /* when that was */
    bool     sync_now;        /* mail among them: no waiting */
    uint32_t tail_warned;     /* bit per type already complained about */
    xi_zone_t active_zone;    /* the active segment's entry, in RAM */
    uint32_t active_zone_no;
    bool     zone_dirty;
    uint32_t since_flush;     /* adds since the zone entry last hit the card */
    uint32_t dedup[XI_DEDUP_RING];
    uint32_t mail_seen[XI_MAIL_RING];
    int      mail_pos;
    /* The meeting point (xi_census_step): who wrote the mail held here,
     * so their identity is kept with it, how much was left first-hand, and
     * how much each author left today. */
    uint32_t mail_auth[XI_AUTH_MAX];
    int      mail_auth_n;
    uint32_t left_n;
    /* The last letter filed as left here, until the caller takes it
     * (xprsindex_left_take): who wrote it, its identifier and the bearer. */
    char     left_id[XPRSIDX_ID_LEN];
    char     left_from[XPRSIDX_CALL_LEN];
    uint8_t  left_bearer;
    struct { uint32_t who, day; uint16_t n; } left_rate[XI_LEFT_RATE_N];
    int      dedup_pos;
    /* Presence repeats: same words, new timestamp. See xi_presence_hash. */
    uint32_t pres[XI_PRESENCE_RING];
    int      pres_pos;
    xprsidx_gate_fn gate;           /* "the radio is idle" — may be NULL */
    xprsidx_verify_cb_t verify;     /* section 9.1, run on the writer task */
    uint32_t verified, unverified, forged;
    uint32_t skipped;               /* not kept: a small store's rank 2 (xi_rank) */
    volatile bool paused;           /* a reader owns the card right now */
    xi_rec_t queue[XI_QUEUE_LEN];   /* decided, not yet on the card */
#ifndef XPRSIDX_HOST_TEST
    TaskHandle_t writer;            /* woken early when the ring fills */
#endif
    int      q_head, q_count;
    uint32_t q_dropped;
    /* XPRS.md 36.11: the retention classes. own[] is this station's base
     * callsign; decl[] the callsigns whose t:mailbox hold: named it. */
    /* 10.7 epoch anchors: when each (station, boot) was first heard. */
    struct {
        char     call[XPRSIDX_CALL_LEN];
        uint32_t boot;
        uint32_t started;        /* wall clock at which that boot began */
    } anchor[XI_ANCHOR_MAX];

    char     own[XPRSIDX_CALL_LEN];
    /* Verified t:mailbox declarations (9.12, 9.12.1, 9.12.2): who declared,
     * the packet's identifier (a cancellation names it), where this station
     * stands in the hold: list (-1: not named -- kept for routing, 12.8.1),
     * the list itself, and the window. Recorded only after the signature
     * held: an unverifiable declaration is a request to misroute somebody's
     * mail, and the old table took it on the add path, before the verifier. */
    struct {
        char     from[XPRSIDX_CALL_LEN];
        char     id[XPRSIDX_ID_LEN];
        int8_t   pos;
        char     hold[40];
        uint32_t since, until, ts;
    } decl[XPRSIDX_DECL_MAX];
    int      decl_n;
    bool     decl_dirty;            /* persisted by the writer task */
    /* The visitors served (12.8.3 step zero): callsign, first and last seen. */
    struct {
        char     call[XPRSIDX_CALL_LEN];
        uint32_t since, last;
    } served[XPRSIDX_SERVED_MAX];
    int      served_n;
    bool     served_dirty;
    /* Regulars: callsign, distinct days heard, and the last day counted, so a
     * station heard twice in one afternoon scores one day and not two. */
    struct {
        char     call[XPRSIDX_CALL_LEN];
        uint16_t days;
        uint32_t last_day;
    } reg[XPRSIDX_REG_MAX];
    int      reg_n;
    bool     reg_dirty;
    uint64_t max_bytes;             /* 0 = no cap */
    /* The owners (xprsindex_set_mine), and a clear of other people's
     * records in progress: every segment below purge_upto is retired, once
     * the records numbered before the clear (below purge_wait) are written. */
    bool   (*mine)(const char *from);
    uint32_t purge_upto, purge_wait;
    bool     trim;      /* the budget was lowered: evict without waiting for a write */
    /* The owner's kinds counted as the store changes (xi_kc_*), indexed by
     * XI_K_*; and the walk that counts what was there before. */
    uint32_t kc_n[4];
    uint64_t kc_b[4];
    uint32_t kc_cursor, kc_end;
    uint32_t kc_skip_lo, kc_skip_hi;   /* stepped over by the walk: not counted */
    bool     kc_valid, kc_dirty;
    bool     kc_go;         /* the owners are known (xprsindex_set_mine): walk */
    uint32_t kc_saved_ms;   /* when kinds.txt was last written */
    bool     busy;          /* the writer has housekeeping left */
    /* The segment being retired, a slice at a time (xi_evict_step). */
    struct {
        bool     on, purge, tight, readable, room_c2;
        int      pass, carried;
        uint32_t first, seg_end, i, seg_size, now;
        uint32_t c2_seen, c2_skip, c2_at;
    } ev;
    /* The type tails losing what an eviction left dead, a slice at a time
     * (xi_trim_step): the tail in hand, and how far it was read. */
    struct {
        bool     on, copying;
        int      type;
        uint32_t i, dead, kept;
    } tt;
    /* The count of the letters held when the store opened (xi_census_step):
     * entries of the message tail still to look at, and how many more may be. */
    struct { bool on; uint32_t left, budget; } cn;
    /* The XDIR1 directory (36.9), kept rather than recomputed. Rebuilding it
     * means reading every record in the store: on the dongle's filled card
     * that is ~800k reads and 256 MB off the SD, holding this store's lock
     * throughout, and the announce path asked for it on a ten-minute clock.
     * Appends fold into it in place; only an eviction can remove a callsign
     * entirely, so only an eviction drops it back to a rebuild. */
    xprsidx_dir_entry_t dircache[XI_DIR_MAX];
    int      dir_n;
    bool     dir_valid;
    uint32_t oldest_first;          /* first index of the oldest segment */
    uint32_t newest_ts;             /* the newest stored packet's own ts: */
    uint32_t boot_newest_ts;        /* newest_ts as it was at open() */
#ifndef XPRSIDX_HOST_TEST
    SemaphoreHandle_t lock;
    const char *lock_by;            /* XI_LOCK: the function holding it */
    int64_t     lock_at;
#endif
};

/* ── Type vocabulary ────────────────────────────────────────────────────── */

static const char *const XI_TYPE_NAME[XI_T__COUNT] = {
    "message", "observation", "receipt", "reaction",
    "request", "identity", "track", "sos",
    "warning", "info", "challenge", "response",
    "blog", "passage", "event", "offer",
    "need", "channel", "mailbox", "service",
    "command", "result", "moderate", "status",
    "place", "poll", "file", "report",
    "ping", "pong",
    "other",
};

const char *xprsidx_type_name(int code)
{
    if (code < 0 || code >= XI_T__COUNT) return "other";
    return XI_TYPE_NAME[code];
}

int xprsidx_type_code(const char *name)
{
    if (!name || !*name) return XI_T_OTHER;
    for (int i = 0; i < XI_T__COUNT; i++) {
        if (strcmp(name, XI_TYPE_NAME[i]) == 0) return i;
    }
    return XI_T_OTHER;
}

uint32_t xprsidx_type_mask(const char *csv)
{
    if (!csv || !*csv) return 0;
    uint32_t mask = 0;
    const char *p = csv;
    while (*p) {
        char name[16];
        int n = 0;
        while (*p && *p != ',' && n < (int)sizeof name - 1) name[n++] = *p++;
        name[n] = '\0';
        while (*p == ',') p++;
        if (n) mask |= 1u << xprsidx_type_code(name);
    }
    return mask;
}

/* ── Small helpers ──────────────────────────────────────────────────────── */

static void xi_copy(char *dst, size_t cap, const char *src, int len)
{
    size_t n = 0;
    for (; src && n + 1 < cap && (len < 0 || n < (size_t)len) && src[n]; n++) {
        dst[n] = src[n];
    }
    dst[n] = '\0';
}

static bool xi_base_eq(const char *a, const char *b);   /* below, with the declarations */
static int xi_served_slot(const xprsidx_t *st, const char *call);
static bool xi_ieq(const char *a, const char *b)
{
    if (!a || !b) return false;
    for (; *a && *b; a++, b++) {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - 32);
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - 32);
        if (ca != cb) return false;
    }
    return *a == *b;
}

/* The format of the segment starting at [first]: by where it falls, since
 * every format change starts at a segment boundary. */
enum { XI_FMT_BIN = 1, XI_FMT_V2 = 2, XI_FMT_V3 = 3 };
static int xi_fmt(const xprsidx_t *st, uint32_t first)
{
    if (first < st->legacy_end) return XI_FMT_BIN;
    if (first < st->v2_end) return XI_FMT_V2;
    return XI_FMT_V3;
}

static void xi_seg_path(const xprsidx_t *st, char *out, size_t cap, uint32_t first)
{
    int f = xi_fmt(st, first);
    snprintf(out, cap, "%s/seg_%010u.%s", st->dir, (unsigned)first,
             f == XI_FMT_BIN ? "bin" : f == XI_FMT_V2 ? "v2" : "v3");
}

/* The table of a sealed .v3 segment. */
static void xi_tab_path(const xprsidx_t *st, char *out, size_t cap, uint32_t first)
{
    snprintf(out, cap, "%s/seg_%010u.t3", st->dir, (unsigned)first);
}

/* Bytes before the first record of a .v2 segment (header and table). */
static uint32_t xi_hdr_bytes(const xprsidx_t *st)
{
    return (uint32_t)sizeof(xi_seghdr_t) + st->recs * 4u;
}

/* A file's size, by stat() and never by ftell(): after SEEK_END, ftell()
 * returns -1 on this FatFs mount (docs/esp32.md, "The SD card"). */
static uint32_t xi_file_size(const char *path)
{
    struct stat sb;
    if (stat(path, &sb) != 0 || sb.st_size < 0) return 0;
    return (uint32_t)sb.st_size;
}

/* An open file's size, from its descriptor: lseek(SEEK_END) on the fd, never
 * the stream's fseek/ftell (FatFs, above) and never stat() by name. On the
 * LittleFS of a board without a card, stat() and the fstat() behind
 * fseek(SEEK_END) look the path up again in a directory of hundreds of files:
 * 55 ms each, and a 40-row query made about twenty of them, a second under
 * the store's lock (C3, 2026-12-19). Both VFS drivers answer lseek from the
 * handle. The stream's position is stale afterwards: every reader here seeks
 * (fseek SEEK_SET) before it reads. */
static uint32_t xi_fp_size(FILE *f)
{
    off_t end = f ? lseek(fileno(f), 0, SEEK_END) : -1;
    return end < 0 ? 0 : (uint32_t)end;
}

/* CRC-16/CCITT-FALSE. A bit at a time: a record is ~300 bytes and this runs
 * on the writer task and the readers, never on a radio's thread. */
static uint16_t xi_crc16(uint16_t crc, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    while (n--) {
        crc ^= (uint16_t)(*p++ << 8);
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

static uint16_t xi_vhdr_crc(const xi_vhdr_t *h, const char *wire)
{
    xi_vhdr_t c = *h;
    c.crc = 0;
    uint16_t crc = xi_crc16(0xFFFF, &c, sizeof c);
    return xi_crc16(crc, wire, h->len);
}
static void xi_zone_path(const xprsidx_t *st, char *out, size_t cap)
{
    snprintf(out, cap, "%s/zone.idx", st->dir);
}
static void xi_type_path(const xprsidx_t *st, char *out, size_t cap, int type)
{
    snprintf(out, cap, "%s/t/%02d.idx", st->dir, type);
}
/* A type tail being written again without its dead entries (xi_trim_step). */
static void xi_type_new_path(const xprsidx_t *st, char *out, size_t cap, int type)
{
    snprintf(out, cap, "%s/t/%02d.new", st->dir, type);
}

/* `ts:` is `YYYY-MM-DD_hh:mm:ss` (section 4.3). Converted to epoch seconds so a
 * range is an integer comparison rather than string work on every record. */
static uint32_t xi_ts_to_epoch(const char *v, int vlen)
{
    if (!v || vlen < 19) return 0;
    int Y = 0, M = 0, D = 0, h = 0, m = 0, s = 0;
    if (sscanf(v, "%4d-%2d-%2d_%2d:%2d:%2d", &Y, &M, &D, &h, &m, &s) != 6) return 0;
    if (Y < 1970 || M < 1 || M > 12 || D < 1 || D > 31) return 0;
    static const int cum[12] = {0,31,59,90,120,151,181,212,243,273,304,334};
    long days = (long)(Y - 1970) * 365 + ((Y - 1969) / 4) + cum[M - 1] + (D - 1);
    if (M > 2 && ((Y % 4 == 0 && Y % 100 != 0) || Y % 400 == 0)) days++;
    return (uint32_t)(days * 86400L + h * 3600 + m * 60 + s);
}

uint32_t xprsindex_ts_to_epoch(const char *ts, int len)
{
    return xi_ts_to_epoch(ts, len);
}

static uint32_t xi_id_hash(const char id[XPRSIDX_ID_LEN])
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < XPRSIDX_ID_LEN && id[i]; i++) {
        h ^= (uint8_t)id[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

/* Open a file the store needs, giving a descriptor back if the pool is out.
 *
 * The card is mounted with a handful of handles -- three on the T-Dongle,
 * because CONFIG_FATFS_SECTOR_4096 and PER_FILE_CACHE make every open FILE
 * cost 4 KB of heap on a board that has about fourteen. The store holds the
 * active segment, a tail, and a CACHED read handle; when an auxiliary file
 * (the zone map, the declarations, the regulars) then wants the fourth, the
 * open fails and something the station needs goes silently unwritten.
 *
 * The read handle is only ever a cache -- it saves a re-open on the next
 * query and holds no state -- so it is the one to give up. Closing it costs
 * one fopen later; not writing the zone map costs newest_ts across the next
 * reboot, and with it catch-up (36.10). */
static void xi_read_close(xprsidx_t *st);
static void xi_tail_close(xprsidx_t *st);

static FILE *xi_fopen_pressed(xprsidx_t *st, const char *path, const char *mode)
{
    FILE *f = fopen(path, mode);
    if (f || (errno != EMFILE && errno != ENFILE)) return f;
    if (st->read_fp) {
        xi_read_close(st);
        f = fopen(path, mode);
        if (f) return f;
    }
    return f;
}

/* ── Zone map ───────────────────────────────────────────────────────────── */

static bool xi_zone_read(const xprsidx_t *st, uint32_t n, xi_zone_t *out)
{
    char path[96];
    xi_zone_path(st, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool ok = fseek(f, (long)n * (long)sizeof(xi_zone_t), SEEK_SET) == 0 &&
              fread(out, sizeof *out, 1, f) == 1;
    fclose(f);
    return ok;
}

static void xi_zone_write(xprsidx_t *st, uint32_t n, const xi_zone_t *z)
{
    char path[96];
    xi_zone_path(st, path, sizeof path);
    FILE *f = xi_fopen_pressed(st, path, "r+b");
    if (!f) f = xi_fopen_pressed(st, path, "w+b");
    if (!f) {
        /* Say it. This is reached with active_fp still held (see
         * xi_sync_card), so a descriptor pool sized for the subsystems rather
         * than the handles leaves the zone map silently unwritten -- and
         * xprsindex_open() rebuilds newest_ts from that map, so catch-up
         * (36.10) quietly stops working across reboots. */
        XI_LOGE("zone map %s not written: %s", path, strerror(errno));
        return;
    }
    if (fseek(f, (long)n * (long)sizeof(xi_zone_t), SEEK_SET) == 0) {
        fwrite(z, sizeof *z, 1, f);
    }
    fclose(f);
}

/* Records held: the indices from the oldest segment on, less the ones the
 * newest old-format segment never filled. Records dropped after their index
 * was taken (xi_judge_rec) are subtracted as they happen, until this runs
 * again. */
static void xi_count_held(xprsidx_t *st)
{
    uint32_t n = st->next_index - st->oldest_first;
    if (st->oldest_first < st->legacy_end && n >= st->legacy_holes)
        n -= st->legacy_holes;
    if (st->oldest_first < st->v2_end && n >= st->v2_holes)
        n -= st->v2_holes;
    st->count = n;
}

/* Whether an open current-format segment was laid down with this store's
 * slot count. One that was not cannot be read with this store's table
 * offsets, and is treated as absent. */
static bool xi_seg_hdr_ok(const xprsidx_t *st, FILE *f, uint16_t version)
{
    xi_seghdr_t h;
    if (fseek(f, 0, SEEK_SET) != 0 || fread(&h, sizeof h, 1, f) != 1) return false;
    return h.magic == XI_SEG_MAGIC && h.version == version && h.slots == st->recs;
}

/* The segment a record index belongs to. */
static uint32_t xi_seg_of(const xprsidx_t *st, uint32_t index)
{
    return (index / st->recs) * st->recs;
}
static uint32_t xi_seg_no(const xprsidx_t *st, uint32_t index) { return index / st->recs; }

/* How many records may go by before the active segment's zone entry is put on
 * the card. Losing it to a power cut costs nothing — it is rebuilt from the
 * segment on the next open — so this is a write-amplification knob, not a
 * durability one. */
#define XI_ZONE_FLUSH_EVERY  64

/* Put the in-RAM entry on the card if it has moved on. */
static void xi_zone_flush(xprsidx_t *st)
{
    if (!st->zone_dirty) return;
    xi_zone_write(st, st->active_zone_no, &st->active_zone);
    st->zone_dirty = false;
    st->since_flush = 0;
}

/* Fold one record into its segment's zone entry, in RAM. Reading and writing
 * zone.idx for every packet was two file opens per record, on a mount where an
 * open is about 10 ms; the entry only has to be correct when somebody reads it,
 * and every reader goes through xi_zone_flush() first. */
static void xi_zone_touch(xprsidx_t *st, const xi_rec_t *r)
{
    uint32_t n = xi_seg_no(st, r->index);
    if (!st->zone_dirty && st->active_zone.first_index != xi_seg_of(st, r->index)) {
        /* First touch of this segment in this session: take whatever the card
         * already holds so a reopened segment keeps its earlier window. */
        if (!xi_zone_read(st, n, &st->active_zone) ||
            st->active_zone.first_index != xi_seg_of(st, r->index)) {
            st->active_zone.first_index = xi_seg_of(st, r->index);
            st->active_zone.min_ts   = r->ts;
            st->active_zone.max_ts   = r->ts;
            st->active_zone.type_mask = 0;
        }
        st->active_zone_no = n;
    } else if (n != st->active_zone_no) {
        xi_zone_flush(st);                       /* the segment rolled */
        if (!xi_zone_read(st, n, &st->active_zone) ||
            st->active_zone.first_index != xi_seg_of(st, r->index)) {
            st->active_zone.first_index = xi_seg_of(st, r->index);
            st->active_zone.min_ts   = r->ts;
            st->active_zone.max_ts   = r->ts;
            st->active_zone.type_mask = 0;
        }
        st->active_zone_no = n;
    }

    if (r->ts) {
        if (!st->active_zone.min_ts || r->ts < st->active_zone.min_ts)
            st->active_zone.min_ts = r->ts;
        if (r->ts > st->active_zone.max_ts) st->active_zone.max_ts = r->ts;
    }
    if (r->type < 32) st->active_zone.type_mask |= (1u << r->type);
    st->zone_dirty = true;
    if (++st->since_flush >= XI_ZONE_FLUSH_EVERY) xi_zone_flush(st);
}

/* ── Type tails ─────────────────────────────────────────────────────────── */

/* The type tails are written a writer pass at a time, not a record at a
 * time. One file stayed open and was closed at every change of type, and
 * mixed traffic changes type at almost every record: on a board's own flash,
 * where the files share one sector buffer, each close wrote the directory
 * entry and the FAT, and a record cost 230 to 670 ms of the store's lock
 * (C3, 2026-12-10). Now each type's entries go down with one open and one
 * close per pass. Every reader comes through xi_sync, which calls this, so a
 * query never misses what is still pending. */
static void xi_tail_close(xprsidx_t *st)
{
    for (uint16_t i = 0; i < st->tpend_n; i++) {
        const uint8_t type = st->tpend_type[i];
        if (type == 0xFF) continue;                  /* written with an earlier type */
        char path[96];
        xi_type_path(st, path, sizeof path, type);
        FILE *f = fopen(path, "ab");
        if (!f) {
            /* Loud, and only once per type: a tail that never opens means
             * "the most recent N of this type" silently answers nothing, and
             * the store looks healthy while it does. */
            if (!(st->tail_warned & (1u << (type & 31)))) {
                st->tail_warned |= (1u << (type & 31));
                XI_LOGW("cannot open %s (errno %d) — recent-%s queries will be "
                        "empty until the index is rebuilt", path, errno,
                        xprsidx_type_name(type));
            }
        }
        for (uint16_t j = i; j < st->tpend_n; j++) {
            if (st->tpend_type[j] != type) continue;
            if (f) fwrite(&st->tpend_idx[j], sizeof st->tpend_idx[j], 1, f);
            st->tpend_type[j] = 0xFF;
        }
        if (f) fclose(f);
    }
    st->tpend_n = 0;
}

static void xi_type_append(xprsidx_t *st, int type, uint32_t index)
{
    /* See the reader: 0 cannot be told from a hole, so it is never stored. */
    if (index == 0 || type < 0 || type > 254) return;
    if (st->tpend_n >= XI_TPEND_N) xi_tail_close(st);
    st->tpend_idx[st->tpend_n] = index;
    st->tpend_type[st->tpend_n] = (uint8_t)type;
    st->tpend_n++;
}

/* Newest-last, so the most recent N are the last N entries. */
/* Read a window of the tail, [skip_end] entries back from the end. Newest last,
 * as stored. Returns how many were read. */
static uint32_t xi_type_tail(const xprsidx_t *st, int type, uint32_t skip_end,
                             uint32_t want, uint32_t *out, uint32_t cap)
{
    char path[96];
    xi_type_path(st, path, sizeof path, type);
    FILE *f = fopen(path, "rb");
    uint32_t got = 0;
    if (f) {
        uint32_t have = xi_fp_size(f) / (uint32_t)sizeof(uint32_t);
        if (skip_end < have) {
            uint32_t avail = have - skip_end;
            uint32_t take = want < avail ? want : avail;
            if (take > cap) take = cap;
            if (take && fseek(f, (long)(avail - take) * (long)sizeof(uint32_t),
                              SEEK_SET) == 0)
                got = (uint32_t)fread(out, sizeof(uint32_t), take, f);
        }
        fclose(f);
    }
    return got;
}

/*
 * The window a query reads a tail through after its first one.
 *
 * Every window is an open of the tail file, and on the LittleFS of a board
 * without a card an open is a directory lookup: 15 ms. The windows were 16
 * and 32 entries on the HTTP task's stack, so a 120-row chat ask opened the
 * same tail eight times (C3, 2026-12-19). The first window stays small (a
 * query for the last four warnings reads one), and the next ones go through
 * this heap window, sized so a chat page is one more open. Not kept open
 * between windows: a card board allows three to six open files in all, and
 * the writer and the scan cursor hold two. No heap: the small window still
 * works, at the old cost.
 */
#define XI_TAIL_BIG 128
typedef struct { uint32_t *buf; uint32_t cap; uint32_t *big; } xi_tail_win_t;

static void xi_tail_win_init(xi_tail_win_t *w, uint32_t *small, uint32_t cap)
{
    w->buf = small;
    w->cap = cap;
    w->big = NULL;
}

/* Called after a window was used: the next one is the big one, if there is
 * room for it. */
static void xi_tail_win_grow(xi_tail_win_t *w)
{
    if (w->big) return;
    w->big = (uint32_t *)malloc(XI_TAIL_BIG * sizeof(uint32_t));
    if (w->big) { w->buf = w->big; w->cap = XI_TAIL_BIG; }
}

static void xi_tail_win_free(xi_tail_win_t *w)
{
    free(w->big);
    w->big = NULL;
}

static bool xi_write_rec(xprsidx_t *st, const xi_rec_t *rec);
static void xi_decl_load(xprsidx_t *st);
static void xi_decl_save(xprsidx_t *st);
static void xi_served_load(xprsidx_t *st);
static void xi_served_save(xprsidx_t *st);
static void xi_reg_load(xprsidx_t *st);
static void xi_reg_save(xprsidx_t *st);
static bool xi_evict_locked(xprsidx_t *st);
static void xi_kc_load(xprsidx_t *st);   /* with the owner's kinds, below */
#ifdef XPRSIDX_HOST_TEST
extern uint32_t xprsindex_test_slice;
#endif
static void xi_census_begin(xprsidx_t *st);
static void xi_census_step(xprsidx_t *st);
static bool xi_left_admit(xprsidx_t *st, const char *from, uint32_t now);
/* Written about now, by this station's clock: the year a letter waits is
 * counted from its own date, so one dated long ago (a replay, a device with
 * a wrong clock) is ordinary custody mail and not promised a year it has
 * already used up. A station with no clock cannot tell and takes it. */
static bool xi_left_fresh(uint32_t ts, uint32_t now)
{
    if (!now || !ts) return true;
    return ts + 86400u >= now && ts <= now + 86400u;
}
static void xi_tails_trim(xprsidx_t *st);
static void xi_tails_adopt(xprsidx_t *st);
static void xi_dir_put(xprsidx_dir_entry_t *out, int *n, int max,
                       const char *call, uint32_t ts);
static void xi_sync_card(xprsidx_t *st);
#ifndef XPRSIDX_HOST_TEST
/* The index writer's stack. A board overrides it with
 * -DXPRS_STACK_IDXWR=<bytes> in its build_flags, sized from `cfg tasks`
 * (stack_unused under load) with a quarter left over; every other board
 * keeps this default. */
#ifndef XPRS_STACK_IDXWR
#define XPRS_STACK_IDXWR 8192
#endif

static void xi_writer_task(void *arg);
#endif
#ifdef XPRSIDX_HOST_TEST
/* No writer task on the host, so the record goes down immediately and the
 * behaviour a test sees matches the device's once its queue has drained. */
static bool xi_write_rec_fwd(xprsidx_t *st, const xi_rec_t *r)
{
    bool ok = xi_write_rec(st, r);
    xi_sync_card(st);
    return ok;
}
#endif

/* ── Records ────────────────────────────────────────────────────────────── */

static bool xi_slot_used(const xi_rec_t *r);

/*
 * Is this slot the record it should be, or is it a hole?
 *
 * A slot that was never written is not zeroes. Seeking past the end of a
 * segment and writing extends the file, and the skipped bytes are whatever
 * the newly allocated cluster held before it was freed -- on this card, most
 * often the rotated log file. `len != 0` was the whole test, and old log text
 * satisfies it: a T-Deck on the bench served records whose from: was a piece
 * of an ESP log line, which is how this was found.
 *
 * A record states its own index, so the slot can be asked whether it is the
 * one being read. Stale bytes do not answer to that, and a hole is skipped
 * by every caller here -- they all `continue` on a false.
 */
static bool xi_rec_is(const xi_rec_t *r, uint32_t index)
{
    return xi_slot_used(r) && r->index == index;
}

/*
 * Does this slot hold anything at all?
 *
 * Weaker than xi_rec_is on purpose, and used for one thing: finding where a
 * segment ends. A slot that fails the strict test is still a slot something
 * was written into, and treating it as the end of the file would put
 * next_index back over records that are really there -- the next packet
 * would then overwrite them. Measured: a card holding 739 records reopened
 * as 0 and started again from the front.
 */
static bool xi_slot_used(const xi_rec_t *r)
{
    return r->len > 0 && r->len <= XPRSIDX_WIRE_MAX;
}

/*
 * Read slot [index] of an open segment of [size] bytes into [out].
 *
 * Every offset is checked against [size] before the stream is asked for it:
 * on this VFS a read past the end leaves the handle in error for good
 * (docs/esp32.md, "do not probe for the end by reading past it"), and the
 * handle is either the writer's or the scan cursor every later read uses.
 */
static bool xi_load(const xprsidx_t *st, FILE *f, uint32_t size, int fmt,
                    const uint32_t *tab, uint32_t index, xi_rec_t *out)
{
    uint32_t slot = index % st->recs;
    if (fmt == XI_FMT_BIN) {
        uint32_t off = slot * (uint32_t)sizeof(xi_rec_t);
        if (off + sizeof *out > size) return false;
        bool ok = fseek(f, (long)off, SEEK_SET) == 0 &&
                  fread(out, sizeof *out, 1, f) == 1;
        return ok && xi_rec_is(out, index);
    }

    uint32_t off = 0;
    if (fmt == XI_FMT_V2) {
        uint32_t at = (uint32_t)sizeof(xi_seghdr_t) + slot * 4u;
        if (at + 4u > size) return false;
        if (fseek(f, (long)at, SEEK_SET) != 0 || fread(&off, 4, 1, f) != 1) return false;
        if (off < xi_hdr_bytes(st)) return false;
    } else {
        if (!tab) return false;
        off = tab[slot];
        if (off < sizeof(xi_seghdr_t)) return false;
    }
    if (off + sizeof(xi_vhdr_t) > size) return false;

    xi_vhdr_t h;
    if (fseek(f, (long)off, SEEK_SET) != 0 || fread(&h, sizeof h, 1, f) != 1)
        return false;
    if (h.magic != XI_REC_MAGIC || h.index != index) return false;
    if (h.len == 0 || h.len > XPRSIDX_WIRE_MAX) return false;
    if (off + sizeof h + h.len > size) return false;

    memset(out, 0, sizeof *out);
    if (fread(out->wire, h.len, 1, f) != 1) return false;
    if (xi_vhdr_crc(&h, out->wire) != h.crc) return false;

    out->index  = h.index;
    out->ts     = h.ts;
    out->rssi   = h.rssi;
    out->flags  = h.flags;
    out->type   = h.type;
    out->bearer = h.bearer;
    out->len    = h.len;
    memcpy(out->id, h.id, sizeof out->id);
    memcpy(out->from, h.from, sizeof out->from);
    memcpy(out->to, h.to, sizeof out->to);
    out->id[sizeof out->id - 1] = '\0';
    out->from[sizeof out->from - 1] = '\0';
    out->to[sizeof out->to - 1] = '\0';
    return true;
}

/*
 * Walk a .v3 segment's records from the front, the way a reboot finds what
 * the last session wrote: [tab] gets each whole record's offset, the return
 * is where the last whole record ends, and *next is one past the highest
 * index seen ([first] when none). The walk stops at the first record that
 * is not whole -- wrong magic, a length out of range, bytes past the end, a
 * CRC that fails or an index outside the segment -- which is how a power cut
 * mid-append looks. What follows it is not trusted.
 */
static uint32_t xi_v3_scan(const xprsidx_t *st, FILE *f, uint32_t size,
                           uint32_t first, uint32_t *tab, uint32_t *ids,
                           uint32_t *next)
{
    if (tab) memset(tab, 0, (size_t)st->recs * 4u);
    if (ids) memset(ids, 0, (size_t)st->recs * 4u);
    uint32_t pos = (uint32_t)sizeof(xi_seghdr_t), hi = first;
    char wire[XPRSIDX_WIRE_MAX + 1];
    while (pos + sizeof(xi_vhdr_t) <= size) {
        xi_vhdr_t h;
        if (fseek(f, (long)pos, SEEK_SET) != 0 || fread(&h, sizeof h, 1, f) != 1) break;
        if (h.magic != XI_REC_MAGIC || h.len == 0 || h.len > XPRSIDX_WIRE_MAX) break;
        if (h.index < first || h.index >= first + st->recs) break;
        uint32_t n = (uint32_t)sizeof h + h.len;
        if (pos + n > size) break;
        if (fread(wire, h.len, 1, f) != 1) break;
        if (xi_vhdr_crc(&h, wire) != h.crc) break;
        if (tab) tab[h.index - first] = pos;
        if (ids) ids[h.index - first] = xi_id_hash(h.id);
        if (h.index + 1 > hi) hi = h.index + 1;
        pos += n;
    }
    if (next) *next = hi;
    return pos;
}

/* [n] uint32s, zeroed, PSRAM first; free() gives them back. */
static uint32_t *xi_u32_alloc(uint32_t n)
{
    uint32_t *p = NULL;
#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    p = heap_caps_calloc(n, 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
    if (!p) p = calloc(n, 4);
    return p;
}

/* A .t3's size: the offsets alone (before 2026-12-11), or with the ids. */
static uint32_t xi_t3_old_size(const xprsidx_t *st) { return st->recs * 4u; }
static uint32_t xi_t3_size(const xprsidx_t *st) { return st->recs * 8u + 4u; }

/* A sealed segment's table, beside it, in one whole-file write: the offsets,
 * then, when [ids] is given, the id hashes behind XI_T3_IDS_MAGIC. Synced: it
 * is what every later read of the segment goes by. */
static bool xi_tab_write(xprsidx_t *st, uint32_t first, const uint32_t *tab,
                         const uint32_t *ids)
{
    char path[96];
    xi_tab_path(st, path, sizeof path, first);
    uint32_t old = xi_file_size(path);
    FILE *f = fopen(path, "wb");
    if (!f) {
        XI_LOGE("segment table %s not written (errno %d)", path, errno);
        return false;
    }
    bool ok = fwrite(tab, 4, st->recs, f) == st->recs;
    if (ok && ids) {
        const uint32_t magic = XI_T3_IDS_MAGIC;
        ok = fwrite(&magic, 4, 1, f) == 1 && fwrite(ids, 4, st->recs, f) == st->recs;
    }
    fflush(f);
    XI_FSYNC(f);
    fclose(f);
    uint32_t now = ids ? xi_t3_size(st) : xi_t3_old_size(st);
    st->used_bytes = st->used_bytes + now > old ? st->used_bytes + now - old : 0;
    if (!ok) XI_LOGE("segment table %s short", path);
    return ok;
}

/* The table of the sealed .v3 segment open on the read cursor: from its .t3,
 * or, when that is missing or short (a power cut between sealing and the
 * table going down), by walking the segment, writing the .t3 then. */
static bool xi_tab_load(xprsidx_t *st, uint32_t first, FILE *seg, uint32_t size)
{
    if (!st->rtab) return false;
    char path[96];
    xi_tab_path(st, path, sizeof path, first);
    FILE *f = fopen(path, "rb");
    if (f) {
        uint32_t tsize = xi_fp_size(f);
        bool ok = (tsize == xi_t3_old_size(st) || tsize == xi_t3_size(st)) &&
                  fseek(f, 0, SEEK_SET) == 0 &&
                  fread(st->rtab, 4, st->recs, f) == st->recs;
        fclose(f);
        if (ok) return true;
    }
    XI_LOGW("segment %u: no table beside it; rebuilt from its records",
            (unsigned)first);
    uint32_t *ids = xi_u32_alloc(st->recs);     /* no room: offsets alone */
    (void)xi_v3_scan(st, seg, size, first, st->rtab, ids, NULL);
    (void)xi_tab_write(st, first, st->rtab, ids);
    free(ids);
    return true;
}

/* ── The ids held (XI_IDSET_MAX_RAM) ─────────────────────────────────────
 * Lock held throughout. A hash is never 0 (xi_id_hash), so 0 is an empty
 * slot. Nothing is ever taken out: a retirement fills the set again from
 * what is left (xi_idset_fill), which is a few small reads. */

#ifdef XPRSIDX_HOST_TEST
uint32_t xprsindex_host_idset_max;   /* the tests' largest set; 0: the board's */
bool xprsindex_host_idset_nomem;     /* the tests' stand-in for a full heap */
#endif

static uint32_t xi_idset_max(void)
{
#ifdef XPRSIDX_HOST_TEST
    if (xprsindex_host_idset_max) return xprsindex_host_idset_max;
#endif
#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM)) return XI_IDSET_MAX_PS;
#endif
    return XI_IDSET_MAX_RAM;
}

/* The ids a set of [cap] slots may hold: 70% of it. */
static uint32_t xi_idset_limit(uint32_t cap) { return cap / 10u * 7u; }

static bool xi_idset_ins(uint32_t *t, uint32_t cap, uint32_t h)
{
    uint32_t i = h % cap;
    while (t[i]) {
        if (t[i] == h) return false;
        i = i + 1u == cap ? 0u : i + 1u;
    }
    t[i] = h;
    return true;
}

static bool xi_idset_has(const xprsidx_t *st, uint32_t h)
{
    if (!st->idset || !h) return false;
    uint32_t i = h % st->idset_cap;
    for (uint32_t k = 0; k < st->idset_cap; k++) {
        if (!st->idset[i]) return false;
        if (st->idset[i] == h) return true;
        i = i + 1u == st->idset_cap ? 0u : i + 1u;
    }
    return false;
}

/* A table of [cap] slots (within the board's bounds), the ids moved over.
 * False when there is no memory for it: the old one stays. */
static bool xi_idset_resize(xprsidx_t *st, uint32_t cap)
{
    const uint32_t max = xi_idset_max();
    if (cap > max) cap = max;
    if (cap < XI_IDSET_MIN) cap = XI_IDSET_MIN;
    if (st->idset && cap <= st->idset_cap) return false;
#ifdef XPRSIDX_HOST_TEST
    if (xprsindex_host_idset_nomem) return false;
#endif
    uint32_t *t = xi_u32_alloc(cap);
    if (!t) return false;
    if (st->idset)
        for (uint32_t i = 0; i < st->idset_cap; i++)
            if (st->idset[i]) (void)xi_idset_ins(t, cap, st->idset[i]);
    free(st->idset);
    st->idset = t;
    st->idset_cap = cap;
    return true;
}

/* One more id held. False when the set cannot take it (at its largest, or
 * no memory to grow): the record is still stored, and the writer fills the
 * set again from the newest (xi_write_rec). */
static bool xi_idset_put(xprsidx_t *st, uint32_t h)
{
    if (!st->idset || !h || xi_idset_has(st, h)) return true;
    if (st->idset_n + 1u > xi_idset_limit(st->idset_cap) &&
        !xi_idset_resize(st, st->idset_cap * 2u)) {
        if (!st->idset_said) {
            XI_LOGW("id set full at %u ids: it keeps the newest from here",
                    (unsigned)st->idset_n);
            st->idset_said = true;
        }
        st->idset_full = true;
        return false;
    }
    if (xi_idset_ins(st->idset, st->idset_cap, h)) st->idset_n++;
    return true;
}

/* A sealed segment's ids into the set, until it holds [stop]: from its .t3,
 * or, for a .t3 from before the ids (or none) and [may_walk], by walking
 * the segment and writing its .t3 again with them. Not the read cursor's
 * table: a retirement may be reading through it. */
static void xi_idset_seg(xprsidx_t *st, uint32_t first, uint32_t stop, bool may_walk)
{
    char path[96];
    xi_tab_path(st, path, sizeof path, first);
    if (xi_file_size(path) == xi_t3_size(st)) {
        FILE *f = fopen(path, "rb");
        if (f) {
            uint32_t win[64], magic = 0;
            bool ok = fseek(f, (long)st->recs * 4L, SEEK_SET) == 0 &&
                      fread(&magic, 4, 1, f) == 1 && magic == XI_T3_IDS_MAGIC;
            for (uint32_t i = 0; ok && i < st->recs && st->idset_n < stop; i += 64) {
                uint32_t take = st->recs - i < 64 ? st->recs - i : 64;
                if (fread(win, 4, take, f) != take) { ok = false; break; }
                for (uint32_t k = 0; k < take && st->idset_n < stop; k++)
                    if (win[k]) (void)xi_idset_put(st, win[k]);
            }
            fclose(f);
            if (ok) return;
        }
    }
    if (!may_walk) return;
    char spath[96];
    xi_seg_path(st, spath, sizeof spath, first);
    uint32_t size = xi_file_size(spath);
    if (size < sizeof(xi_seghdr_t)) return;
    uint32_t *tab = xi_u32_alloc(st->recs), *ids = xi_u32_alloc(st->recs);
    FILE *f = (tab && ids) ? fopen(spath, "rb") : NULL;
    if (f && xi_seg_hdr_ok(st, f, 3)) {
        (void)xi_v3_scan(st, f, size, first, tab, ids, NULL);
        fclose(f);
        f = NULL;
        (void)xi_tab_write(st, first, tab, ids);
        XI_LOGI("segment %u: its ids written beside it", (unsigned)first);
        for (uint32_t s = 0; s < st->recs && st->idset_n < stop; s++)
            if (ids[s]) (void)xi_idset_put(st, ids[s]);
    }
    if (f) fclose(f);
    free(tab);
    free(ids);
}

/* The set again, from what the store holds now: the records waiting for the
 * card, the segment being written, then the sealed .v3 segments newest
 * first, until three quarters full, so the next records have room. Older
 * formats (.bin, .v2: SD stores from before the move) are not read for it;
 * the rings stand in for them, as they always did. */
static void xi_idset_fill(xprsidx_t *st)
{
    if (!st->idset) return;
    /* As large as what is held needs, where the board allows it. */
    uint32_t want = (st->count + st->recs) / 7u * 10u + 1u;
    if (want > st->idset_cap) (void)xi_idset_resize(st, want);
    memset(st->idset, 0, (size_t)st->idset_cap * 4u);
    st->idset_n = 0;
    st->idset_full = false;
    const uint32_t lim = xi_idset_limit(st->idset_cap);
    const uint32_t stop = lim - lim / 4u;
    for (int i = 0; i < st->q_count; i++)
        (void)xi_idset_put(st, xi_id_hash(st->queue[(st->q_head + i) % XI_QUEUE_LEN].id));
    if (st->aids)                       /* slot order is age order: newest first */
        for (uint32_t s = st->recs; s-- > 0 && st->idset_n < stop;)
            if (st->aids[s]) (void)xi_idset_put(st, st->aids[s]);
    if (!st->written_end) return;
    const uint32_t top = xi_seg_of(st, st->written_end - 1u);
    for (uint32_t f = top; st->idset_n < stop; f -= st->recs) {
        if (xi_fmt(st, f) != XI_FMT_V3) break;
        /* The newest, when it is not open, may still be written to: only
         * a table it already has is read, none is made for it. */
        if (!(st->active_fp && f == st->active_first))
            xi_idset_seg(st, f, stop, f != top);
        if (f < st->oldest_first + st->recs) break;
    }
}

static bool xi_read_rec(xprsidx_t *st, uint32_t index, xi_rec_t *out)
{
    /*
     * Never ask a stream for a slot the writer has not put there yet.
     *
     * A record is numbered when it is ACCEPTED and written seconds later by
     * the writer task, so the newest indices a query walks are, for a while,
     * past the end of the file. Reading one fails, and on this VFS a failed
     * read leaves the handle in error for good (docs/esp32.md, "do not probe
     * for the end by reading past it") -- and the handle here is the one the
     * writer appends with. Measured on a T-Deck whose writer had fallen
     * behind: every read through it returned EIO, /api/xprs/history served
     * 0 rows of 37 held, and the hotspot chat showed nothing at all.
     */
    if (index >= st->written_end) return false;

    uint32_t first = xi_seg_of(st, index);

    /* The active segment is read through the handle that is writing it, never
     * by name. FatFs only updates a file's directory entry on sync or close, so
     * a second fopen() of the segment currently being appended sees the size it
     * had at the last sync — usually zero — and every record just written reads
     * back as nothing. POSIX has no such rule, so a host test cannot catch it;
     * the dongle failed exactly this way. The next write fseek()s to its own
     * offset, so moving the position here is safe. */
    if (st->active_fp && first == st->active_first) {
        fflush(st->active_fp);
        return xi_load(st, st->active_fp, st->active_end, XI_FMT_V3, st->atab,
                       index, out);
    }

    /* Anything older is read through a cursor that stays open on the segment
     * being scanned. Opening a segment by name costs ~25 ms on this mount — a
     * directory scan — and a range query reads many records from the same file,
     * so re-opening per record made the open the whole cost of the query. */
    /*
     * A segment that is not there stays not there for the rest of the walk,
     * so it is asked once and not once per record. Every failed fopen
     * is the same ~25 ms directory scan, and it runs under the store's lock:
     * on a T-Deck whose volume would no longer create files (opened with
     * "0 records", every create EACCES), /api/xprs/history spent
     * 11-14 s failing to open the same file 361 times, the writer and every
     * other reader waited behind it, and the task watchdog rebooted the
     * station. The memo is dropped by xi_read_close(), which the writer calls
     * before it creates the segment, and at the start of every query.
     */
    if (!st->read_fp && st->read_missing && st->read_first == first)
        return false;
    if (!st->read_fp || st->read_first != first) {
        if (st->read_fp) fclose(st->read_fp);
        char path[96];
        xi_seg_path(st, path, sizeof path, first);
        st->read_fp = fopen(path, "rb");
        st->read_first = first;
        /* Only "not there" is remembered. A descriptor pool that is full
         * for a moment (EMFILE: the log, a gossip bucket) is retried on the
         * next record, as it always was. */
        st->read_missing = !st->read_fp && errno == ENOENT;
        if (!st->read_fp) return false;
        /* A closed segment, so its handle sees its whole size. */
        st->read_size = xi_fp_size(st->read_fp);
        int fmt = xi_fmt(st, first);
        if ((fmt != XI_FMT_BIN && !xi_seg_hdr_ok(st, st->read_fp, (uint16_t)fmt)) ||
            (fmt == XI_FMT_V3 && !xi_tab_load(st, first, st->read_fp, st->read_size))) {
            fclose(st->read_fp);
            st->read_fp = NULL;
            st->read_missing = true;
            return false;
        }
    }
    return xi_load(st, st->read_fp, st->read_size, xi_fmt(st, first), st->rtab,
                   index, out);
}

/* Drop the scan cursor — before a segment it might hold becomes the one being
 * written, and on close. */
static void xi_read_close(xprsidx_t *st)
{
    if (st->read_fp) { fclose(st->read_fp); st->read_fp = NULL; }
    st->read_first = 0;
    st->read_size = 0;
    st->read_missing = false;
}

static void xi_to_public(const xi_rec_t *in, xprsidx_rec_t *out)
{
    out->index = in->index;
    out->ts    = in->ts;
    out->rssi  = in->rssi;
    out->bearer = in->bearer;
    out->flags = in->flags;
    out->type  = in->type;
    out->len   = in->len;
    xi_copy(out->id, sizeof out->id, in->id, -1);
    xi_copy(out->from, sizeof out->from, in->from, -1);
    xi_copy(out->to, sizeof out->to, in->to, -1);
    uint16_t n = in->len <= XPRSIDX_WIRE_MAX ? in->len : XPRSIDX_WIRE_MAX;
    memcpy(out->wire, in->wire, n);
    out->wire[n] = '\0';
}

/*
 * The section 36 rule, in one place: mail belongs to two stations and nobody
 * else, however the query was phrased.
 */
static bool xi_may_serve(const xi_rec_t *r, const xprsidx_query_t *q)
{
    if (!(r->flags & XI_F_MAIL)) return true;
    if (q->trusted) return true;    /* the operator's own API, not the radio */
    if (!q->asker || !*q->asker) return false;
    return xi_ieq(q->asker, r->to) || xi_ieq(q->asker, r->from);
}

/*
 * What a person catching up wants: the talking, not the presence. An archiver
 * keeps every beacon it hears and they outnumber conversation on any real
 * channel, so a page of the newest twelve is twelve beacons unless something
 * says otherwise. Measured on a bench station: 120 identity, 69 observation,
 * 11 service and no messages in the newest two hundred records.
 */
static bool xi_is_talk(uint8_t type)
{
    switch (type) {
    case XI_T_MESSAGE: case XI_T_REACTION: case XI_T_BLOG:
    case XI_T_EVENT:   case XI_T_WARNING:  case XI_T_SOS:
    case XI_T_INFO:    case XI_T_STATUS:
        return true;
    default:
        return false;
    }
}

/*
 * XPRS.md 36.6: `only:` matches a callsign WHEREVER the packet carries it --
 * as author, as addressee, or inside a list field (hears:, hold:, via:,
 * grant:). Author and addressee are the indexed fields and answer most asks
 * without touching the wire; the list fields need the bytes, so the scan is
 * the fallback rather than the first move. Boundary-checked so X1AB does not
 * match X1ABCD.
 */
static bool xi_mentions(const xi_rec_t *r, const char *call)
{
    if (xi_ieq(call, r->from) || xi_ieq(call, r->to)) return true;
    int cl = (int)strlen(call);
    if (cl <= 0) return false;
    int len = r->len <= XPRSIDX_WIRE_MAX ? r->len : XPRSIDX_WIRE_MAX;
    for (int i = 0; i + cl <= len; i++) {
        if (strncasecmp(r->wire + i, call, (size_t)cl) != 0) continue;
        char before = (i == 0) ? 0 : r->wire[i - 1];
        char after  = (i + cl >= len) ? 0 : r->wire[i + cl];
        bool lb = !(isalnum((unsigned char)before) || before == '-');
        bool rb = !(isalnum((unsigned char)after)  || after  == '-');
        if (lb && rb) return true;
    }
    return false;
}

/*
 * A presence announcement's content, ignoring WHEN it was said.
 *
 * `t:identity` and `t:observation` repeat the same facts forever; only the
 * timestamp moves. The section 5 identifier covers the timestamp, so every
 * repeat is a new id, a new record, and another slot in everybody's archive.
 * Measured on a bench station: 120 of the newest 200 records were one
 * neighbour's identity, 69 were observations, and not one was a message --
 * so a history page of twelve was twelve beacons and the conversation was
 * unreachable.
 *
 * Hashing the wire with `ts:` and `epoch:` skipped makes a repeat detectable.
 * A beacon whose CONTENT changed -- a new peer count, a different key -- hashes
 * differently and is kept, which is the whole point: what is dropped is the
 * saying-it-again, not the saying-something-new.
 */
static uint32_t xi_presence_hash(const char *wire, int len)
{
    uint32_t h = 2166136261u;
    int i = 0;
    while (i < len) {
        int start = i;
        while (i < len && wire[i] != ' ') i++;
        int tlen = i - start;
        bool skip = (tlen > 3 && strncmp(wire + start, "ts:", 3) == 0) ||
                    (tlen > 6 && strncmp(wire + start, "epoch:", 6) == 0);
        if (!skip) {
            for (int k = start; k < start + tlen; k++) {
                h ^= (uint8_t)wire[k];
                h *= 16777619u;
            }
        }
        while (i < len && wire[i] == ' ') i++;
    }
    return h ? h : 1u;
}

/* Types whose repeats say nothing new. Mail and conversation are never
 * suppressed: two identical messages minutes apart were said twice. */
static bool xi_is_presence(int code)
{
    return code == XI_T_IDENTITY || code == XI_T_OBSERVATION ||
           code == XI_T_SERVICE;
}

static bool xi_matches(const xi_rec_t *r, const xprsidx_query_t *q)
{
    if (q->types) {
        /* The list form of kind:. It replaces the single type and the
         * talk-only default: the asker said exactly what it wants. */
        if (r->type >= 32 || !(q->types & (1u << r->type))) return false;
    } else {
        if (q->type >= 0 && r->type != (uint8_t)q->type) return false;
        if (q->type < 0 && q->talk_only && !xi_is_talk(r->type)) return false;
    }
    if (q->since_ts && (r->ts == 0 || r->ts < q->since_ts)) return false;
    if (q->until_ts && (r->ts == 0 || r->ts > q->until_ts)) return false;
    if (q->from && *q->from && !xi_ieq(q->from, r->from)) return false;
    if (q->to && *q->to && !xi_base_eq(q->to, r->to)) return false;
    if (q->only && *q->only && !xi_mentions(r, q->only)) return false;
    if (q->room) {
        if (r->to[0] && r->to[0] != '#') return false;   /* a 1:1 is no room */
        if (r->flags & XI_F_OUTRANGE) return false;      /* heard too far */
        if ((int)xprs_scope_reach_wire(r->wire, (int)r->len) != q->room - 1)
            return false;
    }
    return xi_may_serve(r, q);
}

/* ── Open / scan ────────────────────────────────────────────────────────── */

static void xi_mkdirs(const xprsidx_t *st)
{
    char path[96];
    mkdir(st->dir, 0777);
    snprintf(path, sizeof path, "%s/t", st->dir);
    mkdir(path, 0777);
}

/* How many slots of a segment anything was written into (a power cut can
 * leave a short one): one past the LAST used slot, not the first gap. A
 * dropped write leaves a hole with real records after it, and stopping at the
 * hole both hid them and pointed the next write at them. The weak test,
 * deliberately -- see xi_slot_used. */
static uint32_t xi_scan_tail(xprsidx_t *st, uint32_t first)
{
    char path[96];
    xi_seg_path(st, path, sizeof path, first);
    /* stat(), not ftell(): ftell() after SEEK_END returns -1 on this FatFs
     * mount, `end / 320` was then 0, and this scan returned 0 on every board
     * with a card. next_index fell back to the segment's base number and the
     * station rewrote that segment from its front on every reboot, over the
     * records already in it. Measured on a T-Deck: stat() reports 236,480
     * bytes -- 739 records -- where ftell() reported -1.
     *
     * Probing for the end by reading past it is not the way round either:
     * once a read fails, this VFS keeps the handle in error and every later
     * read fails with it, so the scan that followed found nothing at all. */
    uint32_t size = xi_file_size(path);
    if (!size) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;

    uint32_t n = 0;
    if (xi_fmt(st, first) == XI_FMT_BIN) {
        uint32_t slots = size / (uint32_t)sizeof(xi_rec_t);
        if (slots > st->recs) slots = st->recs;
        xi_rec_t r;
        for (uint32_t i = 0; i < slots; i++) {
            if (fseek(f, (long)i * (long)sizeof(xi_rec_t), SEEK_SET) != 0) break;
            if (fread(&r, sizeof r, 1, f) != 1) break;
            if (xi_slot_used(&r)) n = i + 1;
        }
    } else {
        /* A slot is used when its offset points at bytes the file has. The
         * table is read a window at a time: 4096 slots are 16 KB, more than
         * this board can spare at once. */
        uint32_t hdr = xi_hdr_bytes(st);
        uint32_t win[64];
        uint32_t slots = xi_seg_hdr_ok(st, f, 2) ? st->recs : 0;
        for (uint32_t i = 0; i < slots; i += 64) {
            uint32_t take = st->recs - i < 64 ? st->recs - i : 64;
            uint32_t at = (uint32_t)sizeof(xi_seghdr_t) + i * 4u;
            if (at + take * 4u > size) break;
            if (fseek(f, (long)at, SEEK_SET) != 0) break;
            if (fread(win, 4, take, f) != take) break;
            for (uint32_t k = 0; k < take; k++)
                if (win[k] >= hdr && win[k] < size) n = i + k + 1;
        }
    }
    fclose(f);
    return n;
}

/* The slot count a current-format segment says it has, or 0. */
static uint32_t xi_seg_slots(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    xi_seghdr_t h;
    bool ok = fread(&h, sizeof h, 1, f) == 1;
    fclose(f);
    if (!ok || h.magic != XI_SEG_MAGIC || (h.version != 2 && h.version != 3)) return 0;
    return h.slots;
}

xprsidx_t *xprsindex_open(const char *dir)
{
    return xprsindex_open2(dir, 0);
}

xprsidx_t *xprsindex_open2(const char *dir, uint32_t recs)
{
    if (!dir || !*dir) return NULL;
#if defined(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY) && \
    CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
    /* PSRAM first: the deeper queue above is ten kilobytes of it. */
    xprsidx_t *st = heap_caps_calloc(1, sizeof *st,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!st) st = calloc(1, sizeof *st);
#else
    xprsidx_t *st = calloc(1, sizeof *st);
#endif
    if (!st) return NULL;
    xi_copy(st->dir, sizeof st->dir, dir, -1);
    st->epoch = 'A';
    if (recs < XI_RECS_MIN || recs > 0xFFFFu) recs = XI_RECS_PER_SEG;
    st->recs = recs;
#ifndef XPRSIDX_HOST_TEST
    st->lock = xSemaphoreCreateMutex();
#endif
    xi_mkdirs(st);

    /* Every segment on the volume: which is the newest and the oldest, which
     * are the old fixed format, and what they all weigh. One readdir; the
     * sizes are a stat() each, the same order of cost as the zone pass
     * below. */
    uint32_t last_first = 0, last_v2 = 0, oldest_v2 = 0, oldest = 0, legacy_last = 0;
    uint32_t last_v3 = 0, oldest_v3 = 0;
    bool any = false, any_v2 = false, any_legacy = false, any_v3 = false;
    DIR *d = opendir(st->dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "seg_", 4) != 0) continue;
            char *end = NULL;
            uint32_t first = (uint32_t)strtoul(de->d_name + 4, &end, 10);
            if (!end) continue;
            char path[96];
            snprintf(path, sizeof path, "%s/seg_%010u%.4s", st->dir, (unsigned)first, end);
            /* A sealed segment's table: its bytes count, it is not a segment. */
            if (strcmp(end, ".t3") == 0) { st->used_bytes += xi_file_size(path); continue; }
            int fmt = strcmp(end, ".bin") == 0 ? XI_FMT_BIN
                    : strcmp(end, ".v2") == 0  ? XI_FMT_V2
                    : strcmp(end, ".v3") == 0  ? XI_FMT_V3 : 0;
            if (!fmt) continue;
            st->used_bytes += xi_file_size(path);
            st->nseg++;
            if (!any || first > last_first) last_first = first;
            if (!any || first < oldest) oldest = first;
            any = true;
            if (fmt == XI_FMT_BIN) {
                if (!any_legacy || first > legacy_last) legacy_last = first;
                any_legacy = true;
            } else if (fmt == XI_FMT_V2) {
                if (!any_v2 || first > last_v2) last_v2 = first;
                if (!any_v2 || first < oldest_v2) oldest_v2 = first;
                any_v2 = true;
            } else {
                if (!any_v3 || first > last_v3) last_v3 = first;
                if (!any_v3 || first < oldest_v3) oldest_v3 = first;
                any_v3 = true;
            }
        }
        closedir(d);
    }

    /* The volume decides the slot count, not the caller: a record's segment
     * is index / recs, so a store reopened with a different number would
     * look for every record in the wrong file. The old format always held
     * XI_RECS_PER_SEG. */
    if (any_legacy) {
        /* Old segments map an index to its file by 4096, and so does every
         * segment made while they were on the volume. */
        st->recs = XI_RECS_PER_SEG;
    } else if (any_v2 || any_v3) {
        /* The newest segment's header, else the oldest's (the newest was
         * cut off before its header was down). */
        const char *ext = any_v3 ? "v3" : "v2";
        uint32_t newest = any_v3 ? last_v3 : last_v2;
        uint32_t oldest_c = any_v3 ? oldest_v3 : oldest_v2;
        char path[96];
        snprintf(path, sizeof path, "%s/seg_%010u.%s", st->dir, (unsigned)newest, ext);
        uint32_t on_disk = xi_seg_slots(path);
        if (on_disk < XI_RECS_MIN) {
            snprintf(path, sizeof path, "%s/seg_%010u.%s", st->dir,
                     (unsigned)oldest_c, ext);
            on_disk = xi_seg_slots(path);
        }
        if (on_disk >= XI_RECS_MIN && on_disk != st->recs) {
            XI_LOGW("store holds %u-slot segments; keeping that, not %u",
                    (unsigned)on_disk, (unsigned)st->recs);
            st->recs = on_disk;
        }
    }
    if (any_legacy) st->legacy_end = legacy_last + XI_RECS_PER_SEG;
    if (any_v2) {
        st->v2_end = last_v2 + st->recs;
        /* The newest .v2 cut off before its header was down, or laid down
         * with another slot count: nothing in it can be read, and it used to
         * be started over in place. It is never written again now, so it
         * goes, and the first .v3 takes its place. */
        char path[96];
        snprintf(path, sizeof path, "%s/seg_%010u.v2", st->dir, (unsigned)last_v2);
        FILE *f = fopen(path, "rb");
        bool ok = f && xi_seg_hdr_ok(st, f, 2);
        if (f) fclose(f);
        if (!ok) {
            uint32_t size = xi_file_size(path);
            XI_LOGW("segment %s: not this store's layout; dropped", path);
            unlink(path);
            st->used_bytes = st->used_bytes > size ? st->used_bytes - size : 0;
            st->nseg--;
            st->v2_end = last_v2;
            if (last_v2 == oldest_v2) {
                any_v2 = false;                   /* it was the only one */
            } else {
                last_v2 -= st->recs;              /* the one before it */
            }
            if (last_first == last_v2 + st->recs && !any_v3) {
                /* It was the newest of all: the newest is now whatever
                 * comes before it. */
                last_first = any_v2 ? last_v2 : (any_legacy ? legacy_last : 0);
                any = any_v2 || any_legacy;
                if (!any) oldest = 0;
            }
        }
    }

    /* The two tables, PSRAM first: a C3's 256 slots are 1 KB each, a card's
     * few thousand are tens of KB and belong in PSRAM where there is some. */
#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    st->atab = heap_caps_calloc(st->recs, 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    st->rtab = heap_caps_calloc(st->recs, 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
    if (!st->atab) st->atab = calloc(st->recs, 4);
    if (!st->rtab) st->rtab = calloc(st->recs, 4);
    if (!st->atab || !st->rtab) {
        XI_LOGE("no memory for the segment tables (%u slots)", (unsigned)st->recs);
        free(st->atab);
        free(st->rtab);
        free(st);
        return NULL;
    }
    /* The active segment's ids, for the id set; without them the store
     * runs on the rings alone, as it did before. */
    st->aids = xi_u32_alloc(st->recs);

    if (any) {
        /* The indices the newest segment of an old format never filled are
         * holes, not records held; new records start at the next boundary,
         * in a .v3. */
        if (any_legacy) {
            uint32_t lt = xi_scan_tail(st, legacy_last);
            st->legacy_holes = st->legacy_end - (legacy_last + lt);
        }
        if (any_v2) {
            uint32_t vt = xi_scan_tail(st, last_v2);
            st->v2_holes = st->v2_end - (last_v2 + vt);
        }
        /* With the newest .v2 dropped the new records start at v2_end
         * (where it stood), not after the old segment before it. */
        if (xi_fmt(st, last_first) == XI_FMT_V3) {
            /* The newest segment is the one being written: its table is
             * rebuilt from its records, and it is held open so the next
             * record is appended where the last whole one ends. Anything
             * after that (a power cut mid-append) is cut off. A .t3 beside
             * it is stale by definition and goes; sealing writes it again. */
            char path[96], tpath[96];
            xi_seg_path(st, path, sizeof path, last_first);
            xi_tab_path(st, tpath, sizeof tpath, last_first);
            uint32_t tsize = xi_file_size(tpath);
            if (tsize && unlink(tpath) == 0)
                st->used_bytes = st->used_bytes > tsize ? st->used_bytes - tsize : 0;
            uint32_t size = xi_file_size(path);
            FILE *f = fopen(path, "r+b");
            uint32_t next = last_first, end = 0;
            if (f && size >= sizeof(xi_seghdr_t) && xi_seg_hdr_ok(st, f, 3)) {
                end = xi_v3_scan(st, f, size, last_first, st->atab, st->aids, &next);
                if (end < size) {
                    XI_LOGW("segment %u: %u byte(s) after its last whole record cut off",
                            (unsigned)last_first, (unsigned)(size - end));
                    fflush(f);
                    if (ftruncate(fileno(f), (off_t)end) == 0)
                        st->used_bytes = st->used_bytes > size - end
                                       ? st->used_bytes - (size - end) : 0;
                }
                st->active_fp = f;
                st->active_first = last_first;
                st->active_end = end;
            } else if (f) {
                /* Cut off before its header was down: the writer lays it
                 * down again when it gets there. */
                fclose(f);
            }
            st->next_index = next;
        } else {
            st->next_index = last_first + xi_scan_tail(st, last_first);
            if (xi_fmt(st, last_first) == XI_FMT_BIN && st->next_index < st->legacy_end)
                st->next_index = st->legacy_end;
            if (xi_fmt(st, last_first) == XI_FMT_V2 && st->next_index < st->v2_end)
                st->next_index = st->v2_end;
            if (st->v2_end && st->next_index < st->v2_end) st->next_index = st->v2_end;
            XI_LOGI("older segments end at %u; new records start there in .v3",
                    (unsigned)st->next_index);
        }
        st->written_end = st->next_index;
    }
    /* The oldest segment still on the card (eviction deletes from the
     * front, so the lowest seg_ number is it), and the newest packet ts
     * (from the zone map -- cheap, one pass over 16-byte entries). */
    st->oldest_first = any ? oldest : 0;
    xi_count_held(st);
    for (uint32_t zn = 0;; zn++) {
        xi_zone_t z;
        if (!xi_zone_read(st, zn, &z)) break;
        if (z.max_ts > st->newest_ts && !xi_ts_future(z.max_ts))
            st->newest_ts = z.max_ts;
    }
    /* The catch-up since: (36.10). Snapshot NOW: by the time an archiver
     * peer is sighted, newest_ts has already moved past the hole -- fresh
     * traffic heard since boot is newer than everything missed during the
     * absence, and asking from the live newest asks for nothing. */
    st->boot_newest_ts = st->newest_ts;
    xi_tails_adopt(st);
    xi_decl_load(st);
    xi_reg_load(st);
    xi_served_load(st);
    /* The long dedup ring is RAM, and a restart emptied it: every chat
     * message the mesh was still relaying came in again as a new record
     * (a T-Deck, 2026-10-12: one message stored three times, once per relay
     * path, after a reflash). Seeded from the newest messages kept. */
    {
        uint32_t idx[XI_MAIL_RING];
        uint32_t got = xi_type_tail(st, XI_T_MESSAGE, 0, XI_MAIL_RING, idx, XI_MAIL_RING);
        for (uint32_t i = 0; i < got; i++) {
            xi_rec_t r;
            if (idx[i] == 0 || idx[i] >= st->next_index || !xi_read_rec(st, idx[i], &r))
                continue;
            st->mail_seen[st->mail_pos] = xi_id_hash(r.id);
            st->mail_pos = (st->mail_pos + 1) % XI_MAIL_RING;
        }
        xi_read_close(st);
    }
    /* Tails that eviction could not trim (no room for the copy it used to
     * make) are trimmed here, before the writer can append to them. */
    if (st->oldest_first) xi_tails_trim(st);
    xi_kc_load(st);
    /* Every id held, so a replay of anything kept is known as one. */
    if (st->aids && xi_idset_resize(st, XI_IDSET_MIN)) {
        xi_idset_fill(st);
        XI_LOGI("id set: %u of %u records, %u slots", (unsigned)st->idset_n,
                (unsigned)st->count, (unsigned)st->idset_cap);
    } else {
        XI_LOGW("no memory for the id set: duplicates caught by the rings only");
    }
    st->ready = true;
    xi_census_begin(st);
#ifdef XPRSIDX_HOST_TEST
    while (st->cn.on && !xprsindex_test_slice) xi_census_step(st);
#else
    /* Core 1, deliberately. The BLE controller and host are pinned to core 0
     * (CONFIG_BT_NIMBLE_PINNED_TO_CORE 0), WiFi runs there and so does the main
     * task, while core 1 sits nearly idle. SD transactions are long and this is
     * the one job in the firmware with no reason to compete with a radio for
     * the same processor. */
    /* 8 KB. FATFS and the SDMMC driver are not frugal with stack and 3 KB
     * overflowed under a burst of traffic — the dongle rebooted rather than
     * dropped a record — which is where the old 4 KB came from. It now also
     * verifies a signature before each write, and mbedtls_ecp_muladd on
     * secp256k1 wants several kilobytes of its own; a stack overflow here
     * presents as a reboot loop, so this is sized generously on purpose. */
    /* The first store's stack is reserved in .bss, not taken from the heap
     * when the store opens: by then BLE, WiFi and the LVGL buffers have cut
     * internal RAM into pieces, and on the T-Deck X3SEP2 (2026-12-02) no
     * 8 KB piece was left -- the writer never started, the archive answered
     * nothing, and the station's page and its owner's Devices panel went
     * with it. A store opened again later (rare) asks the heap as before. */
    static StackType_t s_wr_stack[XPRS_STACK_IDXWR / sizeof(StackType_t)];
    static StaticTask_t s_wr_tcb;
    static bool s_wr_static_used;
    st->writer = NULL;
    if (!s_wr_static_used) {
        st->writer = xTaskCreateStaticPinnedToCore(xi_writer_task, "xprsidx_wr",
                                                   XPRS_STACK_IDXWR / sizeof(StackType_t),
                                                   st, 2, s_wr_stack, &s_wr_tcb,
                                                   XPRS_WORK_CORE);
        if (st->writer) s_wr_static_used = true;
    }
    if (!st->writer &&
        xTaskCreatePinnedToCore(xi_writer_task, "xprsidx_wr", XPRS_STACK_IDXWR, st, 2,
                                &st->writer, XPRS_WORK_CORE) != pdPASS) {
        XI_LOGW("writer task failed to start — nothing will reach the card");
        st->ready = false;
        if (st->active_fp) fclose(st->active_fp);
        free(st->atab);
        free(st->rtab);
        free(st->aids);
        free(st->idset);
        free(st);
        return NULL;
    }
#endif
    XI_LOGI("open %s: %u records, %u segments of %u slots, %llu bytes",
            st->dir, (unsigned)st->count, (unsigned)st->nseg,
            (unsigned)st->recs, (unsigned long long)st->used_bytes);
    return st;
}

/* ── Retention (XPRS.md 36.11) ──────────────────────────────────────────
 * Class 3: mail for a callsign whose t:mailbox hold: names this station.
 * Class 2: any other mail (d: without a declaration).
 * Class 1: the spool -- everything else.
 * Eviction deletes the oldest segment, carrying class 2 and 3 records
 * forward into the active one first; nothing survives its own until:. */

static void xi_decl_path(const xprsidx_t *st, char *out, size_t cap)
{
    snprintf(out, cap, "%s/decl.txt", st->dir);
}

static void xi_decl_load(xprsidx_t *st)
{
    char path[96];
    xi_decl_path(st, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[128];
    while (st->decl_n < XPRSIDX_DECL_MAX && fgets(line, sizeof line, f)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (!line[0]) continue;
        char from[XPRSIDX_CALL_LEN] = "", id[XPRSIDX_ID_LEN] = "", hold[40] = "";
        int pos = 0;
        unsigned long since = 0, until = 0, ts = 0;
        int n = sscanf(line, "%15s %6s %d %lu %lu %lu %39s", from, id, &pos,
                       &since, &until, &ts, hold);
        if (n < 1) continue;
        if (n < 7) {                /* a v1 line: the declarer alone, naming us */
            id[0] = 0; pos = 0; since = until = ts = 0;
            xi_copy(hold, sizeof hold, st->own, -1);
        }
        int i = st->decl_n++;
        xi_copy(st->decl[i].from, XPRSIDX_CALL_LEN, from, -1);
        xi_copy(st->decl[i].id, XPRSIDX_ID_LEN, id, -1);
        st->decl[i].pos = (int8_t)pos;
        xi_copy(st->decl[i].hold, sizeof st->decl[i].hold, hold, -1);
        st->decl[i].since = (uint32_t)since;
        st->decl[i].until = (uint32_t)until;
        st->decl[i].ts = (uint32_t)ts;
    }
    fclose(f);
}

static void xi_decl_save(xprsidx_t *st)
{
    char path[96];
    xi_decl_path(st, path, sizeof path);
    FILE *f = xi_fopen_pressed(st, path, "w");
    if (!f) {
        XI_LOGE("declared mailboxes %s not written: %s", path, strerror(errno));
        return;
    }
    for (int i = 0; i < st->decl_n; i++)
        fprintf(f, "%s %s %d %lu %lu %lu %s\n", st->decl[i].from,
                st->decl[i].id[0] ? st->decl[i].id : "-", (int)st->decl[i].pos,
                (unsigned long)st->decl[i].since, (unsigned long)st->decl[i].until,
                (unsigned long)st->decl[i].ts, st->decl[i].hold);
    fclose(f);
    st->decl_dirty = false;
}

/* served.txt: one visitor a line, `call since last`, epoch seconds. */
static void xi_served_path(const xprsidx_t *st, char *out, size_t cap)
{
    snprintf(out, cap, "%s/served.txt", st->dir);
}

static void xi_served_load(xprsidx_t *st)
{
    char path[96];
    xi_served_path(st, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[64];
    while (st->served_n < XPRSIDX_SERVED_MAX && fgets(line, sizeof line, f)) {
        char call[XPRSIDX_CALL_LEN];
        unsigned long since = 0, last = 0;
        if (sscanf(line, "%15s %lu %lu", call, &since, &last) < 1 || !call[0]) continue;
        xi_copy(st->served[st->served_n].call, XPRSIDX_CALL_LEN, call, -1);
        st->served[st->served_n].since = (uint32_t)since;
        st->served[st->served_n].last = (uint32_t)last;
        st->served_n++;
    }
    fclose(f);
}

static void xi_served_save(xprsidx_t *st)
{
    char path[96];
    xi_served_path(st, path, sizeof path);
    FILE *f = xi_fopen_pressed(st, path, "w");
    if (!f) {
        XI_LOGE("served visitors %s not written: %s", path, strerror(errno));
        return;
    }
    for (int i = 0; i < st->served_n; i++)
        fprintf(f, "%s %lu %lu\n", st->served[i].call,
                (unsigned long)st->served[i].since, (unsigned long)st->served[i].last);
    fclose(f);
    st->served_dirty = false;
}

/* Lock held. -1 when @p call is not served. */
static int xi_served_slot(const xprsidx_t *st, const char *call)
{
    for (int i = 0; i < st->served_n; i++)
        if (xi_base_eq(st->served[i].call, call)) return i;
    return -1;
}

bool xprsindex_serve_note(xprsidx_t *st, const char *call, uint32_t now)
{
    if (!st || !call || !*call) return false;
    XI_LOCK(st);
    int i = xi_served_slot(st, call);
    if (i < 0) {
        if (st->served_n < XPRSIDX_SERVED_MAX) {
            i = st->served_n++;
        } else {
            /* Full: the visitor seen longest ago makes room (LRU). Their
             * mail stays in the store at class 2 until its until:. */
            i = 0;
            for (int k = 1; k < st->served_n; k++)
                if (st->served[k].last < st->served[i].last) i = k;
            XI_LOGW("served table full: letting %s go for %s", st->served[i].call, call);
        }
        xi_copy(st->served[i].call, XPRSIDX_CALL_LEN, call, -1);
        /* The base callsign: X1BOA3-7's mailbox is X1BOA3's (3.1). */
        char *dash = strchr(st->served[i].call, '-');
        if (dash) *dash = 0;
        st->served[i].since = now;
    }
    st->served[i].last = now;
    st->served_dirty = true;
    XI_UNLOCK(st);
    return true;
}

void xprsindex_serve_touch(xprsidx_t *st, const char *call, uint32_t now)
{
    if (!st || !call || !*call) return;
    XI_LOCK(st);
    int i = xi_served_slot(st, call);
    if (i >= 0 && now > st->served[i].last) {
        st->served[i].last = now;
        st->served_dirty = true;
    }
    XI_UNLOCK(st);
}

bool xprsindex_serves(xprsidx_t *st, const char *call)
{
    if (!st || !call || !*call) return false;
    XI_LOCK(st);
    bool yes = xi_served_slot(st, call) >= 0;
    XI_UNLOCK(st);
    return yes;
}

int xprsindex_served_count(xprsidx_t *st)
{
    if (!st) return 0;
    XI_LOCK(st);
    int n = st->served_n;
    XI_UNLOCK(st);
    return n;
}

int xprsindex_served_max(void)
{
    return XPRSIDX_SERVED_MAX;
}

/* Base-callsign compare: X1QZ3N-7 declares for X1QZ3N (section 3.1). */
static bool xi_base_eq(const char *a, const char *b)
{
    while (*a && *b && *a != '-' && *b != '-') {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return false;
        a++; b++;
    }
    return (*a == 0 || *a == '-') && (*b == 0 || *b == '-');
}

/* ── Regulars ───────────────────────────────────────────────────────────── */

static void xi_reg_path(const xprsidx_t *st, char *out, size_t cap)
{
    snprintf(out, cap, "%s/regulars.txt", st->dir);
}

static void xi_reg_load(xprsidx_t *st)
{
    char path[96];
    xi_reg_path(st, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[XPRSIDX_CALL_LEN + 24];
    while (st->reg_n < XPRSIDX_REG_MAX && fgets(line, sizeof line, f)) {
        char call[XPRSIDX_CALL_LEN] = "";
        unsigned days = 0, last = 0;
        if (sscanf(line, "%15s %u %u", call, &days, &last) != 3) continue;
        if (!call[0]) continue;
        xi_copy(st->reg[st->reg_n].call, XPRSIDX_CALL_LEN, call, -1);
        st->reg[st->reg_n].days = (uint16_t)days;
        st->reg[st->reg_n].last_day = last;
        st->reg_n++;
    }
    fclose(f);
}

static void xi_reg_save(xprsidx_t *st)
{
    char path[96];
    xi_reg_path(st, path, sizeof path);
    FILE *f = xi_fopen_pressed(st, path, "w");
    if (!f) {
        XI_LOGE("regulars %s not written: %s", path, strerror(errno));
        return;
    }
    for (int i = 0; i < st->reg_n; i++) {
        fprintf(f, "%s %u %u\n", st->reg[i].call,
                (unsigned)st->reg[i].days, (unsigned)st->reg[i].last_day);
    }
    fclose(f);
    st->reg_dirty = false;
}

/*
 * Note that [call] was heard today. Counts DISTINCT DAYS, not packets: a
 * station that beacons every minute for one afternoon is a visitor, and one
 * that says a single thing every morning for a month lives here. Without a
 * synced clock there is no "today", so nothing is counted rather than
 * everything landing on day zero.
 */
static void xi_reg_note(xprsidx_t *st, const char *call, uint32_t now)
{
    if (!call || !*call || now < 1700000000u) return;
    uint32_t day = now / 86400u;
    int lowest = 0;
    for (int i = 0; i < st->reg_n; i++) {
        if (xi_base_eq(st->reg[i].call, call)) {
            if (st->reg[i].last_day == day) return;   /* already counted today */
            st->reg[i].last_day = day;
            if (st->reg[i].days < 0xFFFF) st->reg[i].days++;
            st->reg_dirty = true;
            return;
        }
        if (st->reg[i].days < st->reg[lowest].days) lowest = i;
    }
    if (st->reg_n < XPRSIDX_REG_MAX) {
        xi_copy(st->reg[st->reg_n].call, XPRSIDX_CALL_LEN, call, -1);
        st->reg[st->reg_n].days = 1;
        st->reg[st->reg_n].last_day = day;
        st->reg_n++;
        st->reg_dirty = true;
        return;
    }
    /*
     * Full. A newcomer takes a slot only when the weakest entry is BOTH a
     * one-day wonder and gone for a week -- unlike decl[], where first come
     * wins forever, and unlike plain least-recently-used, which on a busy
     * channel would hand the table to whoever spoke last.
     *
     * The staleness test is load-bearing, not taste. Without it, ninety
     * passing callsigns against sixteen slots each evict the previous one,
     * every record marks the table dirty, and the writer task rewrites the
     * file for the whole of a fill -- which is exactly what it did the first
     * time this was written.
     */
    if (st->reg[lowest].days <= 1 &&
        day > st->reg[lowest].last_day + 7u) {
        xi_copy(st->reg[lowest].call, XPRSIDX_CALL_LEN, call, -1);
        st->reg[lowest].days = 1;
        st->reg[lowest].last_day = day;
        st->reg_dirty = true;
    }
}

/*
 * XPRS.md 10.7: dating a station that has no clock.
 *
 * A station with persistent storage but no wall clock stamps `epoch:B.S` --
 * boot ordinal B, seconds S into that boot. The section says what a receiver
 * that HAS a clock does with it: "a receiver holding a clock records the
 * wall-clock time at which it first heard a given epoch, and can then date
 * every packet of that epoch, including packets delivered days later".
 *
 * So: remember when each (station, boot ordinal) was first heard, and the
 * arithmetic follows -- the packet was written S seconds into that boot, and
 * the boot began (first_heard - S_of_that_first_packet) ago. Without this a
 * clockless station's packets are stored with ts 0, and a record with ts 0 is
 * invisible to every since:/until: window (xi_matches), so a station that
 * cannot say the time cannot be caught up with either.
 *
 * Sixteen slots, oldest evicted: this dates the neighbours a station hears,
 * and one that hears more than sixteen clockless stations in a session is
 * dating the ones it still hears.
 */
static uint32_t xi_epoch_anchor(xprsidx_t *st, const char *call,
                                uint32_t boot, uint32_t secs, uint32_t now)
{
    if (!call || !*call || !now) return 0;      /* no clock here either */
    int oldest = 0;
    for (int i = 0; i < XI_ANCHOR_MAX; i++) {
        if (st->anchor[i].call[0] && xi_base_eq(st->anchor[i].call, call) &&
            st->anchor[i].boot == boot) {
            return st->anchor[i].started + secs;
        }
        if (!st->anchor[i].call[0]) { oldest = i; break; }
        if (st->anchor[i].started < st->anchor[oldest].started) oldest = i;
    }
    /* First packet of this epoch: it fixes when the epoch began. */
    xi_copy(st->anchor[oldest].call, XPRSIDX_CALL_LEN, call, -1);
    st->anchor[oldest].boot = boot;
    st->anchor[oldest].started = (now > secs) ? now - secs : 0;
    return st->anchor[oldest].started + secs;
}

/* `epoch:B.S` as its two numbers. False when the field is absent or malformed,
 * in which case nothing is anchored and the record keeps the ts it had. */
static bool xi_epoch_of(const xprs_t *p, uint32_t *boot, uint32_t *secs)
{
    int vlen = 0;
    const char *v = xprs_get(p, "epoch", &vlen);
    if (!v || vlen <= 0) return false;
    uint32_t b = 0, sec = 0;
    int i = 0;
    for (; i < vlen && v[i] >= '0' && v[i] <= '9'; i++) b = b * 10 + (uint32_t)(v[i] - '0');
    if (i == 0 || i >= vlen || v[i] != '.') return false;
    i++;
    int digits = 0;
    for (; i < vlen && v[i] >= '0' && v[i] <= '9'; i++, digits++)
        sec = sec * 10 + (uint32_t)(v[i] - '0');
    if (!digits) return false;
    *boot = b;
    *secs = sec;
    return true;
}

/* The wall clock, or 0 when nothing has set it (a window cannot be judged
 * then, and 9.12.1's declarations are read as applying). */
static uint32_t xi_wall(void)
{
    uint32_t now = (uint32_t)time(NULL);
    return now > 1600000000u ? now : 0;
}

/* Does declaration i apply at [now] (0: unknown clock, everything applies)? */
static bool xi_decl_active(const xprsidx_t *st, int i, uint32_t now)
{
    if (!now) return true;
    if (st->decl[i].since && now < st->decl[i].since) return false;
    if (st->decl[i].until && now > st->decl[i].until) return false;
    return true;
}

static bool xi_declared(const xprsidx_t *st, const char *call)
{
    uint32_t now = xi_wall();
    for (int i = 0; i < st->decl_n; i++)
        if (st->decl[i].pos >= 0 && xi_base_eq(st->decl[i].from, call) &&
            xi_decl_active(st, i, now)) return true;
    return false;
}

/*
 * XPRS.md 36.11, as a number: 3 kept longest, 1 discarded first.
 *
 * The classes read straight off the packet, as the section says they do:
 * `d:` plus a `hold:` declaration naming this station is 3, `d:` without one
 * is 2, everything else is 1.
 *
 * Being here most days used to earn class 3 as well (xi_regular). The
 * section does not say that, and it let a chatty stranger outrank a
 * recipient who deliberately named this station as their mailbox -- the one
 * thing 36.11 says an archiver may not drop. The regulars table is still
 * kept; it no longer decides this.
 *
 * This used to be computed and thrown away: xi_evict_locked called
 * xi_declared() and discarded the result with a (void) cast, so every record
 * with a d: survived on XI_F_MAIL alone and classes 2 and 3 were the same
 * thing. The host test passed because it only asserted that both survived.
 */
static bool xi_is_alert(const xi_rec_t *r);

/* A base callsign as a number, case-insensitive (the suffix is a device). */
static uint32_t xi_call_hash(const char *c)
{
    uint32_t h = 2166136261u;
    for (; c && *c && *c != '-'; c += 1) {
        char ch = *c;
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        h = (h ^ (uint8_t)ch) * 16777619u;
    }
    return h ? h : 1u;
}

/* Is mail from [call] held here? What keeps an author's identity alive. */
static bool xi_auth_has(const xprsidx_t *st, const char *call)
{
    uint32_t h = xi_call_hash(call);
    for (int i = 0; i < st->mail_auth_n; i += 1)
        if (st->mail_auth[i] == h) return true;
    return false;
}

static void xi_auth_add(xprsidx_t *st, const char *call)
{
    if (!call || !call[0] || xi_auth_has(st, call)) return;
    /* Full: the oldest half is let go. Their identities stop being carried
     * at the next eviction unless their mail is carried again, which puts
     * them straight back (the carry adds its author). */
    if (st->mail_auth_n >= XI_AUTH_MAX) {
        memmove(st->mail_auth, st->mail_auth + XI_AUTH_MAX / 2,
                (XI_AUTH_MAX / 2) * sizeof st->mail_auth[0]);
        st->mail_auth_n = XI_AUTH_MAX / 2;
    }
    st->mail_auth[st->mail_auth_n] = xi_call_hash(call);
    st->mail_auth_n += 1;
}

/* ── What the archive keeps first (QoS.md 4.4, by the owner's order) ─────
 *
 * The owner's order (2026-12-10): what people wrote first (conversation,
 * alerts, news, offers, events: QoS.md L0 and L2, and the owners' own, L1),
 * then the traffic of people who use the station often, then visitors'
 * traffic and the stations' own talk (L3 transactions, L4 keys, L5
 * presence, L6 bulk). Rank 0, 1, 2 in that order. */
#define XI_REGULAR_DAYS  3          /* distinct days heard (xi_reg_note) */
#define XI_SMALL_STORE   (2u * 1024u * 1024u)

static bool xi_is_written(uint8_t type);
static bool xi_by_us(const xprsidx_t *st, const xi_rec_t *r);

/* A letter: what is held for a person who is away (store-and-forward.md 5.5:
 * messages AND receipts), and a reaction to one. */
static bool xi_is_letter(uint8_t type)
{
    return type == XI_T_MESSAGE || type == XI_T_RECEIPT || type == XI_T_REACTION;
}

static bool xi_is_human(uint8_t type)
{
    return xi_is_written(type) || type == XI_T_RECEIPT || type == XI_T_STATUS ||
           type == XI_T_MODERATE || type == XI_T_MAILBOX || type == XI_T_PASSAGE ||
           type == XI_T_CHANNEL || type == XI_T_REPORT;
}

bool xprsindex_wire_is_human(const char *wire, int len)
{
    if (!wire || len <= 0 || !xprs_looks_like((const uint8_t *)wire, len)) return false;
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return false;
    char type[16];
    xprs_type(&p, type, sizeof type);
    const int code = xprsidx_type_code(type);
    return xi_is_human((uint8_t)code) || code == XI_T_IDENTITY;
}

static bool xi_is_regular(const xprsidx_t *st, const char *call)
{
    if (!call || !*call) return false;
    for (int i = 0; i < st->reg_n; i++)
        if (xi_base_eq(st->reg[i].call, call)) return st->reg[i].days >= XI_REGULAR_DAYS;
    return false;
}

static int xi_rank(const xprsidx_t *st, const xi_rec_t *r)
{
    if (xi_is_human(r->type) || xi_by_us(st, r)) return 0;
    /* A key opens a sealed letter, and the author's identity is usually
     * heard before the letter it opens (the presence ring keeps one copy). */
    if (r->type == XI_T_IDENTITY) return 0;
    if (r->to[0] && ((st->own[0] && xi_base_eq(r->to, st->own)) ||
                     (st->mine && st->mine(r->to)))) return 0;
    return xi_is_regular(st, r->from) ? 1 : 2;
}

/* A store this small (a C3's flash) keeps ranks 0 and 1 only: writing every
 * beacon and every station's history ask and retiring them again kept its
 * flash busy without a pause, its heap down to 2 KB and its queue
 * dropping what people wrote (2026-12-10). */
static bool xi_small(const xprsidx_t *st)
{
    return st->max_bytes && st->max_bytes < XI_SMALL_STORE;
}

static int xi_class_of(const xprsidx_t *st, const xi_rec_t *r)
{
    /* Mail is a letter for somebody: a message, a receipt, a reaction.
     * Other stations' commands and results carry a d: too, and were carried
     * forward at every retirement as if they were (C3, 2026-12-10); they are
     * still served to their two parties only (xi_may_serve). */
    if (!(r->flags & XI_F_MAIL) || !xi_is_letter(r->type))
        return xi_is_alert(r) ? 2 : 1;
    /* Left here first-hand, sealed, for whoever arrives: the station is
     * where the two meet, and nothing else holds a copy. */
    if (r->flags & XI_F_LEFT) return 3;
    /* A visitor this station took in as their mailbox (12.8.3 step zero)
     * is a declarer whose declaration may not have been filed yet. */
    return (xi_declared(st, r->to) || xi_served_slot(st, r->to) >= 0) ? 3 : 2;
}

/* A t:mailbox whose hold: names this station: remember the declarer.
 * Called from the add path (RAM only; the writer task persists). */
/* A field's timestamp on a parsed packet, or 0. */
static uint32_t xi_field_ts(const xprs_t *p, const char *key)
{
    int vlen = 0;
    const char *v = xprs_get(p, key, &vlen);
    return v ? xi_ts_to_epoch(v, vlen) : 0;
}

/* A verified t:mailbox (9.12): remembered with its window and its hold:
 * list, this station's place in it (-1 when not named: still worth keeping,
 * because 12.8.1 routes held mail by exactly this answer), or, carrying
 * `remove:mailbox r:<id>`, the withdrawal of one by the same author
 * (9.12.2). Called only for a record whose signature held, on the task
 * that judged it. */
static void xi_decl_note_rec(xprsidx_t *st, const xi_rec_t *r)
{
    xprs_t p;
    if (!xprs_parse(r->wire, r->len, &p)) return;
    int vlen = 0;
    const char *rm = xprs_get(&p, "remove", &vlen);
    if (rm && vlen == 7 && strncmp(rm, "mailbox", 7) == 0) {
        const char *rid = xprs_get(&p, "r", &vlen);
        if (!rid || vlen <= 0) return;
        for (int i = 0; i < st->decl_n; i++) {
            if (!xi_base_eq(st->decl[i].from, r->from)) continue;
            if ((int)strlen(st->decl[i].id) != vlen ||
                strncmp(st->decl[i].id, rid, (size_t)vlen) != 0) continue;
            XI_LOGI("mailbox declaration %s by %s withdrawn", st->decl[i].id, r->from);
            st->decl[i] = st->decl[--st->decl_n];
            st->decl_dirty = true;
            return;
        }
        return;
    }
    /* The archives it names: `archive:`, or `hold:`, the key's earlier name,
     * in a packet that has only that (XPRS.md 9.12). */
    const char *v = xprs_get(&p, "archive", &vlen);
    if (!v || vlen <= 0) v = xprs_get(&p, "hold", &vlen);
    if (!v || vlen <= 0 || vlen >= (int)sizeof st->decl[0].hold) return;
    /* Where this station stands in the comma-separated list, if anywhere. */
    int pos = -1, k = 0;
    const char *q = v, *end = v + vlen;
    while (q < end) {
        const char *c = q;
        while (q < end && *q != ',') q++;
        char one[XPRSIDX_CALL_LEN];
        int n = (int)(q - c);
        if (n > 0 && n < (int)sizeof one) {
            memcpy(one, c, (size_t)n);
            one[n] = 0;
            if (st->own[0] && xi_base_eq(one, st->own) && pos < 0) pos = k;
        }
        k++;
        if (q < end) q++;
    }
    /* The same packet again (a relay's copy, a catch-up replay): nothing new. */
    for (int i = 0; i < st->decl_n; i++)
        if (strcmp(st->decl[i].id, r->id) == 0) return;
    int slot = -1;
    if (st->decl_n < XPRSIDX_DECL_MAX) {
        slot = st->decl_n++;
    } else {
        /* Full: an expired one goes first, then the oldest that does not
         * name us, then the oldest that does. */
        uint32_t now = xi_wall();
        for (int i = 0; i < st->decl_n && slot < 0; i++)
            if (now && st->decl[i].until && now > st->decl[i].until) slot = i;
        for (int want = -1; want <= 0 && slot < 0; want++)
            for (int i = 0; i < st->decl_n; i++)
                if ((want < 0 ? st->decl[i].pos < 0 : st->decl[i].pos >= 0) &&
                    (slot < 0 || st->decl[i].ts < st->decl[slot].ts)) slot = i;
        if (slot < 0) return;
        XI_LOGW("declarations full: %s's makes room for %s's", st->decl[slot].from, r->from);
    }
    xi_copy(st->decl[slot].from, XPRSIDX_CALL_LEN, r->from, -1);
    xi_copy(st->decl[slot].id, XPRSIDX_ID_LEN, r->id, -1);
    st->decl[slot].pos = (int8_t)pos;
    memcpy(st->decl[slot].hold, v, (size_t)vlen);
    st->decl[slot].hold[vlen] = 0;
    st->decl[slot].since = xi_field_ts(&p, "since");
    st->decl[slot].until = xi_field_ts(&p, "until");
    st->decl[slot].ts = r->ts;
    st->decl_dirty = true;
    XI_LOGI("mailbox declaration: %s holds at %s%s", r->from, st->decl[slot].hold,
            pos >= 0 ? " (us among them)" : "");
}

int xprsindex_holders_for(xprsidx_t *st, const char *call, uint32_t now,
                          char *out, size_t cap)
{
    if (!st || !call || !*call || !out || !cap) return 0;
    out[0] = 0;
    if (!now) now = xi_wall();
    XI_LOCK(st);
    /* The narrowest active window wins (9.12.1); open-ended is widest. */
    int best = -1;
    uint64_t bestw = UINT64_MAX;
    for (int i = 0; i < st->decl_n; i++) {
        if (!xi_base_eq(st->decl[i].from, call) || !xi_decl_active(st, i, now)) continue;
        uint64_t w = (st->decl[i].since || st->decl[i].until)
                   ? (uint64_t)(st->decl[i].until ? st->decl[i].until : UINT32_MAX)
                     - st->decl[i].since
                   : UINT64_MAX - 1;
        if (w < bestw || (w == bestw && best >= 0 && st->decl[i].ts > st->decl[best].ts)) {
            best = i; bestw = w;
        }
    }
    int n = 0;
    size_t used = 0;
    bool served = xi_served_slot(st, call) >= 0;
    bool own_in = false;
    if (best >= 0) {
        char tmp[40];
        xi_copy(tmp, sizeof tmp, st->decl[best].hold, -1);
        for (char *t = strtok(tmp, ","); t; t = strtok(NULL, ","))
            if (st->own[0] && xi_base_eq(t, st->own)) own_in = true;
    }
    if (served && st->own[0] && !own_in) {
        used = (size_t)snprintf(out, cap, "%s", st->own);
        n = 1;
    }
    if (best >= 0 && used < cap) {
        used += (size_t)snprintf(out + used, cap - used, "%s%s", n ? "," : "", st->decl[best].hold);
        for (const char *c = st->decl[best].hold; *c; c++) if (*c == ',') n++;
        n++;
    }
    if (used >= cap) out[cap - 1] = 0;
    XI_UNLOCK(st);
    return n;
}

/* The record's own until:, or 0. Parsed from the stored wire. */
static uint32_t xi_rec_until(const xi_rec_t *r)
{
    xprs_t p;
    if (!xprs_parse(r->wire, r->len, &p)) return 0;
    int vlen = 0;
    const char *v = xprs_get(&p, "until", &vlen);
    if (v) return xi_ts_to_epoch(v, vlen);
    /* Mail left at a meeting point waits a year, then makes room. */
    return (r->flags & XI_F_LEFT) && r->ts ? r->ts + XI_LEFT_KEEP_S : 0;
}

/* A standing alert (XPRS.md 25.3): a warning or a notice for this place
 * only, with an end. Kept with custody mail (12.11), because it is a
 * delivery still owed to whoever arrives next. Its withdrawal carries the
 * same until: and is kept by the same rule, or eviction would bring a
 * withdrawn alert back. Expiry is the caller's until: check, which is
 * skipped when the clock is not trusted: an alert on a station with no
 * clock is kept until withdrawn, as 25.3 says. */
static bool xi_is_alert(const xi_rec_t *r)
{
    if (r->type != XI_T_WARNING && r->type != XI_T_INFO) return false;
    xprs_t p;
    if (!xprs_parse(r->wire, r->len, &p)) return false;
    if (xprs_scope_reach(&p) != XPRS_REACH_LOCAL) return false;
    int vlen = 0;
    return xprs_get(&p, "until", &vlen) != NULL && vlen > 0;
}

/* ── The owner's kinds (xprsindex.h, "The owner's view of the store") ──── */

enum { XI_K_NONE = 0, XI_K_MINE, XI_K_MAIL, XI_K_OTHERS };

/* Written by this station or one of its owners: the author alone decides,
 * whatever the record is. */
static bool xi_by_us(const xprsidx_t *st, const xi_rec_t *r)
{
    if (st->own[0] && xi_base_eq(r->from, st->own)) return true;
    return st->mine && st->mine(r->from);
}

/* What a person writes, as against what a station says about itself
 * (status, identity, answers to commands): the part of "ours" an owner
 * means by "my messages", and the part that is never evicted. Identities
 * are left out on purpose: announced again and again, carrying every copy
 * would fill the store with one station's key. */
static bool xi_is_written(uint8_t type)
{
    switch (type) {
    case XI_T_MESSAGE: case XI_T_REACTION: case XI_T_BLOG:  case XI_T_EVENT:
    case XI_T_WARNING: case XI_T_SOS:      case XI_T_INFO:  case XI_T_PLACE:
    case XI_T_POLL:    case XI_T_FILE:     case XI_T_OFFER: case XI_T_NEED:
        return true;
    default:
        return false;
    }
}

static int xi_kind_of(const xprsidx_t *st, const xi_rec_t *r)
{
    bool ours = xi_by_us(st, r);
    if (ours && xi_is_written(r->type)) return XI_K_MINE;
    if (r->flags & XI_F_MAIL) return XI_K_MAIL;
    if (ours || r->type == XI_T_IDENTITY || xi_is_alert(r)) return XI_K_NONE;
    return XI_K_OTHERS;
}

/* What a record costs the volume: its header, its bytes, its table slot. */
static uint32_t xi_rec_cost(const xi_rec_t *r)
{
    return (uint32_t)sizeof(xi_vhdr_t) + r->len + 4u;
}

/* Over budget? Delete the oldest segment, carrying mail forward (36.11).
 * Writer task only, lock held. One segment per call -- the writer loops. */
/* Bytes the store actually occupies: every segment file, as the volume
 * counts it. Summed at open and kept as records are appended and segments go.
 *
 * It used to be the index span times 320, which was right while every record
 * was 320 bytes. Before that it billed nseg * XI_RECS_PER_SEG, which charged
 * the part-full active segment as full: a store with two segments and one
 * record in the second was charged for 8192 records and evicted at half its
 * real budget. */
static uint64_t xi_used_bytes(const xprsidx_t *st)
{
    return st->used_bytes;
}

/* On the host there is no card, no FatFs and no power cut, so fsync buys
 * nothing a test can observe — while costing everything. The host build has no
 * writer task to batch behind (xi_write_rec_fwd calls this per record), and the
 * suite writes 18,000 of them: 1,913 fsyncs at ~15 ms each turned a 3-second
 * test into 4m34s of a process blocked in the ext4 journal. It looks hung, and
 * it was killed as such more than once.
 *
 * fflush stays. That is the half the test can see: it pushes stdio's buffer out
 * so any reopen inside the test reads what was written. Every assertion keeps
 * its meaning; only the durability guarantee, which no host test can exercise,
 * is dropped. */
/* (XI_FSYNC is defined near the top of the file.) */

/*
 * Drop the entries of each type tail that point outside the kept records.
 *
 * A tail gains four bytes for every record of its type and nothing ever took
 * them out, so it outgrew the records it indexes: a year of traffic is a few
 * hundred kilobytes of pointers at segments long gone, which on a volume
 * under a megabyte is the whole archive budget. Every entry outside the live
 * range goes, wherever it is: on a C3 whose tails held 51,000 entries for
 * 6,400 records (2026-11-11) the dead were not a prefix.
 *
 * The survivors are written once, front to back, into a file beside the tail
 * that then takes its name. It used to be compacted in place, and LittleFS
 * keeps a file as a chain of blocks that ends at its start: a write in the
 * middle copies everything behind it again. A tail was copied whole for every
 * 64 entries, under the store's lock, and a T-Deck with 41,000 records was
 * restarted by its watchdog after a minute of it (2026-12-31).
 *
 * And a slice at a time, like the retirement it follows, so a reader never
 * waits for more than a slice. Readers in between read the old tail, whose
 * dead entries they skip as they always did; what is heard in between is
 * appended to the old tail, and the copy goes on until it has that too.
 *
 * Writer task (or open(), before there is one), lock held.
 */
#define XI_TAIL_TRIM_MIN  1024u   /* bytes of dead entries worth a rewrite... */
#define XI_TAIL_TRIM_PART 8u      /* ...and at least this part of the tail */

static bool xi_slice_over(const xprsidx_t *st, int64_t t0, uint32_t done);

static bool xi_tail_dead(const xprsidx_t *st, uint32_t index)
{
    return index == 0 || index < st->oldest_first || index >= st->next_index;
}

/* The tail in hand is done with, one way or another: on to the next. */
static void xi_trim_next(xprsidx_t *st)
{
    st->tt.type++;
    st->tt.copying = false;
    st->tt.i = st->tt.dead = st->tt.kept = 0;
    if (st->tt.type >= XI_T__COUNT) st->tt.on = false;
}

/* One tail as far as the slice goes. Returns false when the slice is over. */
static bool xi_trim_one(xprsidx_t *st, int64_t t0, uint32_t *done)
{
    char path[96], npath[96];
    xi_type_path(st, path, sizeof path, st->tt.type);
    xi_type_new_path(st, npath, sizeof npath, st->tt.type);
    const uint32_t size = xi_file_size(path);
    if (size < XI_TAIL_TRIM_MIN) { xi_trim_next(st); return true; }
    const uint32_t total = size / 4u;
    FILE *f = xi_fopen_pressed(st, path, "rb");
    if (!f) {
        XI_LOGW("type tail %s: cannot open to trim (errno %d)", path, errno);
        if (st->tt.copying) remove(npath);
        xi_trim_next(st);
        return true;
    }
    FILE *w = NULL;
    if (st->tt.copying && !(w = xi_fopen_pressed(st, npath, "ab"))) {
        XI_LOGW("type tail %s: no copy (errno %d), kept as it is", path, errno);
        fclose(f);
        remove(npath);
        xi_trim_next(st);
        return true;
    }
    uint32_t win[64];
    bool readable = fseek(f, (long)st->tt.i * 4L, SEEK_SET) == 0, wrote = true, over = false;
    while (readable && wrote && st->tt.i < total) {
        if (xi_slice_over(st, t0, *done)) { over = true; break; }
        const uint32_t take = total - st->tt.i < 64u ? total - st->tt.i : 64u;
        if (fread(win, 4, take, f) != take) { readable = false; break; }
        uint32_t m = 0;
        for (uint32_t k = 0; k < take; k++) {
            if (xi_tail_dead(st, win[k])) st->tt.dead++;
            else win[m++] = win[k];
        }
        if (w && m) wrote = fwrite(win, 4, m, w) == m;
        st->tt.kept += m;
        st->tt.i += take;
        *done += 1;
    }
    fclose(f);
    if (w) {
        if (fflush(w) != 0) wrote = false;
        if (!over) XI_FSYNC(w);
        if (fclose(w) != 0) wrote = false;
    }
    if (!readable) {
        /* Seen: a tail the full volume damaged. It answers nothing. */
        XI_LOGW("type tail %s: unreadable, removed", path);
        if (st->tt.copying) remove(npath);
        remove(path);
        xi_trim_next(st);
        return true;
    }
    if (!wrote) {
        XI_LOGW("type tail %s: no room for the copy, kept as it is", path);
        remove(npath);
        xi_trim_next(st);
        return true;
    }
    if (over) return false;
    if (!st->tt.copying) {
        const uint32_t dead = st->tt.dead;
        if (dead >= total) {
            /* Nothing alive: the file goes, which needs no room at all. */
            if (remove(path) != 0)
                XI_LOGW("type tail %s: not removed (errno %d)", path, errno);
            xi_trim_next(st);
        } else if (dead * 4u < XI_TAIL_TRIM_MIN || dead < total / XI_TAIL_TRIM_PART) {
            xi_trim_next(st);
        } else {
            remove(npath);                /* whatever a power cut left */
            st->tt.copying = true;
            st->tt.i = st->tt.dead = st->tt.kept = 0;
        }
        return true;
    }
    /* FatFs does not rename onto a file that exists. A power cut between the
     * two leaves the copy, which open() gives its name (xi_tails_adopt). */
    remove(path);
    if (rename(npath, path) != 0)
        XI_LOGW("type tail %s: the copy kept its name (errno %d)", path, errno);
    XI_LOGI("type tail %s: %u entries dropped, %u kept", path,
            (unsigned)st->tt.dead, (unsigned)st->tt.kept);
    xi_trim_next(st);
    return true;
}

/* Returns true while there are tails to look at (call again). */
static bool xi_trim_step(xprsidx_t *st)
{
    if (!st->tt.on) return false;
#ifdef XPRSIDX_HOST_TEST
    const int64_t t0 = 0;
#else
    const int64_t t0 = esp_timer_get_time();
#endif
    uint32_t done = 0;
    xi_tail_close(st);          /* what is pending belongs to the tail */
    xi_read_close(st);          /* the copy needs the descriptors */
    while (st->tt.on && xi_trim_one(st, t0, &done)) {}
    return st->tt.on;
}

static void xi_trim_begin(xprsidx_t *st)
{
    memset(&st->tt, 0, sizeof st->tt);
    st->tt.on = true;
}

/* All of it at once: open(), before anybody can wait for the store. */
static void xi_tails_trim(xprsidx_t *st)
{
    xi_trim_begin(st);
    while (xi_trim_step(st)) {}
}

/* A copy a power cut left behind: it is the tail when the tail is gone (it
 * was whole by then), and rubbish when the tail is still there. */
static void xi_tails_adopt(xprsidx_t *st)
{
    for (int t = 0; t < XI_T__COUNT; t++) {
        char path[96], npath[96];
        struct stat sb;
        xi_type_new_path(st, npath, sizeof npath, t);
        if (stat(npath, &sb) != 0) continue;
        xi_type_path(st, path, sizeof path, t);
        if (stat(path, &sb) == 0) remove(npath);
        else if (rename(npath, path) != 0)
            XI_LOGW("type tail %s: left without its copy (errno %d)", path, errno);
    }
}

/*
 * Is the VOLUME short of room, whatever the archive's own budget says?
 *
 * The budget counts the archive's bytes; the volume counts everybody's
 * clusters. On a C3 (792 KB, 4 KB clusters) the archive was inside its
 * 633 KB budget at 382 KB while the volume had 0 KB free (2026-11-14): the
 * log, the gossip buckets and the cluster slack of every small file took the
 * rest, and a full volume cannot roll a segment, store a file or keep a log.
 * The archive is the store that can give room back, so it does: it keeps an
 * eighth of the volume free (at least 64 KB, at most 4 MB) by dropping its
 * oldest segment, the same way the budget does.
 */
#define XI_FREE_FLOOR_MIN (64ull * 1024u)
#define XI_FREE_FLOOR_MAX (4ull * 1024u * 1024u)
static bool xi_volume_tight(const xprsidx_t *st)
{
    uint64_t tot = xi_card_total(st->dir);
    if (!tot) return false;                       /* unknown: the budget alone */
    uint64_t floor = tot / 8u;
    if (floor < XI_FREE_FLOOR_MIN) floor = XI_FREE_FLOOR_MIN;
    if (floor > XI_FREE_FLOOR_MAX) floor = XI_FREE_FLOOR_MAX;
    return xi_card_free(st->dir) < floor;
}

static void xi_active_close(xprsidx_t *st, bool seal);   /* below, with the writer */
static void xi_sync(xprsidx_t *st);         /* below, with the queries */

/* Is a clear (xprsindex_clear_others) due to retire the oldest segment now?
 * Done once every segment below purge_upto is gone. It waits while records
 * numbered before the clear are still in the write queue: they belong to
 * the segment being retired, which would otherwise be reopened behind it. */
static bool xi_purge_due(xprsidx_t *st)
{
    if (!st->purge_upto) return false;
    if (st->nseg == 0 || st->oldest_first >= st->purge_upto) {
        XI_LOGI("clear: other people's records are gone");
        st->purge_upto = st->purge_wait = 0;
        return false;
    }
    return st->written_end >= st->purge_wait || st->q_count == 0;
}

/* How long one slice may hold the writer. Heard records come first: a
 * slice ends as soon as one is waiting (the queue is eight records on the
 * C3, and a channel answering history fills it in a second), or after
 * 0.3 s. Only when the store is in trouble -- the volume short of room, or
 * an eighth past its budget -- does a slice take up to 0.8 s and leave
 * the queue to fill half way, so a retirement still keeps up with a busy
 * channel (with four records a slice it did not, and the C3's volume
 * filled). The writer drains and comes straight back. */
#define XI_SLICE_US         (300 * 1000)
#define XI_SLICE_URGENT_US  (800 * 1000)

#ifdef XPRSIDX_HOST_TEST
/* The host has no clock on its slices; a test that wants them short says after
 * how many steps one ends. 0: never. */
uint32_t xprsindex_test_slice;
#endif

/* Time to hand the writer back? On the host only when a test asks. */
static bool xi_slice_over(const xprsidx_t *st, int64_t t0, uint32_t done)
{
#ifdef XPRSIDX_HOST_TEST
    (void)st; (void)t0;
    return xprsindex_test_slice && done >= xprsindex_test_slice;
#else
    const bool urgent = st->ev.tight ||
        (st->max_bytes && st->used_bytes > st->max_bytes + st->max_bytes / 8u);
    /* Not even one record while one heard is waiting, unless in trouble. */
    if (!urgent && st->q_count > 0) return true;
    if (done == 0) return false;
    const int64_t took = esp_timer_get_time() - t0;
    if (urgent) return took > XI_SLICE_URGENT_US || st->q_count >= XI_QUEUE_LEN / 2;
    return took > XI_SLICE_US;
#endif
}

/* ── The owner's kinds, counted as the store changes ─────────────────────
 *
 * mine / mail / others (xi_kind_of) in rows and bytes, kept up to date by
 * every write and every eviction, so cmd:zstore answers from memory. The
 * records already on the volume when the store opened are counted by a
 * walk the writer does a few at a time when it has nothing else to do, or
 * not at all when kinds.txt says what they were (saved on the writer's
 * tick and at close, valid while the oldest segment is the one it names).
 *
 * A record is counted when its index is below the walk's cursor or at or
 * past where the walk ends (written after it began). Eviction subtracts
 * what it reads in its first pass if counted; a carried record comes back
 * through xi_write_rec with a new index, and is added there.
 */
static bool xi_kc_counted(const xprsidx_t *st, uint32_t index)
{
    if (index >= st->kc_skip_lo && index < st->kc_skip_hi) return false;
    return index < st->kc_cursor || index >= st->kc_end;
}

static void xi_kc_note(xprsidx_t *st, const xi_rec_t *r, int sign)
{
    int k = xi_kind_of(st, r);
    if (k == XI_K_NONE) return;
    uint64_t b = xi_rec_cost(r);
    if (sign > 0) {
        st->kc_n[k] += 1;
        st->kc_b[k] += b;
    } else {
        st->kc_n[k] = st->kc_n[k] ? st->kc_n[k] - 1 : 0;
        st->kc_b[k] = st->kc_b[k] > b ? st->kc_b[k] - b : 0;
    }
    st->kc_dirty = true;
}

static void xi_kc_path(const xprsidx_t *st, char *out, size_t cap)
{
    snprintf(out, cap, "%s/kinds.txt", st->dir);
}

/* Start counting from nothing: everything on the volume is to be walked. */
static void xi_kc_restart(xprsidx_t *st)
{
    memset(st->kc_n, 0, sizeof st->kc_n);
    memset(st->kc_b, 0, sizeof st->kc_b);
    st->kc_cursor = st->oldest_first;
    st->kc_end = st->next_index;
    st->kc_skip_lo = st->kc_skip_hi = 0;
    st->kc_valid = st->kc_cursor >= st->kc_end;
    st->kc_dirty = true;
}

/* At open: what kinds.txt says, when it still describes this store. */
static void xi_kc_load(xprsidx_t *st)
{
    xi_kc_restart(st);
    char path[96];
    xi_kc_path(st, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    unsigned long upto = 0, oldest = 0;
    unsigned long n[4] = {0};
    unsigned long long b[4] = {0};
    /* A line, then sscanf: fscanf alone links newlib's file scanner, 9 KB
     * of a slot that had none to spare (e-paper, 2026-12-11). */
    char line[160];
    bool have = fgets(line, sizeof line, f) != NULL;
    fclose(f);
    int got = have ? sscanf(line, "XKC1 %lu %lu %lu %llu %lu %llu %lu %llu", &upto, &oldest,
                            &n[XI_K_MINE], &b[XI_K_MINE], &n[XI_K_MAIL], &b[XI_K_MAIL],
                            &n[XI_K_OTHERS], &b[XI_K_OTHERS]) : 0;
    if (got != 8 || oldest != st->oldest_first || upto > st->next_index ||
        upto < st->oldest_first) return;
    for (int k = 1; k < 4; k++) { st->kc_n[k] = (uint32_t)n[k]; st->kc_b[k] = b[k]; }
    /* Counted up to [upto]; what was written after the save is walked. */
    st->kc_cursor = (uint32_t)upto;
    st->kc_end = st->next_index;
    st->kc_valid = st->kc_cursor >= st->kc_end;
    st->kc_dirty = false;
}

/* Lock held. Only a complete count, taken between evictions, is saved:
 * then every record below written_end is in it. */
static void xi_kc_save(xprsidx_t *st)
{
    if (!st->kc_valid || st->ev.on || !st->kc_dirty) return;
    char path[96];
    xi_kc_path(st, path, sizeof path);
    FILE *f = xi_fopen_pressed(st, path, "w");
    if (!f) return;
    fprintf(f, "XKC1 %lu %lu %lu %llu %lu %llu %lu %llu\n",
            (unsigned long)st->written_end, (unsigned long)st->oldest_first,
            (unsigned long)st->kc_n[XI_K_MINE], (unsigned long long)st->kc_b[XI_K_MINE],
            (unsigned long)st->kc_n[XI_K_MAIL], (unsigned long long)st->kc_b[XI_K_MAIL],
            (unsigned long)st->kc_n[XI_K_OTHERS], (unsigned long long)st->kc_b[XI_K_OTHERS]);
    fclose(f);
    st->kc_dirty = false;
}

/* Walk up to [max] records of the ones the count has not seen. Lock held.
 * The segment being retired is stepped over and marked not counted: it
 * goes whole, and what it carries is counted when written again. (Waiting
 * for it instead waited for ever on a store that sits at its budget,
 * where a retirement is always under way.) Waits for records numbered but
 * not yet written. Returns true when it did any work. */
static bool xi_kc_walk(xprsidx_t *st, uint32_t max)
{
    if (st->kc_valid || !st->kc_go) return false;
    if (st->kc_cursor < st->oldest_first) st->kc_cursor = st->oldest_first;
    if (st->ev.on && st->kc_cursor >= st->ev.first && st->kc_cursor < st->ev.seg_end) {
        st->kc_skip_lo = st->ev.first;
        st->kc_skip_hi = st->ev.seg_end;
        st->kc_cursor = st->ev.seg_end;
    }
    uint32_t stop = st->kc_end;
    if (st->written_end < stop && st->q_count) stop = st->written_end;
    xi_rec_t r;
    uint32_t done = 0;
#ifdef XPRSIDX_HOST_TEST
    const int64_t t0 = 0;
#else
    const int64_t t0 = esp_timer_get_time();
#endif
    for (; done < max && st->kc_cursor < stop && !xi_slice_over(st, t0, done);
         done++, st->kc_cursor++) {
        if (st->kc_cursor >= st->written_end) continue;     /* never written: a hole */
        if (xi_read_rec(st, st->kc_cursor, &r)) xi_kc_note(st, &r, +1);
    }
    if (st->kc_cursor >= st->kc_end) {
        st->kc_valid = true;
        XI_LOGI("kinds counted: mine %u, mail %u, others %u",
                (unsigned)st->kc_n[XI_K_MINE], (unsigned)st->kc_n[XI_K_MAIL],
                (unsigned)st->kc_n[XI_K_OTHERS]);
    }
    return done > 0;
}

/* ── Eviction, a slice at a time ────────────────────────────────────────
 *
 * Retiring a segment reads every record in it and writes back what is
 * carried -- on the C3's flash ~200 ms a record carried, so a segment of
 * mail is most of a minute. Done in one go by the writer task, that
 * minute was a minute in which nothing heard was written: the queue
 * filled and records were dropped (700 during one clear, 2026-11-29). So
 * a retirement is a job, [budget] records per call; the writer drains the
 * queue between calls. Readers in between may see a carried record twice
 * (same identifier), as they already could.
 */


/* Set up the retirement of the oldest segment, or say there is none to do. */
static bool xi_evict_begin(xprsidx_t *st)
{
    const bool purge = xi_purge_due(st);
    if (!purge && st->nseg < 2) return false;
    uint64_t used = xi_used_bytes(st);
    const bool over = st->max_bytes && used > st->max_bytes;
    const bool tight = !over && xi_volume_tight(st);
    if (!over && !tight && !purge) return false;

    uint32_t first = st->oldest_first;
    if (first == st->active_first) {
        if (!purge) return false;                    /* never the active one */
        /* A clear retires the segment being written too: close it, and the
         * next record (a carried one, or the next heard) starts the
         * segment the clear numbered from. */
        xi_zone_flush(st);
        /* Sealed: carry-forward reads it back through the cursor. */
        xi_active_close(st, true);
        st->active_first = xi_seg_of(st, st->next_index);
        if (st->active_first == first) {             /* cannot happen: the clear rolled */
            st->purge_upto = st->purge_wait = 0;
            return false;
        }
    }

    char path[96];
    xi_seg_path(st, path, sizeof path, first);
    /* Read through the scan cursor, which knows both formats and never reads
     * past what the file holds. */
    xi_read_close(st);
    xi_rec_t peek;
    (void)xi_read_rec(st, first, &peek);
    const bool readable = st->read_fp != NULL;
    if (purge && !readable) {
        /* A clear deletes only what it has read and judged; a segment it
         * cannot read may hold somebody's mail. Left for eviction. */
        XI_LOGE("clear: %s unreadable (%s), stopping", path, strerror(errno));
        st->purge_upto = st->purge_wait = 0;
        return false;
    }
    /* Not fatal -- the segment is still dropped -- but it means 36.11 carried
     * nothing forward, so mail somebody asked for is gone. Never silently. */
    if (tight) XI_LOGW("volume short of room: %s goes, the archive inside its budget", path);
    if (!readable) {
        XI_LOGE("evicting %s WITHOUT carry-forward: %s", path, strerror(errno));
        xi_kc_restart(st);              /* what it held cannot be subtracted */
    }
    memset(&st->ev, 0, sizeof st->ev);
    st->ev.on = true;
    st->ev.purge = purge;
    st->ev.tight = tight;
    st->ev.readable = readable;
    st->ev.first = first;
    st->ev.seg_end = first + st->recs;
    st->ev.i = first;
    /* The size BEFORE anything is carried: what deleting it gives back,
     * its table included. */
    st->ev.seg_size = xi_file_size(path);
    {
        char tpath[96];
        xi_tab_path(st, tpath, sizeof tpath, first);
        st->ev.seg_size += xi_file_size(tpath);
    }
    uint32_t now = (uint32_t)time(NULL);
    st->ev.now = now < 1700000000u ? 0 : now;
    /* What the store will hold once this segment is gone. If that is still
     * over budget, class 2 is what pays: dropping other people's carried mail
     * is the price of keeping the mail of stations that chose this one. A
     * tight volume carries only what 36.11 keeps longest. */
    const uint64_t after_evict = used > st->ev.seg_size ? used - st->ev.seg_size : 0;
    st->ev.room_c2 = !tight && after_evict <= st->max_bytes;
    return true;
}

/* The segment is done with: delete it and move the oldest on. */
static void xi_evict_finish(xprsidx_t *st)
{
    const uint32_t first = st->ev.first;
    char path[96];
    xi_seg_path(st, path, sizeof path, first);
    xi_read_close(st);
    /* What was carried forward is on the card before the only other copy
     * goes: a power cut between the two must not lose held mail. */
    if (st->ev.carried) {
        xi_sync_card(st);
        st->unsynced = 0;
        st->sync_now = false;
    }
    unlink(path);
    {
        char tpath[96];
        xi_tab_path(st, tpath, sizeof tpath, first);
        unlink(tpath);                    /* a .v3's table; nothing for the others */
    }
    st->nseg--;
    st->used_bytes = st->used_bytes > st->ev.seg_size ? st->used_bytes - st->ev.seg_size : 0;
    /* The next-lowest segment becomes the oldest. Probed with stat() rather
     * than walked with readdir(): the FAT VFS deadlocks a directory walk
     * against a concurrent writer on the same volume (docs/esp32.md), and
     * eviction runs while the station is up, not at boot. Segment firsts are
     * multiples of the slot count, so stepping is exact; the loop only ever
     * steps past a gap left by a segment removed out of band, and stops at
     * the active segment, which always exists. */
    uint32_t next_oldest = st->active_first;
    for (uint32_t cand = first + st->recs;
         cand <= st->active_first; cand += st->recs) {
        char probe[96];
        xi_seg_path(st, probe, sizeof probe, cand);
        struct stat sb;
        if (cand == st->active_first || stat(probe, &sb) == 0) {
            next_oldest = cand;
            break;
        }
    }
    st->oldest_first = next_oldest;
    xi_count_held(st);
    xi_trim_begin(st);                    /* the next slices (xi_evict_step) */
    /* Its ids are no longer held: a copy that comes back is new again. */
    xi_idset_fill(st);
    /* A dropped segment can take a callsign's last record with it, and the
     * cache cannot know which -- rebuild on the next ask. */
    st->dir_valid = false;
    XI_LOGI("evicted seg_%u: %d record(s) carried forward", (unsigned)first,
            st->ev.carried);
    /* Not a census here. Reading every message this store holds, under the
     * lock, each time a segment goes is the stall this component was cured
     * of once already (a board that answered in twenty seconds, 2026-11-22).
     * The authors already known stay known: one whose mail has all gone
     * keeps its identity a while longer, which costs a record. What was
     * left first-hand and not carried is counted off as it goes (below). */
    st->ev.on = false;
}

/* Over budget, short of room, or clearing? Retire the oldest segment,
 * carrying mail forward (36.11), [budget] records per call. Writer task
 * only, lock held. Returns true while there is work (call again). */
static bool xi_evict_step(xprsidx_t *st, uint32_t budget)
{
    /* The tails of the segment before this one first: never both at once. */
    if (st->tt.on) { xi_trim_step(st); return true; }
    if (!st->ev.on && !xi_evict_begin(st)) return false;
    /*
     * Two passes, because 36.11 is an ORDER and not a set. Pass 1 carries what
     * the station may not drop: mail for somebody who chose it, spool its
     * sender marked as mattering, and what the owners wrote. Pass 2 carries
     * everybody else's mail -- a favour -- and only while there is still room
     * for it. A clear is one pass: other people's records go, everything
     * else is carried, every class of mail, whatever the budget.
     *
     * Other people's mail (class 2) is carried only as far as the segment
     * still gives something back: half of it at most, counting what pass 1
     * had to carry, the newest first. Carried whole, a store full of mail
     * for strangers gave back six records of 256 per segment and retired
     * the next one fifty seconds later, for ever (C3, 2026-11-23: 250 of
     * 256 carried, the store held 48 s each time).
     */
    xi_rec_t r;
    uint32_t done = 0;
#ifdef XPRSIDX_HOST_TEST
    const int64_t t0 = 0;
#else
    const int64_t t0 = esp_timer_get_time();
#endif
    while (done < budget && !xi_slice_over(st, t0, done)) {
        if (!st->ev.readable || st->ev.i >= st->ev.seg_end || st->ev.i >= st->written_end) {
            /* End of a pass. */
            if (st->ev.readable && st->ev.pass == 0 && !st->ev.purge) {
                st->ev.pass = 1;
                st->ev.i = st->ev.first;
                const uint32_t half = st->recs / 2u;
                const uint32_t room = (uint32_t)st->ev.carried < half
                                    ? half - (uint32_t)st->ev.carried : 0u;
                st->ev.c2_skip = st->ev.c2_seen > room ? st->ev.c2_seen - room : 0u;
                if (st->ev.c2_skip)
                    XI_LOGI("evict: %u of %u carried-mail records let go to make room",
                            (unsigned)st->ev.c2_skip, (unsigned)st->ev.c2_seen);
                if (!st->ev.room_c2) {
                    XI_LOGI("evict: over budget after the segment goes - "
                            "carried mail dropped, declared mail kept");
                    st->ev.i = st->ev.seg_end;           /* pass 2 skipped */
                }
                continue;
            }
            xi_evict_finish(st);
            return true;
        }
        const uint32_t i = st->ev.i++;
        done++;
        if (!xi_read_rec(st, i, &r)) continue;
        const int pass = st->ev.pass;
        /* Every record of the segment is read once in the first pass: what
         * the count knew of it goes now, and what is carried is counted
         * again under its new index. */
        if (pass == 0 && xi_kc_counted(st, i)) xi_kc_note(st, &r, -1);
        uint32_t until = xi_rec_until(&r);
        if (until && st->ev.now && st->ev.now > until) {            /* expired */
            if (pass == 0 && (r.flags & XI_F_LEFT) && st->left_n) st->left_n -= 1;
            continue;
        }
        int cls = xi_class_of(st, &r);
        const int kind = xi_kind_of(st, &r);
        if (st->ev.purge) {
            if (kind == XI_K_OTHERS) continue;
            if (r.flags & XI_F_MAIL) xi_auth_add(st, r.from);
            r.flags |= XI_F_CARRIED;
            r.index = st->next_index++;
            if (xi_write_rec(st, &r)) st->ev.carried++;
            continue;
        }
        /* What the owners wrote is carried in the first pass, whatever
         * its class: a limit makes room from other people's records. */
        if (kind == XI_K_MINE) cls = 3;
        if (pass == 0 && cls == 2) { st->ev.c2_seen += 1; continue; }  /* waits for pass 2 */
        if (pass == 1 && cls != 2) continue;   /* already carried */
        if (pass == 1) {
            st->ev.c2_at += 1;
            if (st->ev.c2_at <= st->ev.c2_skip) {             /* the oldest go */
                if ((r.flags & XI_F_LEFT) && st->left_n) st->left_n -= 1;
                continue;
            }
        }
        /* What survives a full store: XPRS.md 36.11, which decides by
         * class first and age second, and within a class the oldest goes
         * first. The segment being retired IS the oldest, so the age half
         * is answered by which segment this is; what is left is to carry
         * the classes the section says to carry, and the spool is the class
         * it says goes first. (The spool used to be filtered by `urg:`,
         * which is 13.5's rule for a CARRIER, not 36.11's for an archiver.)
         * ...and the identity of whoever wrote mail held here: a sealed
         * letter opens only against its author's key, and the reader may
         * arrive months after the author's last announcement went with the
         * spool (seen on a C3, 2026-11-22). */
        if (cls == 1 &&
            !(r.type == XI_T_IDENTITY && xi_auth_has(st, r.from))) continue;
        if (r.flags & XI_F_MAIL) xi_auth_add(st, r.from);
        r.flags |= XI_F_CARRIED;
        r.index = st->next_index++;
        if (xi_write_rec(st, &r)) st->ev.carried++;
    }
    return true;
}

/* The whole of it, for the callers that may block (the host, which has no
 * writer task). */
static bool xi_evict_locked(xprsidx_t *st)
{
    bool any = false;
    while (xi_evict_step(st, UINT32_MAX)) any = true;
    return any;
}

void xprsindex_set_own(xprsidx_t *st, const char *call)
{
    if (!st || !call) return;
    xi_copy(st->own, sizeof st->own, call, -1);
    /* A v1 decl.txt line (the declarer alone) was loaded before the callsign
     * was known: it named this station, so it holds here. */
    for (int i = 0; i < st->decl_n; i++)
        if (!st->decl[i].hold[0] && st->decl[i].pos >= 0)
            xi_copy(st->decl[i].hold, sizeof st->decl[i].hold, st->own, -1);
}

uint32_t xprsindex_seg_records(uint64_t budget)
{
    const uint64_t full = sizeof(xi_vhdr_t) + XPRSIDX_WIRE_MAX + 4u;
    uint32_t recs = XI_RECS_PER_SEG;
    while (recs > 256u && (uint64_t)recs * full > budget / 8u) recs /= 2u;
    return recs;
}

void xprsindex_set_lora_local(xprsidx_t *st, bool local)
{
    if (st) st->lora_local = local;
}

int xprsidx_bearer_reach(int bearer, bool lora_local)
{
    switch (bearer) {
    case XI_B_LORA: return lora_local ? XPRS_REACH_LOCAL : XPRS_REACH_REGIONAL;
    case XI_B_RNS:
    case XI_B_TCP:  return XPRS_REACH_GLOBAL;
    default:        return XPRS_REACH_LOCAL;
    }
}

void xprsindex_set_max_bytes(xprsidx_t *st, uint64_t bytes)
{
    if (!st) return;
    if (bytes && (!st->max_bytes || bytes < st->max_bytes)) st->trim = true;
    st->max_bytes = bytes;
#ifndef XPRSIDX_HOST_TEST
    /* A lower budget is met now, not when the next packet is written. */
    if (st->trim && st->writer) xTaskNotifyGive(st->writer);
#endif
}

uint64_t xprsindex_max_bytes(const xprsidx_t *st)
{
    return st ? st->max_bytes : 0;
}

/* ── The owner's view (xprsindex.h) ────────────────────────────────────── */

void xprsindex_set_mine(xprsidx_t *st, bool (*mine)(const char *from))
{
    if (!st) return;
    XI_LOCK(st);
    st->mine = mine;
    st->kc_go = true;          /* the walk may count now: it knows who "mine" is */
    XI_UNLOCK(st);
}

bool xprsindex_kinds(xprsidx_t *st, xprsidx_tally_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!st || !st->ready) return false;
    XI_LOCK(st);
#ifdef XPRSIDX_HOST_TEST
    /* No writer task on the host: the walk happens here. */
    while (!st->kc_valid && xi_kc_walk(st, UINT32_MAX)) {}
#endif
    out->mine_n = st->kc_n[XI_K_MINE];     out->mine_b = st->kc_b[XI_K_MINE];
    out->mail_n = st->kc_n[XI_K_MAIL];     out->mail_b = st->kc_b[XI_K_MAIL];
    out->others_n = st->kc_n[XI_K_OTHERS]; out->others_b = st->kc_b[XI_K_OTHERS];
    bool valid = st->kc_valid;
    XI_UNLOCK(st);
    return valid;
}

bool xprsindex_clear_others(xprsidx_t *st)
{
    if (!st || !st->ready) return false;
    XI_LOCK(st);
    if (st->purge_upto) { XI_UNLOCK(st); return false; }
    /* Everything numbered so far is retired; what is numbered from here on
     * starts a segment of its own, so the one being written can go too. The
     * indices it leaves unfilled are holes, which every reader survives
     * (the same roll an old-format segment gets at open). */
    st->purge_wait = st->next_index;
    uint32_t base = xi_seg_of(st, st->next_index);
    if (st->next_index != base) st->next_index = base + st->recs;
    st->purge_upto = st->next_index;
    XI_LOGI("clear: other people's records below %u go", (unsigned)st->purge_upto);
#ifdef XPRSIDX_HOST_TEST
    while (xi_evict_locked(st)) {}
    xi_count_held(st);
#endif
    XI_UNLOCK(st);
#ifndef XPRSIDX_HOST_TEST
    if (st->writer) xTaskNotifyGive(st->writer);
#endif
    return true;
}

bool xprsindex_clearing(const xprsidx_t *st)
{
    return st && st->purge_upto != 0;
}

#ifdef XPRSIDX_HOST_TEST
void xprsindex_set_volinfo(xprsindex_volinfo_fn fn) { (void)fn; }
#else
static xprsindex_volinfo_fn s_volinfo;
void xprsindex_set_volinfo(xprsindex_volinfo_fn fn) { s_volinfo = fn; }
/* The volume's size and free space, by whatever filesystem it is. */
static bool xi_volinfo(const char *mount, uint64_t *total, uint64_t *freeb)
{
    if (!mount) return false;
    if (s_volinfo) return s_volinfo(mount, total, freeb);
    return esp_vfs_fat_info(mount, total, freeb) == ESP_OK;
}
#endif

uint64_t xprsindex_budget(const char *mount, uint64_t base, bool always_on)
{
#ifdef XPRSIDX_HOST_TEST
    (void)mount; (void)always_on;
    return base;
#else
    uint64_t total = 0, freeb = 0;
    if (!always_on) {
        /* The ordinary budget, but never more than four fifths of the
         * volume, for the reason given below: a store that fills its volume
         * takes the log, the statistics and the conversation down with it.
         * The Heltec V3's 3.8 MB volume was given 10 MB, so by design it
         * ran to zero free -- and a zero-free volume cannot roll a segment,
         * so eviction never got the chance to make room. */
        if (!xi_volinfo(mount, &total, &freeb) || !total)
            return base;
        uint64_t cap = total - total / 5u;
        return cap < base ? cap : base;
    }
    if (!xi_volinfo(mount, &total, &freeb) || !total) {
        XI_LOGW("always-on: cannot size %s, keeping the %llu MB budget",
                mount ? mount : "(null)",
                (unsigned long long)(base / (1024u * 1024u)));
        return base;
    }
    /* Four fifths of the volume. The rest is the log, the stats, the
     * declaration and regulars files, and FAT's own slack -- a store that
     * fills its volume takes the station's logs down with it. */
    uint64_t cap = total - total / 5u;
    /*
     * And a ceiling, which is NOT about space.
     *
     * Eviction drops the directory cache, and rebuilding it walks every
     * record the store holds. That walk is affordable because it is amortised
     * over a whole segment of appends -- but the factor is nseg, so on a
     * volume-sized store it stops being amortised and becomes a full read of
     * the card every time a segment goes. XPRSIDX_BUDGET_MAX is where that
     * trade is still sane (~3.3M records). Going deeper needs the directory
     * to be maintained across an eviction rather than rebuilt, which is the
     * archiver-to-archiver work, not this.
     */
    if (cap > XPRSIDX_BUDGET_MAX) cap = XPRSIDX_BUDGET_MAX;
    if (cap < base) cap = base;
    XI_LOGI("always-on: archive budget %llu MB on %s (%llu MB volume)",
            (unsigned long long)(cap / (1024u * 1024u)), mount,
            (unsigned long long)(total / (1024u * 1024u)));
    return cap;
#endif
}

uint32_t xprsindex_newest_ts(const xprsidx_t *st)
{
    return st ? st->newest_ts : 0;
}

uint32_t xprsindex_boot_newest_ts(const xprsidx_t *st)
{
    return st ? st->boot_newest_ts : 0;
}

void xprsindex_close(xprsidx_t *st)
{
    if (!st) return;
#ifndef XPRSIDX_HOST_TEST
    /* The writer task holds this pointer; freeing under it was a PANIC.
     * Ask it out and wait -- it checks every drain period. */
    st->closing = true;
    if (st->writer) xTaskNotifyGive(st->writer);   /* out now, not next tick */
    for (int i = 0; i < (XI_DRAIN_EVERY_MS * 3) / 50 && !st->writer_gone; i++)
        vTaskDelay(pdMS_TO_TICKS(50));
#endif
    XI_LOCK(st);
    /* What the writer persists on its tick, persisted once more here: a
     * store closed right after a visitor was taken in (or on the host,
     * where there is no writer) must not forget them. */
    if (st->decl_dirty) xi_decl_save(st);
    if (st->reg_dirty) xi_reg_save(st);
    if (st->served_dirty) xi_served_save(st);
    xi_kc_save(st);
    xi_zone_flush(st);
    xi_tail_close(st);
    xi_read_close(st);
    xi_active_close(st, false);
    XI_UNLOCK(st);
    free(st->atab);
    free(st->rtab);
    free(st->aids);
    free(st->idset);
    free(st);
}

bool xprsindex_ready(const xprsidx_t *st) { return st && st->ready; }

uint32_t xprsindex_latest_index(const xprsidx_t *st)
{
    return (st && st->next_index) ? st->next_index - 1 : 0;
}

char xprsindex_epoch(const xprsidx_t *st) { return st ? st->epoch : '?'; }

/* ── Add ────────────────────────────────────────────────────────────────── */

/*
 * Decide what a record's signature says, one packet before it becomes
 * permanent (XPRS.md section 9.1). Returns false when it must not be stored.
 *
 * Called with the lock held, and NEVER from the thread that heard the packet:
 * a verify is a secp256k1 point multiplication, and on the device this runs on
 * the writer task, pinned to core 1, for the same reason the writes do.
 *
 * A FORGED record is dropped. It is the one thing on an open bearer that is
 * evidence of a lie, and an archiver that kept it would hand it to somebody
 * later under the name of the station it impersonates.
 */
static bool xi_judge_rec(xprsidx_t *st, xi_rec_t *r)
{
    if (!(r->flags & XI_F_SIGNED) || !st->verify) return true;
    int v = st->verify(r->wire, r->len, r->from);
    if (v > 0) {
        r->flags |= XI_F_VERIFIED;
        st->verified++;
        return true;
    }
    if (v < 0) {
        st->forged++;
        XI_LOGW("refused a forged packet in the name of %s", r->from);
        return false;
    }
    st->unverified++;
    return true;
}

/* Hand a finished record to the writer. Called with the lock held. */
#ifdef XPRSIDX_HOST_TEST
bool xprsindex_host_queue_full;     /* the test's stand-in for a slow card */
#endif

/* XI_ADD_STORED when the record is on its way to the card, else why not:
 * XI_ADD_DROPPED (the queue is full), XI_ADD_REFUSED (judged, on the host). */
static int xi_queue_rec(xprsidx_t *st, const xi_rec_t *r)
{
#ifdef XPRSIDX_HOST_TEST
    if (xprsindex_host_queue_full) { st->q_dropped++; return XI_ADD_DROPPED; }
    /* The host has no writer task, so the judgement happens here instead — the
     * same call, one thread earlier. */
    xi_rec_t judged = *r;
    if (!xi_judge_rec(st, &judged)) return XI_ADD_REFUSED;
    if (judged.type == XI_T_MAILBOX && (judged.flags & XI_F_VERIFIED))
        xi_decl_note_rec(st, &judged);
    bool ok = xi_write_rec_fwd(st, &judged);
    /* No writer task on the host: retention housekeeping runs inline --
     * in xi_add_locked, once this record's index is spent. Here, a carried
     * record took the very index the caller was about to spend and the two
     * shared a slot (a host-only fault: the device's writer evicts after
     * the accept has moved next_index on). */
    if (st->decl_dirty) xi_decl_save(st);
    if (st->reg_dirty) xi_reg_save(st);
    if (st->served_dirty) xi_served_save(st);
    return ok ? XI_ADD_STORED : XI_ADD_REFUSED;
#else
    if (st->q_count >= XI_QUEUE_LEN) {
        /* The card is slower than the air. Losing the newest is better than
         * blocking the receive path, which is the whole point of the ring. */
        st->q_dropped++;
        if (st->q_dropped == 1 || (st->q_dropped % 100) == 0) {
            XI_LOGW("write queue full — %u records dropped (card too slow)",
                    (unsigned)st->q_dropped);
        }
        return XI_ADD_DROPPED;
    }
    st->queue[(st->q_head + st->q_count) % XI_QUEUE_LEN] = *r;
    st->q_count++;
    /* Half full: wake the writer instead of waiting out its tick.
     *
     * The 2 s cadence is a RADIO setting -- it keeps the card idle so the
     * WiFi station can transmit -- and it is right while records trickle in.
     * A catch-up page does not trickle: it arrives as a burst, and a burst
     * longer than this ring loses its tail with nothing but a log line, while
     * the station that asked moves its resume mark past the records that were
     * dropped. Waking early spends the card's time only when the alternative
     * is losing air, and an idle station never reaches this line. */
    if (st->writer && st->q_count * 2 >= XI_QUEUE_LEN) {
        xTaskNotifyGive(st->writer);
    }
    return XI_ADD_STORED;
#endif
}

static int xi_add_locked(xprsidx_t *st, const char *wire, int len,
                          int rssi, bool outgoing, uint32_t ts_now,
                          int bearer)
{
    if (!st || !st->ready || !wire || len <= 0) return XI_ADD_REFUSED;
    if (len > XPRSIDX_WIRE_MAX) return XI_ADD_REFUSED;
    if (!xprs_looks_like((const uint8_t *)wire, len)) return XI_ADD_REFUSED;

    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return XI_ADD_REFUSED;

    char type[16];
    xprs_type(&p, type, sizeof type);
    int code = xprsidx_type_code(type);
    /* A liveness probe is meaningless once it is old (see the header). */
    if (code == XI_T_PING || code == XI_T_PONG) return XI_ADD_REFUSED;

    xi_rec_t r;
    memset(&r, 0, sizeof r);
    xprs_id_of(wire, len, r.id);

    uint32_t h = xi_id_hash(r.id);
    for (int i = 0; i < XI_DEDUP_RING; i++) {
        if (st->dedup[i] == h) return XI_ADD_DUPLICATE;   /* heard again, already kept */
    }
    /* Held already, though both rings forgot it long ago: a history answer
     * replaying what is kept here, or the first catch-up after a restart. */
    if (xi_idset_has(st, h)) {
        st->held_again++;
        return XI_ADD_DUPLICATE;
    }
    /* The same announcement with a new clock on it: keep the first, drop the
     * repeats, so an archive fills with what was said rather than with who
     * was present. */
    uint32_t ph = 0;
    if (xi_is_presence(code)) {
        ph = xi_presence_hash(wire, len);
        for (int i = 0; i < XI_PRESENCE_RING; i++) {
            if (st->pres[i] == ph) return XI_ADD_DUPLICATE;
        }
    }

    char buf[XPRSIDX_CALL_LEN];
    if (xprs_get_str(&p, "f", buf, sizeof buf)) xi_copy(r.from, sizeof r.from, buf, -1);
    if (xprs_get_str(&p, "d", buf, sizeof buf)) xi_copy(r.to, sizeof r.to, buf, -1);

    int vlen = 0;
    const char *ts = xprs_get(&p, "ts", &vlen);
    r.ts = ts ? xi_ts_to_epoch(ts, vlen) : 0;
    if (!r.ts) {
        /* 10.7: no ts:, but perhaps an epoch this station can anchor. Tried
         * before the arrival-time fallback, because a carried packet arrives
         * long after it was written and the anchor knows the difference. */
        uint32_t boot = 0, secs = 0;
        if (xi_epoch_of(&p, &boot, &secs))
            r.ts = xi_epoch_anchor(st, r.from, boot, secs, ts_now);
    }
    if (!r.ts) r.ts = ts_now;

    r.index = st->next_index;
    r.rssi  = (int8_t)rssi;
    r.type  = (uint8_t)code;
    r.bearer = (uint8_t)(bearer >= 0 && bearer <= 255 ? bearer : 0);
    r.len   = (uint16_t)len;
    r.flags = 0;
    if (r.to[0]) r.flags |= XI_F_MAIL;
    /* (Sealed or in the clear alike: a station stores what it is given and
     * needs nobody's key to do it. Sealing is the writer's choice.)
     * The meeting point: a message its author left here first-hand
     * (through this station's page, or heard directly on a local bearer,
     * never a relay's copy and never off the internet) for somebody else.
     * Kept with declared mail while there is room for it, a bounded number
     * a day from one author; past either bound it is ordinary custody mail,
     * carried while it can be. A spammer needs to stand at the station, and
     * gets twenty. */
    if (r.to[0] && code == XI_T_MESSAGE &&
        !xprs_get(&p, "via", &vlen) &&
        !(st->own[0] && xi_base_eq(r.to, st->own)) &&
        (outgoing || xprsidx_bearer_reach(bearer, st->lora_local) == XPRS_REACH_LOCAL) &&
        xi_left_fresh(r.ts, ts_now ? ts_now : xi_wall()) &&
        xi_left_admit(st, r.from, ts_now ? ts_now : xi_wall())) {
        r.flags |= XI_F_LEFT;
        /* An author on the air is told (the caller airs it); one who wrote
         * through this station's page has its answer already. */
        if (!outgoing) {
            xi_copy(st->left_id, sizeof st->left_id, r.id, -1);
            xi_copy(st->left_from, sizeof st->left_from, r.from, -1);
            st->left_bearer = r.bearer;
        }
    }
    if (r.flags & XI_F_MAIL) xi_auth_add(st, r.from);
    /* Mail, and the conversation: a chat message comes back round as a
     * relay's re-air (via:) long after the short ring has turned over. */
    bool talk = r.to[0] || code == XI_T_MESSAGE;
    if (talk)
        for (int i = 0; i < XI_MAIL_RING; i++)
            if (st->mail_seen[i] == h) return XI_ADD_DUPLICATE;    /* already kept */
    if (outgoing) r.flags |= XI_F_OUTGOING;
    /* 9.11: a scope binds the bearer a packet was heard on too. What came
     * from wider than its scope, or with a scope word nobody here knows, is
     * kept and goes no further: replay, history and the rooms read this. */
    if (!outgoing &&
        !xprs_reach_admits(xprs_scope_reach(&p),
                           (xprs_reach_t)xprsidx_bearer_reach(bearer, st->lora_local)))
        r.flags |= XI_F_OUTRANGE;
    if (xprs_get(&p, "sig", &vlen)) r.flags |= XI_F_SIGNED;
    memcpy(r.wire, wire, (size_t)len);

    /* A ts from the future is not "the newest thing held": one packet
     * stamped 2106 (seen on a C3, 2026-11-23) made every catch-up ask for
     * history since 2106, which nobody has, for as long as it was kept. */
    if (r.ts > st->newest_ts && !xi_ts_future(r.ts)) st->newest_ts = r.ts;
    /* Who is actually here. Counted from the AUTHOR of anything stored, so
     * presence is observed rather than declared -- see xi_reg_note. */
    xi_reg_note(st, r.from, ts_now);
    /* A small store keeps what people wrote and its regulars' traffic;
     * the author is counted above first, so a visitor who keeps coming
     * becomes a regular. */
    if (!outgoing && xi_small(st) && xi_rank(st, &r) == 2) {
        st->skipped++;
        return XI_ADD_REFUSED;
    }

    /* Hand it to the card BEFORE spending the index on it. A full queue
     * drops the newest record on purpose (the card is slower than the air),
     * and advancing next_index first meant the next record was written a
     * slot further on -- leaving 320 bytes that no write ever covered and
     * that the reader then had to be lied to by. Nothing is spent on a
     * record that was not taken.
     *
     * A record the writer task later refuses (a forged signature, judged off
     * this task) still leaves its slot empty. That hole is the reader's to
     * survive, and xi_rec_is() is how. */
    int queued = xi_queue_rec(st, &r);
    if (queued != XI_ADD_STORED) return queued;

    /* Decided, and accepted. */
    st->dedup[st->dedup_pos] = h;
    st->dedup_pos = (st->dedup_pos + 1) % XI_DEDUP_RING;
    /* At accept, like the rings: a copy heard while this one waits for the
     * card is the same record. One the writer then refuses (forged) stays
     * in the set until it is next filled, as it stays in the rings. */
    (void)xi_idset_put(st, h);
    if (talk) {
        st->mail_seen[st->mail_pos] = h;
        st->mail_pos = (st->mail_pos + 1) % XI_MAIL_RING;
    }
    if (ph) {
        st->pres[st->pres_pos] = ph;
        st->pres_pos = (st->pres_pos + 1) % XI_PRESENCE_RING;
    }
    st->next_index++;
    st->count++;
#ifdef XPRSIDX_HOST_TEST
    if (st->cn.on) xi_census_step(st);          /* as the writer does */
    else while (xi_evict_locked(st)) {}
#endif
    return XI_ADD_STORED;
}

/* The half that touches the card. Runs on the writer task (or, on the host,
 * straight from xi_add_locked). The lock is already held. */
/* Lay a new .v3 segment down: its header, synced at once. FatFs writes a
 * file's size to its directory entry only on sync or close, so a reset
 * before then leaves an empty file and the next boot cannot read the slot
 * count from it (a T-Deck reset a minute after its first update). */
static bool xi_seg_init(xprsidx_t *st, FILE *f)
{
    xi_seghdr_t h = { XI_SEG_MAGIC, 3, (uint16_t)st->recs };
    if (fseek(f, 0, SEEK_SET) != 0 || fwrite(&h, sizeof h, 1, f) != 1) return false;
    fflush(f);
    XI_FSYNC(f);
    return true;
}

/* Stop writing the active segment. [seal]: it is done with (the writer
 * moved on, or a clear retires it), so its table goes down beside it, after
 * the records it points at are on the card. Without [seal] (the store is
 * closing) the table is left to be rebuilt from the records at the next
 * open, where this segment is still the one being written. */
static void xi_active_close(xprsidx_t *st, bool seal)
{
    if (!st->active_fp) return;
    fflush(st->active_fp);
    XI_FSYNC(st->active_fp);
    fclose(st->active_fp);
    st->active_fp = NULL;
    if (seal) (void)xi_tab_write(st, st->active_first, st->atab, st->aids);
    memset(st->atab, 0, (size_t)st->recs * 4u);
    if (st->aids) memset(st->aids, 0, (size_t)st->recs * 4u);
}

static bool xi_write_rec(xprsidx_t *st, const xi_rec_t *rec)
{
    const xi_rec_t r = *rec;
    int code = r.type;

    uint32_t seg_first = xi_seg_of(st, r.index);
    /* Older formats are read, never written: the store opens past them, so
     * only a bug could get here. */
    if (xi_fmt(st, seg_first) != XI_FMT_V3) return false;
    if (r.len == 0 || r.len > XPRSIDX_WIRE_MAX) return false;
    if (!st->active_fp || st->active_first != seg_first) {
        xi_active_close(st, true);
        if (st->read_first == seg_first) xi_read_close(st);
        char path[96];
        xi_seg_path(st, path, sizeof path, seg_first);
        /* Closed everywhere else, so stat() sees the whole file. */
        uint32_t size = xi_file_size(path);
        FILE *f = fopen(path, "r+b");
        uint32_t end = 0;
        if (f && size >= sizeof(xi_seghdr_t) && xi_seg_hdr_ok(st, f, 3)) {
            /* One that is already there (a clear's restart, or a segment
             * this store is reopened into): carry on after its last whole
             * record, its table rebuilt from them. */
            end = xi_v3_scan(st, f, size, seg_first, st->atab, st->aids, NULL);
        } else {
            /* New, or cut off before its header was down, or laid down with
             * another slot count, which this store cannot read: started
             * again, and what it held is lost. */
            if (f) {
                if (size >= sizeof(xi_seghdr_t))
                    XI_LOGW("segment %s: not this store's layout; starting it again", path);
                fclose(f);
                st->used_bytes = st->used_bytes > size ? st->used_bytes - size : 0;
            } else {
                st->nseg++;
            }
            f = fopen(path, "w+b");
            if (!f || !xi_seg_init(st, f)) {
                XI_LOGE("segment %s: could not be created (errno %d)", path, errno);
                if (f) fclose(f);
                st->active_first = seg_first;
                return false;
            }
            memset(st->atab, 0, (size_t)st->recs * 4u);
            if (st->aids) memset(st->aids, 0, (size_t)st->recs * 4u);
            end = (uint32_t)sizeof(xi_seghdr_t);
            st->used_bytes += end;
        }
        st->active_fp = f;
        st->active_first = seg_first;
        st->active_end = end;
    }
    if (!st->active_fp) return false;

    /* The record: header and wire in one append. */
    uint8_t buf[sizeof(xi_vhdr_t) + XPRSIDX_WIRE_MAX];
    xi_vhdr_t h;
    memset(&h, 0, sizeof h);
    h.magic  = XI_REC_MAGIC;
    h.flags  = r.flags;
    h.type   = r.type;
    h.bearer = r.bearer;
    h.index  = r.index;
    h.ts     = r.ts;
    h.rssi   = r.rssi;
    h.len    = (uint8_t)r.len;
    memcpy(h.id, r.id, sizeof h.id);
    memcpy(h.from, r.from, sizeof h.from);
    memcpy(h.to, r.to, sizeof h.to);
    h.crc = xi_vhdr_crc(&h, r.wire);
    memcpy(buf, &h, sizeof h);
    memcpy(buf + sizeof h, r.wire, r.len);
    uint32_t n = (uint32_t)sizeof h + r.len;

    /* Appended, always: the one write a record costs. Its place goes into
     * the RAM table after the bytes are written. */
    uint32_t off = st->active_end;
    if (fseek(st->active_fp, (long)off, SEEK_SET) != 0) return false;
    if (fwrite(buf, n, 1, st->active_fp) != 1) return false;
    st->atab[r.index % st->recs] = off;
    st->active_end += n;
    /* Its id is held now. A set that could not take it is filled again from
     * the newest records, here on the writer, never on the receive path. */
    if (st->aids) {
        const uint32_t idh = xi_id_hash(r.id);
        st->aids[r.index % st->recs] = idh;
        if (!xi_idset_put(st, idh)) xi_idset_fill(st);
    }
    st->used_bytes += n;
    if (r.index + 1 > st->written_end) st->written_end = r.index + 1;
    if (r.index >= st->kc_end) xi_kc_note(st, &r, +1);

    /* Indexes AFTER the record: they are derived, so a power cut between the
     * two leaves them short and rebuildable rather than pointing at nothing. */
    xi_zone_touch(st, &r);
    xi_type_append(st, code, r.index);
    /* Fold into the directory rather than dirtying it: a stored record can
     * only add a callsign or move one's last_ts forward, and xi_dir_put does
     * both in place, so the directory stays answerable without ever reading
     * the store back. HERE and not at accept -- accept is upstream of the
     * verifier, and a forged packet that is refused on this task must never
     * have reached the directory this station publishes. */
    if (st->dir_valid) xi_dir_put(st->dircache, &st->dir_n, XI_DIR_MAX, r.from, r.ts);
    return true;
}

/* fflush only pushes stdio's buffer into FatFs. FatFs writes the file's
 * DIRECTORY ENTRY on sync or close, and nothing closes this handle when the
 * power goes — so without this the whole active segment is invisible after a
 * reboot: the records are on the card, the entry still says the file is empty,
 * and the next open counts none of them. Measured by losing 2000 records to a
 * reset.
 *
 * Once per drained batch rather than once per record: a batch is a fraction of
 * a second of traffic, and per-record it was the SD bus running constantly
 * underneath the radio. */

static void xi_sync_card(xprsidx_t *st)
{
    if (st->active_fp) XI_FSYNC(st->active_fp);
    /* The tail needs it for the same reason the segment does: FatFs writes a
     * file's size on sync or close, and appended bytes that never reach the
     * card leave the file LONGER than its contents — the reader then finds
     * zeroes where the newest entries should be, and "the most recent N of this
     * type" answers nothing while the records sit safely in their segment. */
    xi_tail_close(st);   /* written and closed: the size is on the card */
    xi_zone_flush(st);
}

/* ── Query ──────────────────────────────────────────────────────────────── */

/* "The most recent N of this type" — straight off the type tail. */
/* Entries read per pass, and the most we will look at before giving up. */
#define XI_TAIL_WINDOW   32
#define XI_TAIL_MAX_SCAN 4096

/*
 * Where a query's answer goes. Newest first is record order, and that is
 * time order for everything but what a retirement carried: it is written
 * again at the top with its old time. On a small store whose group posts
 * are mail, every retirement carries a segment's worth, and the newest
 * hundred indices were all old posts -- the room's history answered them
 * and nothing said since (C3, 2026-12-11). So a carried record waits
 * (index and time only, re-read when it goes) until the walk reaches
 * something older than it. Every retirement carries a run of them (125 on
 * that C3), so the list holds as many as the answer can: one pushed out of
 * a full list is older than [limit] others and could never be in it. On the
 * heap (PSRAM first), 8 bytes a row, only once something carried is met; with
 * no room, a short list on the stack whose newest goes first when full.
 */
#define XI_DEFER_MIN 24
typedef struct {
    xprsidx_t *st;
    const xprsidx_query_t *q;
    xprsidx_emit_cb_t cb;
    void *ctx;
    uint32_t limit;
    size_t emitted;
    bool stopped;
    xprsidx_rec_t *pub;
    uint32_t n, cap;
    uint32_t *idx, *ts;              /* heap: [cap] each, one allocation */
    uint32_t sidx[XI_DEFER_MIN], sts[XI_DEFER_MIN];
} xi_out_t;

static bool xi_out_done(const xi_out_t *o)
{
    return o->stopped || o->emitted >= o->limit;
}

static void xi_out_send(xi_out_t *o)
{
    o->emitted++;
    if (o->cb && !o->cb(o->pub, o->ctx)) o->stopped = true;
}

static uint32_t xi_out_pick(const xi_out_t *o, bool newest)
{
    uint32_t b = 0;
    for (uint32_t i = 1; i < o->n; i++) {
        bool better = newest
            ? (o->ts[i] > o->ts[b] || (o->ts[i] == o->ts[b] && o->idx[i] > o->idx[b]))
            : (o->ts[i] < o->ts[b] || (o->ts[i] == o->ts[b] && o->idx[i] < o->idx[b]));
        if (better) b = i;
    }
    return b;
}

static void xi_out_drop(xi_out_t *o, uint32_t b)
{
    o->n--;
    o->idx[b] = o->idx[o->n];
    o->ts[b] = o->ts[o->n];
}

/* Let go of the waiting records newer than [above] (all of them if [all]),
 * newest first. [scratch] is a record buffer the caller does not need. */
static void xi_out_flush(xi_out_t *o, uint32_t above, bool all, xi_rec_t *scratch)
{
    while (o->n && !xi_out_done(o)) {
        uint32_t b = xi_out_pick(o, true);
        if (!all && o->ts[b] <= above) return;
        uint32_t idx = o->idx[b];
        xi_out_drop(o, b);
        if (!xi_read_rec(o->st, idx, scratch)) continue;
        xi_to_public(scratch, o->pub);
        xi_out_send(o);
    }
}

/* [r] matched the query: answer it, or hold it back if it was carried. */
static void xi_out_put(xi_out_t *o, xi_rec_t *r)
{
    if (xi_out_done(o)) return;
    if (o->q->newest_first && (r->flags & XI_F_CARRIED)) {
        if (!o->cap) {
            uint32_t want = o->limit < 1024u ? o->limit : 1024u;
            uint32_t *m = want > XI_DEFER_MIN ? xi_u32_alloc(want * 2u) : NULL;
            if (m) { o->idx = m; o->ts = m + want; o->cap = want; }
            else   { o->idx = o->sidx; o->ts = o->sts; o->cap = XI_DEFER_MIN; }
        }
        if (o->n == o->cap) {
            const bool whole = o->cap >= o->limit;
            uint32_t b = xi_out_pick(o, !whole);
            if (whole) {
                /* [limit] newer ones wait: the oldest can never be answered. */
                if (r->ts < o->ts[b] || (r->ts == o->ts[b] && r->index < o->idx[b])) return;
                xi_out_drop(o, b);
            } else if (r->ts >= o->ts[b]) {        /* short list: it is the newest */
                xi_to_public(r, o->pub);
                xi_out_send(o);
                return;
            } else {                               /* short list: its newest goes */
                uint32_t idx = o->idx[b];
                o->idx[b] = r->index;
                o->ts[b] = r->ts;
                if (xi_read_rec(o->st, idx, r)) {
                    xi_to_public(r, o->pub);
                    xi_out_send(o);
                }
                return;
            }
        }
        o->idx[o->n] = r->index;
        o->ts[o->n] = r->ts;
        o->n++;
        return;
    }
    uint32_t newest = 0;
    for (uint32_t i = 0; i < o->n; i++) if (o->ts[i] > newest) newest = o->ts[i];
    if (o->n && newest > r->ts) {
        /* What waits and is newer goes first. r is the buffer the flush
         * reads into (no second record on the HTTP task's stack), so this
         * one is read again after. */
        const uint32_t idx = r->index, ts = r->ts;
        xi_out_flush(o, ts, false, r);
        if (xi_out_done(o) || !xi_read_rec(o->st, idx, r)) return;
    }
    xi_to_public(r, o->pub);
    xi_out_send(o);
}

static size_t xi_out_end(xi_out_t *o, xi_rec_t *scratch)
{
    xi_out_flush(o, 0, true, scratch);
    if (o->idx && o->idx != o->sidx) free(o->idx);
    return o->emitted;
}

static size_t xi_query_recent_typed(xprsidx_t *st, const xprsidx_query_t *q,
                                    xprsidx_emit_cb_t cb, void *ctx,
                                    uint32_t limit)
{
    uint32_t idx[XI_TAIL_WINDOW];
    uint32_t skip = 0;
    xi_rec_t r;
    xprsidx_rec_t pub;
    xi_out_t o = { .st = st, .q = q, .cb = cb, .ctx = ctx, .limit = limit, .pub = &pub };

    /* Walk the tail backwards a window at a time rather than taking one fixed
     * bite of it. Entries get skipped for ordinary reasons — the record is mail
     * this asker may not see, it falls outside the time range — and for
     * disagreeable ones: a torn tail can end in zeroes that point at record 0.
     * A single fixed window meant a handful of those hid every real answer
     * behind them, and asking for ONE recent warning returned none while asking
     * for three returned three. */
    xi_tail_win_t w;
    xi_tail_win_init(&w, idx, XI_TAIL_WINDOW);
    while (!xi_out_done(&o) && skip < XI_TAIL_MAX_SCAN) {
        const uint32_t *win = w.buf;
        const uint32_t wcap = w.cap;
        uint32_t got = xi_type_tail(st, q->type, skip, wcap, w.buf, wcap);
        if (got == 0) break;                       /* reached the start */
        for (uint32_t i = got; i > 0 && !xi_out_done(&o); i--) {
            uint32_t n = win[i - 1];
            /* A zero is ambiguous: it is either a pointer to record 0 or the
             * hole a half-synced file leaves behind, and nothing on disk tells
             * the two apart. Treated as a hole — the cost is that the very
             * first record a store ever takes is not in the fast path for its
             * type, and a range query still finds it. */
            if (n == 0) continue;
            if (n >= st->next_index) continue;     /* never written: torn tail */
            if (!xi_read_rec(st, n, &r)) continue;
            if (!xi_matches(&r, q)) continue;
            xi_out_put(&o, &r);
        }
        skip += got;
        if (got < wcap) break;                     /* that was the whole file */
        xi_tail_win_grow(&w);
    }
    xi_tail_win_free(&w);
    return xi_out_end(&o, &r);
}

/*
 * Newest first over a few types at once -- the hotspot chat's message,
 * reaction and status -- from their tails, merged by record number, so it
 * costs what the single-type query costs and never walks segments. The chat
 * page asks this every three seconds; the range walk it fell back to read
 * every record in the store to find fifty-five, held the store's lock while
 * it did, and the writer starved behind it until its queue overflowed.
 * Small windows: this runs on the HTTP task's stack.
 */
#define XI_MULTI_MAX  4
#define XI_MULTI_WIN  16
static size_t xi_query_recent_types(xprsidx_t *st, const xprsidx_query_t *q,
                                    xprsidx_emit_cb_t cb, void *ctx,
                                    uint32_t limit)
{
    struct { int type; uint32_t small[XI_MULTI_WIN]; xi_tail_win_t w;
             uint32_t pos, skip; bool done; }
        c[XI_MULTI_MAX];
    int nc = 0;
    for (int t = 0; t < 32 && nc < XI_MULTI_MAX; t++)
        if (q->types & (1u << t)) {
            c[nc].type = t;
            c[nc].pos = 0;
            c[nc].skip = 0;
            c[nc].done = false;
            xi_tail_win_init(&c[nc].w, c[nc].small, XI_MULTI_WIN);
            nc++;
        }
    uint32_t scanned = 0, last = UINT32_MAX;
    bool zero_seen = false;
    xi_rec_t r;
    xprsidx_rec_t pub;
    xi_out_t o = { .st = st, .q = q, .cb = cb, .ctx = ctx, .limit = limit, .pub = &pub };
    while (!xi_out_done(&o) && scanned < XI_TAIL_MAX_SCAN) {
        int best = -1;
        for (int i = 0; i < nc; i++) {
            if (c[i].pos == 0 && !c[i].done) {
                if (c[i].skip) xi_tail_win_grow(&c[i].w);
                uint32_t got = xi_type_tail(st, c[i].type, c[i].skip, c[i].w.cap,
                                            c[i].w.buf, c[i].w.cap);
                c[i].skip += got;
                c[i].pos = got;
                if (got < c[i].w.cap) c[i].done = true;
            }
            if (c[i].pos && (best < 0 ||
                             c[i].w.buf[c[i].pos - 1] > c[best].w.buf[c[best].pos - 1]))
                best = i;
        }
        if (best < 0) break;
        uint32_t n = c[best].w.buf[--c[best].pos];
        scanned++;
        /* A zero is record 0 or a torn tail's hole (see above). Here it is
         * read, once: the record says which index it holds, and the mail
         * count and the chat page both start at the first record kept. */
        if (n >= st->next_index || n == last) continue;
        if (n == 0) { if (zero_seen) continue; zero_seen = true; }
        last = n;
        if (!xi_read_rec(st, n, &r)) continue;
        if (!xi_matches(&r, q)) continue;
        xi_out_put(&o, &r);
    }
    /* Record 0 is never in a tail (xi_type_append), and newest first it
     * comes last: asked after the tails ran out. */
    if (!xi_out_done(&o) && scanned < XI_TAIL_MAX_SCAN && !zero_seen &&
        st->oldest_first == 0 && st->next_index > 0 &&
        xi_read_rec(st, 0, &r) && xi_matches(&r, q)) {
        xi_out_put(&o, &r);
    }
    for (int i = 0; i < nc; i++) xi_tail_win_free(&c[i].w);
    return xi_out_end(&o, &r);
}

/*
 * A time range. Segments are written in time order, so the zone map answers
 * "which segments can possibly contain this range" without opening any of them
 * — and type_mask drops the segments that hold none of the wanted type.
 */
static size_t xi_query_range(xprsidx_t *st, const xprsidx_query_t *q,
                             xprsidx_emit_cb_t cb, void *ctx, uint32_t limit)
{
    uint32_t nseg = st->next_index ? xi_seg_no(st, st->next_index - 1) + 1 : 0;
    xi_rec_t r;
    xprsidx_rec_t pub;
    xi_out_t o = { .st = st, .q = q, .cb = cb, .ctx = ctx, .limit = limit, .pub = &pub };

    for (uint32_t s = 0; s < nseg && !xi_out_done(&o); s++) {
        uint32_t sn = q->newest_first ? (nseg - 1 - s) : s;
        xi_zone_t z;
        if (xi_zone_read(st, sn, &z) && z.first_index == sn * st->recs) {
            /* Skip whole segments the range or the type cannot be in. */
            if (q->until_ts && z.min_ts && z.min_ts > q->until_ts) continue;
            if (q->since_ts && z.max_ts && z.max_ts < q->since_ts) continue;
            if (q->type >= 0 && q->type < 32 && z.type_mask &&
                !(z.type_mask & (1u << q->type))) {
                continue;
            }
            /* Same pruning for the list form: a segment holding none of the
             * asked-for types has nothing to scan. */
            if (q->types && z.type_mask && !(z.type_mask & q->types)) {
                continue;
            }
        }
        uint32_t first = sn * st->recs;
        uint32_t last  = first + st->recs - 1;
        if (last >= st->next_index) last = st->next_index ? st->next_index - 1 : 0;
        for (uint32_t k = 0; k <= last - first && !xi_out_done(&o); k++) {
            uint32_t i = q->newest_first ? (last - k) : (first + k);
            if (!xi_read_rec(st, i, &r)) continue;
            if (!xi_matches(&r, q)) continue;
            xi_out_put(&o, &r);
        }
    }
    return xi_out_end(&o, &r);
}

/* Everything a reader looks at, on the card. The write path keeps the zone
 * entry in RAM and the tail in a stdio buffer; a query is rare and this is what
 * makes that safe. */
static void xi_sync(xprsidx_t *st)
{
    xi_zone_flush(st);
    /* Closed, not flushed: the tail is read back by name, and by the same FatFs
     * rule as xi_read_rec() a name lookup sees the size from the last close. It
     * reopens on the next packet of that type. */
    xi_tail_close(st);
    if (st->active_fp) fflush(st->active_fp);
}

static size_t xi_query_locked(xprsidx_t *st, const xprsidx_query_t *q,
                              xprsidx_emit_cb_t cb, void *ctx)
{
    if (!st || !st->ready || !q) return 0;
    xi_sync(st);
    st->read_missing = false;   /* a new question may find what the last did not */
    uint32_t limit = q->limit ? q->limit : XI_DEFAULT_LIMIT;

    /* The "most recent warnings" shape: a typed newest-first query never walks
     * segments, however big the card is. */
    if (q->newest_first && q->type >= 0 && q->type < XI_T__COUNT) {
        return xi_query_recent_typed(st, q, cb, ctx, limit);
    }
    if (q->newest_first && q->type < 0 && q->types &&
        __builtin_popcount(q->types) <= XI_MULTI_MAX) {
        return xi_query_recent_types(st, q, cb, ctx, limit);
    }
    return xi_query_range(st, q, cb, ctx, limit);
}

#ifdef XPRSIDX_BENCH
/* Fill the store with synthetic traffic spread over two years and time the two
 * questions this design exists to answer. Compiled ONLY under -DXPRSIDX_BENCH,
 * so it costs the shipped firmware nothing; it is here rather than in a test
 * because the number that matters is SD I/O on the device, which no host can
 * stand in for. See the header for why these two queries and not others. */
static bool xi_bench_sink(const xprsidx_rec_t *r, void *ctx)
{
    (void)r;
    (*(uint32_t *)ctx)++;
    return true;
}

void xprsindex_bench(xprsidx_t *st, uint32_t n)
{
    if (!st || !st->ready) { XI_LOGW("bench: no store"); return; }

    /* 2024-08-13 09:00:00 UTC, walking forward ~2 years across n records. */
    const uint32_t t0 = 1723539600u;
    const uint32_t step = (63072000u / (n ? n : 1));
    char w[XPRSIDX_WIRE_MAX + 1];
    char ts[24];

    int64_t a0 = esp_timer_get_time();
    uint32_t wrote = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t t = t0 + i * step;
        /* Cheap epoch -> the ts: shape, good enough to be parsed back. */
        uint32_t days = t / 86400u, rem = t % 86400u;
        uint32_t y = 1970, d = days;
        for (;;) {
            uint32_t len = ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) ? 366 : 365;
            if (d < len) break;
            d -= len; y++;
        }
        snprintf(ts, sizeof ts, "%04u-%02u-%02u_%02u:%02u:%02u",
                 (unsigned)y, (unsigned)(d / 31 + 1), (unsigned)(d % 31 + 1),
                 (unsigned)(rem / 3600), (unsigned)((rem / 60) % 60),
                 (unsigned)(rem % 60));
        /* One warning in every fifty; the rest is the ordinary mix. */
        char from[16], peers[8];
        bool warn = i % 50 == 0;
        snprintf(from, sizeof from, "%s%04u", warn ? "X3B" : "X1B", (unsigned)i);
        snprintf(peers, sizeof peers, "%u", (unsigned)(i % 30));
        xprs_t p;
        xprs_init(&p);
        xprs_put(&p, "t", warn ? "warning" : "observation");
        xprs_put(&p, "f", from);
        if (warn) {
            xprs_put(&p, "pos", "39.40,-8.20");
            xprs_put(&p, "kind", "fire");
            xprs_put(&p, "sev", "danger");
        } else {
            xprs_put(&p, "link", "ble");
            xprs_put(&p, "peers", peers);
        }
        xprs_put(&p, "ts", ts);
        int len = xprs_encode(&p, w, sizeof w);
        if (len > 0 && xprsindex_add(st, w, len, -60, false, 0)) wrote++;
    }
    int64_t a1 = esp_timer_get_time();
    XI_LOGW("bench: wrote %u/%u records in %lld ms (%lld us each)",
            (unsigned)wrote, (unsigned)n, (a1 - a0) / 1000,
            wrote ? (a1 - a0) / wrote : 0);

    /* What the warning tail actually holds, and what those records actually
     * are — the two halves of "the tail answered nothing". */
    {
        uint32_t idx[8];
        xi_sync(st);
        uint32_t got = xi_type_tail(st, XI_T_WARNING, 0, 8, idx, 8);
        XI_LOGW("bench: warning tail holds %u of the last 8", (unsigned)got);
        for (uint32_t i = 0; i < got; i++) {
            xi_rec_t r;
            bool ok = xi_read_rec(st, idx[i], &r);
            XI_LOGW("bench:   tail[%u]=%u read=%d type=%s len=%u from=%s",
                    (unsigned)i, (unsigned)idx[i], (int)ok,
                    ok ? xprsidx_type_name(r.type) : "?",
                    ok ? (unsigned)r.len : 0u, ok ? r.from : "?");
        }
    }

    uint32_t seen = 0;
    xprsidx_query_t q1 = { .type = XI_T_WARNING, .newest_first = true, .limit = 20 };
    int64_t b0 = esp_timer_get_time();
    size_t n1 = xprsindex_query(st, &q1, xi_bench_sink, &seen);
    int64_t b1 = esp_timer_get_time();
    XI_LOGW("bench: 20 most recent warnings -> %u in %lld us",
            (unsigned)n1, b1 - b0);

    /* "What was sent last year": the 365 days ending a year ago. */
    seen = 0;
    xprsidx_query_t q2 = { .since_ts = t0, .until_ts = t0 + 31536000u,
                           .type = -1, .limit = 50 };
    int64_t c0 = esp_timer_get_time();
    size_t n2 = xprsindex_query(st, &q2, xi_bench_sink, &seen);
    int64_t c1 = esp_timer_get_time();
    XI_LOGW("bench: 50 from the year to %u -> %u in %lld us",
            (unsigned)(t0 + 31536000u), (unsigned)n2, c1 - c0);

    xprsidx_stats_t s;
    xprsindex_stats(st, &s);
    XI_LOGW("bench: store now %u records, %u segments, %llu bytes free",
            (unsigned)s.count, (unsigned)s.segments,
            (unsigned long long)s.free_bytes);
}
#endif /* XPRSIDX_BENCH */

#ifndef XPRSIDX_HOST_TEST
/*
 * The only task that touches the card for writing. Low priority on purpose:
 * everything else — the radios, the BLE host, the web server — matters more
 * than how soon a record is durable, and a full ring is a bounded loss whereas
 * a busy SD bus is a station nobody can reach.
 */
static void xi_writer_task(void *arg)
{
    xprsidx_t *st = (xprsidx_t *)arg;
    for (;;) {
        /* The tick is the floor, not the only wake: a filling ring notifies. */
        /* A retirement that is not urgent leaves the store alone a while
         * between its slices: at 20 ms a C3 whose store sits at its budget
         * held the lock over 90% of the time, and every reader and the
         * receive path waited behind it (2026-12-10). Urgent (well over the
         * budget, or the volume short) keeps the short breath. */
        const bool calm = st->busy && !st->ev.tight &&
            !(st->max_bytes && st->used_bytes > st->max_bytes + st->max_bytes / 8u) &&
            !st->purge_upto;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(calm ? XI_CALM_EVERY_MS : st->busy ? XI_BUSY_EVERY_MS
                                                         : XI_DRAIN_EVERY_MS));
        if (st->closing) {                /* close() wants the store back */
            st->writer_gone = true;
            vTaskDelete(NULL);
        }
        /* A reader has the card: wait it out, it is one request. Skipping
         * the whole turn instead starved the writer under a page that asks
         * every three seconds -- the queue filled and the newest records,
         * the ones being chatted, were dropped. */
        for (int w = 0; st->paused && w < 100 && !st->closing; w++)
            vTaskDelay(pdMS_TO_TICKS(20));
        if (st->paused) continue;

        int n = 0;
        for (;;) {
            /* ONE record per lock, never a whole drain.
             *
             * The HTTP server has a single worker task, so a handler that
             * blocks on this mutex takes down every endpoint on the device, not
             * just its own — which is exactly what holding it across a batch of
             * SD writes did. A reader now waits for one record at most, and for
             * nothing at all once it has asked for the pause below. */
            XI_LOCK(st);
            if (st->paused || st->q_count == 0) { XI_UNLOCK(st); break; }
            if (st->gate && !st->gate()) { XI_UNLOCK(st); break; }
            xi_rec_t rec = st->queue[st->q_head];
            st->q_head = (st->q_head + 1) % XI_QUEUE_LEN;
            st->q_count--;

            /* The queue exists to move work off the thread that heard the
             * packet; judging authorship is more of the same work, and the
             * record is about to be written by this task anyway. Judged with
             * the store let go: a signature takes 250 to 400 ms on a C3 and
             * reads nothing of the store, and the lock held through it was
             * what every reader and the receive path waited on (2026-12-10). */
            XI_UNLOCK(st);
            int64_t t0 = esp_timer_get_time();
            bool keep = xi_judge_rec(st, &rec);
            int64_t t1 = esp_timer_get_time();
            XI_LOCK(st);
            if (keep) {
                if (rec.type == XI_T_MAILBOX && (rec.flags & XI_F_VERIFIED))
                    xi_decl_note_rec(st, &rec);
                xi_write_rec(st, &rec);
                n++;
                /* Custody, not every d:: a message or receipt for somebody,
                 * what was left here first-hand, a mailbox declaration. The
                 * stations' cmd:history asks carry d: too, and were most of
                 * the traffic. */
                if ((rec.flags & XI_F_LEFT) || rec.type == XI_T_MAILBOX ||
                    ((rec.flags & XI_F_MAIL) &&
                     (rec.type == XI_T_MESSAGE || rec.type == XI_T_RECEIPT)))
                    st->sync_now = true;
            }
            int64_t t2 = esp_timer_get_time();
            /* Where a slow record's time went: the signature or the card. */
            if (t2 - t0 >= 500000)
                XI_LOGW("writer: one record %d ms: judge %d (unlocked), write %d (type %d)",
                        (int)((t2 - t0) / 1000), (int)((t1 - t0) / 1000),
                        (int)((t2 - t1) / 1000), (int)rec.type);
            if (!keep) {
                /* Counted when it was accepted, on the task that heard it;
                 * the judgement happens here, so the correction does too.
                 * (The host judges inside the accept instead, where the
                 * record is never counted in the first place.) */
                if (st->count) st->count--;
            }
            XI_UNLOCK(st);
        }
        /* Housekeeping also when nothing was written: a clear asked for,
         * a budget lowered, a retirement under way or the kinds still being
         * counted go on at once, not with the next packet. */
        if (n || st->cn.on || st->purge_upto || st->trim || st->ev.on || st->tt.on ||
            (!st->kc_valid && st->kc_go)) {
            XI_LOCK(st);
            int64_t h0 = esp_timer_get_time();
            /* On the card at once when mail was written (a message left with
             * a station must survive its power going); the rest at most every
             * XI_SYNC_EVERY_US. Each sync writes the directory entry and the
             * FAT, 0.4 to 1.2 s on a C3's flash, and ran after every pass of
             * two seconds (2026-12-10). Readers never need it: the active
             * segment is read through the handle that writes it. */
            st->unsynced += (uint32_t)n;
            if (st->unsynced && (st->sync_now || h0 - st->synced_us >= XI_SYNC_EVERY_US)) {
                xi_sync_card(st);
                st->unsynced = 0;
                st->sync_now = false;
                st->synced_us = h0;
            }
            int64_t h1 = esp_timer_get_time();
            /* Over budget? One slice of a retirement per pass, so what was
             * heard meanwhile is written first (36.11: mail carries forward,
             * the spool goes first). Once it has nothing to give, a lowered
             * budget waits for writes again. */
            if (st->cn.on) xi_census_step(st);     /* a retirement waits for it */
            else if (!xi_evict_step(st, UINT32_MAX)) st->trim = false;
            /* And a slice of the first count, whether or not a retirement
             * is under way: on a store that sits at its budget one always
             * is, and the count waited behind it for ever (C3). */
            int64_t h2 = esp_timer_get_time();
            xi_kc_walk(st, UINT32_MAX);
            int64_t h3 = esp_timer_get_time();
            if (st->decl_dirty) xi_decl_save(st);
            if (st->reg_dirty) xi_reg_save(st);
            if (st->served_dirty) xi_served_save(st);
            uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
            if (st->kc_dirty && now_ms - st->kc_saved_ms > 60000u) {
                xi_kc_save(st);
                st->kc_saved_ms = now_ms;
            }
            int64_t h4 = esp_timer_get_time();
            if (h4 - h0 >= 500000)
                XI_LOGW("writer: housekeeping %d ms: sync %d, evict %d, count %d, saves %d (%d written)",
                        (int)((h4 - h0) / 1000), (int)((h1 - h0) / 1000), (int)((h2 - h1) / 1000),
                        (int)((h3 - h2) / 1000), (int)((h4 - h3) / 1000), n);
            XI_UNLOCK(st);
        }
        /* Work left: come back after a breath, not after the drain period.
         * The breath is what lets the receive path's records in. */
        st->busy = st->cn.on || st->purge_upto || st->trim || st->ev.on || st->tt.on ||
                   (!st->kc_valid && st->kc_go);
    }
}
#endif


/* How much first-hand mail a store keeps in its longest-lived class: a
 * quarter of its budget, between 32 and 2000 records. */
static uint32_t xi_left_max(const xprsidx_t *st)
{
    uint64_t n = st->max_bytes ? (st->max_bytes / 4u) / sizeof(xi_rec_t) : 400u;
    if (n < 32u) n = 32u;
    if (n > 2000u) n = 2000u;
    return (uint32_t)n;
}

/* May [from] leave one more today, and is there room? */
static bool xi_left_admit(xprsidx_t *st, const char *from, uint32_t now)
{
    if (st->left_n >= xi_left_max(st)) return false;
    const uint32_t who = xi_call_hash(from), day = now / 86400u;
    int slot = 0;
    for (int i = 0; i < XI_LEFT_RATE_N; i += 1) {
        if (st->left_rate[i].who == who && st->left_rate[i].day == day) {
            if (st->left_rate[i].n >= XI_LEFT_PER_DAY) return false;
            st->left_rate[i].n += 1;
            st->left_n += 1;
            return true;
        }
        if (st->left_rate[i].day < st->left_rate[slot].day) slot = i;
    }
    st->left_rate[slot].who = who;
    st->left_rate[slot].day = day;
    st->left_rate[slot].n = 1;
    st->left_n += 1;
    return true;
}

/* Who wrote the mail held here, and how much of it was left first-hand.
 *
 * Read once after the store opens, by the writer, a slice at a time. It was
 * one pass inside the opening: up to 4,000 records, 75 s on a T-Deck
 * (X3SEP2, 2027-01-01), and the station kept nothing it heard until it was
 * over. What is filed meanwhile is counted when it is accepted
 * (xi_add_locked), so the count starts where the tail ended at the opening and
 * goes back from there. No segment is retired until it is done: a retirement
 * asks it whose identities to keep, and trims the tail it reads. Until then
 * left_n is short, so a letter may be taken into the longest-lived class
 * past its bound. */
#define XI_CENSUS_MAX  4096u
#define XI_CENSUS_WIN  16u

static void xi_census_note(xprsidx_t *st, const xi_rec_t *r)
{
    if (r->type != XI_T_MESSAGE || !(r->flags & XI_F_MAIL)) return;
    xi_auth_add(st, r->from);
    if (r->flags & XI_F_LEFT) st->left_n += 1;
}

static void xi_census_begin(xprsidx_t *st)
{
    char path[96];
    xi_type_path(st, path, sizeof path, XI_T_MESSAGE);
    st->mail_auth_n = 0;
    st->left_n = 0;
    st->cn.left = xi_file_size(path) / (uint32_t)sizeof(uint32_t);
    st->cn.budget = XI_CENSUS_MAX;
    /* Record 0 is in no tail (xi_type_append). */
    xi_rec_t r;
    if (st->oldest_first == 0 && st->next_index > 0 && xi_read_rec(st, 0, &r))
        xi_census_note(st, &r);
    st->cn.on = st->cn.left > 0;
}

/* One slice. Lock held, writer task. */
static void xi_census_step(xprsidx_t *st)
{
#ifdef XPRSIDX_HOST_TEST
    const int64_t t0 = 0;
#else
    const int64_t t0 = esp_timer_get_time();
#endif
    uint32_t done = 0;
    while (st->cn.left && st->cn.budget && !xi_slice_over(st, t0, done)) {
        uint32_t win[XI_CENSUS_WIN];
        uint32_t take = st->cn.left < XI_CENSUS_WIN ? st->cn.left : XI_CENSUS_WIN;
        char path[96];
        xi_type_path(st, path, sizeof path, XI_T_MESSAGE);
        FILE *f = fopen(path, "rb");
        bool ok = f && fseek(f, (long)(st->cn.left - take) * (long)sizeof win[0], SEEK_SET) == 0 &&
                  fread(win, sizeof win[0], take, f) == take;
        if (f) fclose(f);
        if (!ok) { st->cn.left = 0; break; }
        while (take && st->cn.budget && !xi_slice_over(st, t0, done)) {
            const uint32_t i = win[--take];
            st->cn.left -= 1;
            st->cn.budget -= 1;
            done += 1;
            xi_rec_t r;
            /* 0 is a hole, and what is not on the card any more stays out. */
            if (i == 0 || i < st->oldest_first || i >= st->next_index) continue;
            if (xi_read_rec(st, i, &r)) xi_census_note(st, &r);
        }
    }
    if (st->cn.left && st->cn.budget) return;
    st->cn.on = false;
    XI_LOGI("letters counted: %u left here, %d authors",
            (unsigned)st->left_n, st->mail_auth_n);
}

#ifdef XPRSIDX_HOST_TEST
uint32_t xprsindex_test_left(const xprsidx_t *st, bool *counting)
{
    if (counting) *counting = st->cn.on;
    return st->left_n;
}
#endif

/* The public entry points hold the lock; everything below them assumes it. */
bool xprsindex_left_take(xprsidx_t *st, char *id, int id_cap, char *from, int from_cap,
                         int *bearer)
{
    if (!st) return false;
    /* Asked after every packet the station files: the common answer, none,
     * is read without the lock (a stale read costs one turn). */
    if (!st->left_id[0]) return false;
    bool got = false;
    XI_LOCK(st);
    if (st->left_id[0]) {
        xi_copy(id, (size_t)id_cap, st->left_id, -1);
        xi_copy(from, (size_t)from_cap, st->left_from, -1);
        if (bearer) *bearer = st->left_bearer;
        st->left_id[0] = 0;
        got = true;
    }
    XI_UNLOCK(st);
    return got;
}

bool xprsindex_add(xprsidx_t *st, const char *wire, int len,
                   int rssi, bool outgoing, uint32_t ts_now)
{
    return xprsindex_add2(st, wire, len, rssi, outgoing, ts_now,
                          XI_B_UNKNOWN);
}

bool xprsindex_add2(xprsidx_t *st, const char *wire, int len,
                    int rssi, bool outgoing, uint32_t ts_now, int bearer)
{
    return xprsindex_add3(st, wire, len, rssi, outgoing, ts_now, bearer) == XI_ADD_STORED;
}

int xprsindex_add3(xprsidx_t *st, const char *wire, int len,
                   int rssi, bool outgoing, uint32_t ts_now, int bearer)
{
    if (!st) return XI_ADD_REFUSED;
    XI_LOCK(st);
    int r = xi_add_locked(st, wire, len, rssi, outgoing, ts_now, bearer);
    XI_UNLOCK(st);
    return r;
}

const char *xprsidx_bearer_name(int code)
{
    switch (code) {
    case XI_B_ESPNOW: return "espnow";
    case XI_B_LAN:    return "lan";
    case XI_B_BLE:    return "ble";
    case XI_B_LORA:   return "lora";
    case XI_B_RNS:    return "rns";
    case XI_B_TCP:    return "tcp";
    default:          return "";
    }
}

typedef struct {
    int n;
    const char *own;
    bool (*skip)(const char *id);
} xi_tally_t;

static bool xi_mail_tally(const xprsidx_rec_t *rec, void *ctx)
{
    xi_tally_t *t = (xi_tally_t *)ctx;
    if (!rec->to[0] || rec->to[0] == '#') return true;      /* not mail */
    if (t->own && t->own[0] && xi_base_eq(rec->from, t->own)) return true;
    if (t->skip && t->skip(rec->id)) return true;           /* acknowledged */
    t->n++;
    return true;
}

int xprsindex_mail_count(xprsidx_t *st, const char *call, int cap,
                         bool (*skip)(const char *id))
{
    if (!st || cap <= 0) return 0;
    /* On the BASE callsign: section 3.1 says a station answers to its bare
     * callsign and to its own suffixed forms, so X1BOA3-7 asking after mail
     * is asking after X1BOA3's. Without this a device that numbers itself
     * is told there is nothing waiting for it. */
    char base[XPRSIDX_CALL_LEN] = "";
    if (call && *call) {
        size_t i = 0;
        while (i + 1 < sizeof base && call[i] && call[i] != '-') {
            base[i] = call[i];
            i++;
        }
        base[i] = 0;
    }
    call = base[0] ? base : NULL;
    xi_tally_t t = { .n = 0, .own = st->own, .skip = skip };
    xprsidx_query_t q = {
        .type = -1,
        .types = xprsidx_type_mask("message"),
        .to = call,
        /* The asker is the recipient, so 36's mail rule lets their own mail
         * be counted; with no callsign this is the station's own total and
         * is trusted for the same reason /api/xprs/mail is. The tally
         * itself keeps only mail, from somebody else, not yet acknowledged;
         * the limit bounds the records LOOKED AT, so a station with a long
         * spool still answers in one page's worth of reading. */
        .asker = call,
        .trusted = (call == NULL),
        .limit = (uint32_t)cap * 4,
        .newest_first = true,
    };
    XI_LOCK(st);
    xi_query_locked(st, &q, xi_mail_tally, &t);
    XI_UNLOCK(st);
    return t.n > cap ? cap : t.n;
}

size_t xprsindex_query(xprsidx_t *st, const xprsidx_query_t *q,
                       xprsidx_emit_cb_t cb, void *ctx)
{
    if (!st) return 0;
    XI_LOCK(st);
    size_t n = xi_query_locked(st, q, cb, ctx);
    XI_UNLOCK(st);
    return n;
}

/* ── The directory (XPRS.md §36.9) ──────────────────────────────────────── */

/* Insertion sort by callsign, keeping the newest ts per station. The list is
 * small — an archiver with more archived callsigns than this has outgrown a
 * dongle — and staying sorted as we go is what lets a peer diff two
 * directories by reading them straight through. */
static void xi_dir_put(xprsidx_dir_entry_t *out, int *n, int max,
                       const char *call, uint32_t ts)
{
    if (!call || !call[0]) return;
    int i = 0;
    for (; i < *n; i++) {
        int cmp = strcmp(out[i].call, call);
        if (cmp == 0) {
            if (ts > out[i].last_ts) out[i].last_ts = ts;   /* keep the newest */
            return;
        }
        if (cmp > 0) break;                                  /* insert here */
    }
    if (*n >= max) return;               /* full: the tail is simply not listed */
    for (int k = *n; k > i; k--) out[k] = out[k - 1];
    snprintf(out[i].call, sizeof out[i].call, "%s", call);
    out[i].last_ts = ts;
    (*n)++;
}

/* Walk the live span into `out`. Lock held. Starts at the OLDEST KEPT index,
 * not at zero: everything below it was evicted, and on a store that has
 * turned over once those are the majority of the indices -- each one a seek
 * and a read that fails. */
static int xi_dir_build_locked(xprsidx_t *st, xprsidx_dir_entry_t *out, int max)
{
    int n = 0;
    xi_rec_t r;
    for (uint32_t i = st->oldest_first; i < st->next_index; i++) {
        if (!xi_read_rec(st, i, &r)) continue;
        /* Mail is listed by its SENDER only. Naming the addressee would tell a
         * peer who receives mail here, which is the envelope §36.7 keeps. */
        xi_dir_put(out, &n, max, r.from, r.ts);
    }
    return n;
}

int xprsindex_directory(xprsidx_t *st, xprsidx_dir_entry_t *out, int max)
{
    if (!st || !st->ready || !out || max <= 0) return 0;
    XI_LOCK(st);
    xi_sync(st);

    int n;
    if (max > XI_DIR_MAX) {
        /* More than the cache holds: answer with a full walk rather than
         * truncating the answer to the cache's capacity. */
        n = xi_dir_build_locked(st, out, max);
    } else {
        if (!st->dir_valid) {
            st->dir_n = xi_dir_build_locked(st, st->dircache, XI_DIR_MAX);
            st->dir_valid = true;
        }
        n = st->dir_n < max ? st->dir_n : max;
        for (int i = 0; i < n; i++) out[i] = st->dircache[i];
    }
    XI_UNLOCK(st);
    return n;
}

int xprsindex_dir_render(const xprsidx_dir_entry_t *entries, int n,
                         char *out, size_t cap)
{
    if (!out || cap < 8) return -1;
    size_t len = 0;
    int w = snprintf(out, cap, "XDIR1\n");
    if (w < 0 || (size_t)w >= cap) return -1;
    len = (size_t)w;
    for (int i = 0; i < n && entries; i++) {
        /* `call ts` — the two value types the format already has (§4.3), so a
         * reader needs no new parser for a directory. */
        char ts[24] = "-";
        if (entries[i].last_ts) {
            uint32_t t = entries[i].last_ts;
            uint32_t days = t / 86400u, rem = t % 86400u, y = 1970, d = days;
            for (;;) {
                uint32_t l = ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) ? 366 : 365;
                if (d < l) break;
                d -= l; y++;
            }
            static const int cum[12] = {0,31,59,90,120,151,181,212,243,273,304,334};
            bool leap = ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0);
            int mon = 11;
            for (int m = 0; m < 12; m++) {
                int start = cum[m] + ((leap && m >= 2) ? 1 : 0);
                if ((int)d < start) { mon = m - 1; break; }
            }
            int mstart = cum[mon] + ((leap && mon >= 2) ? 1 : 0);
            snprintf(ts, sizeof ts, "%04u-%02u-%02u_%02u:%02u:%02u",
                     (unsigned)y, (unsigned)(mon + 1), (unsigned)(d - mstart + 1),
                     (unsigned)(rem / 3600), (unsigned)((rem / 60) % 60),
                     (unsigned)(rem % 60));
        }
        w = snprintf(out + len, cap - len, "%s %s\n", entries[i].call, ts);
        if (w < 0 || (size_t)w >= cap - len) return -1;
        len += (size_t)w;
    }
    return (int)len;
}

void xprsindex_set_gate(xprsidx_t *st, xprsidx_gate_fn gate)
{
    if (st) st->gate = gate;
}

void xprsindex_pause_writes(xprsidx_t *st, bool paused)
{
    if (!st) return;
    st->paused = paused;
#ifndef XPRSIDX_HOST_TEST
    if (!paused) {
        if (st->writer && st->q_count) xTaskNotifyGive(st->writer);
        return;
    }
#else
    if (!paused) return;
#endif
    /* Take and release the lock once: when this returns, the writer is not
     * inside a record, so the caller has the card to itself. */
    XI_LOCK(st);
    XI_UNLOCK(st);
}

void xprsindex_queue_stats(xprsidx_t *st, uint32_t *out_waiting,
                           uint32_t *out_dropped)
{
    if (out_waiting) *out_waiting = st ? (uint32_t)st->q_count : 0;
    if (out_dropped) *out_dropped = st ? st->q_dropped : 0;
}

bool xprsindex_get(xprsidx_t *st, uint32_t index, xprsidx_rec_t *out)
{
    if (!st || !out) return false;
    /* Under the lock like every other reader. `xi_read_rec` reaches through
     * `active_fp` — the handle the writer task is appending with — and FatFs
     * makes no promise about two tasks seeking one FILE*: without this, a read
     * issued while a packet is being written returns a record that is half
     * somebody else's seek, and moves the writer's file position under it. */
    XI_LOCK(st);
    bool ok = false;
    if (index < st->next_index) {
        xi_rec_t r;
        if (xi_read_rec(st, index, &r)) {
            xi_to_public(&r, out);
            ok = true;
        }
    }
    XI_UNLOCK(st);
    return ok;
}

void xprsindex_set_verifier(xprsidx_t *st, xprsidx_verify_cb_t cb)
{
    if (!st) return;
    XI_LOCK(st);
    st->verify = cb;
    XI_UNLOCK(st);
}

/* ── Rescue (XPRS.md 12.11, applied to a volume that has to be formatted) ──
 * A buffer of entries, each a kind byte then its body:
 *   'D' len call             a station whose t:mailbox hold: names this one
 *   'R' bearer flags rssi ts(4, little-endian) len wire    a mail record
 * Declarations first, then declared mail, then other mail: what does not
 * fit is what 12.11 drops first. */

static bool xi_rescue_put(uint8_t *buf, size_t cap, size_t *at,
                          const void *p, size_t n)
{
    if (*at + n > cap) return false;
    memcpy(buf + *at, p, n);
    *at += n;
    return true;
}

size_t xprsindex_rescue_mail(xprsidx_t *st, uint8_t *buf, size_t cap,
                             uint32_t *out_records)
{
    if (out_records) *out_records = 0;
    if (!st || !buf) return 0;
    size_t at = 0;
    XI_LOCK(st);
    for (int i = 0; i < st->decl_n; i++) {
        if (st->decl[i].pos < 0) continue;      /* not ours to hold for */
        uint8_t hdr[2] = { 'D', (uint8_t)strnlen(st->decl[i].from, XPRSIDX_CALL_LEN) };
        size_t mark = at;
        if (!xi_rescue_put(buf, cap, &at, hdr, 2) ||
            !xi_rescue_put(buf, cap, &at, st->decl[i].from, hdr[1])) {
            at = mark;
            break;
        }
    }
    XI_UNLOCK(st);

    uint32_t now = (uint32_t)time(NULL);
    if (now < 1700000000u) now = 0;
    uint32_t n = 0;
    bool full = false;
    for (int cls = 3; cls >= 2 && !full; cls--) {
        for (uint32_t i = st->oldest_first; i < st->written_end && !full; i++) {
            xi_rec_t r;
            XI_LOCK(st);
            bool ok = xi_read_rec(st, i, &r) && xi_class_of(st, &r) == cls;
            XI_UNLOCK(st);
            if (!ok || r.len == 0 || r.len > XPRSIDX_WIRE_MAX) continue;
            uint32_t until = xi_rec_until(&r);
            if (until && now && now > until) continue;      /* expired */
            uint8_t hdr[9] = { 'R', r.bearer, r.flags, (uint8_t)r.rssi,
                               (uint8_t)r.ts, (uint8_t)(r.ts >> 8),
                               (uint8_t)(r.ts >> 16), (uint8_t)(r.ts >> 24),
                               (uint8_t)r.len };
            size_t mark = at;
            if (!xi_rescue_put(buf, cap, &at, hdr, sizeof hdr) ||
                !xi_rescue_put(buf, cap, &at, r.wire, r.len)) {
                at = mark;
                full = true;
                break;
            }
            n++;
        }
    }
    XI_LOCK(st);
    xi_read_close(st);
    XI_UNLOCK(st);
    if (full) XI_LOGW("rescue: %u bytes hold %u mail record(s); the rest does not fit",
                      (unsigned)cap, (unsigned)n);
    if (out_records) *out_records = n;
    return at;
}

uint32_t xprsindex_restore_mail(xprsidx_t *st, const uint8_t *buf, size_t len)
{
    if (!st || !buf) return 0;
    uint32_t n = 0;
    size_t at = 0;
    XI_LOCK(st);
    while (at < len) {
        uint8_t kind = buf[at];
        if (kind == 'D' && at + 2 <= len) {
            uint8_t cl = buf[at + 1];
            if (at + 2 + cl > len) break;
            char call[XPRSIDX_CALL_LEN];
            xi_copy(call, sizeof call, (const char *)buf + at + 2, cl);
            if (call[0] && !xi_declared(st, call) && st->decl_n < XPRSIDX_DECL_MAX) {
                /* Across a format the declarer is kept the v1 way: naming
                 * us, open-ended; the packet itself re-files the window. */
                int i = st->decl_n++;
                memset(&st->decl[i], 0, sizeof st->decl[i]);
                xi_copy(st->decl[i].from, XPRSIDX_CALL_LEN, call, -1);
                xi_copy(st->decl[i].hold, sizeof st->decl[i].hold, st->own, -1);
                st->decl_dirty = true;
            }
            at += 2u + cl;
        } else if (kind == 'R' && at + 9 <= len) {
            const uint8_t *h = buf + at;
            uint8_t wl = h[8];
            if (wl == 0 || wl > XPRSIDX_WIRE_MAX || at + 9 + wl > len) break;
            xi_rec_t r;
            memset(&r, 0, sizeof r);
            r.bearer = h[1];
            r.flags = h[2];
            r.rssi = (int8_t)h[3];
            r.ts = (uint32_t)h[4] | ((uint32_t)h[5] << 8) |
                   ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 24);
            r.len = wl;
            memcpy(r.wire, h + 9, wl);
            r.wire[wl] = '\0';
            xprs_t p;
            if (!xprs_parse(r.wire, r.len, &p)) { at += 9u + wl; continue; }
            char tbuf[16];
            xprs_type(&p, tbuf, sizeof tbuf);
            r.type = (uint8_t)xprsidx_type_code(tbuf);
            xprs_id_of(r.wire, r.len, r.id);
            /* A store that held a message twice rescued it twice: the
             * first copy is the one kept. */
            if (xi_idset_has(st, xi_id_hash(r.id))) { at += 9u + wl; continue; }
            char cb[XPRSIDX_CALL_LEN];
            if (xprs_get_str(&p, "f", cb, sizeof cb)) xi_copy(r.from, sizeof r.from, cb, -1);
            if (xprs_get_str(&p, "d", cb, sizeof cb)) xi_copy(r.to, sizeof r.to, cb, -1);
            r.index = st->next_index++;
            if (xi_write_rec(st, &r)) n++;
            if (r.to[0]) {          /* heard again after the format: kept */
                st->mail_seen[st->mail_pos] = xi_id_hash(r.id);
                st->mail_pos = (st->mail_pos + 1) % XI_MAIL_RING;
            }
            at += 9u + wl;
        } else {
            break;
        }
    }
    if (st->decl_dirty) xi_decl_save(st);
    if (st->served_dirty) xi_served_save(st);
    xi_count_held(st);
    xi_sync_card(st);
    XI_UNLOCK(st);
    XI_LOGI("rescue: %u mail record(s) and %d declaration(s) restored",
            (unsigned)n, st->decl_n);
    return n;
}

void xprsindex_stats(xprsidx_t *st, xprsidx_stats_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!st) { out->epoch = '?'; return; }
    out->count        = st->count;
    out->latest_index = xprsindex_latest_index(st);
    out->segments     = st->nseg;
    out->used_bytes   = st->used_bytes;
    out->epoch        = st->epoch;
    out->total_bytes  = xi_card_total(st->dir);
    out->free_bytes   = xi_card_free(st->dir);
    out->verified     = st->verified;
    out->skipped      = st->skipped;
    out->unverified   = st->unverified;
    out->forged       = st->forged;
    out->held_again   = st->held_again;
}

#ifndef XPRSIDX_HOST_TEST
/* The volume info wants the MOUNT POINT ("/sdcard"), not the store's own
 * directory below it, and returns ESP_ERR_INVALID_STATE for anything deeper. */
static void xi_mount_of(const char *d, char *out, size_t cap)
{
    size_t n = 0;
    if (d && *d == '/') {
        for (n = 1; n + 1 < cap && d[n] && d[n] != '/'; n++) out[n] = d[n];
        out[0] = '/';
    }
    out[n] = '\0';
}

static uint64_t xi_card_total(const char *d)
{
    char mnt[32]; xi_mount_of(d, mnt, sizeof mnt);
    uint64_t tot = 0, fre = 0;
    if (!xi_volinfo(mnt, &tot, &fre)) return 0;
    return tot;
}
static uint64_t xi_card_free(const char *d)
{
    char mnt[32]; xi_mount_of(d, mnt, sizeof mnt);
    uint64_t tot = 0, fre = 0;
    if (!xi_volinfo(mnt, &tot, &fre)) return 0;
    return fre;
}
#endif
