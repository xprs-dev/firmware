/**
 * @file xb_worth.h
 * @brief What is worth carrying from one short-range bearer to another.
 *
 * The APRS iGate's rule, for Bluetooth, the LAN and ESP-NOW (2026-12-10).
 * The Dart twin is core/lib/src/services/xprs/xprs_bridge.dart
 * (xprsBridgeKind, XprsBridge.worthBridging); the two are kept rule for rule.
 *
 *   - What a person said or a sensor reported (a message, a post, a like,
 *     a receipt, an event, an alert, a file's description, an observation,
 *     a position) always crosses, whoever heard it already: many stations
 *     have Bluetooth and LoRa and no LAN, and this is what they carry.
 *   - Other addressed traffic does not cross when its addressee was heard
 *     first-hand on the bearer it came from (it has it). Station talk (asks,
 *     answers, requests, file pieces, pings) crosses only toward an
 *     addressee heard on the other bearer, first-hand or through relays,
 *     and never when it is addressed to nobody.
 *   - An announcement (identity, service, mailbox) crosses at most once per
 *     author and type per xw_beacon_every() seconds.
 *   - A beacon or station talk whose ts: is over XW_STALE_S old is a replay
 *     (a history answer), not live, and does not cross.
 *
 * Measured on the home LAN before it (performance.md 8.38): 72% of what
 * crossed was stations' catch-up asks and their answers, and not one
 * message. LoRa keeps its own rule (lr_worth, xb_qos).
 *
 * Decisions on injected facts, no heap, one fixed table.
 */
#ifndef XB_WORTH_H
#define XB_WORTH_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { XW_SAID = 0, XW_BEACON, XW_MACHINE } xw_kind_t;

typedef enum {
    XW_OK = 0,
    XW_STALE,       /* an old replay */
    XW_HAD_IT,      /* its addressee heard it where it came from */
    XW_NOT_THERE,   /* station talk for nobody heard on the other bearer */
    XW_TOO_SOON,    /* a beacon carried there too recently */
    XW_WHY_N
} xw_why_t;

typedef struct {
    /* Heard first-hand on [bearer] in the last [secs]? */
    bool (*heard_direct)(const char *call, const char *bearer, int secs);
    /* Heard on [bearer] at all, relayed too? NULL: heard_direct. */
    bool (*heard_on)(const char *call, const char *bearer, int secs);
    /* Seconds since 1970, or 0 when this station has no time. */
    uint32_t (*epoch)(void);
    /* A monotonic second count. */
    uint32_t (*now_s)(void);
} xw_hooks_t;

#define XW_STALE_S      600
#define XW_HEARD_S      600

void xw_init(const xw_hooks_t *hooks);
xw_kind_t xw_kind(const char *wire, int len);
/* Seconds between one author's beacons of one type toward [to]. */
uint32_t xw_beacon_every(const char *to);
/* Should [wire], heard on bearer [from], be offered to bearer [to]? */
xw_why_t xw_worth(const char *wire, int len, const char *from, const char *to);
/* Refusals so far, by reason (XW_OK counts what crossed). */
uint32_t xw_count(xw_why_t why);
void xw_reset(void);

#ifdef __cplusplus
}
#endif
#endif
