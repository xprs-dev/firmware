/*
 * test_detools_host -- the vendored detools applies a real patch, made by
 * the Python detools the publisher uses (test/mkfix.py, then
 *   detools create_patch -c heatshrink -t sequential from.bin to.bin to_from.patch),
 * fed in 240-byte pieces as XBLOB-L blocks arrive, from a "flash" source to a
 * "flash" output -- the way a station applies a delta
 * (firmware/docs/update-carriers.md 2.5). The images are regenerated here
 * with the same generator mkfix.py uses, so only the patch is a fixture.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "detools.h"

#define N_FROM 150000

static uint8_t g_from[N_FROM];
static uint8_t g_to[200000];
static size_t  g_to_len;
static uint8_t g_out[200000];
static size_t  g_out_len;
static size_t  g_from_pos;

static void img(uint32_t seed, uint8_t *out, size_t n)
{
    uint32_t x = seed;
    for (size_t i = 0; i < n; i++) {
        x = x * 1103515245u + 12345u;
        out[i] = ((i / 64) % 3) ? (uint8_t)((x >> 16) & 0x3f) : (uint8_t)(i & 0xff);
    }
}

/* The same edits as mkfix.py. */
static void make_to(void)
{
    static const char ins[] = "XPRS new code ";
    size_t o = 0;
    memcpy(g_to, g_from, 1000); o = 1000;
    for (int k = 0; k < 40; k++) { memcpy(g_to + o, ins, 14); o += 14; }
    memcpy(g_to + o, g_from + 1000, N_FROM - 1000); o += N_FROM - 1000;
    for (size_t i = 50000; i < 50400; i++) g_to[i] ^= 0x5a;
    memmove(g_to + 120000, g_to + 121000, o - 121000); o -= 1000;
    static const char tail[] = "tail of the new image";
    memcpy(g_to + o, tail, sizeof tail - 1); o += sizeof tail - 1;
    g_to_len = o;
}

static int from_read(void *arg, uint8_t *buf, size_t size)
{
    (void)arg;
    if (g_from_pos + size > N_FROM) return -1;
    memcpy(buf, g_from + g_from_pos, size);
    g_from_pos += size;
    return 0;
}
static int from_seek(void *arg, int offset)
{
    (void)arg;
    long p = (long)g_from_pos + offset;
    if (p < 0 || p > N_FROM) return -1;
    g_from_pos = (size_t)p;
    return 0;
}
static int to_write(void *arg, const uint8_t *buf, size_t size)
{
    (void)arg;
    if (g_out_len + size > sizeof g_out) return -1;
    memcpy(g_out + g_out_len, buf, size);
    g_out_len += size;
    return 0;
}

static int apply(const uint8_t *patch, size_t plen)
{
    struct detools_apply_patch_t ap;
    g_from_pos = 0; g_out_len = 0;
    int r = detools_apply_patch_init(&ap, from_read, from_seek, plen, to_write, NULL);
    if (r != DETOOLS_OK) return r;
    for (size_t off = 0; off < plen; off += 240) {
        size_t n = plen - off < 240 ? plen - off : 240;
        r = detools_apply_patch_process(&ap, patch + off, n);
        if (r < 0) return r;
    }
    r = detools_apply_patch_finalize(&ap);
    return r < 0 ? r : 0;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "test/to_from.patch";
    FILE *f = fopen(path, "rb");
    if (!f) { printf("no fixture %s\n", path); return 1; }
    static uint8_t patch[16384];
    size_t plen = fread(patch, 1, sizeof patch, f);
    fclose(f);
    int fails = 0;
    printf("xprs_detools host tests (apply state %zu bytes)\n", sizeof(struct detools_apply_patch_t));

    img(1, g_from, N_FROM);
    make_to();

    int r = apply(patch, plen);
    printf("  %-34s ", "patch applies, output = new image");
    if (r == 0 && g_out_len == g_to_len && memcmp(g_out, g_to, g_to_len) == 0) printf("ok\n");
    else { printf("FAIL (r=%d len %zu want %zu)\n", r, g_out_len, g_to_len); fails++; }

    /* Against the wrong base the patch still "applies" (detools has no idea
     * what it was made against): the output is wrong, and the station's sha
     * check and the manifest's base_sha are what catch it. */
    g_from[70000] ^= 0xFF;
    r = apply(patch, plen);
    printf("  %-34s ", "wrong base -> different output");
    if (r != 0 || g_out_len != g_to_len || memcmp(g_out, g_to, g_to_len) != 0) printf("ok\n");
    else { printf("FAIL (wrong base produced the new image)\n"); fails++; }
    g_from[70000] ^= 0xFF;

    r = apply(patch, plen - 100);
    printf("  %-34s ", "truncated patch is an error");
    if (r != 0 || g_out_len != g_to_len) printf("ok\n");
    else { printf("FAIL\n"); fails++; }

    printf("%s (%d failing)\n", fails ? "FAILED" : "all passed", fails);
    return fails ? 1 : 0;
}
