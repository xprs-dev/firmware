/* Host test for xlease.c: who holds a callsign (XPRS.md 6.4.2). */
#include "xlease.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } \
    } while (0)

static uint8_t A[32], B[32];
static char path[64];
static const uint32_t T0 = 1797800000u;
#define DAY 86400u

static int lines(void)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int n = 0, ch;
    while ((ch = fgetc(f)) != EOF) n += ch == '\n';
    fclose(f);
    return n;
}

static int counted;
static void count_cb(const char *call, const uint8_t pub[32], uint32_t last, void *ctx)
{
    (void)call; (void)pub; (void)last; (void)ctx;
    counted++;
}

int main(void)
{
    memset(A, 0xaa, 32);
    memset(B, 0xbb, 32);
    snprintf(path, sizeof path, "/tmp/xlease_test.%d", (int)getpid());
    remove(path);
    char gave[24];
    uint8_t h[32];

    /* Leased: everything but a group. */
    CHECK(xlease_leased("CT1ABC"));
    CHECK(xlease_leased("X1QPZR"));
    CHECK(xlease_leased("x6abcd-2"));
    CHECK(!xlease_leased("X5CLUB"));
    CHECK(!xlease_leased(""));

    /* Nobody yet; the first key takes it, a second is refused. */
    CHECK(xlease_check(path, "CT1ABC", A, T0, NULL) == XLEASE_FREE);
    CHECK(xlease_claim(path, "CT1ABC", A, T0, 8, gave, sizeof gave));
    CHECK(xlease_check(path, "ct1abc-9", A, T0, NULL) == XLEASE_SAME);
    CHECK(xlease_check(path, "CT1ABC", B, T0 + DAY, h) == XLEASE_OTHER);
    CHECK(memcmp(h, A, 32) == 0);

    /* Heard again within a day: nothing written. A day later: written. */
    CHECK(!xlease_claim(path, "CT1ABC", A, T0 + 60, 8, gave, sizeof gave));
    CHECK(xlease_claim(path, "CT1ABC", A, T0 + 2 * DAY, 8, gave, sizeof gave));
    CHECK(lines() == 1);

    /* A year after it was last heard it is free, and the newcomer takes it. */
    uint32_t later = T0 + 2 * DAY + XLEASE_YEAR_S + DAY;
    CHECK(xlease_check(path, "CT1ABC", B, later, NULL) == XLEASE_FREE);
    CHECK(xlease_claim(path, "CT1ABC", B, later, 8, gave, sizeof gave));
    CHECK(xlease_check(path, "CT1ABC", A, later, NULL) == XLEASE_OTHER);

    /* No clock: nothing lapses. */
    CHECK(xlease_check(path, "CT1ABC", A, 0, NULL) == XLEASE_OTHER);

    /* One X1 per key: a new one gives up the old; an issued rides along. */
    remove(path);
    CHECK(xlease_claim(path, "X1QPZ", A, T0, 8, gave, sizeof gave));
    CHECK(xlease_claim(path, "CT1ABC", A, T0, 8, gave, sizeof gave));
    CHECK(xlease_claim(path, "X1QPZR8", A, T0 + 10, 8, gave, sizeof gave));
    CHECK(strcmp(gave, "X1QPZ") == 0);
    CHECK(xlease_check(path, "X1QPZ", B, T0, NULL) == XLEASE_FREE);
    CHECK(xlease_check(path, "CT1ABC", A, T0, NULL) == XLEASE_SAME);
    CHECK(xlease_check(path, "X1QPZR8", A, T0, NULL) == XLEASE_SAME);
    /* An X3 beside the X1 is another kind. */
    CHECK(xlease_claim(path, "X3QPZR", A, T0 + 20, 8, gave, sizeof gave));
    CHECK(gave[0] == 0);
    CHECK(xlease_check(path, "X1QPZR8", A, T0, NULL) == XLEASE_SAME);

    /* hub1 is pinned to its key and never written. */
    CHECK(xlease_check(path, "X3N5K5", A, T0, h) == XLEASE_OTHER);
    CHECK(memcmp(h, XLEASE_PRIMARY_PUB, 32) == 0);
    CHECK(xlease_check(path, "X3N5K5", XLEASE_PRIMARY_PUB, T0, NULL) == XLEASE_SAME);
    CHECK(!xlease_claim(path, "X3N5K5", A, T0, 8, gave, sizeof gave));

    /* A group is nobody's. */
    CHECK(!xlease_claim(path, "X5CLUB", A, T0, 8, gave, sizeof gave));
    CHECK(xlease_check(path, "X5CLUB", B, T0, NULL) == XLEASE_FREE);

    /* Full: the one heard longest ago goes. */
    remove(path);
    for (int i = 0; i < 4; i++) {
        char c[16];
        uint8_t k[32];
        memset(k, i + 1, 32);
        snprintf(c, sizeof c, "CT%dAAA", i);
        CHECK(xlease_claim(path, c, k, T0 + (uint32_t)i * 100, 4, gave, sizeof gave));
    }
    CHECK(lines() == 4);
    CHECK(xlease_claim(path, "CT9ZZZ", B, T0 + 1000, 4, gave, sizeof gave));
    CHECK(lines() == 4);
    uint8_t k0[32];
    memset(k0, 1, 32);
    CHECK(xlease_check(path, "CT0AAA", k0, T0 + 1000, NULL) == XLEASE_FREE);
    CHECK(xlease_check(path, "CT9ZZZ", B, T0 + 1000, NULL) == XLEASE_SAME);

    /* Every live lease, for seeding the station's table after a restart. */
    counted = 0;
    CHECK(xlease_each(path, T0 + 1000, count_cb, NULL) == 4);
    CHECK(counted == 4);
    counted = 0;
    CHECK(xlease_each(path, T0 + 1000 + XLEASE_YEAR_S + DAY, count_cb, NULL) == 0);

    /* A missing file holds nothing. */
    remove(path);
    CHECK(xlease_check(path, "CT1ABC", A, T0, NULL) == XLEASE_FREE);
    CHECK(xlease_each(path, T0, count_cb, NULL) == 0);

    remove(path);
    if (fails) { fprintf(stderr, "%d failed\n", fails); return 1; }
    printf("xlease: all passed\n");
    return 0;
}
