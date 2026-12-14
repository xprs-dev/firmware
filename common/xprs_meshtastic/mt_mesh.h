/**
 * @file mt_mesh.h
 * @brief The Meshtastic repeater and the XPRS <-> Meshtastic bridge.
 *
 * One instance per LoRa radio. The LoRa bearer hands it every frame that is
 * not XPRS (mt_mesh_on_frame); the station hands it every XPRS packet it
 * hears or sends on any bearer (mt_mesh_on_xprs); the bearer task ticks it.
 * It hands back raw frames to air (ops.air, which does CAD and charges the
 * duty ledger) and translated XPRS wires to deliver (ops.deliver).
 *
 * What it does, in docs/lora.md's words:
 *
 *  - REPEATER. Meshtastic's managed flood: a frame not heard before, with
 *    hops left, not ours and not addressed to one of our nodes, is re-aired
 *    after an SNR-weighted wait with hop_limit - 1 and our relay byte, and
 *    the re-air is cancelled if somebody else relays it first. Frames are
 *    relayed whether or not we can decode them, as every Meshtastic router
 *    does.
 *  - BRIDGE IN. LongFast text becomes t:message f:MT<node>, a DM to one of
 *    our virtual nodes becomes t:message d:<callsign>, a tapback becomes a
 *    t:reaction, a NodeInfo becomes an unsigned t:identity with the name as
 *    nick. Every translation carries zmid:<from><id> and via:<this station>
 *    and is dated to the minute, so two bridges that hear the same frame
 *    produce the same packet and the same section 5 identifier.
 *  - BRIDGE OUT. t:message d:MT<node> becomes a DM from the sender's virtual
 *    node, acked into a signed gateway receipt; a broadcast t:message is
 *    mirrored to LongFast under a per-hour cap; add:like becomes a tapback.
 *    Every outbound frame's (from, id) is derived from the XPRS packet, so
 *    all bridges air the same frame and cancel each other on hearing it.
 *
 * Platform-free like xprsbearer.c: the host harness drives it with a fake
 * clock and a fake radio (test_mt_mesh_host.c).
 */
#ifndef XPRS_MT_MESH_H
#define XPRS_MT_MESH_H

#include <stdbool.h>
#include <stdint.h>

#include "mt.h"
#include "xprs.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { MT_PRIO_RELAY = 0, MT_PRIO_OWN = 1, MT_PRIO_URGENT = 2 };

/* Where an XPRS packet handed to mt_mesh_on_xprs came from. */
enum {
    MT_XPRS_HEARD = 0,  /* heard on some bearer, somebody else's */
    MT_XPRS_OWN   = 1,  /* this station's own, or handed to it to air (a
                           phone on BLE, the local UI): the one case where
                           a refusal is said out loud */
    MT_XPRS_VERIFIED = 2, /* heard, and its signature checked out against
                           its author's key: the only packets a position is
                           taken from (XPRS.md 9.11.5). Offered again, after
                           the MT_XPRS_HEARD offer, by whatever verifies;
                           used for nothing else. */
};

typedef struct {
    /* Air one frame now: CAD, the duty ledger, the radio. false = not now
     * (busy channel, spent budget); the frame stays queued and is retried. */
    bool     (*air)(void *ctx, const uint8_t *frame, int len, int prio);
    uint32_t (*now_ms)(void);
    uint32_t (*random)(void);
    /* A translated XPRS wire for every bearer except LoRa, and the local
     * UI. [sign]: sign it as this station (gateway receipts); the
     * translations of other people's words are never signed. [rssi] is
     * the frame's as this radio measured it: the node's own signal when
     * nothing relayed the frame, the last repeater's when something did;
     * [hops] is how many of that network's relays it came through
     * (hop_start - hop_limit); [relay] names that last repeater when the
     * header's relay byte matches exactly one node we know, "" otherwise.
     * 0, 0, "" for a receipt. */
    void     (*deliver)(void *ctx, const char *wire, int len, bool sign,
                        int rssi, int hops, const char *relay);
    /* A node of the other network was heard (any decoded frame, not only
     * the ones that become a translation: a node that sends telemetry and
     * never texts is in reach all the same). Also a repeater we could name,
     * at hops 0: it transmitted, we heard it. Arguments as for deliver.
     * Optional. */
    void     (*heard)(void *ctx, const char *call, int rssi, int hops,
                      const char *relay);
    /* The time field for a packet composed now, e.g. "ts:2026-09-19_12:04:00"
     * (seconds zeroed when [to_minute]), or an epoch: when there is no clock.
     * Returns its length, 0 when the station can say nothing. */
    int      (*stamp)(void *ctx, char *out, int cap, bool to_minute);
    /* UTC now in seconds, or 0 when the station has no clock (optional). */
    uint32_t (*utc_now)(void *ctx);
    /* The station's offset from UTC in seconds, [known] false when nobody
     * has said (optional): a text mirrored late then says its time in UTC. */
    int32_t  (*tz_offset)(void *ctx, bool *known);
    /* A verified nick for an XPRS callsign, when the station holds one. */
    bool     (*nick_of)(void *ctx, const char *call, char *out, int cap);
    /* One log line (optional). */
    void     (*log)(void *ctx, const char *line);
    /* The Meshtastic keys learned, kept across a restart (optional): the
     * firmware answers a NodeInfo request from one node once in 12 hours,
     * so a bridge that forgot a key at every boot could not DM that node
     * again for half a day. [buf] is an array of mt_keyrec_t. */
    int      (*keys_load)(void *ctx, void *buf, int cap);
    void     (*keys_save)(void *ctx, const void *buf, int len);
    /* The XPRS callsigns this bridge has announced on Meshtastic, kept
     * across a restart (optional). Only those: they are the nodes a
     * Meshtastic user can see and DM, and a node number cannot be turned
     * back into a callsign, so a bridge that forgot them would flood such a
     * DM past itself until that station happened to speak again. Written
     * when one is announced for the first time, not for every callsign
     * heard. [buf] is an array of char[MT_CALL_LEN], bare, NUL-padded. */
    int      (*vnodes_load)(void *ctx, void *buf, int cap);
    void     (*vnodes_save)(void *ctx, const void *buf, int len);
    /* This station's own position as it publishes it (XPRS.md 15.1: the
     * barred pos: value and acc: in metres); false when it shares none.
     * Asked now and then by the tick (optional). */
    bool     (*self_pos)(void *ctx, char *pos, int cap, uint32_t *acc_m);
    /* True when this station has an internet path of its own (Reticulum
     * up): its packets reach the internet without anybody's MQTT gateway,
     * so it airs no MQTT copy (optional; absent = no uplink). */
    bool     (*uplink)(void *ctx);
    void      *ctx;
} mt_mesh_ops_t;

typedef struct {
    bool     repeat;          /* relay Meshtastic frames */
    bool     bridge;          /* translate both ways */
    uint16_t bcast_per_hour;  /* broadcasts mirrored to LongFast, per hour */
    uint16_t nodeinfo_min;    /* how often a node of ours re-announces */
    uint16_t pos_min;         /* how often a position of ours is re-aired
                                 (0 = MT_POS_EVERY_MIN) */
    bool     mqtt;            /* air MQTT copies (mt_mesh_mqtt_offer) */
} mt_mesh_cfg_t;

/* MQTT copies a station airs in an hour, at most (app docs/plan-mqtt.md). */
#define MT_MQTT_PER_HOUR  6

/* Two sizes. A board with PSRAM keeps the bridge there and can afford the
 * roomy one; a board without (the Heltec V3, measured 2026-09-19) had
 * 7.8 KB of internal heap left with it, largest block 2.6 KB, so the
 * tables shrink there -- a node list of twelve, two DMs waiting for an
 * ack -- which is what a station on a pole needs anyway. */
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif
#if defined(MT_SMALL) || (defined(ESP_PLATFORM) && !defined(CONFIG_SPIRAM))
#define MT_KEYS       12
#define MT_TXQ        4
#define MT_NODES      12
#define MT_VNODES     12
#define MT_SEEN       40
#define MT_IDMAP      32
#define MT_PENDING    2
#else
#define MT_KEYS       32
#define MT_TXQ        6
#define MT_NODES      24
#define MT_VNODES     24
#define MT_SEEN       64
#define MT_IDMAP      128
#define MT_PENDING    4
#endif
#define MT_SEEN_MS    600000u       /* ten minutes, as the firmware's history */
#define MT_RELAY_STALE_MS 60000u
#define MT_OWN_STALE_MS   600000u
#define MT_DM_RETRY_MS    30000u
/* How long a DM waits behind the NodeInfo that carries its key: the frame
 * at SF11 plus the NodeInfo's own contention delay, with room to spare. */
#ifndef MT_AFTER_NODEINFO_MS
#define MT_AFTER_NODEINFO_MS 6000u
#endif
#define MT_DM_TRIES       3
#define MT_DM_PARK_MS     (24u * 3600u * 1000u)
/* How old an XPRS packet may be and still cross. Echo carousels and history
 * replays keep old packets moving on the XPRS side; after a restart the
 * bridge has forgotten what it sent, and Meshtastic's own duplicate filter
 * hides a repeat from its user but not from the channel's airtime. */
#define MT_BCAST_FRESH_S  1800u
#define MT_DM_FRESH_S     (6u * 3600u)
/* Heard traffic is not mirrored in the first moments after boot (the wait
 * the NodeInfo already has), and never without a clock: the carousel of
 * old packets the bearers replay would land on LongFast as news, dated by
 * the reader's radio as the moment they arrived. */
#define MT_MIRROR_SETTLE_MS 20000u
/* A text older than this when it is aired carries the time it was written
 * in front, because a Meshtastic frame has no field for it. */
#define MT_DATE_AGE_S     120u
/* Positions and telemetry heard from a Meshtastic node become one
 * observation of it at most this often, sooner only when it moved further
 * than its position's accuracy (and never less than MT_OBS_MOVE_M); a part
 * older than MT_OBS_FRESH_MS is left out of the next one. */
#define MT_OBS_EVERY_MS   (15u * 60u * 1000u)
#define MT_OBS_FRESH_MS   (MT_BCAST_FRESH_S * 1000u)
#define MT_OBS_MOVE_M     100u
/* Positions out (XPRS.md 9.11.5): ours and those of the XPRS callsigns
 * whose words this bridge carried within MT_POS_ACTIVE_MS, re-aired every
 * MT_POS_EVERY_MIN (Meshtastic's default is fifteen minutes; a shared
 * channel is better served hourly), sooner when the square changes but
 * never twice inside MT_POS_GAP_MS. The tick looks every MT_POS_LOOK_MS. */
#define MT_POS_EVERY_MIN  60u
#define MT_POS_ACTIVE_MS  (3600u * 1000u)
#define MT_POS_GAP_MS     (5u * 60u * 1000u)
#define MT_POS_LOOK_MS    30000u
/* Text bytes in one frame: 239 after the header, less the Data's own
 * fields (at most 17). */
#define MT_TEXT_MAX       220
/* One XPRS sender's share of the channel: this many broadcasts an hour, so
 * that one busy person cannot spend the bridge's whole hourly budget. */
#define MT_SENDER_PER_HOUR 4

typedef struct {
    bool     used;
    uint8_t  prio;
    uint8_t  len;
    uint32_t from, id;           /* the frame's key, for the cancel */
    uint32_t due_ms, queued_ms;
    uint8_t  frame[MT_FRAME_MAX];
} mt_txq_t;

/* What a node last said about itself on Position and Telemetry, kept so
 * the next observation can carry all of it (docs/lora.md section 8,
 * "Positions and telemetry"). Compact units: tenths, millivolts, whole
 * km/h and degrees; a value is there when its bit in *_has is set (a bit
 * is cleared when the value is out of range). *_ms are 0 while that part
 * was never heard. */
typedef struct {
    uint32_t pos_ms, dev_ms, env_ms;
    uint32_t obs_ms;             /* last t:observation delivered for it */
    int32_t  lat_i, lon_i;       /* degrees x 1e7, as the node sent them */
    int32_t  sent_lat, sent_lon; /* what the last observation said; 0,0 = none */
    uint32_t uptime_s;
    int16_t  alt_m;
    uint16_t dir_deg;
    uint16_t volt_mv;
    uint16_t busy10, tx10;       /* channel use and own airtime, % x 10 */
    int16_t  temp10;             /* C x 10 */
    uint16_t hum10, press10, wind10, rain1_10, rain24_10;
    uint16_t wdir;
    uint8_t  spd_kmh;
    uint8_t  prec_bits;          /* precision_bits, 0 = the whole fix */
    uint8_t  batt;               /* 0..100 */
    uint8_t  pos_has, dev_has, env_has;  /* MT_POS_*, MT_DEV_*, MT_ENV_* */
    bool     env_ever;           /* it has reported weather: a SENSOR is type:wx */
} mt_obs_t;

typedef struct {
    uint32_t num;
    uint32_t heard_ms;
    uint32_t identity_ms;        /* last t:identity delivered for it */
    mt_obs_t obs;
    uint8_t  role;               /* User.role from its NodeInfo */
    char     long_name[MT_LONG_NAME_MAX];
    char     short_name[MT_SHORT_NAME_MAX];
    bool     xprs;               /* a virtual node some bridge announced */
    int8_t   snr;
} mt_node_t;

/* A Meshtastic node's X25519 key, learned from its NodeInfo: what a DM to
 * it is sealed to and a DM from it opened with. Kept apart from the node
 * list, which turns over with who was heard last, and saved (ops.keys_save). */
typedef struct {
    uint32_t num;
    uint8_t  pk[32];
} mt_keyrec_t;

#define MT_CALL_LEN 12

typedef struct {
    uint32_t num;
    uint32_t seen_ms;            /* last XPRS packet from it */
    uint32_t announced_ms;       /* last NodeInfo we aired for it; 0 = never */
    uint32_t sent_ms[MT_SENDER_PER_HOUR]; /* its last broadcasts here, for its share */
    bool     announce_due;       /* the tick announces it (curve work) */
    bool     keep;               /* announced on Meshtastic: saved, evicted last */
    uint8_t  pos_bits;           /* its position's precision_bits; 0 = none */
    uint8_t  sent_bits;          /* what the last Position aired said */
    char     call[MT_CALL_LEN];  /* bare */
    /* Its own published position, already cut (mt_pos_from_xprs), and the
     * last one aired for it. */
    int32_t  lat_i, lon_i;
    int32_t  sent_lat, sent_lon;
    uint32_t pos_sent_ms;        /* 0 = never */
    uint32_t crossed_ms;         /* its words last went onto Meshtastic here */
} mt_vnode_t;

typedef struct {
    uint32_t from, id, t_ms;
} mt_seen_t;

typedef struct {
    uint32_t mesh_id;
    char     xid[XPRS_ID_LEN];
} mt_idmap_t;

/* A DM out, until its ack. It keeps the PLAINTEXT Data: a DM is sealed to
 * the recipient's key (mt_pki), and each airing is sealed afresh, so a DM
 * can wait for a key it does not have yet. */
typedef struct {
    bool     used;
    bool     aired;              /* we put it on the air at least once */
    bool     asked_key;          /* NodeInfo requested from the recipient */
    bool     due;                /* the tick seals and queues it */
    bool     rekeyed;            /* re-sent once after a PKI_UNKNOWN_PUBKEY */
    uint8_t  tries;
    uint8_t  dlen;
    uint32_t to, from, id;
    uint32_t sent_ms, created_ms;
    char     sender[12];         /* the XPRS author, for the receipt */
    char     xid[XPRS_ID_LEN];
    uint8_t  data[MT_FRAME_MAX - MT_HDR_LEN - MT_PKI_OVERHEAD];
} mt_pending_t;

typedef struct {
    uint32_t rx_frames, rx_decoded, rx_dupes;
    uint32_t relayed, relay_cancelled, relay_skipped;
    uint32_t text_in, text_out, dm_acked, dm_rekeyed, receipts;
    uint32_t dm_not_here;      /* DMs to a node this bridge never heard, left */
    /* Replies that crossed as plain words: the message they answer is not
     * in the id map (older than its last MT_IDMAP texts, before a restart,
     * or never on this bridge), so the reply_id / r: could not be named. */
    uint32_t reply_unmapped;
    uint32_t nodeinfo_out, bcast_capped, dropped;
    uint32_t pki_in, pki_fail, key_asks;
    /* Mirroring XPRS onto the mesh: heard traffic refused for want of a
     * clock, refused as too soon after boot, refused as old news; and texts
     * aired with the time they were written in front. */
    uint32_t no_clock, settling, stale, dated;
    /* Broadcasts refused as not the Regional room's (9.11.3), and as one
     * sender's share of the hour spent. */
    uint32_t not_regional, sender_capped;
    /* Position and Telemetry into t:observation: delivered; held back by
     * the 15-minute rate (merged into the next); refused as from the
     * internet (via_mqtt), as old news by their own time, for want of a
     * clock or too soon after boot; and payloads that did not parse. */
    uint32_t obs, obs_capped, obs_mqtt, obs_stale, obs_no_clock,
             obs_settling, obs_bad;
    /* Positions out (XPRS.md 9.11.5): aired; held back by the broadcast
     * hour; and positions withdrawn (pos:-, or a beacon without one). */
    uint32_t pos_out, pos_capped, pos_cleared;
    /* MQTT copies (mt_mesh_mqtt_offer): aired; refused as over the hour's
     * MT_MQTT_PER_HOUR; and not wanted (an uplink of our own, a room that
     * stays off the internet, a type nobody waits for, too long). */
    uint32_t mqtt_out, mqtt_capped, mqtt_skipped;
} mt_mesh_stats_t;

typedef struct {
    mt_mesh_ops_t   ops;
    mt_mesh_cfg_t   cfg;
    char            call[12];    /* this station, bare */
    char            nick[20];
    uint32_t        self;        /* mt_node_of_call(call) */
    uint8_t         lf_hash;
    uint32_t        boot_ms;
    mt_txq_t        q[MT_TXQ];
    mt_node_t       nodes[MT_NODES];
    mt_vnode_t      vnodes[MT_VNODES];
    mt_seen_t       seen[MT_SEEN];
    int             seen_pos;
    mt_idmap_t      idmap[MT_IDMAP];
    int             idmap_pos;
    mt_pending_t    pend[MT_PENDING];
    mt_keyrec_t     keys[MT_KEYS];
    int             keys_pos;            /* next slot to reuse */
    bool            keys_dirty;
    uint32_t        keys_saved_ms;
    bool            vnodes_dirty;
    uint32_t        vnodes_saved_ms;
    /* The last time a DIRECT message went either way here: an inbound one
     * delivered, or one of ours acknowledged. Channel chatter is left out
     * on purpose -- a busy public channel never goes quiet, and a radio
     * that stayed for it would never serve the other network again. */
    uint32_t        last_dm_ms;
    /* The frame being handled: what ops.deliver says about its translation
     * (see there). Set by mt_mesh_on_frame before it decodes. */
    int             rx_rssi;
    int             rx_hops;
    char            rx_relay[12];
    uint8_t         bcast_min[60];   /* mirrored broadcasts per minute */
    uint32_t        bcast_head_ms;
    uint8_t         bcast_head;
    uint32_t        pos_look_ms;     /* the tick last looked at positions */
    uint32_t        mqtt_hour_ms;    /* when the MQTT copies' hour began */
    uint8_t         mqtt_count;      /* copies aired in it */
    mt_mesh_stats_t st;
    /* Scratch, owned by the instance: the bearer task's stack is 5 KB and
     * shared with every other bearer (docs/esp32.md, the stack floors). */
    xprs_t          xp;
    xprs_t          xb;              /* a packet being built */
    uint8_t         buf[MT_FRAME_MAX];
    uint8_t         frame[MT_FRAME_MAX];
    char            wire[XPRS_MAX_WIRE + 64];
    char            text[XPRS_MAX_WIRE + 1];
    char            payload[MT_TEXT_MAX + 16];   /* a text with its time in front */
    char            logline[120];
} mt_mesh_t;

void mt_mesh_init(mt_mesh_t *m, const mt_mesh_ops_t *ops,
                  const mt_mesh_cfg_t *cfg, const char *own_call,
                  const char *own_nick);

/* A frame heard on the radio that mt_xprs_unwrap() said is not XPRS. */
void mt_mesh_on_frame(mt_mesh_t *m, const uint8_t *frame, int len, int rssi,
                      int snr);

/* An XPRS frame heard on the radio: only its (from, id), so the flood
 * filter knows it and never relays it as Meshtastic traffic. */
void mt_mesh_note_xprs_frame(mt_mesh_t *m, const uint8_t *frame, int len);

/* An XPRS packet this station heard or originated, on any bearer. Cheap
 * and callable from any task (under the caller's lock): the curve work a
 * DM or a NodeInfo costs (X25519, about 1.3 KB of stack) is left for
 * mt_mesh_tick, on the bearer task. */
void mt_mesh_on_xprs(mt_mesh_t *m, const char *wire, int len, int origin);

void mt_mesh_tick(mt_mesh_t *m, uint32_t now_ms);

/* An XPRS packet this station holds for the internet with no internet of
 * its own: air ONE copy that stock Meshtastic gateways upload to MQTT, where
 * XPRS listeners take it (app docs/plan-mqtt.md). Call it for our own
 * packets and those a person handed over (Bluetooth, the LAN, the UI),
 * never for traffic heard from other stations. It refuses, and counts:
 * an uplink of our own (ops.uplink), the Local and Regional rooms (they
 * stay off the internet, XPRS.md 9.11), a type nobody waits for (only
 * message, receipt, reaction, command, result), a wire longer than one
 * frame, a translation from the mesh, and anything past MT_MQTT_PER_HOUR.
 * [first_hand]: take it only when nobody carried it (no via:), for a
 * station that cannot tell a person's packet from a relayed one otherwise
 * (the P1-Pro hears phones on Bluetooth as adverts). True when a copy was
 * queued. */
bool mt_mesh_mqtt_offer(mt_mesh_t *m, const char *wire, int len,
                        bool first_hand);

/* Change the station's nick (announced at the next NodeInfo). */
void mt_mesh_set_nick(mt_mesh_t *m, const char *nick);

/* Meshtastic nodes heard, for a status page. Returns how many; [i] 0..n-1. */
int mt_mesh_node(const mt_mesh_t *m, int i, const mt_node_t **out);

/* Is this bridge in the middle of something?
 *
 * True while a queued frame is due or nearly due, while a direct message
 * is still inside its retry budget, or while a direct message went either
 * way in the last [recent_ms]. It is asked by a station that shares one
 * radio between two networks and has to decide whether this is a moment
 * to walk away from: a bridge answering yes is one whose counterpart is
 * probably still waiting, and Meshtastic's sender gives up after three
 * airings (15 to 45 s), so leaving mid-exchange loses the exchange. */
bool mt_mesh_busy(const mt_mesh_t *m, uint32_t now_ms, uint32_t recent_ms);

/* For tests and the status page: slot time in ms at LongFast. */
uint32_t mt_mesh_slot_ms(void);

#ifdef __cplusplus
}
#endif
#endif /* XPRS_MT_MESH_H */
