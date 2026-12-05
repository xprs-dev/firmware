/* fwz_inflate.inc -- one zlib/deflate decoder, stamped out where it is needed.
 *
 * The install has to inflate an image INTO the region the CPU runs from, so
 * that instance lives in RAM (section .data) and may touch nothing in flash:
 * no library calls, no constant tables (.rodata is flash), no switch jump
 * tables, every helper inlined into the one function. The same body,
 * compiled as ordinary code, is the check that runs before anything is
 * erased. Include it with these defined:
 *
 *   FWZ_NAME             the function's name
 *   FWZ_ATTR             attributes for it (a section, optimize flags) or empty
 *   FWZ_PUT(pos, b)      store output byte b at offset pos; may `goto fwz_fail`
 *   FWZ_BACK(pos, dist)  the output byte at pos - dist (dist <= 4096, <= pos)
 *
 * It defines   FWZ_ATTR static int32_t FWZ_NAME(const uint8_t *in, uint32_t in_len,
 *                                                 uint32_t out_max, uint32_t *in_used)
 * returning the output length, or -1. The two zlib header bytes are skipped,
 * not judged (fwz_check does that), and *in_used is where the Adler-32
 * trailer starts. Integer division is the M4's UDIV instruction, not a
 * library call, so `/` and `%` are safe in the RAM copy. Algorithm: Mark
 * Adler's puff.c, canonical Huffman decoded bit by bit. */

#define FWZ_CAT2(a, b) a##b
#define FWZ_CAT(a, b) FWZ_CAT2(a, b)
#define FWZ_H FWZ_CAT(FWZ_NAME, _huff)

typedef struct { int16_t count[16]; int16_t symbol[288]; } FWZ_H;

FWZ_ATTR static int32_t FWZ_NAME(const uint8_t *in, uint32_t in_len, uint32_t out_max,
                                 uint32_t *in_used)
{
    uint32_t inpos = 2, bitbuf = 0, pos = 0;
    int bitcnt = 0, last = 0;
    FWZ_H lencode, distcode;
    int16_t lengths[320], offs[16];
    uint16_t lbase[29], dbase[30];
    uint8_t lext[29], dext[30], order[19];
    int i;

    /* The tables puff keeps as constants, computed (see the header). */
    {
        uint32_t b = 3;
        for (i = 0; i < 29; i++) {
            int e = i < 8 ? 0 : (i - 4) >> 2;
            if (i == 28) { b = 258; e = 0; }
            lbase[i] = (uint16_t)b; lext[i] = (uint8_t)e;
            b += 1u << e;
        }
        b = 1;
        for (i = 0; i < 30; i++) {
            int e = i < 4 ? 0 : (i - 2) >> 1;
            dbase[i] = (uint16_t)b; dext[i] = (uint8_t)e;
            b += 1u << e;
        }
        /* 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15, five bits each */
        uint32_t w[4];
        w[0] = 0x0e804a30u; w[1] = 0x08b2a8c9u; w[2] = 0x02e1346cu; w[3] = 0x0000000fu;
        for (i = 0; i < 19; i++) order[i] = (uint8_t)((w[i / 6] >> (5 * (i % 6))) & 31u);
    }

#define FWZ_NEED(n) do {                                                   \
        while (bitcnt < (n)) {                                             \
            if (inpos >= in_len) goto fwz_fail;                            \
            bitbuf |= (uint32_t)in[inpos++] << bitcnt; bitcnt += 8;        \
        } } while (0)
#define FWZ_BITS(var, n) do {                                              \
        int fwz_n_ = (n);                                                  \
        if (fwz_n_ == 0) { (var) = 0; break; }                             \
        FWZ_NEED(fwz_n_);                                                  \
        (var) = (int)(bitbuf & ((1u << fwz_n_) - 1u));                     \
        bitbuf >>= fwz_n_; bitcnt -= fwz_n_; } while (0)
    /* Build h from lens[0..n): puff's construct(); over-subscribed fails,
     * incomplete is allowed only for a code with one symbol (fixed and
     * single-distance codes). */
#define FWZ_BUILD(h, lens, n) do {                                         \
        int fwz_l_, fwz_left_ = 1;                                         \
        for (fwz_l_ = 0; fwz_l_ < 16; fwz_l_++) (h).count[fwz_l_] = 0;     \
        for (i = 0; i < (n); i++) (h).count[(lens)[i]]++;                  \
        for (fwz_l_ = 1; fwz_l_ < 16; fwz_l_++) {                          \
            fwz_left_ <<= 1; fwz_left_ -= (h).count[fwz_l_];               \
            if (fwz_left_ < 0) goto fwz_fail;                              \
        }                                                                  \
        offs[1] = 0;                                                       \
        for (fwz_l_ = 1; fwz_l_ < 15; fwz_l_++)                            \
            offs[fwz_l_ + 1] = (int16_t)(offs[fwz_l_] + (h).count[fwz_l_]);\
        for (i = 0; i < (n); i++)                                          \
            if ((lens)[i]) (h).symbol[offs[(lens)[i]]++] = (int16_t)i;     \
    } while (0)
#define FWZ_DECODE(var, h) do {                                            \
        int fwz_code_ = 0, fwz_first_ = 0, fwz_index_ = 0, fwz_l_, fwz_b_; \
        (var) = -1;                                                        \
        for (fwz_l_ = 1; fwz_l_ < 16; fwz_l_++) {                          \
            FWZ_BITS(fwz_b_, 1);                                           \
            fwz_code_ |= fwz_b_;                                           \
            int fwz_c_ = (h).count[fwz_l_];                                \
            if (fwz_code_ - fwz_c_ < fwz_first_) {                         \
                (var) = (h).symbol[fwz_index_ + (fwz_code_ - fwz_first_)]; \
                break;                                                     \
            }                                                              \
            fwz_index_ += fwz_c_; fwz_first_ += fwz_c_;                    \
            fwz_first_ <<= 1; fwz_code_ <<= 1;                             \
        }                                                                  \
        if ((var) < 0) goto fwz_fail; } while (0)

    while (!last) {
        int type;
        FWZ_BITS(last, 1);
        FWZ_BITS(type, 2);
        if (type == 0) {                       /* stored */
            bitbuf = 0; bitcnt = 0;
            if (inpos + 4 > in_len) goto fwz_fail;
            uint32_t len = in[inpos] | ((uint32_t)in[inpos + 1] << 8);
            uint32_t nlen = in[inpos + 2] | ((uint32_t)in[inpos + 3] << 8);
            inpos += 4;
            if (len != (~nlen & 0xFFFFu) || inpos + len > in_len || pos + len > out_max) goto fwz_fail;
            while (len--) { FWZ_PUT(pos, in[inpos]); pos++; inpos++; }
            continue;
        }
        if (type == 1) {                       /* fixed codes */
            for (i = 0; i < 144; i++) lengths[i] = 8;
            for (; i < 256; i++) lengths[i] = 9;
            for (; i < 280; i++) lengths[i] = 7;
            for (; i < 288; i++) lengths[i] = 8;
            FWZ_BUILD(lencode, lengths, 288);
            for (i = 0; i < 30; i++) lengths[i] = 5;
            FWZ_BUILD(distcode, lengths, 30);
        } else if (type == 2) {                /* dynamic codes */
            int nlen, ndist, ncode, idx = 0;
            FWZ_BITS(nlen, 5); nlen += 257;
            FWZ_BITS(ndist, 5); ndist += 1;
            FWZ_BITS(ncode, 4); ncode += 4;
            if (nlen > 286 || ndist > 30) goto fwz_fail;
            for (i = 0; i < 19; i++) lengths[i] = 0;
            for (int k = 0; k < ncode; k++) { int v; FWZ_BITS(v, 3); lengths[order[k]] = (int16_t)v; }
            FWZ_BUILD(lencode, lengths, 19);
            while (idx < nlen + ndist) {
                int sym, len = 0, rep;
                FWZ_DECODE(sym, lencode);
                if (sym < 16) { lengths[idx++] = (int16_t)sym; continue; }
                if (sym == 16) {
                    if (idx == 0) goto fwz_fail;
                    len = lengths[idx - 1];
                    FWZ_BITS(rep, 2); rep += 3;
                } else if (sym == 17) { FWZ_BITS(rep, 3); rep += 3; }
                else                  { FWZ_BITS(rep, 7); rep += 11; }
                if (idx + rep > nlen + ndist) goto fwz_fail;
                while (rep--) lengths[idx++] = (int16_t)len;
            }
            if (lengths[256] == 0) goto fwz_fail;
            FWZ_BUILD(lencode, lengths, nlen);
            FWZ_BUILD(distcode, lengths + nlen, ndist);
        } else {
            goto fwz_fail;
        }
        for (;;) {                             /* the block's codes */
            int sym;
            FWZ_DECODE(sym, lencode);
            if (sym < 256) {
                if (pos >= out_max) goto fwz_fail;
                FWZ_PUT(pos, (uint8_t)sym); pos++;
                continue;
            }
            if (sym == 256) break;
            sym -= 257;
            if (sym >= 29) goto fwz_fail;
            int extra, len, dsym, dist;
            FWZ_BITS(extra, lext[sym]);
            len = lbase[sym] + extra;
            FWZ_DECODE(dsym, distcode);
            if (dsym >= 30) goto fwz_fail;
            FWZ_BITS(extra, dext[dsym]);
            dist = dbase[dsym] + extra;
            if ((uint32_t)dist > pos || dist > 4096 || pos + (uint32_t)len > out_max) goto fwz_fail;
            while (len--) { uint8_t c = FWZ_BACK(pos, (uint32_t)dist); FWZ_PUT(pos, c); pos++; }
        }
    }
    *in_used = inpos;                          /* the Adler-32 follows */
    return (int32_t)pos;
fwz_fail:
    return -1;
#undef FWZ_NEED
#undef FWZ_BITS
#undef FWZ_BUILD
#undef FWZ_DECODE
}

#undef FWZ_H
#undef FWZ_CAT
#undef FWZ_CAT2
