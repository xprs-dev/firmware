/*
 * xprs — the XPRS wire format (aurora docs/XPRS.md), C mirror of
 * lib/services/xprs/{xprs_packet,xprs_id,xprs_vocab}.dart.
 *
 * One line of text under 250 bytes, `key:value` fields separated by single
 * spaces, `t:` first, `m:` last (its value swallows the rest of the packet):
 *
 *   t:message f:X1QZ3N d:LISBOA ts:2026-08-08_14:26:40 m:net starts in ten minutes
 *
 * Everything here is pure logic over caller-owned buffers — no radio, no
 * storage, no ESP-IDF except the sha256 hook (xprs_sha256_idf.c on target,
 * supplied by the harness on host). test_xprs_host.c replays the same corpus
 * as test/xprs_packet_test.dart (test/xprs_corpus.json), so the two parsers
 * and both identifier derivations cannot drift apart unnoticed.
 *
 * Parsing is ZERO-COPY: fields point into the caller's buffer, values are not
 * NUL-terminated (they carry lengths). Field order is preserved because the
 * identifier is a hash of the packet as written — nothing here sorts,
 * normalises or rewrites.
 */
#ifndef XPRS_CODEC_H
#define XPRS_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The largest a packet may be on any bearer (docs/XPRS.md section 4). */
#define XPRS_MAX_WIRE   250
/* Fields in one packet. The spec has no cap; the densest packet in the 205
 * corpus examples holds 14 fields, so 32 leaves real headroom on a device
 * where a parse lives on the stack. A packet with MORE fields fails to parse
 * outright rather than being read partially — storing a subset would derive a
 * WRONG identifier, and a 250-byte packet needs pathological 3-byte fields to
 * get anywhere near this. */
#define XPRS_MAX_FIELDS 32
/* An identifier: 6 lowercase hex characters + NUL. */
#define XPRS_ID_LEN     7
/* A callsign buffer, NUL included. Callsigns have no fixed length (section
 * 3), and the stored ones used to be 10 wide, which cut a Meshtastic node's
 * `MT` + 8 hex digits to nine and addressed every reply to somebody else.
 * 12 holds that, an X callsign of five characters with a -99 suffix, and
 * CT1ABC-10. */
#define XPRS_CALL_LEN   12

typedef struct {
    const char *key;   /* into the caller's buffer */
    uint16_t    klen;
    const char *val;   /* into the caller's buffer; NOT NUL-terminated */
    uint16_t    vlen;
} xprs_field_t;

typedef struct {
    xprs_field_t f[XPRS_MAX_FIELDS];
    int          n;
    /* Read in the order the stable releases up to 1.16 write (sig:/via:
     * ahead of m:, m: last), and written back in it: their parser reads m:
     * to the end, so a relayed copy in the new order would show them the
     * signature as words. Signed text and id are the same either way. */
    bool         old_order;
} xprs_t;

/* Provided by xprs_sha256_idf.c on the target (mbedtls); the host test
 * harness links its own implementation instead. */
void xprs_sha256(const uint8_t *in, size_t len, uint8_t out[32]);

/* Is [wire] an XPRS packet at all? The seam mirrored from mesh_frame.dart:
 * starts "t:" and contains no 0x1F byte (a compact XPRS parcel has two). */
bool xprs_looks_like(const uint8_t *wire, int len);

/* Parse one wire packet. Returns false only when it is not XPRS at all (no
 * leading `t:`, or no field survived). Malformed tokens are skipped without
 * error — design rule 8 — exactly as XprsPacket.parse does. [wire] must stay
 * alive as long as [out] is used. */
bool xprs_parse(const char *wire, int len, xprs_t *out);

/* Is [wire] a packet of type [type]? The cheap test a receive path makes
 * on every packet it hears before deciding to parse it. */
bool xprs_is_type(const char *wire, int len, const char *type);

/* The first value of [key] straight off a wire, without a parse (no
 * xprs_t on the stack): for the receive paths that look at one field of
 * every packet heard. Finds every field but m: (parse for that), sig: and
 * via: where xprs_parse finds them. Copied NUL-terminated (truncated to
 * cap-1; cap 0 only answers whether it is there); false when absent. */
bool xprs_peek_str(const char *wire, int len, const char *key, char *out, int cap);
/* The same, zero-copy: the value in [wire] and its length, or NULL. */
const char *xprs_peek(const char *wire, int len, const char *key, int *vlen);

/* First value for [key], or NULL. Sets *vlen when non-NULL is returned. */
const char *xprs_get(const xprs_t *p, const char *key, int *vlen);

/* The index in p->f of the first [key] at or after [from], or -1. A builder
 * that has to shed fields to fit sets p->n to it. */
int xprs_index_of(const xprs_t *p, const char *key, int from);

/* First value for [key] copied out NUL-terminated (truncates to cap-1).
 * Returns false when the key is absent (out[0] is then 0). */
bool xprs_get_str(const xprs_t *p, const char *key, char *out, int cap);

/* The packet type — the value of the first field, which parse guarantees is
 * `t`. Copied NUL-terminated into [out]. */
void xprs_type(const xprs_t *p, char *out, int cap);

/* ---- building a packet ----------------------------------------------------
 * The one way a packet is made in C (nothing else glues "k:v" text):
 *
 *   xprs_t p;
 *   xprs_init(&p);
 *   xprs_put(&p, "t", "command");
 *   xprs_put(&p, "f", call);
 *   xprs_put(&p, "m", text);
 *   int n = xprs_encode(&p, wire, sizeof wire);
 *
 * Like a parse, the fields point into the caller's strings, which must stay
 * alive until the encode. A NULL or empty value is skipped (nothing is put,
 * true is returned). A key that is not a valid key (section 4), a value other
 * than m:'s that holds a space, or a packet already holding XPRS_MAX_FIELDS
 * fields is refused: false, and the packet is spoilt so that xprs_encode
 * returns -1 for it -- a caller that ignores the result cannot air a packet
 * that silently lacks a field. Format numbers into small local buffers
 * first. */
void xprs_init(xprs_t *p);
bool xprs_put(xprs_t *p, const char *key, const char *val);
/* The same with a value of [vlen] bytes, not NUL-terminated. */
bool xprs_put_n(xprs_t *p, const char *key, const char *val, int vlen);

/* Put every `k:v` of [text], fields separated by single spaces as a packet
 * writes them ("ts:2026-12-08_10:00:00 peers:3"; a spare space is no
 * matter), in their order, pointing into [text]. An `m:` token takes the rest of [text]. For the pieces a
 * station composes once and puts in more than one packet (a time field, the
 * state a result reports); empty text and empty values put nothing. A token that is not a
 * field is refused like a bad put: false, and the packet does not encode. */
bool xprs_put_fields(xprs_t *p, const char *text);

/* The wire text: `t:` and every other field in the order they were put (or
 * parsed), then m:, then sig:, then via: (section 4), joined "k:v" with
 * single spaces. Returns the length written, or -1 when it does not fit
 * [cap] (needs len+1 for the NUL), when a value other than m: holds a space
 * (the same refusal as the core's XprsPacket.of), or when a put was
 * refused. */
int xprs_encode(const xprs_t *p, char *out, int cap);

/* The six-character identifier (docs/XPRS.md section 5): first 6 hex chars of
 * sha256(packet with sig: and via: removed). Never transmitted. */
void xprs_id(const xprs_t *p, char id[XPRS_ID_LEN]);

/* Identifier straight from wire form. Returns false when it does not parse. */
bool xprs_id_of(const char *wire, int len, char id[XPRS_ID_LEN]);

/* The exact text a signature covers (section 9.1): the packet with `sig:` and
 * `via:` removed. The SAME text the section 5 identifier is derived from, which
 * is not a coincidence — both have to survive relaying, and relaying only ever
 * touches `via:`.
 *
 * A verifier has to rebuild this byte for byte, and two implementations
 * disagreeing about it is the kind of bug that only shows up once both are
 * deployed. Returns the length written, or -1 when it would not fit. */
int xprs_signed_text(const xprs_t *p, char *out, int cap);

/* ---- transport vocabulary (xprs_vocab.dart) ------------------------------ */

/* Urgency levels, ordered lowest-first (section 13.5): the custody store
 * evicts lowest-urgency-first, oldest-first within a level. */
enum {
    XPRS_URG_LOW    = 0,
    XPRS_URG_NORMAL = 1,
    XPRS_URG_HIGH   = 2,
    XPRS_URG_URGENT = 3,
};

/* Parse urg: — anything unrecognised (or absent) is NORMAL, as fromWire does.
 * Use xprs_get to distinguish "absent" from "stated" when admission needs to
 * (a stranger's unstated mail is parked at LOW, docs/store-and-forward.md). */
int xprs_urg(const xprs_t *p);

/* Relay budget by type (section 13.1): sos|warning 9, everything else 3. */
int xprs_relay_limit(const xprs_t *p);

/* Callsigns in via:, i.e. hops taken (section 13). 0 when absent. */
int xprs_via_count(const xprs_t *p);

/* Is [self] already in via:? (section 13.2 — a station in the path never
 * relays, whatever the count says.) Case-insensitive. */
bool xprs_via_contains(const xprs_t *p, const char *self);

/** True when `via:` is empty or names nobody except @p self (13.2.1: the
 *  author repeating itself is not somebody else having relayed it). */
bool xprs_via_only(const xprs_t *p, const char *self);

/** True when the packet carries a `relay:` (13.2.2), whatever it names. */
bool xprs_has_relay(const xprs_t *p);

/** True when @p self is the next hop `relay:` names -- the first callsign in
 *  it that does not yet appear in `via:` (13.2.2). False when there is no
 *  `relay:`, and false when the list is spent. */
bool xprs_relay_next_is(const xprs_t *p, const char *self);

/* scope:local — for the bearers in range now; never carried, never gatewayed
 * (section 9.11.1). */
bool xprs_scope_local(const xprs_t *p);

/*
 * XPRS.md 9.11: how far a packet may go, as an ordered class, and the class
 * of every bearer. A scope admits its own class and every narrower one.
 * UNKNOWN is a lowercase scope word this implementation does not know: the
 * packet may be read and must not be relayed, carried or gated.
 */
typedef enum {
    XPRS_REACH_LOCAL = 0,      /* ble, wifi, espnow, lan */
    XPRS_REACH_REGIONAL = 1,   /* lora, halow, vhf, uhf, hf, cb, pmr */
    XPRS_REACH_GLOBAL = 2,     /* internet, satellite; also no scope at all */
    XPRS_REACH_UNKNOWN = 3,
} xprs_reach_t;

/* A `scope:` value. NULL or empty, `global` and country codes are GLOBAL. */
xprs_reach_t xprs_reach_of_value(const char *v, int vl);
xprs_reach_t xprs_scope_reach(const xprs_t *p);
/* The same off a raw wire, without parsing it: the first scope: before m:. */
xprs_reach_t xprs_scope_reach_wire(const char *wire, int len);
/* May a packet of scope @p scope go on (or have come from) a bearer of
 * class @p bearer? Never for an unknown scope. */
static inline bool xprs_reach_admits(xprs_reach_t scope, xprs_reach_t bearer)
{
    return scope != XPRS_REACH_UNKNOWN && bearer <= scope;
}
/* A scope's name in a JSON row or a room: "local", "regional", "global",
 * "unknown". */
const char *xprs_reach_name(xprs_reach_t r);

/* Does [addr] name a station rather than a group (section 6.3)? A group name
 * is 1-16 uppercase letters; anything with a digit is a callsign — except an
 * X5 prefix, which is a (closed) group. Mirrors MeshCustodyDelegate._isStation. */
bool xprs_is_station(const char *addr, int len);

/* Is [call] self-generated (section 3): X1 to X5, derived from a key and
 * issued by nobody? Such a callsign may never be originated onto licensed
 * spectrum (section 6.4.1). The ITU allocates no X-and-digit prefix, so the
 * first two characters decide it, and a malformed tail does not turn one into
 * an issued callsign. Nothing can tell whether any OTHER callsign was really
 * issued (section 6.4.2); this answers only the question the rule asks. */
bool xprs_is_self_generated(const char *call, int len);

/* Is [call] a node of another network, written as an XPRS callsign by a
 * gateway: `MT` (Meshtastic) or `MC` (MeshCore, reserved) followed by
 * exactly eight uppercase hexadecimal digits of the node number, matched
 * whole (docs/lora.md)? Nobody issued it, nobody can sign for it. */
bool xprs_is_foreign_call(const char *call, int len);

/* Self-generated (X1 to X5) or foreign: no radio authority issued it, so
 * it may never be originated onto licensed spectrum (section 6.4.1). */
bool xprs_is_unissued(const char *call, int len);

/* Rebuild [wire] with [self] appended to via: (created at the very end, after m: and sig:, when absent),
 * which is what a relay transmits (section 13). Neither the identifier nor a
 * signature changes — both are computed with via: removed. Returns the new
 * length, or -1 when relaying is forbidden (self already in the path, the
 * type's relay budget is spent) or the result would not fit [cap]. */
int xprs_append_via(const char *wire, int len, const char *self,
                    char *out, int cap);

/* [wire] as this station passes on a packet it is not relaying hop by hop:
 * a cmd:history replay, a copy kept and aired again (the echo carousel), a
 * deposit made for a visitor, held mail released, a bridge onto Reticulum
 * (XPRS.md 11.2.1 and "What a station passes on for somebody else says
 * so"). Somebody else's packet with no via: leaves with [self] in it, so a
 * listener does not read its author as standing here; our own packets and
 * ones already marked leave as they are (a marked one already says it was
 * carried, and no relay budget applies to a replay). Always writes the wire
 * to send into [out]: the original when it cannot be marked (it does not
 * parse, or the mark would not fit XPRS_MAX_WIRE). Returns its length, or
 * -1 when [cap] cannot hold even the original. */
int xprs_carry(const char *wire, int len, const char *self,
               char *out, int cap);

/* ---- where a station is (sections 15.1, 6.2.1) -------------------------
 * The ranges an owner picks from, in metres, coarsest first: each leaves one
 * more decimal readable. 100 km is the default. The same list and rule as
 * the core (xprs_shared_position.dart: kXprsPosRangesM, xprsPosAuthored). */
#define XPRS_POS_RANGES 5
extern const uint32_t xprs_pos_ranges_m[XPRS_POS_RANGES];

/* Decimals everyone may read for a range: none for 100 km, one for 10 km,
 * two for 1 km, three for 100 m, four for 10 m. */
int xprs_pos_decimals(uint32_t range_m);

/* The finest offered range that is not finer than [acc_m]: an older value
 * (25 km, 5 km) is never made more precise than its owner chose. */
uint32_t xprs_pos_range_for(uint32_t acc_m);

/* [lat],[lon] as a station airs it for [range_m]: the fix to four decimals,
 * every digit past the range a bar (U+2588), so 38.7077,-9.1365 at 100 km
 * is "38█████,-9█████". The square its readable digits name, never a
 * rounding. False when it does not fit [cap] or is out of range. */
bool xprs_pos_barred(double lat, double lon, uint32_t range_m, char *out, int cap);

#ifdef __cplusplus
}
#endif
#endif /* XPRS_CODEC_H */
