/*
 * xcarry -- a station that delivers a firmware update to another station
 * for its owner (firmware/docs/update-carriers.md 2.2; XPRS.md 11.8, "A
 * station that delivers for its owner").
 *
 * The owner signs two packets: the TARGET's `cmd:update ver: size: sha:`
 * and, for this station, `cmd:zcarry to: r: bearer: src:`. The application
 * checks both signatures, the approval and the image (xcarry trusts what it
 * is handed: it is the transport), then drives this state machine:
 *
 *   FETCH   the image is being fetched from the publisher's folder (app)
 *   CHAN    `cmd:zchan lora:xprs until:` aired on the target's channel, its
 *           200 awaited; then this station moves to XPRS LoRa too
 *   OFFER   the target's signed cmd:update aired verbatim, once now, no
 *           via:, inside its 300 s window; its 202 awaited
 *   LANE    a target that speaks XBLOB-L says so with START(tag) right after
 *           its 202; one that says nothing within 30 s gets cmd:zfw text
 *   TEXT    cmd:zfw chunks, then cmd:zfwsig, then cmd:zfwq rounds
 *   BLOB    XBLOB-L, full image or delta (manifest v2); FAIL base -> full
 *   DONE    the target answered 202 "installing"
 *
 * Every frame is paced: this transfer spends at most 1/[share_div] of the
 * bearer's hour (half on XPRS LoRa, a quarter on somebody else's channel),
 * and never what the bearer's own ledger has not got. Reports to the owner
 * go out at most once a minute, except the final one.
 *
 * Pure logic: no radio, no storage, no OS. The app binds xcarry_ops_t,
 * feeds what it hears from the target, and ticks it.
 */
#ifndef XCARRY_H
#define XCARRY_H

#include <stdbool.h>
#include <stdint.h>
#include "xprs_blob.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XCARRY_CHUNK        128      /* cmd:zfw bytes per packet (update.cpp) */
#define XCARRY_MAX_IMAGE    (256u * 1024u)
#define XCARRY_MAX_CHUNKS   (XCARRY_MAX_IMAGE / XCARRY_CHUNK)
#define XCARRY_BLOCK        240      /* XBLOB-L block */
#define XCARRY_WINDOW_S     300      /* the command window (11.4) */
#define XCARRY_ROUND_MS     20000u   /* a control packet's retry spacing */
#define XCARRY_LANE_WAIT_MS 30000u   /* how long a target has to say START */
#define XCARRY_ROUNDS       12       /* silent rounds before 504 */
#define XCARRY_REPORT_MS    60000u   /* one report a minute at most */
#define XCARRY_WIRE_MAX     250      /* XPRS_MAX_WIRE */

typedef enum {
    XCP_IDLE = 0, XCP_FETCH, XCP_CHAN, XCP_OFFER, XCP_LANE, XCP_TEXT, XCP_QUERY,
    XCP_BLOB, XCP_DONE, XCP_FAILED
} xc_phase_t;

typedef struct {
    void *ctx;
    uint32_t (*now_ms)(void *ctx);
    uint32_t (*now_s)(void *ctx);                 /* unix seconds, for the window */
    /* An XPRS text wire on the transfer bearer, now. The bearer charges its
     * own ledger; xcarry has already checked the share. False: refused. */
    bool     (*air_wire)(void *ctx, const char *wire, int len);
    /* One XBLOB-L frame: XBLOB_SEND_OK, XBLOB_SEND_BUSY (ledger/radio), <0 dead. */
    int      (*air_frame)(void *ctx, const uint8_t *f, int len);
    uint32_t (*airtime_ms)(void *ctx, int len);   /* on-air time of [len] bytes */
    uint32_t (*ledger_free_ms)(void *ctx);        /* the bearer's own hour, what is left */
    uint32_t (*hour_budget_ms)(void *ctx);        /* the bearer's hour budget */
    /* Payload bytes: the image for TEXT and full BLOB, the patch for a delta. */
    int      (*image_read)(void *ctx, uint32_t off, uint8_t *dst, int cap);
    /* A delta was refused (FAIL base): switch the payload to the full image.
     * Return false when the full image is not at hand. */
    bool     (*use_full)(void *ctx);
    void     (*report)(void *ctx, int code, const char *m);
    void     (*save)(void *ctx, const void *state, int len);   /* may be NULL */
    void     (*set_chan)(void *ctx, bool xprs);                /* may be NULL */
} xcarry_ops_t;

/* What the application verified and hands over. */
typedef struct {
    char     owner[16];       /* who signed both packets */
    char     target[16];
    char     update_id[8];    /* the target's cmd:update, by its section 5 id */
    char     chan_id[8];      /* the cmd:zchan, "" when none */
    char     update_wire[XCARRY_WIRE_MAX + 1];
    char     chan_wire[XCARRY_WIRE_MAX + 1];
    uint32_t update_ts;       /* the cmd:update's ts:, unix seconds */
    char     ver[24];
    uint32_t size;            /* the output image */
    uint8_t  sha[32];
    char     sig85[64];       /* the publisher's approval */
    uint8_t  kind;            /* XBLOB_KIND_FULL / _DELTA */
    uint8_t  base8[8];
    uint32_t psize;           /* payload bytes (patch size for a delta) */
    uint8_t  share_div;       /* 2 = half the hour (XPRS LoRa), 4 = a quarter */
} xcarry_job_t;

#define XCARRY_SNAP_MAX (4 + 1 + (int)sizeof(xcarry_job_t) + XCARRY_MAX_CHUNKS / 8)

typedef struct {
    const xcarry_ops_t *ops;
    xcarry_job_t job;
    xc_phase_t phase;
    uint32_t phase_ms;        /* when the phase began or last retried */
    uint8_t  rounds;          /* silent rounds in this phase */
    bool     on_xprs;         /* this station moved to XPRS LoRa for the transfer */

    /* TEXT */
    uint8_t  missing[XCARRY_MAX_CHUNKS / 8];
    uint32_t nchunks, cursor, sent;
    bool     sig_sent;

    /* BLOB */
    xblob_t  blob;
    bool     blob_started;
    uint32_t finished_ms;     /* every block acknowledged at */

    /* pacing: this transfer's own rolling hour, one bucket a minute */
    uint32_t spent[60];
    uint32_t spent_min;       /* the minute bucket[ ... ] index was last rolled to */
    uint32_t air_total_ms;
    bool     waiting_air;     /* last tick wanted to send and could not */

    /* reports */
    uint32_t last_report_ms;
    bool     reported_once;
    int      final_code;
    char     final_m[96];
    uint32_t done_frames;

    /* scratch, kept here so the whole carrier is one allocation (PSRAM on
     * a board that has it) and nothing of it sits in internal .bss */
    uint8_t  named[XCARRY_MAX_CHUNKS / 8];
    uint8_t  snap[XCARRY_SNAP_MAX];
    xblob_ops_t blob_ops;
} xcarry_t;

/* Begin a job. [fetching] true while the app still fetches the image:
 * it calls xcarry_image_ready() when it holds it. Reports 202. */
void xcarry_start(xcarry_t *c, const xcarry_ops_t *ops, const xcarry_job_t *job,
                  bool fetching);
/* The image is at hand (after FETCH). False + 408 if the window passed. */
bool xcarry_image_ready(xcarry_t *c);
/* The fetch failed: 404 to the owner. */
void xcarry_fetch_failed(xcarry_t *c, int code, const char *why);

/* A t:result from the target to the owner: [r] what it answers, [code], [m]. */
void xcarry_on_result(xcarry_t *c, const char *r, int code, const char *m);
/* An XBLOB frame heard on the transfer bearer (tag checked here). */
void xcarry_on_frame(xcarry_t *c, const uint8_t *f, int len);

/* Drive it, a few times a second. */
void xcarry_tick(xcarry_t *c);

/* The owner said stop:1. */
void xcarry_stop(xcarry_t *c, const char *why);

bool xcarry_busy(const xcarry_t *c);
/* "<done>/<total>" units and air this hour, for /api/status. */
void xcarry_progress(const xcarry_t *c, uint32_t *done, uint32_t *total,
                     uint32_t *air_hour_ms, uint32_t *share_ms);

/* Persist and resume: the job and its bitmaps. A resumed carrier asks the
 * target what is missing (zfwq, or a fresh XBLOB-L manifest pass, which a
 * receiver holding blocks answers with NEED). */
int  xcarry_snapshot(const xcarry_t *c, void *out, int cap);
bool xcarry_resume(xcarry_t *c, const xcarry_ops_t *ops, const void *in, int len);

/* The ranges a cmd:zfwq 206 lists ("3,7,20-41"): sets those bits, clears
 * the rest up to the last index named. Exposed for the test. */
void xcarry_parse_missing(xcarry_t *c, const char *m);

#ifdef __cplusplus
}
#endif
#endif
