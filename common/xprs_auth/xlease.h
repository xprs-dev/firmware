/*
 * xlease -- which key holds a callsign (XPRS.md 6.4.2, the callsign
 * directory).
 *
 * Every callsign with a key (an issued one, and X1 to X4, X6) is held by the
 * first key heard claiming it in a verified t:identity, for a year after
 * that key was last heard under it. A key holds one callsign of each kind
 * X1..X4/X6: a new X1 gives up the old one. X5 (a group) is nobody's. hub1
 * (X3N5K5) is pinned to its own key.
 *
 * The leases are a text file, one line per callsign:
 *
 *     CALL HEX64 FIRST LAST
 *
 * FIRST and LAST are Unix seconds by this station's clock, 0 while it had
 * none (such a line never lapses until it is heard with a clock). The file
 * is read and rewritten line by line, so it costs no RAM: it is asked only
 * when an identity arrives, which is rare. The station keeps the keys it is
 * using in its own table; this file is the authority behind it, and what
 * survives a restart.
 *
 * Pure C over stdio: the same code runs in test_xlease_host.sh.
 */
#ifndef XLEASE_H
#define XLEASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define XLEASE_YEAR_S (365u * 86400u)
/* A holder heard again is written down at most once a day. */
#define XLEASE_TOUCH_S 86400u

typedef enum {
    XLEASE_FREE = 0,   /* nobody holds it (or it lapsed): the key may claim it */
    XLEASE_SAME = 1,   /* this key holds it */
    XLEASE_OTHER = 2,  /* another key holds it: the claim is refused */
} xlease_verdict_t;

/* Whether [call] is held by lease: every callsign but a group's (X5). */
bool xlease_leased(const char *call);

/* The primary directory's callsign and key (hub1). */
extern const char XLEASE_PRIMARY_CALL[];
extern const uint8_t XLEASE_PRIMARY_PUB[32];

/* Who holds [call], for [pub]. [holder], when not NULL, receives the
 * holder's key on XLEASE_SAME and XLEASE_OTHER. [now] is Unix seconds or 0
 * (no clock: nothing lapses). A missing file holds nothing. */
xlease_verdict_t xlease_check(const char *path, const char *call,
                              const uint8_t pub[32], uint32_t now,
                              uint8_t holder[32]);

/* [pub] holds [call], heard [now]: call only when xlease_check said FREE or
 * SAME. Drops the call's old line, the other callsign of the same kind this
 * key held (named in [gave_up], else empty) and every lapsed line; at [max]
 * lines the one heard longest ago goes. A holder heard again within a day
 * is not written. Returns whether the file was written. */
bool xlease_claim(const char *path, const char *call, const uint8_t pub[32],
                  uint32_t now, int max, char *gave_up, size_t gave_cap);

/* Each lease still held at [now], in file order; returns how many. */
int xlease_each(const char *path, uint32_t now,
                void (*cb)(const char *call, const uint8_t pub[32],
                           uint32_t last, void *ctx),
                void *ctx);

#endif
