/*
 * xprs_diag -- a station's diagnostics, askable over the air.
 *
 * A roof board is usually kilometres away on ESP-NOW or LoRa, and the
 * questions a person would climb up to answer -- is it well, what did it
 * die of, what did it say before it died -- are all already in its RAM:
 * /api/diag, the log, the coredump summary, the health roster. This
 * component puts them behind three signed, owner-gated XPRS commands and
 * a few bytes on a beacon that already exists, so the radio that carries
 * the traffic also carries the post-mortem, without adding any traffic of
 * its own.
 *
 *   cmd:zdiag         one frame: fw, uptime, heap, reset reason, health,
 *                     bearer counters, last crash
 *   cmd:zcore         two frames: the coredump summary -- crashing task and
 *                     backtrace PCs, to addr2line on the ground
 *   cmd:zlog          the log, paged like cmd:history (25.2.1): 202, then
 *                     lines newest first as code:206 frames, then 200/206;
 *                     since:/until: narrow the window, zq: filters, zl:last
 *                     reads the words that survived the last crash
 *
 * And the owner's station API (docs/station-api.md), answered in `zd:`
 * items (xz.h), paged 206...200 when they do not fit one frame:
 *
 *   cmd:zcaps         which of these this station answers
 *   cmd:znet          its addresses, networks and ports
 *   cmd:zstore        its volumes and what its store holds (202, then the
 *                     items: counting takes a while); zd:limit=<MB> sets
 *                     the archive's budget, zd:clear=others empties it of
 *                     other people's records
 *   cmd:zbearers      which bearers it has and which are on; zd:ble=off,
 *                     espnow=on... switches them (the one the ask came
 *                     on only with force=1)
 *   cmd:zrestart      202, then a restart, acted on once even across it
 *
 * Every ask goes through xauth_check (25.4): direct, signed, on the allow
 * list, inside its 300 s window, idempotent. Pages share the history budget
 * (31.2) and are paced per bearer, so a LoRa node cannot be asked into
 * breaching its duty cycle. The z prefix keeps all of it private (8, 34)
 * until the packets have been shown and agreed.
 *
 * Shared by every board: the app (xprs_app) and the dongle both register
 * it with a handful of callbacks and call the pump from a core-1 task.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "xprs.h"
#include "xz.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *callsign;                                   /* borrowed */
    /** The board's id as its firmware folder and approvals name it
     *  ("heltec-v3"): said as zb: in the zdiag answer, so the owner's phone
     *  picks the right image without asking. NULL leaves it out. */
    const char *board;
    /** Sign a wire in place (xprsid_sign wrapper); returns the new length. */
    int  (*sign)(char *wire, int len, int cap);
    /** Air one wire on the named bearer: "espnow" "lora" "ble" "lan". */
    void (*air)(const char *bearer, const char *wire, int len);
    /** rx, tx, cancel, drop, issued, done, fail, peers -- or leave zero. */
    void (*stats)(uint32_t out[8]);
    /** The rotating log files, newest first; NULL when the board keeps no
     *  log on flash -- then this component keeps a short RAM tail itself. */
    const char *log_cur, *log_prev;
    /** Wall clock in epoch seconds, 0 when unsynced. May be NULL. */
    uint32_t (*epoch_now)(void);
    /** The airtime budget (31.2), shared with cmd:history. NULL = unmetered. */
    bool (*budget)(const char *from, uint32_t now_s);
    void (*budget_record)(const char *from, uint32_t now_s);
    /** Hook esp_log ourselves (boards without their own vprintf hook). */
    bool hook_log;

    /* ── The owner's station API (docs/station-api.md) ─────────────────
     * cmd:zcaps and cmd:znet are answered here from esp_netif and the WiFi
     * driver; the board adds what only it knows. Each NULL leaves its part
     * out, and zcaps says only what is answered. */
    /** Append the board's own znet items (`port=web/80`...) with xz_put. */
    void (*znet_more)(xz_t *z);
    /**
     * cmd:zstore. [zd] is the command's zd: ("" for a plain ask), [step]
     * counts the calls for this one ask from 0. Fill [z] and return 200;
     * or XDIAG_WORKING to be called again next tick (nothing aired); or 202
     * to have `202` aired once and be called again; or 400/500/501 with the
     * reason in [m]. Runs on the pump's task.
     */
    int  (*zstore)(const char *zd, int step, xz_t *z, char *m, int mcap);
    /** Whether zstore takes `zd:limit=` / `zd:clear=others` here (what
     *  zcaps says as store=limit / store=clear). */
    bool zstore_limit, zstore_clear, zstore_repair;
    /**
     * cmd:zbearers. [zd] is the command's zd: ("" for a plain ask), [bearer]
     * the one the ask arrived on. Switches what zd: names, then fills [z]
     * with every bearer the station has (`ble=on`, `lora=meshtastic`...)
     * and returns 200; or 400/409/501 with the reason in [m], nothing
     * changed. NULL: the command is not answered (zcaps leaves it out).
     */
    int  (*zbearers)(const char *zd, const char *bearer, xz_t *z, char *m, int mcap);
    /**
     * cmd:zchan (update-carriers.md 2.3): lease the LoRa radio to [lora]
     * (`xprs`) until [until_s] (epoch, 0 = the longest lease) -- live,
     * nothing written, back to the configured channel at the end, after
     * ten minutes without a transfer through this station, or at a
     * restart. [act] is false for a repeat: say what is, change nothing.
     * Returns 200, or 400/409 with the reason in [m]. NULL: answered 501.
     */
    int  (*zchan)(const char *lora, uint32_t until_s, bool act, char *m, int mcap);
    /** A station with no clock takes its owner's (XPRS.md 11.10): called
     *  with the `ts:` of a command whose signature verified against an
     *  owner's key while the station had none, before it is judged again.
     *  NULL: such a command is answered 408. */
    void (*owner_clock)(const char *ts);
    /** Restart the station (cmd:zrestart), after the 202 has gone. NULL:
     *  answered 501. */
    void (*restart)(void);
} xdiag_cfg_t;

/** A zstore callback's "not yet, call me again". */
#define XDIAG_WORKING 1

/** Reads the reset reason, validates the last-words ring, installs the
 *  log hook when asked. Call once, after xcfg_init(), before the bearers. */
void xdiag_init(const xdiag_cfg_t *cfg);

/** Receive-task side: is this a z-command addressed to us? Then copy it
 *  into the one slot. Parse and memcpy only -- the signature is checked
 *  on the pump's task. Returns true when the packet was taken. */
bool xdiag_park(const char *wire, int len, const char *bearer);
/** Same, for a caller that has already parsed the wire: the receive tasks
 *  are small and a second xprs_t on their stack is not free. */
bool xdiag_park_parsed(const xprs_t *p, const char *wire, int len,
                       const char *bearer);

/** Core-1 task, once per tick (250..1500 ms): verifies a parked ask, airs
 *  at most one frame when one is due. Never blocks. */
void xdiag_pump(uint32_t now_ms);

/** Appends " uptime:6h zh:3f/3f[ zc:...]" to a beacon; returns bytes
 *  written, 0 when there was no room. The leading space is included. */
int  xdiag_beacon_fields(char *buf, int cap);
/* A duration as XPRS.md's coarse qty ("26h", "9d", "45m"): the one
 * rendering every beacon and answer on a station uses for uptime: and
 * lifetime:, so a reader parses one shape. */
void xdiag_qty_word(uint32_t seconds, char *out, int cap);

/** Feed from the board's own log hook: one formatted line, any task. */
void xdiag_log_line(const char *line, int n);

/** True when this boot followed a panic or watchdog and the words before
 *  it were recovered from RTC memory. */
bool xdiag_last_words_valid(void);

/**
 * Who starved the task watchdog on the boot that just ended, or NULL.
 *
 * NOT the same thing as the core dump's task, and the difference is the
 * whole reason this exists: `exc_task` names whatever was on the CPU when
 * the panic fired, which on a multi-task core is usually the
 * highest-priority task there rather than the one that stopped feeding the
 * watchdog. The watchdog's own ISR knows the right answer and prints it with
 * ESP_EARLY_LOGE, which bypasses the log hook and so survives nothing; this
 * captures it into RTC memory instead. [cores] takes the failing-CPU mask.
 */
const char *xdiag_twdt_starved(uint32_t *cores);

/** Console test hooks, only in a build with -DXDIAG_TEST_HOOKS:
 *  "cfg zpanic" aborts, "cfg zhang" spins with interrupts off (an
 *  interrupt-watchdog crash, the shape the T-Decks died in). Returns true
 *  when the line was one of these. Always false otherwise. */
bool xdiag_console(const char *line);

#ifdef __cplusplus
}
#endif
