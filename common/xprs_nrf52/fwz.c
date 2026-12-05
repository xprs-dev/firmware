/* fwz -- see fwz.h. */
#include "fwz.h"
#include <stdlib.h>
#include <string.h>

bool fwz_is_stream(const uint8_t *p, uint32_t len)
{
    if (len < 6) return false;
    uint8_t cmf = p[0], flg = p[1];
    return (cmf & 0x0F) == 8 && (cmf >> 4) <= 4 && !(flg & 0x20) &&
           ((uint32_t)cmf * 256u + flg) % 31u == 0;
}

/* ── The check: inflate into a 4 KB ring, keep nothing ────────────────── */

static uint8_t *s_ring;
static uint32_t s_a1, s_a2, s_since;
static uint8_t  s_first8[8];

#define FWZ_NAME fwz_inflate_check
#define FWZ_ATTR
#define FWZ_PUT(pos, b) do {                                                 \
        uint8_t fwz_b = (b);                                                \
        s_ring[(pos) & 4095u] = fwz_b;                                      \
        if ((pos) < 8) s_first8[(pos)] = fwz_b;                             \
        s_a1 += fwz_b; s_a2 += s_a1;                                        \
        if (++s_since == 5552) { s_a1 %= 65521u; s_a2 %= 65521u; s_since = 0; } \
    } while (0)
#define FWZ_BACK(pos, dist) (s_ring[((pos) - (dist)) & 4095u])
#include "fwz_inflate.inc"
#undef FWZ_NAME
#undef FWZ_ATTR
#undef FWZ_PUT
#undef FWZ_BACK

int32_t fwz_check(const uint8_t *in, uint32_t in_len, uint32_t out_max, uint8_t first8[8])
{
    if (!fwz_is_stream(in, in_len)) return -1;
    s_ring = (uint8_t *)malloc(4096);
    if (!s_ring) return -1;
    s_a1 = 1; s_a2 = 0; s_since = 0;
    memset(s_first8, 0, sizeof s_first8);
    uint32_t used = 0;
    int32_t n = fwz_inflate_check(in, in_len, out_max, &used);
    free(s_ring);
    s_ring = NULL;
    if (n < 0 || used + 4 > in_len) return -1;
    s_a1 %= 65521u; s_a2 %= 65521u;
    uint32_t want = ((uint32_t)in[used] << 24) | ((uint32_t)in[used + 1] << 16) |
                    ((uint32_t)in[used + 2] << 8) | in[used + 3];
    if (((s_a2 << 16) | s_a1) != want) return -1;
    if (first8) memcpy(first8, s_first8, 8);
    return n;
}

/* ── The encoder ──────────────────────────────────────────────────────── */

#define W      4096u                /* the window; CMF says so */
#define HBITS  12
#define CHAIN  64                   /* candidates tried per position */
#define MINM   3
#define MAXM   258

typedef struct {
    uint8_t   *page;
    uint32_t   pagelen, fill, off;
    uint32_t   bits; int nbits;
    fwz_sink_t sink; void *ctx;
    bool       bad;
} out_t;

static void out_byte(out_t *o, uint8_t b)
{
    if (o->bad) return;
    o->page[o->fill++] = b;
    if (o->fill == o->pagelen) {
        if (!o->sink(o->ctx, o->off, o->page, o->fill)) o->bad = true;
        o->off += o->fill;
        o->fill = 0;
    }
}

/* LSB-first, as deflate packs everything but the Huffman codes. */
static void put_bits(out_t *o, uint32_t v, int n)
{
    o->bits |= v << o->nbits;
    o->nbits += n;
    while (o->nbits >= 8) { out_byte(o, (uint8_t)o->bits); o->bits >>= 8; o->nbits -= 8; }
}

/* A Huffman code goes in MSB first: reversed into the LSB-first stream. */
static void put_code(out_t *o, uint32_t code, int len)
{
    uint32_t r = 0;
    for (int i = 0; i < len; i++) { r = (r << 1) | (code & 1u); code >>= 1; }
    put_bits(o, r, len);
}

static void put_lit(out_t *o, unsigned sym)      /* the fixed literal/length code */
{
    if (sym < 144)      put_code(o, 0x30u + sym, 8);
    else if (sym < 256) put_code(o, 0x190u + (sym - 144u), 9);
    else if (sym < 280) put_code(o, sym - 256u, 7);
    else                put_code(o, 0xC0u + (sym - 280u), 8);
}

static void put_match(out_t *o, unsigned len, unsigned dist)
{
    unsigned b = 3, i;
    if (len == 258) put_lit(o, 285);          /* 258 has its own code */
    else {
        for (i = 0; i < 28; i++) {
            unsigned e = i < 8 ? 0 : (i - 4) >> 2;
            if (len < b + (1u << e)) { put_lit(o, 257 + i); if (e) put_bits(o, len - b, (int)e); break; }
            b += 1u << e;
        }
    }
    b = 1;
    for (i = 0; i < 30; i++) {
        unsigned e = i < 4 ? 0 : (i - 2) >> 1;
        if (dist < b + (1u << e)) { put_code(o, i, 5); if (e) put_bits(o, dist - b, (int)e); return; }
        b += 1u << e;
    }
}

static inline uint32_t hash3(const uint8_t *p)
{
    return (((uint32_t)p[0] << 8) ^ ((uint32_t)p[1] << 4) ^ p[2]) & ((1u << HBITS) - 1u);
}

int32_t fwz_deflate(const uint8_t *src, uint32_t n, uint32_t page, fwz_sink_t sink, void *ctx)
{
    out_t o;
    memset(&o, 0, sizeof o);
    o.page = (uint8_t *)malloc(page);
    uint32_t *head = (uint32_t *)malloc(sizeof(uint32_t) << HBITS);
    uint16_t *prev = (uint16_t *)malloc(sizeof(uint16_t) * W);   /* distance back, 0: none */
    if (!o.page || !head || !prev) { free(o.page); free(head); free(prev); return -1; }
    memset(head, 0, sizeof(uint32_t) << HBITS);       /* 0: none (positions are stored +1) */
    o.pagelen = page; o.sink = sink; o.ctx = ctx;

    out_byte(&o, 0x48);            /* CMF: deflate, 4 KB window */
    out_byte(&o, 0x0D);            /* FLG: (0x480D % 31) == 0, no dictionary */
    put_bits(&o, 1, 1);            /* BFINAL */
    put_bits(&o, 1, 2);            /* BTYPE 01: fixed codes */

    uint32_t a1 = 1, a2 = 0, since = 0;
    uint32_t i = 0;
    while (i < n) {
        unsigned best = 0, bdist = 0;
        if (i + MINM <= n) {
            uint32_t h = hash3(src + i);
            uint32_t c = head[h];
            unsigned maxm = n - i < MAXM ? n - i : MAXM;
            for (int tries = 0; c && tries < CHAIN; tries++) {
                uint32_t cp = c - 1;
                if (cp >= i || i - cp > W) break;
                if (src[cp + best] == src[i + best]) {
                    unsigned m = 0;
                    while (m < maxm && src[cp + m] == src[i + m]) m++;
                    if (m > best) { best = m; bdist = i - cp; if (m == maxm) break; }
                }
                uint16_t d = prev[cp & (W - 1)];
                if (!d) break;
                c -= d;
            }
        }
        unsigned take = best >= MINM ? best : 1;
        if (best >= MINM) put_match(&o, best, bdist);
        else              put_lit(&o, src[i]);
        for (unsigned k = 0; k < take; k++, i++) {
            if (i + MINM <= n) {
                uint32_t h = hash3(src + i), hd = head[h];
                prev[i & (W - 1)] = (uint16_t)(hd && i + 1 - hd <= W ? i + 1 - hd : 0);
                head[h] = i + 1;
            }
            a1 += src[i]; a2 += a1;
            if (++since == 5552) { a1 %= 65521u; a2 %= 65521u; since = 0; }
        }
    }
    put_lit(&o, 256);              /* end of block */
    if (o.nbits) put_bits(&o, 0, 8 - o.nbits);
    a1 %= 65521u; a2 %= 65521u;
    uint32_t ad = (a2 << 16) | a1;
    out_byte(&o, (uint8_t)(ad >> 24)); out_byte(&o, (uint8_t)(ad >> 16));
    out_byte(&o, (uint8_t)(ad >> 8));  out_byte(&o, (uint8_t)ad);
    if (o.fill && !o.bad && !sink(ctx, o.off, o.page, o.fill)) o.bad = true;
    int32_t total = (int32_t)(o.off + o.fill);
    free(o.page); free(head); free(prev);
    return o.bad ? -1 : total;
}
