/* Host test for fwz: the station's deflate and both inflate instances,
 * against Python's zlib (test_fwz_host.sh makes the reference streams).
 *   test_fwz <raw> <publisher stream> <device stream out> */
#include "fwz.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *slurp(const char *p, uint32_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); long l = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(l ? l : 1);
    if (fread(b, 1, l, f) != (size_t)l) exit(2);
    fclose(f); *n = (uint32_t)l; return b;
}

/* The install's instance, here writing into an array and reading its own
 * output back, exactly as the RAM copy reads the flash it has written. */
static uint8_t *s_out;
#define FWZ_NAME fwz_inflate_into
#define FWZ_ATTR
#define FWZ_PUT(pos, b) (s_out[(pos)] = (b))
#define FWZ_BACK(pos, dist) (s_out[(pos) - (dist)])
#include "fwz_inflate.inc"

static uint8_t *s_dev; static uint32_t s_devlen, s_cap;
static bool sink(void *c, uint32_t off, const uint8_t *b, uint32_t len)
{
    (void)c;
    if (off != s_devlen || off + len > s_cap) return false;
    memcpy(s_dev + off, b, len); s_devlen += len; return true;
}

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char **argv)
{
    (void)argc;
    uint32_t rn, pn;
    uint8_t *raw = slurp(argv[1], &rn), *pub = slurp(argv[2], &pn);
    /* The publisher's stream: checked, then inflated whole. */
    uint8_t first8[8];
    int32_t n = fwz_check(pub, pn, rn + 16, first8);
    CHECK(n == (int32_t)rn, "check of the publisher stream: %d, want %u", n, rn);
    CHECK(n < 0 || rn < 8 || !memcmp(first8, raw, 8), "first8");
    if (rn > 0) CHECK(fwz_check(pub, pn, rn - 1, NULL) < 0, "out_max is enforced");
    if (pn > 10) {
        uint8_t *bad = malloc(pn); memcpy(bad, pub, pn); bad[pn - 1] ^= 1;
        CHECK(fwz_check(bad, pn, rn + 16, NULL) < 0, "a wrong Adler-32 is refused");
        CHECK(fwz_check(pub, pn - 5, rn + 16, NULL) < 0, "a cut stream is refused");
        free(bad);
    }
    s_out = malloc(rn + 16);
    uint32_t used = 0;
    int32_t m = fwz_inflate_into(pub, pn, rn + 16, &used);
    CHECK(m == (int32_t)rn && !memcmp(s_out, raw, rn), "the install instance rebuilds the image");
    /* The station's own stream. */
    s_cap = rn + rn / 8 + 64; s_dev = malloc(s_cap); s_devlen = 0;
    int32_t d = fwz_deflate(raw, rn, 4096, sink, NULL);
    CHECK(d == (int32_t)s_devlen && d > 0, "deflate: %d (%u)", d, s_devlen);
    CHECK(fwz_check(s_dev, s_devlen, rn + 16, NULL) == (int32_t)rn, "the station's stream checks");
    memset(s_out, 0, rn + 16);
    m = fwz_inflate_into(s_dev, s_devlen, rn + 16, &used);
    CHECK(m == (int32_t)rn && !memcmp(s_out, raw, rn), "and inflates back to the image");
    /* A sink that refuses (it would not fit) ends the deflate with -1. */
    if (rn > 20000) {
        s_cap = s_devlen / 2; s_devlen = 0;
        CHECK(fwz_deflate(raw, rn, 4096, sink, NULL) < 0, "a full sink stops it");
    }
    s_cap = rn + rn / 8 + 64; s_devlen = 0;
    fwz_deflate(raw, rn, 4096, sink, NULL);
    FILE *f = fopen(argv[3], "wb"); fwrite(s_dev, 1, s_devlen, f); fclose(f);
    printf("%s: %u bytes, publisher %u (%.3f), station %u (%.3f)\n", strrchr(argv[1], '/') + 1, rn, pn,
           rn ? (double)pn / rn : 0, s_devlen, rn ? (double)s_devlen / rn : 0);
    return fails ? 1 : 0;
}
