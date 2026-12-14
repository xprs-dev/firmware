/* mt_mesh.c -- the Meshtastic repeater and the XPRS bridge. See mt_mesh.h.
 *
 * Two rules to know before changing anything here:
 *
 *   - every frame this file originates on behalf of an XPRS packet has a
 *     (from, id) DERIVED from that packet, never drawn at random, so that
 *     several bridges hearing the same XPRS packet air the same frame and
 *     the second one cancels on hearing the first;
 *   - a translation back into XPRS is dated to the minute and carries
 *     zmid:, so several bridges hearing the same frame produce the same
 *     XPRS packet and the same section 5 identifier.
 */

#include "mt_mesh.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "xprs.h"

/* ── Small things ─────────────────────────────────────────────────────── */

static void mlog(mt_mesh_t *m, const char *fmt, ...)
{
    if (!m->ops.log) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m->logline, sizeof m->logline, fmt, ap);
    va_end(ap);
    m->ops.log(m->ops.ctx, m->logline);
}

static inline int32_t since(uint32_t now, uint32_t then)
{
    return (int32_t)(now - then);
}

/* The first four bytes of sha256(dom || a || b), never 0. */
static uint32_t h4(mt_mesh_t *m, const char *dom, const void *a, int an,
                   const void *b, int bn)
{
    uint8_t *s = m->buf;               /* scratch; MT_FRAME_MAX bytes */
    int n = 0;
    int dl = (int)strlen(dom);
    if (dl + an + bn > MT_FRAME_MAX) {
        if (an > MT_FRAME_MAX - dl) an = MT_FRAME_MAX - dl;
        bn = MT_FRAME_MAX - dl - an;
    }
    memcpy(s, dom, (size_t)dl);
    n += dl;
    if (an > 0) { memcpy(s + n, a, (size_t)an); n += an; }
    if (bn > 0) { memcpy(s + n, b, (size_t)bn); n += bn; }
    uint8_t h[32];
    xprs_sha256(s, (size_t)n, h);
    uint32_t v = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) |
                 ((uint32_t)h[2] << 8) | h[3];
    return v ? v : 1;
}

uint32_t mt_mesh_slot_ms(void)
{
    /* The firmware's slot: CAD (2 symbols + half a symbol, SX126x) plus
     * 7.6 ms of propagation, turnaround and MAC time. At SF11/250 kHz a
     * symbol is 8.192 ms: 2.5 x 8.192 + 7.6 = 28 ms. */
    uint32_t sym_us = (1u << MT_LF_SF) * 1000000u / MT_LF_BW_HZ;
    return (sym_us * 5u / 2u + 7600u) / 1000u;
}

/* How long a relay waits: the firmware's CLIENT rule. A faint copy came
 * from far away and is the one worth repeating, so it waits least. */
static uint32_t relay_delay(mt_mesh_t *m, int snr)
{
    int cw = 3 + (snr + 20) * 5 / 30;      /* SNR -20..10 onto CW 3..8 */
    if (cw < 3) cw = 3;
    if (cw > 8) cw = 8;
    uint32_t slot = mt_mesh_slot_ms();
    return 2u * 8u * slot + (m->ops.random() % (1u << cw)) * slot;
}

/* Our own frames go out after a short random wait: several bridges will
 * want to air the same one, and the first to speak silences the rest. */
static uint32_t own_delay(mt_mesh_t *m)
{
    return 300u + (m->ops.random() % 32u) * mt_mesh_slot_ms();
}

/* ── Rings and tables ─────────────────────────────────────────────────── */

static bool seen_has(mt_mesh_t *m, uint32_t from, uint32_t id, uint32_t now)
{
    for (int i = 0; i < MT_SEEN; i++) {
        const mt_seen_t *s = &m->seen[i];
        if (s->t_ms && s->from == from && s->id == id &&
            since(now, s->t_ms) < (int32_t)MT_SEEN_MS)
            return true;
    }
    return false;
}

static void seen_add(mt_mesh_t *m, uint32_t from, uint32_t id, uint32_t now)
{
    mt_seen_t *s = &m->seen[m->seen_pos];
    s->from = from;
    s->id = id;
    s->t_ms = now ? now : 1;
    m->seen_pos = (m->seen_pos + 1) % MT_SEEN;
}

static mt_node_t *node_get(mt_mesh_t *m, uint32_t num, bool create)
{
    mt_node_t *oldest = NULL;
    for (int i = 0; i < MT_NODES; i++) {
        mt_node_t *n = &m->nodes[i];
        if (n->num == num && n->heard_ms) return n;
        /* A free slot, else the one heard longest ago. */
        if (!oldest || (oldest->heard_ms &&
                        (!n->heard_ms || since(oldest->heard_ms, n->heard_ms) > 0)))
            oldest = n;
    }
    if (!create) return NULL;
    memset(oldest, 0, sizeof *oldest);
    oldest->num = num;
    return oldest;
}

static mt_vnode_t *vnode_by_num(mt_mesh_t *m, uint32_t num)
{
    for (int i = 0; i < MT_VNODES; i++)
        if (m->vnodes[i].seen_ms && m->vnodes[i].num == num)
            return &m->vnodes[i];
    return NULL;
}

/* Bare callsign, uppercase, into [out]. */
static int bare_upper(const char *in, int len, char *out, int cap)
{
    int n = 0;
    for (int i = 0; i < len && in[i] != '-' && n < cap - 1; i++) {
        char c = in[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        out[n++] = c;
    }
    out[n] = 0;
    return n;
}

static mt_vnode_t *vnode_learn(mt_mesh_t *m, const char *call, int len,
                               uint32_t now)
{
    char bare[12];
    if (bare_upper(call, len, bare, sizeof bare) < 3) return NULL;
    uint32_t num = mt_node_of_call(bare, (int)strlen(bare));
    mt_vnode_t *v = vnode_by_num(m, num), *spare = NULL;
    if (!v) {
        /* A free slot; else one never announced on Meshtastic, heard
         * longest ago; else the announced one heard longest ago. An
         * announced node is one somebody on Meshtastic may be writing to. */
        for (int i = 0; i < MT_VNODES; i++) {
            mt_vnode_t *c = &m->vnodes[i];
            if (c->num == m->self && c->seen_ms) continue;   /* ours, kept */
            if (!c->seen_ms) { spare = c; break; }
            if (!spare || (c->keep != spare->keep ? !c->keep
                                                  : since(spare->seen_ms, c->seen_ms) > 0))
                spare = c;
        }
        if (!spare) return NULL;
        if (spare->keep) m->vnodes_dirty = true;   /* one fewer to save */
        v = spare;
        memset(v, 0, sizeof *v);
        v->num = num;
        snprintf(v->call, sizeof v->call, "%s", bare);
    }
    v->seen_ms = now ? now : 1;
    return v;
}

static void idmap_put(mt_mesh_t *m, uint32_t mesh_id, const char *xid)
{
    mt_idmap_t *e = &m->idmap[m->idmap_pos];
    e->mesh_id = mesh_id;
    snprintf(e->xid, sizeof e->xid, "%s", xid);
    m->idmap_pos = (m->idmap_pos + 1) % MT_IDMAP;
}

static const char *idmap_xid(mt_mesh_t *m, uint32_t mesh_id)
{
    if (!mesh_id) return NULL;
    for (int i = 0; i < MT_IDMAP; i++)
        if (m->idmap[i].mesh_id == mesh_id && m->idmap[i].xid[0])
            return m->idmap[i].xid;
    return NULL;
}

static uint32_t idmap_mesh(mt_mesh_t *m, const char *xid, int xlen)
{
    for (int i = 0; i < MT_IDMAP; i++)
        if (m->idmap[i].xid[0] && (int)strlen(m->idmap[i].xid) == xlen &&
            memcmp(m->idmap[i].xid, xid, (size_t)xlen) == 0)
            return m->idmap[i].mesh_id;
    return 0;
}

static const uint8_t *key_of(mt_mesh_t *m, uint32_t num)
{
    for (int i = 0; i < MT_KEYS; i++)
        if (m->keys[i].num == num && num) return m->keys[i].pk;
    return NULL;
}

static void key_put(mt_mesh_t *m, uint32_t num, const uint8_t pk[32])
{
    for (int i = 0; i < MT_KEYS; i++) {
        if (m->keys[i].num != num) continue;
        if (memcmp(m->keys[i].pk, pk, 32) == 0) return;
        memcpy(m->keys[i].pk, pk, 32);
        m->keys_dirty = true;
        return;
    }
    mt_keyrec_t *k = &m->keys[m->keys_pos];
    m->keys_pos = (m->keys_pos + 1) % MT_KEYS;
    k->num = num;
    memcpy(k->pk, pk, 32);
    m->keys_dirty = true;
}

/* Per-hour cap on mirrored broadcasts: sixty one-minute buckets. */
static void bcast_roll(mt_mesh_t *m, uint32_t now)
{
    if (!m->bcast_head_ms) { m->bcast_head_ms = now ? now : 1; return; }
    int32_t gap = since(now, m->bcast_head_ms);
    if (gap >= 7200000) {
        memset(m->bcast_min, 0, sizeof m->bcast_min);
        m->bcast_head_ms = now ? now : 1;
        return;
    }
    while (gap >= 60000) {
        m->bcast_head = (uint8_t)((m->bcast_head + 1) % 60);
        m->bcast_min[m->bcast_head] = 0;
        m->bcast_head_ms += 60000;
        gap -= 60000;
    }
}

static bool bcast_take(mt_mesh_t *m, uint32_t now)
{
    bcast_roll(m, now);
    uint32_t sum = 0;
    for (int i = 0; i < 60; i++) sum += m->bcast_min[i];
    if (sum >= m->cfg.bcast_per_hour) return false;
    if (m->bcast_min[m->bcast_head] < 255) m->bcast_min[m->bcast_head]++;
    return true;
}

/* One sender's share of the hour (MT_SENDER_PER_HOUR): has this one spent
 * it? [note] records a broadcast that is going out. */
static bool sender_spent(const mt_vnode_t *v, uint32_t now)
{
    int recent = 0;
    for (int i = 0; i < MT_SENDER_PER_HOUR; i++)
        if (v->sent_ms[i] && since(now, v->sent_ms[i]) < 3600000) recent++;
    return recent >= MT_SENDER_PER_HOUR;
}
static void sender_note(mt_vnode_t *v, uint32_t now)
{
    int slot = 0;
    for (int i = 0; i < MT_SENDER_PER_HOUR; i++) {
        if (!v->sent_ms[i]) { slot = i; break; }
        if (since(v->sent_ms[slot], v->sent_ms[i]) > 0) slot = i;   /* oldest */
    }
    v->sent_ms[slot] = now ? now : 1;
}

/* ── The transmit queue ───────────────────────────────────────────────── */

static bool q_push(mt_mesh_t *m, const uint8_t *frame, int len, int prio,
                   uint32_t delay, uint32_t from, uint32_t id)
{
    uint32_t now = m->ops.now_ms();
    mt_txq_t *slot = NULL;
    for (int i = 0; i < MT_TXQ && !slot; i++)
        if (!m->q[i].used) slot = &m->q[i];
    if (!slot) {
        /* Full: a relay makes room only by displacing an older relay. */
        for (int i = 0; i < MT_TXQ; i++) {
            mt_txq_t *c = &m->q[i];
            if (c->prio > prio) continue;
            if (!slot || since(slot->queued_ms, c->queued_ms) > 0) slot = c;
        }
        if (!slot) { m->st.dropped++; return false; }
        m->st.dropped++;
    }
    memcpy(slot->frame, frame, (size_t)len);
    slot->len = (uint8_t)len;
    slot->prio = (uint8_t)prio;
    slot->from = from;
    slot->id = id;
    slot->queued_ms = now;
    slot->due_ms = now + delay;
    slot->used = true;
    return true;
}

/* Somebody else aired (from, id): whatever we had queued for it is moot. */
static bool q_cancel(mt_mesh_t *m, uint32_t from, uint32_t id)
{
    bool any = false;
    for (int i = 0; i < MT_TXQ; i++) {
        mt_txq_t *c = &m->q[i];
        if (!c->used || c->from != from || c->id != id) continue;
        c->used = false;
        any = true;
        if (c->prio == MT_PRIO_RELAY) m->st.relay_cancelled++;
    }
    /* A DM another bridge put on the air is theirs to see acknowledged. */
    for (int i = 0; i < MT_PENDING; i++) {
        mt_pending_t *p = &m->pend[i];
        if (p->used && !p->aired && p->from == from && p->id == id)
            p->used = false;
    }
    return any;
}

/* ── Frames we originate ──────────────────────────────────────────────── */

/* Build an encrypted LongFast frame into m->frame. Returns its length. */
static int lf_frame(mt_mesh_t *m, uint32_t to, uint32_t from, uint32_t id,
                    bool want_ack, const mt_data_t *d)
{
    mt_hdr_t h = { 0 };
    h.to = to;
    h.from = from;
    h.id = id;
    h.hop_limit = MT_HOP_DEFAULT;
    h.hop_start = MT_HOP_DEFAULT;
    h.want_ack = want_ack;
    h.channel = m->lf_hash;
    h.relay_node = (uint8_t)m->self;
    mt_hdr_build(&h, m->frame);
    int n = mt_data_encode(d, m->frame + MT_HDR_LEN, MT_FRAME_MAX - MT_HDR_LEN);
    if (n < 0) return 0;
    if (!mt_crypt(mt_default_key, 16, from, id, m->frame + MT_HDR_LEN, n))
        return 0;
    return MT_HDR_LEN + n;
}

/* The NodeInfo for one of our nodes, to [to] (broadcast, or whoever asked).
 * [ask]: want_response, so a node whose key we lack answers with its own. */
static void nodeinfo_queue(mt_mesh_t *m, mt_vnode_t *v, uint32_t to, bool ask)
{
    mt_user_t u;
    memset(&u, 0, sizeof u);
    mt_user_id_of(v->num, u.id);
    char nick[20] = "";
    if (v->num == m->self) snprintf(nick, sizeof nick, "%s", m->nick);
    else if (m->ops.nick_of) m->ops.nick_of(m->ops.ctx, v->call, nick, sizeof nick);
    /* The callsign always shows, because it is the address: a Meshtastic
     * user reading "joao X1QZ3N" can say which one they meant. It is also
     * how another bridge recognises this node as ours (mt_mesh_on_frame). */
    if (nick[0])
        snprintf(u.long_name, sizeof u.long_name, "%.*s %s",
                 (int)(sizeof u.long_name - 2 - strlen(v->call)), nick, v->call);
    else
        snprintf(u.long_name, sizeof u.long_name, "%s", v->call);
    int cl = (int)strlen(v->call);
    snprintf(u.short_name, sizeof u.short_name, "%s",
             v->call + (cl > 4 ? cl - 4 : 0));
    u.hw_model = MT_HW_PRIVATE;
    /* The DERIVED key (mt_node_keys): every bridge presents the same one,
     * and Meshtastic keeps the first key it hears for a node. */
    uint8_t priv[32];
    mt_node_keys(v->call, (int)strlen(v->call), priv, u.public_key);
    u.has_public_key = true;

    uint8_t pl[128];
    int pn = mt_user_encode(&u, pl, sizeof pl);
    if (pn < 0) return;
    mt_data_t d = { 0 };
    d.portnum = MT_PORT_NODEINFO;
    d.payload = pl;
    d.payload_len = pn;
    d.want_response = ask;
    uint32_t key[2] = { to, ask };
    uint32_t id = h4(m, "XPRS/mt/ni", u.long_name, (int)strlen(u.long_name),
                     key, (int)sizeof key);
    uint32_t now = m->ops.now_ms();
    if (seen_has(m, v->num, id, now)) return;   /* another bridge said it */
    int n = lf_frame(m, to, v->num, id, false, &d);
    if (!n) return;
    seen_add(m, v->num, id, now);
    if (q_push(m, m->frame, n, MT_PRIO_OWN, own_delay(m) / 2, v->num, id)) {
        if (!v->keep && v->num != m->self) {
            v->keep = true;
            m->vnodes_dirty = true;
        }
        v->announced_ms = now ? now : 1;
        m->st.nodeinfo_out++;
    }
}

static void nodeinfo_if_stale(mt_mesh_t *m, mt_vnode_t *v)
{
    uint32_t now = m->ops.now_ms();
    uint32_t period = (uint32_t)m->cfg.nodeinfo_min * 60000u;
    if (!v->announced_ms || since(now, v->announced_ms) > (int32_t)period)
        nodeinfo_queue(m, v, MT_BROADCAST, false);
}

/* Seal a waiting DM to its recipient's key and queue it; without the key,
 * ask the recipient for its NodeInfo and wait (the DM goes when the key
 * arrives, identity_in / decoded_in). */
static bool pend_air(mt_mesh_t *m, mt_pending_t *p)
{
    const uint8_t *pk = key_of(m, p->to);
    mt_vnode_t *v = vnode_by_num(m, p->from);
    if (!v) return false;
    if (!pk) {
        if (!p->asked_key) {
            p->asked_key = true;
            m->st.key_asks++;
            nodeinfo_queue(m, v, p->to, true);
            mlog(m, "mt: no key for %08x yet -- asked; DM %s waits",
                 (unsigned)p->to, p->xid);
        }
        return false;
    }
    mt_hdr_t h = { 0 };
    h.to = p->to;
    h.from = p->from;
    h.id = p->id;
    h.hop_limit = MT_HOP_DEFAULT;
    h.hop_start = MT_HOP_DEFAULT;
    h.want_ack = true;
    h.channel = 0;                        /* PKI, not a channel */
    h.relay_node = (uint8_t)m->self;
    mt_hdr_build(&h, m->frame);
    uint8_t priv[32];
    mt_node_keys(v->call, (int)strlen(v->call), priv, NULL);
    int n = mt_pki_encrypt(priv, pk, p->from, p->id, m->ops.random(),
                           p->data, p->dlen, m->frame + MT_HDR_LEN,
                           MT_FRAME_MAX - MT_HDR_LEN);
    if (n < 0) return false;
    /* A node that has only just been announced (the tick queues its NodeInfo
     * right before this) speaks after it: a DM that overtakes the key it is
     * sealed under cannot be opened, and the recipient then holds its id as
     * seen, so no retry of it ever gets through (2026-09-19, the desktop's
     * first DM to the witness). */
    uint32_t now = m->ops.now_ms();
    uint32_t delay = own_delay(m);
    if (!p->aired && v->announced_ms && since(now, v->announced_ms) < 10000)
        delay += MT_AFTER_NODEINFO_MS;
    return q_push(m, m->frame, MT_HDR_LEN + n, MT_PRIO_OWN, delay,
                  p->from, p->id);
}

/* A Routing ack from one of our nodes for something it was sent with
 * want_ack, [hop] hops back. The id is derived from what it acknowledges,
 * so a re-ack is the same frame and every bridge sends the same one.
 * [again]: send it even though it was sent before (the sender repeated
 * itself, so the first one did not arrive). */
static void routing_queue(mt_mesh_t *m, uint32_t from_node, const mt_hdr_t *h,
                          int hop, bool again, int err)
{
    uint8_t pl[4];
    int pn = mt_routing_encode(pl, sizeof pl, err);
    mt_data_t d = { 0 };
    d.portnum = MT_PORT_ROUTING;
    d.payload = pl;
    d.payload_len = pn;
    d.request_id = h->id;
    uint32_t key[2] = { h->from, h->id };
    uint32_t id = h4(m, err ? "XPRS/mt/nak" : "XPRS/mt/ack", key,
                     (int)sizeof key, NULL, 0);
    uint32_t now = m->ops.now_ms();
    if (!again && seen_has(m, from_node, id, now)) return;
    for (int i = 0; i < MT_TXQ; i++)
        if (m->q[i].used && m->q[i].from == from_node && m->q[i].id == id)
            return;                       /* already on its way */
    int n = lf_frame(m, h->from, from_node, id, false, &d);
    if (!n) return;
    int back = hop < 0 ? 0 : hop > MT_HOP_MAX ? MT_HOP_MAX : hop;
    m->frame[12] = (uint8_t)((m->frame[12] & ~0xE7) | (back & 7) | ((back & 7) << 5));
    seen_add(m, from_node, id, now);
    q_push(m, m->frame, n, MT_PRIO_OWN, own_delay(m) / 2, from_node, id);
}

static void ack_queue(mt_mesh_t *m, uint32_t from_node, const mt_hdr_t *h,
                      int hop, bool again)
{
    routing_queue(m, from_node, h, hop, again, 0);
}

/* ── Meshtastic to XPRS ───────────────────────────────────────────────── */

static int stamp(mt_mesh_t *m, char *out, int cap)
{
    return m->ops.stamp ? m->ops.stamp(m->ops.ctx, out, cap, true) : 0;
}

/* One wire to the station. */
static void deliver(mt_mesh_t *m, const char *wire, int len, bool sign)
{
    if (!m->ops.deliver) return;
    /* A receipt is ours; a translation carries the frame's own reading. */
    m->ops.deliver(m->ops.ctx, wire, len, sign,
                   sign ? 0 : m->rx_rssi, sign ? 0 : m->rx_hops,
                   sign ? "" : m->rx_relay);
}

/* Is [t] one of the two tapbacks XPRS has a word for? (section 28 assigns
 * add:like and add:repost; a heart and a thumb are both a like.) */
static bool is_like(const uint8_t *t, int n)
{
    static const uint8_t thumb[] = { 0xF0, 0x9F, 0x91, 0x8D };
    static const uint8_t heart[] = { 0xE2, 0x9D, 0xA4 };
    return (n >= 4 && memcmp(t, thumb, 4) == 0) ||
           (n >= 3 && memcmp(t, heart, 3) == 0);
}

/* A Meshtastic text into one or more XPRS packets. [dst] is the XPRS
 * callsign a DM was for, NULL for the public channel. */
static void text_in(mt_mesh_t *m, const mt_hdr_t *h, const mt_data_t *d,
                    const char *dst)
{
    char from[12];
    mt_call_of_node(h->from, from, sizeof from);
    char ts[40];
    int tn = stamp(m, ts, sizeof ts);
    /* The public channel is a regional bearer (XPRS.md 9.11.5): what is
     * said on it lands in the Regional room whatever its sender chose about
     * the internet -- regional never reaches the internet, so Meshtastic's
     * "OK to MQTT" consent is honoured either way, and the valley's talk
     * does not become the conversation that travels. A direct message is for
     * one callsign wherever it is: it travels when the sender allowed the
     * internet, and stays on the air when not. */
    bool consent = d->has_bitfield && (d->bitfield & MT_BITFIELD_OK_TO_MQTT);
    const char *scope = (dst && consent) ? NULL : "regional";
    const char *rx = idmap_xid(m, d->reply_id);
    if (d->reply_id && !rx && m->st.reply_unmapped++ % 20 == 0)
        mlog(m, "mt: a reply to %08x crosses as words: not in the id map "
             "(%lu so far)", (unsigned)d->reply_id,
             (unsigned long)m->st.reply_unmapped);
    char zmid[20];
    snprintf(zmid, sizeof zmid, "%08x%08x", (unsigned)h->from, (unsigned)h->id);
    xprs_t *p = &m->xb;

    if (d->emoji && d->reply_id) {
        if (!rx || !is_like(d->payload, d->payload_len)) return;
        xprs_init(p);
        xprs_put(p, "t", "reaction");
        xprs_put(p, "f", from);
        xprs_put(p, "d", dst);
        if (tn) xprs_put_fields(p, ts);
        xprs_put(p, "scope", scope);
        xprs_put(p, "r", rx);
        xprs_put(p, "zmid", zmid);
        xprs_put(p, "via", m->call);
        xprs_put(p, "add", "like");
        int en = xprs_encode(p, m->wire, XPRS_MAX_WIRE + 1);
        if (en > 0) {
            deliver(m, m->wire, en, false);
            m->st.text_in++;
        }
        return;
    }

    /* The text: what a packet may carry in m: (no line breaks, no NUL). */
    int n = 0;
    for (int i = 0; i < d->payload_len && n < (int)sizeof m->text - 1; i++) {
        char c = (char)d->payload[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c == 0) continue;
        m->text[n++] = c;
    }
    while (n > 0 && m->text[n - 1] == ' ') n--;
    m->text[n] = 0;
    if (!n) return;

    /* Every part says the same fields; how long they are without the
     * message decides whether it fits whole. */
#define TEXT_HEAD() do { \
        xprs_init(p); \
        xprs_put(p, "t", "message"); \
        xprs_put(p, "f", from); \
        xprs_put(p, "d", dst); \
        if (tn) xprs_put_fields(p, ts); \
        xprs_put(p, "scope", scope); \
        xprs_put(p, "r", rx); \
        xprs_put(p, "zmid", zmid); \
        xprs_put(p, "via", m->call); \
    } while (0)
    TEXT_HEAD();
    int hl = xprs_encode(p, m->wire, (int)sizeof m->wire);
    if (hl <= 0) return;

    int whole = hl + 3 + n;
    if (whole <= XPRS_MAX_WIRE) {
        xprs_put_n(p, "m", m->text, n);
        int wl = xprs_encode(p, m->wire, XPRS_MAX_WIRE + 1);
        if (wl <= 0) return;
        deliver(m, m->wire, wl, false);
        char xid[XPRS_ID_LEN];
        if (xprs_id_of(m->wire, wl, xid)) idmap_put(m, h->id, xid);
        m->st.text_in++;
        return;
    }

    /* Too long for one packet: split at spaces (XPRS.md 7.6), every field
     * repeated on every part. " n:1/9" is six bytes. */
    int room = XPRS_MAX_WIRE - (hl + 6 + 3);
    if (room < 16) return;
    int starts[9], lens[9], parts = 0, pos = 0;
    while (pos < n && parts < 9) {
        int take = n - pos;
        if (take > room) {
            take = room;
            for (int k = room; k > room / 2; k--)
                if (m->text[pos + k] == ' ') { take = k; break; }
        }
        starts[parts] = pos;
        lens[parts] = take;
        parts++;
        pos += take;
        while (pos < n && m->text[pos] == ' ') pos++;
    }
    for (int i = 0; i < parts; i++) {
        char part[24];
        snprintf(part, sizeof part, "%d/%d", i + 1, parts);
        TEXT_HEAD();
        xprs_put(p, "n", part);
        xprs_put_n(p, "m", m->text + starts[i], lens[i]);
        int wl = xprs_encode(p, m->wire, XPRS_MAX_WIRE + 1);
        if (wl > 0) deliver(m, m->wire, wl, false);
    }
#undef TEXT_HEAD
    m->st.text_in++;
}

/* A NodeInfo into an unsigned identity, when it says something new. */
static void identity_in(mt_mesh_t *m, const mt_hdr_t *h, mt_node_t *nd,
                        const mt_user_t *u, bool ok_to_mqtt)
{
    (void)ok_to_mqtt;      /* a name is the channel's: regional either way */
    uint32_t now = m->ops.now_ms();
    bool changed = strcmp(nd->long_name, u->long_name) != 0;
    snprintf(nd->long_name, sizeof nd->long_name, "%s", u->long_name);
    snprintf(nd->short_name, sizeof nd->short_name, "%s", u->short_name);
    if (!changed && nd->identity_ms &&
        since(now, nd->identity_ms) < 6 * 3600 * 1000)
        return;
    char nick[20];
    if (!mt_nick_from_name(u->long_name, nick, sizeof nick) &&
        !mt_nick_from_name(u->short_name, nick, sizeof nick))
        return;
    char from[12], ts[40];
    mt_call_of_node(h->from, from, sizeof from);
    int tn = stamp(m, ts, sizeof ts);
    char zmid[20];
    snprintf(zmid, sizeof zmid, "%08x%08x", (unsigned)h->from, (unsigned)h->id);
    xprs_t *p = &m->xb;
    xprs_init(p);
    xprs_put(p, "t", "identity");
    xprs_put(p, "f", from);
    if (tn) xprs_put_fields(p, ts);
    xprs_put(p, "scope", "regional");
    xprs_put(p, "nick", nick);
    xprs_put(p, "zmid", zmid);
    xprs_put(p, "via", m->call);
    int wl = xprs_encode(p, m->wire, XPRS_MAX_WIRE + 1);
    if (wl > 0) {
        deliver(m, m->wire, wl, false);
        nd->identity_ms = now ? now : 1;
    }
}

/* ── Positions and telemetry into observations ───────────────────────── */

/* [v] / 10^dec, written with [dec] decimals: "-0.5", "1013.2", "38.72". */
static int put_dec(char *out, int cap, long v, int dec)
{
    unsigned long p = 1;
    for (int i = 0; i < dec; i++) p *= 10;
    unsigned long a = v < 0 ? (unsigned long)(-v) : (unsigned long)v;
    if (!dec) return snprintf(out, (size_t)cap, "%s%lu", v < 0 ? "-" : "", a);
    return snprintf(out, (size_t)cap, "%s%lu.%0*lu", v < 0 ? "-" : "", a / p,
                    dec, a % p);
}

/* [v] / [unit], rounded half away from zero. */
static long round_div(long v, long unit)
{
    return v >= 0 ? (v + unit / 2) / unit : -((-v + unit / 2) / unit);
}

/* [x] x 10, rounded, when it lies in [lo, hi] (a NaN never does). */
static bool tenths(float x, float lo, float hi, long *out)
{
    if (!(x >= lo && x <= hi)) return false;
    *out = (long)(x * 10.0f + (x >= 0 ? 0.5f : -0.5f));
    return true;
}

/* The decimals a position sent with [bits] of precision may claim
 * (XPRS.md 15.1: never more than the sender kept), and in [acc_m] the
 * radius the written value is good to: half the sender's step plus half
 * of ours. The whole fix (0 or 32 bits) is written to four decimals, a
 * normal satellite fix, with no acc: since the node did not say one. */
static int prec_dec(uint32_t bits, uint32_t *acc_m)
{
    *acc_m = 0;
    if (bits == 0 || bits >= 32) return 4;
    uint32_t step = 1u << (32 - bits);          /* degrees x 1e7 */
    int d = 4;
    uint32_t unit = 1000;                       /* 1e-4 degree */
    while (d > 0 && unit < step) { d--; unit *= 10; }
    uint64_t err = (uint64_t)step / 2 + unit / 2;
    *acc_m = (uint32_t)((err * 111320u + 9999999u) / 10000000u);
    return d;
}

/* A distance in metres the way acc: wants it, rounded up: "730m",
 * "8.5km", "180km". */
static int put_dist(char *out, int cap, uint32_t m)
{
    if (m < 1000) return snprintf(out, (size_t)cap, "%lum",
                                  (unsigned long)((m + 9) / 10 * 10));
    if (m < 100000) {
        int n = put_dec(out, cap, (long)((m + 99) / 100), 1);
        return n + snprintf(out + n, (size_t)(cap - n), "km");
    }
    return snprintf(out, (size_t)cap, "%lukm", (unsigned long)((m + 999) / 1000));
}

/* The coarse uptime XPRS.md 15.5 asks for: "45min", "26h", "38day". */
static int put_dur(char *out, int cap, uint32_t s)
{
    if (s < 120) return snprintf(out, (size_t)cap, "%lus", (unsigned long)s);
    if (s < 7200) return snprintf(out, (size_t)cap, "%lumin", (unsigned long)(s / 60));
    if (s < 172800) return snprintf(out, (size_t)cap, "%luh", (unsigned long)(s / 3600));
    return snprintf(out, (size_t)cap, "%luday", (unsigned long)(s / 86400));
}

/* About how far apart two positions are, in metres: the larger of the two
 * legs, with the longitude leg shortened by cos(latitude) (a polynomial;
 * no libm in this component). It errs short by up to a third, which only
 * means a move slightly past the threshold waits for the 15 minutes. */
static uint32_t apart_m(int32_t lat1, int32_t lon1, int32_t lat2, int32_t lon2)
{
    float dy = (float)lat1 - (float)lat2;
    float dx = (float)lon1 - (float)lon2;
    if (dy < 0) dy = -dy;
    if (dx < 0) dx = -dx;
    if (dx > 1.8e9f) dx = 3.6e9f - dx;          /* across the date line */
    float r = (float)lat1 * 1.745329e-9f;       /* radians */
    float c = 1.0f - r * r / 2.0f + r * r * r * r / 24.0f;
    if (c < 0) c = 0;
    dx *= c;
    float d = (dx > dy ? dx : dy) * 0.011132f;  /* metres per 1e-7 degree */
    return d > 4e9f ? 4000000000u : (uint32_t)d;
}

/* What XPRS.md 21.2 calls a node of this Meshtastic role, or NULL. */
static const char *obs_type(const mt_node_t *nd)
{
    switch (nd->role) {
    case MT_ROLE_ROUTER: case MT_ROLE_ROUTER_CLIENT:
    case MT_ROLE_REPEATER: case MT_ROLE_ROUTER_LATE:
        return "digi";
    case MT_ROLE_TRACKER: case MT_ROLE_TAK_TRACKER:
        return "portable";
    case MT_ROLE_SENSOR:
        return nd->obs.env_ever ? "wx" : NULL;
    default:
        return NULL;
    }
}

/* An observation being built: the packet, the bytes its pieces are kept
 * in until the encode, and the length of the wire so far. */
typedef struct { xprs_t *p; char *arena; int used, cap, n; } obs_b_t;

/* Put [piece] (one "k:v" or several) into the observation when the wire
 * still fits under [lim]. */
static void obs_add(obs_b_t *b, int lim, const char *piece, int pn)
{
    if (pn <= 0 || b->n + 1 + pn > lim || b->used + pn + 1 > b->cap) return;
    char *at = b->arena + b->used;
    memcpy(at, piece, (size_t)pn);
    at[pn] = 0;
    b->used += pn + 1;
    if (xprs_put_fields(b->p, at)) b->n += 1 + pn;
}

/* One t:observation of [nd] out of every part of it still fresh, in the
 * order that matters most when 250 bytes cannot hold it all: where it is,
 * its battery, the weather, then voltage, uptime and the channel; a piece
 * that does not fit is left out and the next smaller one still tried. Returns whether one was delivered. */
static bool obs_out(mt_mesh_t *m, const mt_hdr_t *h, mt_node_t *nd, uint32_t now)
{
    mt_obs_t *o = &nd->obs;
    char from[12], ts[40], zmid[20], pc[56];
    mt_call_of_node(h->from, from, sizeof from);
    int tn = stamp(m, ts, sizeof ts);
    snprintf(zmid, sizeof zmid, "%08x%08x", (unsigned)h->from, (unsigned)h->id);
    /* " zmid:" + 16 + " via:" + the callsign close the packet. */
    int tl = 6 + (int)strlen(zmid) + 5 + (int)strlen(m->call);
    const char *type = obs_type(nd);
    int lim = XPRS_MAX_WIRE - tl - (type ? 6 + (int)strlen(type) : 0);
    char *w = m->wire;
    /* The pieces are kept in m->text, which only text_in uses. */
    obs_b_t b = { &m->xb, m->text, 0, (int)sizeof m->text, 0 };
    xprs_init(b.p);
    xprs_put(b.p, "t", "observation");
    xprs_put(b.p, "f", from);
    if (tn) xprs_put_fields(b.p, ts);
    xprs_put(b.p, "scope", "regional");
    b.n = xprs_encode(b.p, w, (int)sizeof m->wire);
    if (b.n <= 0) return false;
    int head = b.n;
    bool pos = o->pos_ms && since(now, o->pos_ms) < (int32_t)MT_OBS_FRESH_MS;
    bool dev = o->dev_ms && since(now, o->dev_ms) < (int32_t)MT_OBS_FRESH_MS;
    bool env = o->env_ms && since(now, o->env_ms) < (int32_t)MT_OBS_FRESH_MS;
    bool said_pos = false;
    long v;

    if (pos && (o->pos_has & MT_POS_LATLON)) {
        uint32_t acc;
        int d = prec_dec(o->prec_bits, &acc);
        long unit = 1;
        for (int i = d; i < 7; i++) unit *= 10;
        int k = snprintf(pc, sizeof pc, "pos:");
        k += put_dec(pc + k, (int)sizeof pc - k, round_div(o->lat_i, unit), d);
        pc[k++] = ',';
        k += put_dec(pc + k, (int)sizeof pc - k, round_div(o->lon_i, unit), d);
        int before = b.n;
        obs_add(&b, lim, pc, k);
        said_pos = b.n != before;
        if (said_pos && acc) {
            k = snprintf(pc, sizeof pc, "acc:");
            k += put_dist(pc + k, (int)sizeof pc - k, acc);
            obs_add(&b, lim, pc, k);
        }
    }
    if (pos && (o->pos_has & MT_POS_ALT))
        obs_add(&b, lim, pc, snprintf(pc, sizeof pc, "alt:%dm", o->alt_m));
    if (pos && (o->pos_has & MT_POS_SPEED)) {
        obs_add(&b, lim, pc, snprintf(pc, sizeof pc, "spd:%ukm/h", o->spd_kmh));
        /* A course means something only while it moves. */
        if (o->spd_kmh && (o->pos_has & MT_POS_TRACK))
            obs_add(&b, lim, pc, snprintf(pc, sizeof pc, "dir:%udeg", o->dir_deg));
    }
    if (dev && (o->dev_has & MT_DEV_BATT))
        obs_add(&b, lim, pc, snprintf(pc, sizeof pc, "batt:%u%%", o->batt));
    if (env) {
        static const struct { uint8_t bit; const char *key, *unit; } k_env[] = {
            { MT_ENV_TEMP, "temp", "C" },   { MT_ENV_HUM, "hum", "%" },
            { MT_ENV_PRESS, "press", "hPa" }, { MT_ENV_WIND, "wind", "m/s" },
            { MT_ENV_WDIR, "wdir", "deg" }, { MT_ENV_RAIN1, "rain1", "mm" },
            { MT_ENV_RAIN24, "rain24", "mm" },
        };
        for (unsigned i = 0; i < sizeof k_env / sizeof k_env[0]; i++) {
            if (!(o->env_has & k_env[i].bit)) continue;
            int dec = 1;
            switch (k_env[i].bit) {
            case MT_ENV_TEMP:   v = o->temp10; break;
            case MT_ENV_HUM:    v = (o->hum10 + 5) / 10; dec = 0; break;
            case MT_ENV_PRESS:  v = o->press10; break;
            case MT_ENV_WIND:   v = o->wind10; break;
            case MT_ENV_WDIR:   v = o->wdir; dec = 0; break;
            case MT_ENV_RAIN1:  v = o->rain1_10; break;
            default:            v = o->rain24_10; break;
            }
            int k = snprintf(pc, sizeof pc, "%s:", k_env[i].key);
            k += put_dec(pc + k, (int)sizeof pc - k, v, dec);
            k += snprintf(pc + k, sizeof pc - (size_t)k, "%s", k_env[i].unit);
            obs_add(&b, lim, pc, k);
        }
    }
    if (dev) {
        if (o->dev_has & MT_DEV_VOLT) {
            int k = snprintf(pc, sizeof pc, "volt:");
            k += put_dec(pc + k, (int)sizeof pc - k, (o->volt_mv + 5) / 10, 2);
            obs_add(&b, lim, pc, k + snprintf(pc + k, sizeof pc - (size_t)k, "V"));
        }
        if (o->dev_has & MT_DEV_UPTIME) {
            int k = snprintf(pc, sizeof pc, "uptime:");
            obs_add(&b, lim, pc, k + put_dur(pc + k, (int)sizeof pc - k, o->uptime_s));
        }
        /* busy: and txtime: are readings of a bearer and need link:
         * (XPRS.md 15.6.1): the node's own LoRa. */
        if (o->dev_has & (MT_DEV_CHUTIL | MT_DEV_AIRTX)) {
            int k = snprintf(pc, sizeof pc, "link:lora");
            if (o->dev_has & MT_DEV_CHUTIL) {
                k += snprintf(pc + k, sizeof pc - (size_t)k, " busy:");
                k += put_dec(pc + k, (int)sizeof pc - k, o->busy10, 1);
                pc[k++] = '%';
            }
            if (o->dev_has & MT_DEV_AIRTX) {
                k += snprintf(pc + k, sizeof pc - (size_t)k, " txtime:");
                k += put_dec(pc + k, (int)sizeof pc - k, o->tx10, 1);
                pc[k++] = '%';
            }
            pc[k] = 0;
            obs_add(&b, lim, pc, k);
        }
    }
    if (b.n == head) return false;           /* nothing fresh to say */
    xprs_put(b.p, "type", type);
    xprs_put(b.p, "zmid", zmid);
    xprs_put(b.p, "via", m->call);
    int n = xprs_encode(b.p, w, XPRS_MAX_WIRE + 1);
    if (n <= 0) return false;
    deliver(m, w, n, false);
    o->obs_ms = now ? now : 1;
    if (said_pos) { o->sent_lat = o->lat_i; o->sent_lon = o->lon_i; }
    m->st.obs++;
    return true;
}

/* A Position or a Telemetry broadcast from [nd]: kept, and said as an
 * observation unless one went out in the last 15 minutes and the node has
 * not moved further than its position is good to. A held-back part is
 * merged into the next one while it stays fresh. */
static void obs_in(mt_mesh_t *m, const mt_hdr_t *h, const mt_data_t *d,
                   mt_node_t *nd)
{
    /* What came over the internet is from anywhere, not this valley. */
    if (h->via_mqtt) { m->st.obs_mqtt++; return; }
    /* The mirror gate: without a clock, or in the first seconds after
     * boot, the bridge cannot tell a reading from a replay. */
    uint32_t utc = m->ops.utc_now ? m->ops.utc_now(m->ops.ctx) : 0;
    uint32_t now = m->ops.now_ms();
    if (!utc) { m->st.obs_no_clock++; return; }
    if (since(now, m->boot_ms) < (int32_t)MT_MIRROR_SETTLE_MS) {
        m->st.obs_settling++;
        return;
    }
    mt_obs_t *o = &nd->obs;
    bool moved = false;
    uint32_t when;
    long v;
    if (d->portnum == MT_PORT_POSITION) {
        mt_position_t p;
        if (!mt_position_decode(d->payload, d->payload_len, &p)) {
            m->st.obs_bad++;
            return;
        }
        when = p.time;
        if (when && when < utc && utc - when > MT_BCAST_FRESH_S) { m->st.obs_stale++; return; }
        if (!(p.has & (MT_POS_LATLON | MT_POS_ALT | MT_POS_SPEED))) return;
        o->pos_has = 0;
        if (p.has & MT_POS_LATLON) {
            o->lat_i = p.lat_i;
            o->lon_i = p.lon_i;
            o->prec_bits = (uint8_t)(p.precision_bits >= 32 ? 0 : p.precision_bits);
            o->pos_has |= MT_POS_LATLON;
            uint32_t acc;
            prec_dec(o->prec_bits, &acc);
            if (acc < MT_OBS_MOVE_M) acc = MT_OBS_MOVE_M;
            moved = (o->sent_lat || o->sent_lon) &&
                    apart_m(p.lat_i, p.lon_i, o->sent_lat, o->sent_lon) > acc;
        }
        if ((p.has & MT_POS_ALT) && p.alt_m > -1000 && p.alt_m < 30000) {
            o->alt_m = (int16_t)p.alt_m;
            o->pos_has |= MT_POS_ALT;
        }
        if ((p.has & MT_POS_SPEED) && p.speed_kmh < 255) {
            o->spd_kmh = (uint8_t)p.speed_kmh;
            o->pos_has |= MT_POS_SPEED;
        }
        if (p.has & MT_POS_TRACK) {
            o->dir_deg = (uint16_t)mt_track_deg(p.track);
            o->pos_has |= MT_POS_TRACK;
        }
        o->pos_ms = now ? now : 1;
    } else {
        mt_telemetry_t t;
        if (!mt_telemetry_decode(d->payload, d->payload_len, &t)) {
            m->st.obs_bad++;
            return;
        }
        if (t.kind == MT_TEL_NONE) return;      /* an arm XPRS does not carry */
        when = t.time;
        if (when && when < utc && utc - when > MT_BCAST_FRESH_S) { m->st.obs_stale++; return; }
        uint8_t has = 0;
        if (t.kind == MT_TEL_DEVICE) {
            /* Over 100 is external power: no charge to report. */
            if ((t.has & MT_DEV_BATT) && t.battery <= 100) {
                o->batt = (uint8_t)t.battery;
                has |= MT_DEV_BATT;
            }
            if ((t.has & MT_DEV_VOLT) && t.voltage > 0.05f && t.voltage < 60.0f) {
                o->volt_mv = (uint16_t)(t.voltage * 1000.0f + 0.5f);
                has |= MT_DEV_VOLT;
            }
            if ((t.has & MT_DEV_CHUTIL) && tenths(t.ch_util, 0, 100, &v)) {
                o->busy10 = (uint16_t)v;
                has |= MT_DEV_CHUTIL;
            }
            if ((t.has & MT_DEV_AIRTX) && tenths(t.air_tx, 0, 100, &v)) {
                o->tx10 = (uint16_t)v;
                has |= MT_DEV_AIRTX;
            }
            if (t.has & MT_DEV_UPTIME) {
                o->uptime_s = t.uptime_s;
                has |= MT_DEV_UPTIME;
            }
            if (!has) return;
            o->dev_has = has;
            o->dev_ms = now ? now : 1;
        } else {
            if ((t.has & MT_ENV_TEMP) && tenths(t.temp_c, -90, 70, &v)) {
                o->temp10 = (int16_t)v;
                has |= MT_ENV_TEMP;
            }
            if ((t.has & MT_ENV_HUM) && tenths(t.hum, 0, 100, &v)) {
                o->hum10 = (uint16_t)v;
                has |= MT_ENV_HUM;
            }
            if ((t.has & MT_ENV_PRESS) && tenths(t.press_hpa, 300, 1100, &v)) {
                o->press10 = (uint16_t)v;
                has |= MT_ENV_PRESS;
            }
            if ((t.has & MT_ENV_WIND) && tenths(t.wind_ms, 0, 120, &v)) {
                o->wind10 = (uint16_t)v;
                has |= MT_ENV_WIND;
            }
            if ((t.has & MT_ENV_WDIR) && t.wind_dir <= 360) {
                o->wdir = (uint16_t)(t.wind_dir % 360);
                has |= MT_ENV_WDIR;
            }
            if ((t.has & MT_ENV_RAIN1) && tenths(t.rain1_mm, 0, 2000, &v)) {
                o->rain1_10 = (uint16_t)v;
                has |= MT_ENV_RAIN1;
            }
            if ((t.has & MT_ENV_RAIN24) && tenths(t.rain24_mm, 0, 5000, &v)) {
                o->rain24_10 = (uint16_t)v;
                has |= MT_ENV_RAIN24;
            }
            if (!has) return;
            o->env_has = has;
            o->env_ever = true;
            o->env_ms = now ? now : 1;
        }
    }
    if (o->obs_ms && since(now, o->obs_ms) < (int32_t)MT_OBS_EVERY_MS && !moved) {
        m->st.obs_capped++;
        return;
    }
    obs_out(m, h, nd, now);
}

/* Does [name] carry a callsign whose node number is [num]? That is the
 * mark of a virtual node another bridge announced (nodeinfo_queue). */
static bool names_our_node(const char *name, uint32_t num)
{
    const char *p = name;
    while (*p) {
        while (*p == ' ') p++;
        const char *s = p;
        while (*p && *p != ' ') p++;
        int n = (int)(p - s);
        if (n >= 3 && n <= 11 && mt_node_of_call(s, n) == num) return true;
    }
    return false;
}

/* The receipt a gateway gives for a DM a Meshtastic node acknowledged,
 * signed by this station (docs/lora.md: a gateway receipt). */
static void receipt_out(mt_mesh_t *m, const mt_pending_t *p, bool ok, int err)
{
    char ts[40];
    int tn = stamp(m, ts, sizeof ts);
    char why[32];
    snprintf(why, sizeof why, "Meshtastic said %d", err);
    xprs_t *b = &m->xb;
    xprs_init(b);
    xprs_put(b, "t", "receipt");
    xprs_put(b, "f", m->call);
    xprs_put(b, "d", p->sender);
    if (tn) xprs_put_fields(b, ts);
    xprs_put(b, "r", p->xid);
    xprs_put(b, "s", ok ? "ack" : "no");
    if (!ok) xprs_put(b, "m", why);
    int wl = xprs_encode(b, m->wire, XPRS_MAX_WIRE + 1);
    if (wl > 0) {
        deliver(m, m->wire, wl, true);
        m->st.receipts++;
    }
}

static void decoded_in(mt_mesh_t *m, const mt_hdr_t *h, const mt_data_t *d,
                       int snr)
{
    uint32_t now = m->ops.now_ms();
    mt_vnode_t *ours_to = h->to == MT_BROADCAST ? NULL : vnode_by_num(m, h->to);
    bool from_ours = h->from == m->self || vnode_by_num(m, h->from) != NULL;
    mt_node_t *nd = NULL;
    if (!from_ours) {
        nd = node_get(m, h->from, true);
        nd->heard_ms = now ? now : 1;
        nd->snr = (int8_t)snr;
        if (nd->xprs) from_ours = true;
        if (!nd->xprs && m->ops.heard) {
            char c[12];
            mt_call_of_node(h->from, c, sizeof c);
            m->ops.heard(m->ops.ctx, c, m->rx_rssi, m->rx_hops, m->rx_relay);
        }
    }

    switch (d->portnum) {
    case MT_PORT_TEXT:
        if (from_ours || !m->cfg.bridge) return;
        if (h->to != MT_BROADCAST && !ours_to) return;   /* somebody else's DM */
        /* A direct message is an exchange somebody is waiting on, and a
         * radio shared with another network should not walk out of it
         * (mt_mesh_busy). A broadcast is not: the channel is never quiet. */
        if (ours_to) m->last_dm_ms = m->ops.now_ms();
        /* text_in first: d->payload lives in m->frame, which the ack's
         * frame is built in. */
        text_in(m, h, d, ours_to ? ours_to->call : NULL);
        break;

    case MT_PORT_NODEINFO: {
        mt_user_t u;
        if (!mt_user_decode(d->payload, d->payload_len, &u)) return;
        if (ours_to && d->want_response) nodeinfo_queue(m, ours_to, h->from, false);
        if (from_ours || !nd) return;
        if (names_our_node(u.long_name, h->from)) {
            nd->xprs = true;             /* another bridge's virtual node */
            return;
        }
        nd->role = (uint8_t)u.role;
        if (u.has_public_key) {
            key_put(m, h->from, u.public_key);
            for (int i = 0; i < MT_PENDING; i++) {
                mt_pending_t *p = &m->pend[i];
                if (p->used && !p->aired && p->to == h->from) pend_air(m, p);
            }
        }
        if (m->cfg.bridge)
            identity_in(m, h, nd, &u, d->has_bitfield &&
                                      (d->bitfield & MT_BITFIELD_OK_TO_MQTT));
        break;
    }

    case MT_PORT_POSITION:
    case MT_PORT_TELEMETRY:
        /* Broadcasts only: a position sent to one node is that node's. */
        if (from_ours || !nd || !m->cfg.bridge || h->to != MT_BROADCAST) return;
        obs_in(m, h, d, nd);
        break;

    case MT_PORT_ROUTING: {
        if (!d->request_id) return;
        int err = 0;
        if (!mt_routing_decode(d->payload, d->payload_len, &err)) return;
        for (int i = 0; i < MT_PENDING; i++) {
            mt_pending_t *p = &m->pend[i];
            if (!p->used || p->id != d->request_id || p->from != h->to) continue;
            if (err == MT_ERR_PKI_UNKNOWN_PUBKEY && !p->rekeyed) {
                /* The recipient could not open it: it has no key for our
                 * node. Tell it the key, then say it again under a new id,
                 * because the recipient holds the old one as seen and would
                 * drop a repeat of it. Derived, so every bridge picks the
                 * same new id. Once: a second 35 is an answer. */
                mt_vnode_t *v = vnode_by_num(m, p->from);
                if (v) nodeinfo_queue(m, v, h->from, false);
                uint32_t k[2] = { p->from, p->id };
                p->id = h4(m, "XPRS/mt/dm-again", k, (int)sizeof k, NULL, 0);
                seen_add(m, p->from, p->id, now);
                idmap_put(m, p->id, p->xid);
                p->rekeyed = true;
                p->aired = false;
                p->tries = 0;
                p->due = true;
                m->st.dm_rekeyed++;
                mlog(m, "mt: %08x has no key for %08x -- told it; DM %s again as %08x",
                     (unsigned)h->from, (unsigned)p->from, p->xid, (unsigned)p->id);
                continue;
            }
            p->used = false;
            m->last_dm_ms = m->ops.now_ms();
            m->st.dm_acked++;
            mlog(m, "mt: %08x acked DM %s from %s (err %d)",
                 (unsigned)h->from, p->xid, p->sender, err);
            receipt_out(m, p, err == 0, err);
        }
        break;
    }
    default:
        break;
    }

    /* The firmware's reliability rule (ReliableRouter): a packet to one of
     * our nodes that wants an ack gets one -- back as far as it came -- and
     * an ack or a reply that itself wants one (a DM's ack does) gets a
     * zero-hop ack when it came straight from its sender. Without the
     * second, the witness retried its ack three times and reported
     * MAX_RETRANSMIT for a DM that had been delivered (2026-09-19). */
    if (ours_to && h->want_ack) {
        bool response = d->request_id || d->reply_id;
        int hops_away = h->hop_start - h->hop_limit;
        if (!response)
            ack_queue(m, ours_to->num, h, h->hop_start ? h->hop_start : MT_HOP_DEFAULT,
                      false);
        else if (hops_away == 0 || h->next_hop)
            ack_queue(m, ours_to->num, h, 0, false);
    }
}

/* The repeater that aired a relayed copy, when the header's relay byte
 * names exactly one node we know. That repeater transmitted and we heard
 * it: a direct sighting at this signal, said through the heard hook. */
static void relay_name(mt_mesh_t *m, uint8_t byte, int rssi)
{
    if (!byte) return;                       /* older firmware: none */
    const mt_node_t *hit = NULL;
    for (int i = 0; i < MT_NODES; i++) {
        const mt_node_t *nd = &m->nodes[i];
        if (!nd->heard_ms || nd->xprs || (uint8_t)nd->num != byte) continue;
        if (hit) return;                     /* two candidates: say nothing */
        hit = nd;
    }
    if (!hit) return;
    mt_call_of_node(hit->num, m->rx_relay, sizeof m->rx_relay);
    if (m->ops.heard) m->ops.heard(m->ops.ctx, m->rx_relay, rssi, 0, "");
}

void mt_mesh_on_frame(mt_mesh_t *m, const uint8_t *frame, int len, int rssi,
                      int snr)
{
    mt_hdr_t h;
    if (!m || !mt_hdr_parse(frame, len, &h) || !h.from) return;
    m->st.rx_frames++;
    /* What a translation of this frame may say about the node's distance.
     * The signal is what this radio measured: the node's own when nothing
     * relayed the frame, the last repeater's when something did -- still a
     * distance, to whoever it was heard from. A frame from firmware too old
     * to write hop_start reads as direct. */
    m->rx_hops = h.hop_start > h.hop_limit ? h.hop_start - h.hop_limit : 0;
    m->rx_rssi = rssi;
    m->rx_relay[0] = 0;
    if (m->rx_hops) relay_name(m, h.relay_node, rssi);
    uint32_t now = m->ops.now_ms();

    if (seen_has(m, h.from, h.id, now)) {
        m->st.rx_dupes++;
        /* Somebody relayed it, or another bridge aired the frame we were
         * about to: either way ours adds nothing (the firmware's CLIENT
         * rule, and XPRS 9.2.1's). */
        q_cancel(m, h.from, h.id);
        /* But the original sender repeating a reliable packet to one of our
         * nodes means our ack was lost: send it again. */
        mt_vnode_t *rv = h.to != MT_BROADCAST ? vnode_by_num(m, h.to) : NULL;
        if (rv && h.want_ack && h.hop_start && h.hop_start == h.hop_limit) {
            uint32_t key[2] = { h.from, h.id };
            uint32_t aid = h4(m, "XPRS/mt/ack", key, (int)sizeof key, NULL, 0);
            if (seen_has(m, rv->num, aid, now))   /* we did ack it once */
                ack_queue(m, rv->num, &h, h.hop_start, true);
        }
        return;
    }
    seen_add(m, h.from, h.id, now);

    /* Parked DMs go the moment their recipient is heard (XPRS.md 12.8.1). */
    for (int i = 0; i < MT_PENDING; i++) {
        mt_pending_t *p = &m->pend[i];
        if (p->used && p->to == h.from && p->tries >= MT_DM_TRIES &&
            since(now, p->sent_ms) > 60000) {
            p->tries = MT_DM_TRIES - 1;          /* one more go */
            pend_air(m, p);
        }
    }

    bool to_ours = h.to == m->self || (h.to != MT_BROADCAST &&
                                       vnode_by_num(m, h.to));
    if (h.channel == m->lf_hash && len > MT_HDR_LEN) {
        int pn = len - MT_HDR_LEN;
        memcpy(m->buf, frame + MT_HDR_LEN, (size_t)pn);
        mt_data_t d;
        if (mt_crypt(mt_default_key, 16, h.from, h.id, m->buf, pn) &&
            mt_data_decode(m->buf, pn, &d)) {
            m->st.rx_decoded++;
            /* decoded_in may reuse m->buf through h4(); the Data points
             * into it, so the payload is moved to m->frame first. */
            if (d.payload_len > 0 && d.payload_len <= MT_FRAME_MAX) {
                memcpy(m->frame, d.payload, (size_t)d.payload_len);
                d.payload = m->frame;
            }
            decoded_in(m, &h, &d, snr);
        }
    } else if (h.channel == 0 && to_ours && len > MT_HDR_LEN + MT_PKI_OVERHEAD) {
        /* A DM to one of our nodes, sealed to its key. */
        mt_vnode_t *v = vnode_by_num(m, h.to);
        const uint8_t *spk = key_of(m, h.from);
        if (v && spk) {
            uint8_t priv[32];
            mt_node_keys(v->call, (int)strlen(v->call), priv, NULL);
            int pn = mt_pki_decrypt(priv, spk, h.from, h.id,
                                    frame + MT_HDR_LEN, len - MT_HDR_LEN, m->buf);
            mt_data_t d;
            if (pn > 0 && mt_data_decode(m->buf, pn, &d)) {
                m->st.pki_in++;
                if (d.payload_len > 0 && d.payload_len <= MT_FRAME_MAX) {
                    memcpy(m->frame, d.payload, (size_t)d.payload_len);
                    d.payload = m->frame;
                }
                decoded_in(m, &h, &d, snr);
            } else {
                m->st.pki_fail++;
                mlog(m, "mt: DM %08x from %08x to %s does not open",
                     (unsigned)h.id, (unsigned)h.from, v->call);
            }
        } else if (v) {
            /* We do not know the sender's key. Say so the firmware's way,
             * PKI_UNKNOWN_PUBKEY: the sender answers it with its NodeInfo at
             * once (a NodeInfo REQUEST it answers only once in 12 hours),
             * and its user sees why the DM failed and can send it again. */
            m->st.key_asks++;
            if (h.want_ack)
                routing_queue(m, v->num, &h, h.hop_start ? h.hop_start
                                                          : MT_HOP_DEFAULT,
                              false, MT_ERR_PKI_UNKNOWN_PUBKEY);
            else
                nodeinfo_queue(m, v, h.from, true);
            mlog(m, "mt: DM from %08x to %s, key unknown -- said so",
                 (unsigned)h.from, v->call);
        }
    }

    /* The repeater. Frames are relayed whether or not we could read them,
     * as every Meshtastic router does. */
    if (!m->cfg.repeat) return;
    if (!h.hop_limit || !h.id || to_ours || h.from == m->self) {
        m->st.relay_skipped++;
        return;
    }
    if (h.next_hop && h.next_hop != (uint8_t)m->self) {
        m->st.relay_skipped++;
        return;
    }
    uint8_t *cp = (uint8_t *)m->wire;     /* scratch, >= MT_FRAME_MAX */
    memcpy(cp, frame, (size_t)len);
    cp[12] = (uint8_t)((cp[12] & ~0x07) | ((h.hop_limit - 1) & 0x07));
    cp[15] = (uint8_t)m->self;
    if (q_push(m, cp, len, MT_PRIO_RELAY, relay_delay(m, snr), h.from, h.id))
        m->st.relayed++;
}

void mt_mesh_note_xprs_frame(mt_mesh_t *m, const uint8_t *frame, int len)
{
    mt_hdr_t h;
    if (!m || !mt_hdr_parse(frame, len, &h)) return;
    uint32_t now = m->ops.now_ms();
    if (!seen_has(m, h.from, h.id, now)) seen_add(m, h.from, h.id, now);
}

/* ── XPRS to Meshtastic ───────────────────────────────────────────────── */

static bool get(const xprs_t *p, const char *k, const char **v, int *n)
{
    *v = xprs_get(p, k, n);
    return *v && *n > 0;
}

/* ts:YYYY-MM-DD_HH:MM:SS to seconds since 1970 (0 when it is not one). */
static uint32_t ts_epoch(const char *v, int n)
{
    if (n != 19 || v[4] != '-' || v[7] != '-' || v[10] != '_') return 0;
    int f[6], pos[6] = { 0, 5, 8, 11, 14, 17 }, len[6] = { 4, 2, 2, 2, 2, 2 };
    for (int i = 0; i < 6; i++) {
        f[i] = 0;
        for (int k = 0; k < len[i]; k++) {
            char c = v[pos[i] + k];
            if (c < '0' || c > '9') return 0;
            f[i] = f[i] * 10 + (c - '0');
        }
    }
    /* days from civil (Howard Hinnant's algorithm) */
    int y = f[0] - (f[1] <= 2);
    int era = y / 400;
    int yoe = y - era * 400;
    int mp = (f[1] + 9) % 12;
    int doy = (153 * mp + 2) / 5 + f[2] - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097 + doe - 719468;
    return (uint32_t)(days * 86400L + f[3] * 3600L + f[4] * 60L + f[5]);
}

/* Seconds since 1970 to month, day, hour and minute: ts_epoch backwards
 * (the same civil-from-days algorithm). */
static void civil(uint32_t e, int *mo, int *d, int *hh, int *mm)
{
    uint32_t rem = e % 86400u;
    *hh = (int)(rem / 3600u);
    *mm = (int)(rem % 3600u / 60u);
    long z = (long)(e / 86400u) + 719468;
    long era = z / 146097;
    long doe = z - era * 146097;
    long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *mo = (int)(mp < 10 ? mp + 3 : mp - 9);
}

/* "[14:26] " for a text written at [t], in the station's local time when it
 * knows its zone and "[14:26Z] " in UTC when it does not, with the day in
 * front when it is not the reader's today: "[10-23 14:26] ". Returns the
 * length written. */
static int date_prefix(mt_mesh_t *m, uint32_t t, uint32_t utc, char *out, int cap)
{
    bool known = false;
    int32_t off = m->ops.tz_offset ? m->ops.tz_offset(m->ops.ctx, &known) : 0;
    if (!known) off = 0;
    uint32_t lt = t + (uint32_t)off, ln = utc + (uint32_t)off;
    int mo, d, hh, mm;
    civil(lt, &mo, &d, &hh, &mm);
    if (lt / 86400u != ln / 86400u)
        return snprintf(out, (size_t)cap, "[%02d-%02d %02d:%02d%s] ", mo, d, hh, mm,
                        known ? "" : "Z");
    return snprintf(out, (size_t)cap, "[%02d:%02d%s] ", hh, mm, known ? "" : "Z");
}

/* ── Positions out (XPRS.md 9.11.5) ───────────────────────────────────── */

/* An acc: value in metres (XPRS.md 15.9: m, km, ft, mi, nmi; bare is
 * metres); 0 when it is not one. */
static uint32_t acc_metres(const char *v, int n)
{
    uint32_t whole = 0, frac = 0, fdiv = 1;
    int i = 0;
    while (i < n && v[i] >= '0' && v[i] <= '9' && whole < 100000000u)
        whole = whole * 10 + (uint32_t)(v[i++] - '0');
    if (i < n && v[i] == '.') {
        i++;
        while (i < n && v[i] >= '0' && v[i] <= '9' && fdiv < 1000) {
            frac = frac * 10 + (uint32_t)(v[i++] - '0');
            fdiv *= 10;
        }
        while (i < n && v[i] >= '0' && v[i] <= '9') i++;
    }
    const char *u = v + i;
    int un = n - i;
    uint32_t mul = 1000, div = 1000;            /* metres, in thousandths */
    if (un == 2 && !memcmp(u, "km", 2)) mul = 1000000;
    else if (un == 2 && !memcmp(u, "ft", 2)) mul = 305;
    else if (un == 2 && !memcmp(u, "mi", 2)) mul = 1609344;
    else if (un == 3 && !memcmp(u, "nmi", 3)) mul = 1852000;
    else if (!(un == 0 || (un == 1 && u[0] == 'm'))) return 0;
    uint64_t t = (uint64_t)whole * mul + (uint64_t)frac * mul / fdiv;
    return (uint32_t)((t + div - 1) / div);
}

static void pos_clear(mt_mesh_t *m, mt_vnode_t *v)
{
    if (!v->pos_bits) return;
    v->pos_bits = 0;
    m->st.pos_cleared++;
}

/* A callsign's own position, from a packet whose signature checked out
 * (MT_XPRS_VERIFIED): only what it published itself, undirected and not
 * local; pos:- -- or a beacon or observation without pos: -- withdraws
 * it. Kept on its virtual node, which exists because the same packet was
 * offered as heard first; a callsign this bridge holds no node for is
 * nobody it would speak for. */
static void pos_take(mt_mesh_t *m, const xprs_t *p, const char *f, int fn)
{
    char bare[12];
    if (bare_upper(f, fn, bare, sizeof bare) < 3) return;
    mt_vnode_t *v = vnode_by_num(m, mt_node_of_call(bare, (int)strlen(bare)));
    if (!v || v->num == m->self) return;          /* ours: ops.self_pos */
    int n;
    if (xprs_get(p, "d", &n)) return;              /* said to one, not to all */
    if (!xprs_reach_admits(xprs_scope_reach(p), XPRS_REACH_REGIONAL)) return;
    const char *pv = xprs_get(p, "pos", &n);
    if (!pv) {
        char type[16];
        xprs_type(p, type, sizeof type);
        if (!strcmp(type, "service") || !strcmp(type, "observation"))
            pos_clear(m, v);
        return;
    }
    if (n == 1 && pv[0] == '-') {
        pos_clear(m, v);
        return;
    }
    int an;
    const char *av = xprs_get(p, "acc", &an);
    uint32_t acc = av ? acc_metres(av, an) : 0;
    int32_t la, lo;
    uint32_t b;
    if (!mt_pos_from_xprs(pv, n, acc, &la, &lo, &b)) return;
    v->lat_i = la;
    v->lon_i = lo;
    v->pos_bits = (uint8_t)b;
}

/* One Position for one of our nodes, a broadcast from that node. The id is
 * the content and the hour, so every bridge that carries the same callsign
 * airs the same frame in the same hour and the second cancels on hearing
 * the first. */
static void pos_air(mt_mesh_t *m, mt_vnode_t *v, uint32_t now)
{
    uint8_t pl[40];
    int pn = mt_position_encode(v->lat_i, v->lon_i, v->pos_bits, pl, sizeof pl);
    if (pn < 0) return;
    uint32_t utc = m->ops.utc_now ? m->ops.utc_now(m->ops.ctx) : 0;
    uint32_t key[2] = { v->num, utc ? utc / 3600u : 0x80000000u | (now / 3600000u) };
    uint32_t id = h4(m, "XPRS/mt/pos", pl, pn, key, (int)sizeof key);
    bool other = seen_has(m, v->num, id, now);    /* another bridge aired it */
    if (!other) {
        if (!bcast_take(m, now)) {
            m->st.pos_capped++;
            return;
        }
        mt_data_t d = { 0 };
        d.portnum = MT_PORT_POSITION;
        d.payload = pl;
        d.payload_len = pn;
        d.has_bitfield = true;                    /* regional: never to MQTT */
        d.bitfield = 0;
        int n = lf_frame(m, MT_BROADCAST, v->num, id, false, &d);
        if (!n) return;
        seen_add(m, v->num, id, now);
        if (!q_push(m, m->frame, n, MT_PRIO_OWN, own_delay(m), v->num, id)) return;
        m->st.pos_out++;
        mlog(m, "mt: position of %s as %08x/%08x (%u bits)", v->call,
             (unsigned)v->num, (unsigned)id, (unsigned)v->pos_bits);
    }
    v->sent_lat = v->lat_i;
    v->sent_lon = v->lon_i;
    v->sent_bits = v->pos_bits;
    v->pos_sent_ms = now ? now : 1;
}

/* Now and then: our own position from the station, then at most one
 * Position aired per look -- ours, or that of a callsign whose words went
 * onto Meshtastic here within the hour -- when it is new, changed, or
 * an hour old. A node says who it is (NodeInfo) before where it is. */
static void pos_look(mt_mesh_t *m, uint32_t now)
{
    if (m->pos_look_ms && since(now, m->pos_look_ms) < (int32_t)MT_POS_LOOK_MS) return;
    m->pos_look_ms = now ? now : 1;
    if (since(now, m->boot_ms) < (int32_t)MT_MIRROR_SETTLE_MS) return;
    mt_vnode_t *own = vnode_by_num(m, m->self);
    if (own && m->ops.self_pos) {
        char pv[64];
        uint32_t acc = 0;
        int32_t la, lo;
        uint32_t b;
        if (m->ops.self_pos(m->ops.ctx, pv, (int)sizeof pv, &acc) &&
            mt_pos_from_xprs(pv, (int)strlen(pv), acc, &la, &lo, &b)) {
            own->lat_i = la;
            own->lon_i = lo;
            own->pos_bits = (uint8_t)b;
        } else {
            pos_clear(m, own);
        }
    }
    uint32_t utc = m->ops.utc_now ? m->ops.utc_now(m->ops.ctx) : 0;
    int32_t every = (int32_t)((uint32_t)m->cfg.pos_min * 60000u);
    for (int i = 0; i < MT_VNODES; i++) {
        mt_vnode_t *v = &m->vnodes[i];
        if (!v->seen_ms || !v->pos_bits || !v->announced_ms) continue;
        if (v->num != m->self &&
            (!utc || !v->crossed_ms || since(now, v->crossed_ms) >= (int32_t)MT_POS_ACTIVE_MS))
            continue;
        bool changed = !v->pos_sent_ms || v->sent_lat != v->lat_i ||
                       v->sent_lon != v->lon_i || v->sent_bits != v->pos_bits;
        if (v->pos_sent_ms &&
            since(now, v->pos_sent_ms) < (changed ? (int32_t)MT_POS_GAP_MS : every))
            continue;
        pos_air(m, v, now);
        return;
    }
}

bool mt_mesh_mqtt_offer(mt_mesh_t *m, const char *wire, int len,
                        bool first_hand)
{
    if (!m || !m->cfg.mqtt || !wire || len <= 0 || len > XPRS_MAX_WIRE)
        return false;
    xprs_t *p = &m->xp;
    if (!xprs_parse(wire, len, p)) return false;
    const char *f;
    int fn, vn;
    if (!get(p, "f", &f, &fn)) return false;
    uint32_t mtnode;
    /* What came from the mesh never goes back to it. */
    if (mt_node_of_mtcall(f, fn, &mtnode) || xprs_get(p, "zmid", &vn) ||
        (first_hand && xprs_via_count(p) > 0)) {
        m->st.mqtt_skipped++;
        return false;
    }
    char type[16];
    xprs_type(p, type, sizeof type);
    static const char *const wanted[] = {
        "message", "receipt", "reaction", "command", "result",
    };
    bool want = false;
    for (size_t i = 0; i < sizeof wanted / sizeof wanted[0]; i++)
        if (strcmp(type, wanted[i]) == 0) want = true;
    /* Only what may cross the internet: the Local and Regional rooms never
     * do (XPRS.md 9.11), whichever way they would go. */
    if (!want || !xprs_reach_admits(xprs_scope_reach(p), XPRS_REACH_GLOBAL) ||
        len > MT_MQTT_ONE_FRAME ||
        (m->ops.uplink && m->ops.uplink(m->ops.ctx))) {
        m->st.mqtt_skipped++;
        return false;
    }
    uint32_t now = m->ops.now_ms();
    if (!m->mqtt_hour_ms || since(now, m->mqtt_hour_ms) >= 3600000) {
        m->mqtt_hour_ms = now ? now : 1;
        m->mqtt_count = 0;
    }
    if (m->mqtt_count >= MT_MQTT_PER_HOUR) {
        if (m->st.mqtt_capped++ % 10 == 0)
            mlog(m, "mt: MQTT copy refused, %d this hour already (%lu so far)",
                 MT_MQTT_PER_HOUR, (unsigned long)m->st.mqtt_capped);
        return false;
    }
    mt_hdr_t h;
    int n = mt_xprs_mqtt_frame(wire, len, m->self, m->lf_hash, m->frame, &h);
    if (!n) {
        m->st.mqtt_skipped++;
        return false;
    }
    /* Once per packet, however often it is offered (a courier's repeats). */
    if (seen_has(m, h.from, h.id, now)) return false;
    seen_add(m, h.from, h.id, now);
    if (!q_push(m, m->frame, n, MT_PRIO_OWN, own_delay(m), h.from, h.id))
        return false;
    m->mqtt_count++;
    m->st.mqtt_out++;
    mlog(m, "mt: MQTT copy of a %s from %.*s to the inbox (%u this hour)",
         type, fn, f, (unsigned)m->mqtt_count);
    return true;
}

void mt_mesh_on_xprs(mt_mesh_t *m, const char *wire, int len, int origin)
{
    if (!m || !wire || len <= 0 || len > XPRS_MAX_WIRE) return;
    xprs_t *p = &m->xp;
    if (!xprs_parse(wire, len, p)) return;
    const char *f;
    int fn, vn;
    if (!get(p, "f", &f, &fn)) return;
    uint32_t mtnode;
    /* What came from the mesh never goes back to it, whoever translated it. */
    if (mt_node_of_mtcall(f, fn, &mtnode) || xprs_get(p, "zmid", &vn)) return;
    if (!xprs_is_station(f, fn)) return;
    if (origin == MT_XPRS_VERIFIED) {
        if (m->cfg.bridge) pos_take(m, p, f, fn);
        return;
    }

    uint32_t now = m->ops.now_ms();
    mt_vnode_t *sv = vnode_learn(m, f, fn, now);
    if (!sv || !m->cfg.bridge) return;

    char type[16];
    xprs_type(p, type, sizeof type);
    bool msg = strcmp(type, "message") == 0;
    bool react = strcmp(type, "reaction") == 0;
    if (!msg && !react) return;

    /* Heard traffic crosses only under a clock, and not in the first moments
     * after boot. The bearers keep old packets moving (echo carousels, the
     * archive's replays, BLE digipeats), and a bridge with no clock cannot
     * tell them from news; what it aired would then reach every Meshtastic
     * reader dated as the moment it arrived. The station's own user's words
     * go regardless: a person is waiting, and what they just typed is new. */
    uint32_t utc = m->ops.utc_now ? m->ops.utc_now(m->ops.ctx) : 0;
    if (origin != MT_XPRS_OWN) {
        if (!utc) {
            if (m->st.no_clock++ % 50 == 0)
                mlog(m, "mt: no clock -- heard traffic is not mirrored (%lu so far)",
                     (unsigned long)m->st.no_clock);
            return;
        }
        if (since(now, m->boot_ms) < (int32_t)MT_MIRROR_SETTLE_MS) {
            m->st.settling++;
            return;
        }
    }

    const char *dv;
    int dn = 0;
    uint32_t to = MT_BROADCAST;
    if (get(p, "d", &dv, &dn)) {
        if (!mt_node_of_mtcall(dv, dn, &to)) return;   /* XPRS-only address */
        /* A DM goes onto this radio only for a node this bridge has heard
         * on it (since boot, or its key, learned here and kept), or when
         * one of this station's own users handed it over. A reply sent
         * from far away reaches every bridge on the internet; without this
         * each of them would air it, and ask for the key of a node that is
         * nowhere near, on a channel it shares with everybody. The bridge
         * that hears the node is the one that delivers. */
        if (origin != MT_XPRS_OWN && !node_get(m, to, false) && !key_of(m, to)) {
            m->st.dm_not_here++;
            return;
        }
    }
    char xid[XPRS_ID_LEN];
    xprs_id(p, xid);
    /* Heard again (an echo, a digipeat, a history replay): it is on the
     * mesh already, or waiting to be. */
    if (idmap_mesh(m, xid, (int)strlen(xid))) return;
    /* Or old news, which after a restart this bridge cannot tell from new. */
    const char *tv;
    int tn2;
    uint32_t written = 0;             /* the sender's ts:, when it has one */
    if (get(p, "ts", &tv, &tn2)) written = ts_epoch(tv, tn2);
    if (utc && written && utc > written) {
        uint32_t fresh = to == MT_BROADCAST ? MT_BCAST_FRESH_S : MT_DM_FRESH_S;
        if (utc - written > fresh) {
            if (m->st.stale++ % 50 == 0)
                mlog(m, "mt: %s is %lu s old -- not mirrored (%lu so far)", xid,
                     (unsigned long)(utc - written), (unsigned long)m->st.stale);
            return;
        }
    }

    if (xprs_get(p, "x", &vn)) {
        /* A sealed body cannot cross: Meshtastic cannot open section 6.2's
         * cipher, and a bridge that could would be reading the mail. Said
         * out loud only to the station that handed it to us. */
        if (to != MT_BROADCAST && origin == MT_XPRS_OWN) {
            char ts[40];
            int tn = stamp(m, ts, sizeof ts);
            xprs_t *b = &m->xb;
            xprs_init(b);
            xprs_put(b, "t", "receipt");
            xprs_put(b, "f", m->call);
            xprs_put(b, "d", sv->call);
            if (tn) xprs_put_fields(b, ts);
            xprs_put(b, "r", xid);
            xprs_put(b, "s", "no");
            xprs_put(b, "m", "sealed, Meshtastic cannot open it");
            int wl = xprs_encode(b, m->wire, XPRS_MAX_WIRE + 1);
            if (wl > 0) deliver(m, m->wire, wl, true);
        }
        return;
    }
    /* XPRS.md 9.11.3/9.11.5: this network's public channel is a regional
     * bearer that it shares with everybody in the valley, so it gets the
     * Regional room and nothing wider. A global packet is the conversation
     * that travels the internet, and does not belong on one valley's air;
     * a local one does not go on a radio band; a scope word this station
     * does not know is a reason not to relay. A direct message is for one
     * node this bridge hears, wherever its author stood: it crosses unless
     * it was local. */
    xprs_reach_t reach = xprs_scope_reach(p);
    if (to == MT_BROADCAST) {
        if (reach != XPRS_REACH_REGIONAL) {
            m->st.not_regional++;
            return;
        }
    } else if (!xprs_reach_admits(reach, XPRS_REACH_REGIONAL)) {
        return;
    }

    mt_data_t d = { 0 };
    d.portnum = MT_PORT_TEXT;
    /* A broadcast is never marked fit for MQTT: regional never reaches the
     * internet (9.11.1), and Meshtastic's uplinking nodes honour the bit. A
     * direct message that was global may go wherever its recipient is. */
    d.has_bitfield = true;
    d.bitfield = (to != MT_BROADCAST && reach == XPRS_REACH_GLOBAL)
                 ? MT_BITFIELD_OK_TO_MQTT : 0;
    const char *rv;
    int rn;
    bool answers = get(p, "r", &rv, &rn);
    if (answers) d.reply_id = idmap_mesh(m, rv, rn);

    if (react) {
        const char *av;
        int an;
        if (!get(p, "add", &av, &an) || an != 4 || memcmp(av, "like", 4) ||
            !d.reply_id)
            return;
        static const uint8_t thumb[] = { 0xF0, 0x9F, 0x91, 0x8D };
        d.payload = thumb;
        d.payload_len = 4;
        d.emoji = 1;
    } else {
        const char *mv;
        int mn;
        if (!get(p, "m", &mv, &mn)) return;
        /* A Meshtastic frame has no field for when a text was written, so
         * its reader sees the moment it reached their radio. A text that
         * travelled -- carried, relayed from far -- says its own time
         * first, so that "see you at the quay" is not read two hours late
         * as news. */
        int pl = 0;
        if (utc && written && utc > written && utc - written > MT_DATE_AGE_S) {
            pl = date_prefix(m, written, utc, m->payload, sizeof m->payload);
            m->st.dated++;
        }
        if (mn > MT_TEXT_MAX - pl) mn = MT_TEXT_MAX - pl;
        if (pl > 0) {
            memcpy(m->payload + pl, mv, (size_t)mn);
            d.payload = (const uint8_t *)m->payload;
            d.payload_len = pl + mn;
        } else {
            d.payload = (const uint8_t *)mv;
            d.payload_len = mn;
        }
    }

    if (to == MT_BROADCAST) {
        if (sender_spent(sv, now)) {
            m->st.sender_capped++;
            return;
        }
        if (!bcast_take(m, now)) {
            m->st.bcast_capped++;
            return;
        }
        sender_note(sv, now);
    }

    int tl = xprs_signed_text(p, m->text, sizeof m->text);
    if (tl < 0) return;
    uint32_t id = h4(m, "XPRS/mt/text", m->text, tl, NULL, 0);
    if (seen_has(m, sv->num, id, now)) return;   /* another bridge did it */

    sv->announce_due = true;             /* nodeinfo_if_stale, on the tick */
    sv->crossed_ms = now ? now : 1;      /* its position may follow (pos_look) */
    idmap_put(m, id, xid);
    m->st.text_out++;
    if (answers && !d.reply_id && m->st.reply_unmapped++ % 20 == 0)
        mlog(m, "mt: %s answers %.*s, not in the id map: aired as words "
             "(%lu so far)", xid, rn, rv, (unsigned long)m->st.reply_unmapped);
    mlog(m, "mt: %s %s -> %08x as %08x/%08x (%s)", react ? "like" : "text",
         xid, (unsigned)to, (unsigned)sv->num, (unsigned)id, sv->call);

    if (to == MT_BROADCAST) {
        int n = lf_frame(m, to, sv->num, id, false, &d);
        if (!n) return;
        seen_add(m, sv->num, id, now);
        q_push(m, m->frame, n, MT_PRIO_OWN, own_delay(m), sv->num, id);
        return;
    }
    /* A DM: sealed to the recipient's key (mt_pki), watched for its ack,
     * which becomes the gateway receipt. */
    mt_pending_t *slot = NULL;
    for (int i = 0; i < MT_PENDING; i++) {
        mt_pending_t *c = &m->pend[i];
        if (!c->used) { slot = c; break; }
        if (!slot || since(slot->created_ms, c->created_ms) > 0) slot = c;
    }
    memset(slot, 0, sizeof *slot);
    int dl = mt_data_encode(&d, slot->data, (int)sizeof slot->data);
    if (dl < 0) return;
    slot->used = true;
    slot->dlen = (uint8_t)dl;
    slot->to = to;
    slot->from = sv->num;
    slot->id = id;
    slot->created_ms = now ? now : 1;
    snprintf(slot->sender, sizeof slot->sender, "%s", sv->call);
    snprintf(slot->xid, sizeof slot->xid, "%s", xid);
    seen_add(m, sv->num, id, now);
    slot->due = true;                    /* pend_air, on the tick */
}

/* ── The clock ────────────────────────────────────────────────────────── */

void mt_mesh_tick(mt_mesh_t *m, uint32_t now)
{
    if (!m) return;

    /* Our own node says who it is, soon after boot and then on the period;
     * a node about to speak for an XPRS callsign says who it is first. */
    mt_vnode_t *own = vnode_by_num(m, m->self);
    if (own && since(now, m->boot_ms) > 20000) nodeinfo_if_stale(m, own);
    for (int i = 0; i < MT_VNODES; i++) {
        mt_vnode_t *v = &m->vnodes[i];
        if (!v->announce_due) continue;
        v->announce_due = false;
        nodeinfo_if_stale(m, v);
    }
    for (int i = 0; i < MT_PENDING; i++) {
        mt_pending_t *p = &m->pend[i];
        if (!p->used || !p->due) continue;
        p->due = false;
        pend_air(m, p);
    }
    if (m->cfg.bridge) pos_look(m, now);

    if (m->vnodes_dirty && m->ops.vnodes_save &&
        (!m->vnodes_saved_ms || since(now, m->vnodes_saved_ms) > 60000)) {
        m->vnodes_dirty = false;
        m->vnodes_saved_ms = now ? now : 1;
        char calls[MT_VNODES][MT_CALL_LEN];
        int n = 0;
        memset(calls, 0, sizeof calls);
        for (int i = 0; i < MT_VNODES; i++)
            if (m->vnodes[i].seen_ms && m->vnodes[i].keep &&
                m->vnodes[i].num != m->self)
                memcpy(calls[n++], m->vnodes[i].call, MT_CALL_LEN);
        m->ops.vnodes_save(m->ops.ctx, calls, n * MT_CALL_LEN);
    }

    /* The keys are 1.2 KB of NVS, and a busy mesh teaches a new one nearly
     * every minute: saved once a minute, they rewrote the whole 24 KB NVS
     * about every quarter hour, and the T-Deck X3SEP2 ended in a boot loop
     * on an NVS with no page left to collect into (2026-12-01). Half an hour
     * of keys lost to a power pull is a NodeInfo away from coming back. */
#define MT_KEYS_SAVE_MS (30u * 60u * 1000u)
    if (m->keys_dirty && m->ops.keys_save &&
        (!m->keys_saved_ms || since(now, m->keys_saved_ms) > (int32_t)MT_KEYS_SAVE_MS)) {
        m->keys_dirty = false;
        m->keys_saved_ms = now ? now : 1;
        m->ops.keys_save(m->ops.ctx, m->keys, (int)sizeof m->keys);
    }

    /* DMs waiting for their ack. */
    for (int i = 0; i < MT_PENDING; i++) {
        mt_pending_t *p = &m->pend[i];
        if (!p->used) continue;
        if (since(now, p->created_ms) > (int32_t)MT_DM_PARK_MS) {
            p->used = false;
            continue;
        }
        if (!p->aired || p->tries >= MT_DM_TRIES) continue;
        if (since(now, p->sent_ms) < (int32_t)MT_DM_RETRY_MS) continue;
        bool queued = false;
        for (int k = 0; k < MT_TXQ; k++)
            if (m->q[k].used && m->q[k].from == p->from && m->q[k].id == p->id)
                queued = true;
        if (!queued) {
            p->sent_ms = now;            /* the next try's clock starts now */
            pend_air(m, p);
        }
    }

    /* One frame per tick: the one most worth sending among those due. */
    int best = -1;
    for (int i = 0; i < MT_TXQ; i++) {
        mt_txq_t *c = &m->q[i];
        if (!c->used) continue;
        uint32_t stale = c->prio == MT_PRIO_RELAY ? MT_RELAY_STALE_MS
                                                  : MT_OWN_STALE_MS;
        if (since(now, c->queued_ms) > (int32_t)stale) {
            c->used = false;
            m->st.dropped++;
            continue;
        }
        if (since(now, c->due_ms) < 0) continue;
        if (best < 0 || c->prio > m->q[best].prio ||
            (c->prio == m->q[best].prio && since(m->q[best].due_ms, c->due_ms) > 0))
            best = i;
    }
    if (best < 0) return;
    mt_txq_t *c = &m->q[best];
    if (!m->ops.air(m->ops.ctx, c->frame, c->len, c->prio)) {
        /* Busy channel or spent budget: try again a little later. */
        c->due_ms = now + mt_mesh_slot_ms() * (1u + m->ops.random() % 8u);
        return;
    }
    c->used = false;
    for (int i = 0; i < MT_PENDING; i++) {
        mt_pending_t *p = &m->pend[i];
        if (p->used && p->from == c->from && p->id == c->id) {
            p->aired = true;
            p->tries++;
            p->sent_ms = now;
        }
    }
}

void mt_mesh_set_nick(mt_mesh_t *m, const char *nick)
{
    if (!m) return;
    snprintf(m->nick, sizeof m->nick, "%s", nick ? nick : "");
    mt_vnode_t *own = vnode_by_num(m, m->self);
    if (own) own->announced_ms = 0;
}

int mt_mesh_node(const mt_mesh_t *m, int i, const mt_node_t **out)
{
    int n = 0;
    for (int k = 0; k < MT_NODES; k++) {
        if (!m->nodes[k].heard_ms || m->nodes[k].xprs) continue;
        if (n == i && out) *out = &m->nodes[k];
        n++;
    }
    return n;
}

/* See mt_mesh.h. Three reasons to stay, in the order they cost most:
 * a frame already due to go, a direct message still inside its retry
 * budget, and an exchange that was live a moment ago. */
bool mt_mesh_busy(const mt_mesh_t *m, uint32_t now_ms, uint32_t recent_ms)
{
    if (!m) return false;
    for (int i = 0; i < MT_TXQ; i++)
        if (m->q[i].used && (int32_t)(now_ms - m->q[i].due_ms) >= -1000)
            return true;
    for (int i = 0; i < MT_PENDING; i++) {
        const mt_pending_t *p = &m->pend[i];
        if (!p->used) continue;
        if (!p->aired || p->tries < MT_DM_TRIES) return true;
    }
    if (m->last_dm_ms && (uint32_t)(now_ms - m->last_dm_ms) < recent_ms)
        return true;
    return false;
}

void mt_mesh_init(mt_mesh_t *m, const mt_mesh_ops_t *ops,
                  const mt_mesh_cfg_t *cfg, const char *own_call,
                  const char *own_nick)
{
    memset(m, 0, sizeof *m);
    m->ops = *ops;
    m->cfg = *cfg;
    if (!m->cfg.nodeinfo_min) m->cfg.nodeinfo_min = 180;
    if (!m->cfg.pos_min) m->cfg.pos_min = MT_POS_EVERY_MIN;
    bare_upper(own_call, (int)strlen(own_call), m->call, sizeof m->call);
    snprintf(m->nick, sizeof m->nick, "%s", own_nick ? own_nick : "");
    m->self = mt_node_of_call(m->call, (int)strlen(m->call));
    m->lf_hash = mt_longfast_hash();
    m->boot_ms = m->ops.now_ms();
    vnode_learn(m, m->call, (int)strlen(m->call), m->boot_ms);
    if (m->ops.keys_load) {
        int n = m->ops.keys_load(m->ops.ctx, m->keys, (int)sizeof m->keys);
        int got = n > 0 ? n / (int)sizeof(mt_keyrec_t) : 0;
        if (got > MT_KEYS) got = MT_KEYS;
        for (int i = got; i < MT_KEYS; i++) memset(&m->keys[i], 0, sizeof m->keys[i]);
        m->keys_pos = got % MT_KEYS;
        if (got) mlog(m, "mt: %d Meshtastic key(s) remembered", got);
    }
    if (m->ops.vnodes_load) {
        char calls[MT_VNODES][MT_CALL_LEN];
        int n = m->ops.vnodes_load(m->ops.ctx, calls, (int)sizeof calls);
        int got = n > 0 ? n / MT_CALL_LEN : 0, kept = 0;
        for (int i = 0; i < got && i < MT_VNODES; i++) {
            calls[i][MT_CALL_LEN - 1] = 0;
            /* Heard "long ago", announced before: found by a DM to it. */
            mt_vnode_t *v = vnode_learn(m, calls[i], (int)strlen(calls[i]), 1);
            if (v) {
                v->keep = true;
                kept++;
            }
        }
        m->vnodes_dirty = false;
        if (kept) mlog(m, "mt: speaking for %d XPRS callsign(s) again", kept);
    }
}
