/* fwz -- firmware images kept compressed on an nRF52 station.
 *
 * A zlib stream (RFC 1950/1951) with a window of at most 4 KB (CMF 0x48):
 * what the publisher makes with zlib level 9, wbits 12, for the incoming
 * image, and what fwz_deflate() makes on the station for the rollback copy.
 * Decoded by fwz_inflate.inc, whose RAM copy writes the image over the
 * running one at install (common/xprs_nrf52/update.cpp,
 * docs/update-carriers.md 2.1). Platform-free; host test test_fwz_host.sh. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* True when [p] opens a zlib stream fwz can decode (deflate, window <= 4 KB,
 * header check). A raw nRF52 image opens with its stack pointer, 0x20..., so
 * the two cannot be confused. */
bool fwz_is_stream(const uint8_t *p, uint32_t len);

/* Decode [in] without keeping the output: the length it inflates to, or -1
 * when it is not a whole, well-formed stream whose Adler-32 matches, or it
 * would exceed [out_max]. [first8] gets the first 8 output bytes (the vector
 * table's stack pointer and reset handler) when not NULL. Needs 4 KB of heap
 * for the window. */
int32_t fwz_check(const uint8_t *in, uint32_t in_len, uint32_t out_max, uint8_t first8[8]);

/* Compress [src, src+n) into a zlib stream, handed out a page at a time:
 * [sink](ctx, offset, bytes, len) returns false to stop. The pages are
 * [page] bytes, the last one short (at a multiple of [page] from the start:
 * a flash sink erases a page per call). Returns the stream's length, or -1
 * (no memory, or the sink refused, e.g. it would not fit). Fixed Huffman
 * codes, a 4 KB window, hash chains; FWZ_DEFLATE_HEAP + [page] bytes of
 * heap while it runs. */
#define FWZ_DEFLATE_HEAP (4u * 4096u + 2u * 4096u)
typedef bool (*fwz_sink_t)(void *ctx, uint32_t off, const uint8_t *bytes, uint32_t len);
int32_t fwz_deflate(const uint8_t *src, uint32_t n, uint32_t page, fwz_sink_t sink, void *ctx);

#ifdef __cplusplus
}
#endif
