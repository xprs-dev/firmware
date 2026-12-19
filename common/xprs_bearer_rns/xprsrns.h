/**
 * @file xprsrns.h
 * @brief The Reticulum bearer: this archiver, reachable over RNS.
 *
 * The station's XPRS wires ride Reticulum as signed wapp-datagram announces
 * -- app_data `[len]"xprs"[wire]` on the station's own `xprs.wapp`
 * destination -- which is byte-for-byte the lane the XPRS app already
 * speaks (`wappBroadcast` / `XprsIngest.reticulum`). Nothing on the phone or
 * desktop side changes: an ESP32 archiver simply starts appearing on the
 * same funnel, its `t:service` archived under the mailbox-declaration rule,
 * its `cmd:history` replies verified against the XPRS signatures they
 * already carry.
 *
 * The uplink is `xprs_rns`'s TCP interface, pointed wherever the operator
 * says: a public hub, or -- the configuration that actually makes a station
 * reachable, given that community hubs do not cross-forward announces
 * between their own clients -- a nearby XPRS node's TCP server on 4242,
 * which ingests directly and relays onward.
 *
 * config.ini:
 *   rns_hub      host[:port]  -- empty (the default) leaves the bearer idle
 *   rns_pace_ms  minimum gap between announces (default 1100; raise toward
 *                a public hub, which polices announce rates per destination)
 *
 * Compiled out entirely when CONFIG_XPRS_BEARER_RNS is off: every call
 * below becomes a no-op and a board without the memory pays nothing.
 */
#ifndef XPRS_BEARER_RNS_H
#define XPRS_BEARER_RNS_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include "rns.h"
#include "rns_serve.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_XPRS_BEARER_RNS

/** One XPRS wire heard over Reticulum. Called on the uplink's own task;
 *  copy and return, exactly as the other bearer callbacks do. */
typedef void (*xprsrns_wire_cb_t)(const char *wire, int len);

/**
 * Bring the bearer up: load (or mint and persist) the RNS identity, dial
 * the configured uplink, deliver inbound wires to @p cb. Idles quietly when
 * no `rns_hub` is configured. Safe to call once from app start.
 */
void xprsrns_init(xprsrns_wire_cb_t cb);

/**
 * @brief This station has an address: start the uplink xprsrns_init() set up.
 *
 * The hub task, its peer table and its socket are claimed here, not at boot,
 * because before an address they can reach nobody. Called on every address;
 * a no-op once up, and tried again at the next address if it failed.
 */
void xprsrns_net_up(void);

/**
 * @brief Come up on a Reticulum transport somebody else already started.
 *
 * There is one receive-callback slot on the uplink, so a board whose own
 * code owns it cannot use xprsrns_init() -- that would unhook it silently.
 * Such a board calls this and then hands every hub frame to xprsrns_feed().
 */
void xprsrns_attach(xprsrns_wire_cb_t cb);

/** One frame off the uplink, for a board that owns the receive callback. */
void xprsrns_feed(const uint8_t *frame, size_t len);

/**
 * @brief The signed wire this station announces itself with on connect.
 *
 * A t:identity (section 9.3): `t:identity f:<call> ts:… k:npub1… sig:…`.
 * The station builds and signs it -- this component will not, because the
 * connect callback runs on the socket task and an Ed25519 signature does not
 * belong there. Without one, the connect announcement carries only the app
 * tag and teaches listeners nothing, so nobody can address this station
 * until it happens to air other traffic.
 */
void xprsrns_set_hello(const char *wire, int len);

/** The i-th addressable callsign, for reporting. False past the end. */
bool xprsrns_peer_at(int i, char *call, size_t cap);

/** Air one wire as a signed wapp announce. False when the uplink is down,
 *  the wire does not fit, or the bearer is idle. Paced internally.
 *
 *  This is the BROADCAST lane, and its reach is smaller than it looks: the
 *  public community hubs do not cross-forward announces between their own
 *  clients, so a wire aired this way reaches whatever shares our uplink and
 *  nothing beyond it. Use it for what is addressed to everybody. */
bool xprsrns_send(const char *wire, int len);

/** xprsrns_send, later, on the uplink's own task: for a caller whose stack
 *  cannot hold an Ed25519 signature (the HTTP server's, 6 KB on a C3, which
 *  overflowed signing one, 2026-11-14) or that must not wait for a pacing
 *  slot. The wire is copied; false when the uplink is down, it does not fit
 *  or the few slots are taken. */
bool xprsrns_send_later(const char *wire, int len);

/**
 * Send one wire ADDRESSED to a callsign we have heard announce.
 *
 * An encrypted single packet to that station's own destination: the lane a
 * hub actually forwards, and therefore the only way one station reaches
 * another across the internet. No link is opened and no session is kept --
 * this codec has neither -- so there is no delivery receipt either. That is
 * the right trade for anything that will be asked again on its own schedule
 * (a poll, a replay request, a gossip query) and the wrong one for mail,
 * which travels under custody instead.
 *
 * False when the uplink is down, the wire does not fit, or -- the ordinary
 * case -- we have never heard that callsign announce and so cannot address
 * it. A caller that gets false may fall back to the broadcast lane.
 */
bool xprsrns_send_to(const char *callsign, const char *wire, int len);

/** True when [callsign] can be addressed right now (we hold its destination
 *  and public key from an announce we verified). */
bool xprsrns_can_address(const char *callsign);

/** How many peers we can currently address. */
int xprsrns_peer_count(void);

/* ── The bulk lane (XPRS.md 11.2): what xprs_fwfetch needs of the uplink ── */

/** Packets for a link this station opened: everything addressed to a link
 *  id, and every LRPROOF. Called on the uplink's task. */
void xprsrns_set_link_cb(void (*cb)(const rns_packet_t *p));
/** One raw Reticulum packet onto the uplink (a link request, link data). */
bool xprsrns_send_packet(const uint8_t *pkt, size_t len);
/** A peer's `xprs/files` route: destination, full public key, and the
 *  transport node to go through when it is not a neighbour. Any output may
 *  be NULL; false when the peer is unknown. */
bool xprsrns_peer_route(const char *call, uint8_t dest[RNS_HASH_LEN],
                        uint8_t pub[RNS_PUB_LEN], uint8_t next_hop[RNS_HASH_LEN],
                        bool *have_hop);

/** Counters for the addressed lane: packets out, packets in, sends refused
 *  for want of a known destination, and peers currently addressable. */
void xprsrns_addressed_stats(uint32_t *tx, uint32_t *rx, uint32_t *no_peer,
                             int *peers);

/** Directed packets sent through a hub (HEADER_2), path requests made,
 *  packets addressed to us that would not decrypt, and wires not announced
 *  because the clock was not set yet, and neighbours made addressable from
 *  their beacon's `lx:`. */
void xprsrns_route_stats(uint32_t *via_hub, uint32_t *path_req,
                         uint32_t *undecryptable, uint32_t *no_clock,
                         uint32_t *lx_learned);

/** Up = socket connected. */
bool xprsrns_is_up(void);

/** A neighbour's beacon said where to write to it (`lx:`, XPRS.md 3.1.1):
 *  a Reticulum destination of its identity, LXMF's on a phone. Cheap and
 *  without I/O, for the receive path: the socket task asks the hub for that
 *  path, and the answer carries the key, from which the neighbour's own
 *  xprs.wapp destination follows. Ignored once [call] is addressable. */
void xprsrns_note_address(const char *call, const char *lx_hex);

/** A callsign this station needs to address and cannot yet (an archiver it
 *  was told to use, a station it must answer). Its xprs.wapp destination is
 *  then learned from the name its LXMF announce carries, since XPRS.md
 *  12.12.2 has a resolver read every name the transport offers. No I/O. */
void xprsrns_want(const char *call);

/** Hand a copy of one of this station's own publications (no `d:`) to each
 *  archiver named in `archivers` that can be addressed, as one directed
 *  packet each (XPRS.md 12.12.2: the push across the internet is an
 *  addressed copy per chosen archiver). Signs nothing; encrypts per
 *  archiver, so call it from a task sized for that. */
void xprsrns_deposit(const char *wire, int len);

/** Copies deposited, archivers that could not be addressed when one was due,
 *  and callsigns resolved from LXMF announce names. */
void xprsrns_archive_stats(uint32_t *deposited, uint32_t *no_dest,
                           uint32_t *named);

/** This station's xprs.wapp destination as 32 hex characters, for `lx:`
 *  on its beacons (XPRS.md 3.1.1: where to write to this device). False
 *  until the bearer is set up. */
bool xprsrns_dest_hex(char out[33]);

/** Counters for a status line: wires in, wires out, announces refused by
 *  pacing, frames that were not for us. */
void xprsrns_stats(uint32_t *rx, uint32_t *tx, uint32_t *paced,
                   uint32_t *other);

/* ── The visitor API over Reticulum links (spec/API-HTTP.md, "The same API
 *    over a Reticulum link") ─────────────────────────────────────────── */

/**
 * A request handler: [data] is the msgpack of the request's data (one object),
 * [link_id] the link it came on. Runs on the request task, which may block (a
 * loopback HTTP call, a signature). Set [*out] to the msgpack of the
 * response's data (NULL answers nil) and return true; false sends no answer.
 */
typedef bool (*xprsrns_req_fn)(const uint8_t *data, size_t len,
                               const uint8_t link_id[RNS_HASH_LEN], rns_src_t **out);

/**
 * Answer requests for [path] on links to this station's xprs.wapp destination.
 * The first call starts the link server (2 links on a board without PSRAM,
 * 4 with; 10 minutes idle) and its request task, whose stack is claimed
 * there, so call it at boot. A request too large to take (16 KB without
 * PSRAM, 512 KB with) is answered 413 in the /xprs/api shape. False when the
 * bearer is idle or out of memory.
 */
bool xprsrns_serve(const char *path, xprsrns_req_fn fn);

/** A response source over [buf] (malloc'd, [len] bytes): taken, freed when
 *  sent. NULL when the heap cannot hold the wrapper (then [buf] is freed). */
rns_src_t *xprsrns_src_ram(uint8_t *buf, size_t len);

/** The station's identity wire as last set (xprsrns_set_hello), or 0. */
int xprsrns_hello(char *out, size_t cap);

/** Links open to us now, and what the server holds for them in bytes. */
void xprsrns_serve_stats(int *links, size_t *bytes, uint32_t *requests);

#else /* the bearer is configured out: every call is a visible no-op */

typedef void (*xprsrns_wire_cb_t)(const char *wire, int len);
static inline void xprsrns_init(xprsrns_wire_cb_t cb) { (void)cb; }
static inline void xprsrns_net_up(void) {}
static inline void xprsrns_attach(xprsrns_wire_cb_t cb) { (void)cb; }
static inline void xprsrns_feed(const uint8_t *f, size_t n) { (void)f; (void)n; }
static inline void xprsrns_set_hello(const char *w, int n) { (void)w; (void)n; }
static inline bool xprsrns_peer_at(int i, char *c, size_t n)
{ (void)i; (void)c; (void)n; return false; }
static inline bool xprsrns_send(const char *wire, int len)
{ (void)wire; (void)len; return false; }
static inline bool xprsrns_send_later(const char *wire, int len)
{ (void)wire; (void)len; return false; }
static inline bool xprsrns_send_to(const char *c, const char *wire, int len)
{ (void)c; (void)wire; (void)len; return false; }
static inline bool xprsrns_can_address(const char *c) { (void)c; return false; }
static inline int xprsrns_peer_count(void) { return 0; }
static inline void xprsrns_set_link_cb(void (*cb)(const rns_packet_t *p)) { (void)cb; }
static inline bool xprsrns_send_packet(const uint8_t *pkt, size_t len)
{ (void)pkt; (void)len; return false; }
static inline bool xprsrns_peer_route(const char *call, uint8_t dest[RNS_HASH_LEN],
                                      uint8_t pub[RNS_PUB_LEN], uint8_t next_hop[RNS_HASH_LEN],
                                      bool *have_hop)
{ (void)call; (void)dest; (void)pub; (void)next_hop; (void)have_hop; return false; }
static inline void xprsrns_addressed_stats(uint32_t *tx, uint32_t *rx,
                                           uint32_t *np, int *peers)
{ if (tx) *tx = 0; if (rx) *rx = 0; if (np) *np = 0; if (peers) *peers = 0; }
static inline void xprsrns_route_stats(uint32_t *v, uint32_t *q, uint32_t *u,
                                       uint32_t *c, uint32_t *l)
{ if (v) *v = 0; if (q) *q = 0; if (u) *u = 0; if (c) *c = 0; if (l) *l = 0; }
static inline bool xprsrns_is_up(void) { return false; }
typedef bool (*xprsrns_req_fn)(const uint8_t *data, size_t len,
                               const uint8_t link_id[RNS_HASH_LEN], rns_src_t **out);
static inline bool xprsrns_serve(const char *p, xprsrns_req_fn fn) { (void)p; (void)fn; return false; }
static inline rns_src_t *xprsrns_src_ram(uint8_t *b, size_t n) { (void)n; free(b); return NULL; }
static inline int xprsrns_hello(char *o, size_t c) { (void)o; (void)c; return 0; }
static inline void xprsrns_serve_stats(int *l, size_t *b, uint32_t *r)
{ if (l) *l = 0; if (b) *b = 0; if (r) *r = 0; }
static inline bool xprsrns_dest_hex(char out[33]) { (void)out; return false; }
static inline void xprsrns_note_address(const char *c, const char *l)
{ (void)c; (void)l; }
static inline void xprsrns_want(const char *c) { (void)c; }
static inline void xprsrns_deposit(const char *w, int n) { (void)w; (void)n; }
static inline void xprsrns_archive_stats(uint32_t *d, uint32_t *n, uint32_t *m)
{ if (d) *d = 0; if (n) *n = 0; if (m) *m = 0; }
static inline void xprsrns_stats(uint32_t *rx, uint32_t *tx, uint32_t *paced,
                                 uint32_t *other)
{ if (rx) *rx = 0; if (tx) *tx = 0; if (paced) *paced = 0; if (other) *other = 0; }

#endif /* CONFIG_XPRS_BEARER_RNS */

#ifdef __cplusplus
}
#endif
#endif /* XPRS_BEARER_RNS_H */
