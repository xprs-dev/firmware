/* Host test for xz.c: ./test_xz_host.sh */
#include <stdio.h>
#include <string.h>

#include "xz.h"

static int g_checks, g_fail;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; \
    printf("  FAIL %s:%d  ", __func__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); } } while (0)

static void test_encode(void)
{
    char out[128];
    CHECK(xz_enc("Casa do Mar", out, sizeof out) == 15 &&
          strcmp(out, "Casa%20do%20Mar") == 0, "space: %s", out);
    xz_enc("a,b/c=d%e", out, sizeof out);
    CHECK(strcmp(out, "a%2Cb%2Fc%3Dd%25e") == 0, "separators: %s", out);
    xz_enc("caf\xc3\xa9", out, sizeof out);
    CHECK(strcmp(out, "caf%C3%A9") == 0, "utf-8: %s", out);
    xz_enc("fe80::1", out, sizeof out);
    CHECK(strcmp(out, "fe80::1") == 0, "colons stay: %s", out);
    CHECK(xz_enc("Casa do Mar", out, 8) == -1, "overflow not refused");

    char back[64];
    CHECK(xz_dec("Casa%20do%20Mar", 15, back, sizeof back) == 11 &&
          strcmp(back, "Casa do Mar") == 0, "decode: %s", back);
    CHECK(xz_dec("caf%c3%a9", 9, back, sizeof back) == 5 &&
          strcmp(back, "caf\xc3\xa9") == 0, "lower-case hex");
    CHECK(xz_dec("50%", 3, back, sizeof back) == 3 && strcmp(back, "50%") == 0,
          "a lone %% is kept: %s", back);
}

static void test_builder(void)
{
    char buf[200];
    xz_t z;
    xz_init(&z, buf, sizeof buf);
    xz_item(&z, "ip");
    xz_part(&z, "wifi");
    xz_part(&z, "st1");
    xz_part(&z, "192.168.1.148");
    xz_num(&z, 24);
    xz_put(&z, "wifi", "Casa do Mar");
    xz_putn(&z, "port", 80);
    int n = xz_done(&z);
    CHECK(strcmp(buf, "ip=wifi/st1/192.168.1.148/24,wifi=Casa%20do%20Mar,port=80") == 0,
          "built: %s", buf);
    CHECK(n == (int)strlen(buf), "length %d", n);
    CHECK(!z.full, "full too soon");

    /* An item that does not fit is taken back whole. */
    char small[24];
    xz_init(&z, small, sizeof small);
    xz_put(&z, "api", "1");
    xz_put(&z, "wifi", "a network name that is far too long");
    xz_put(&z, "x", "y");
    xz_done(&z);
    CHECK(strcmp(small, "api=1,x=y") == 0, "partial item left behind: %s", small);
    CHECK(z.full, "full not said");

    /* Reading the arguments of a command back. */
    char v[16];
    CHECK(xz_get("limit=500", "limit", v, sizeof v) && strcmp(v, "500") == 0, "limit");
    CHECK(xz_get("x=1,clear=others", "clear", v, sizeof v) && strcmp(v, "others") == 0,
          "clear: %s", v);
    CHECK(!xz_get("clearx=others", "clear", v, sizeof v), "prefix matched");
    CHECK(!xz_get("", "limit", v, sizeof v), "empty matched");
    CHECK(xz_get("limit=", "limit", v, sizeof v) && v[0] == 0, "empty value");
    static const char *const known[] = { "limit", "clear", NULL };
    char bad[16];
    CHECK(!xz_unknown("limit=5,clear=others", known, bad, sizeof bad), "known refused");
    CHECK(xz_unknown("limit=5,wipe=all", known, bad, sizeof bad) &&
          strcmp(bad, "wipe") == 0, "unknown passed: %s", bad);
}

static void test_paging(void)
{
    const char *items = "aaaa=1,bbbb=22,cccc=333,dddd=4444,e=5";
    char page[64];
    int pos = 0, dropped = 0, pages = 0;
    char all[256] = "";
    int n;
    while ((n = xz_page(items, &pos, 16, page, sizeof page, &dropped)) > 0) {
        pages++;
        CHECK(n <= 16, "page of %d over the room", n);
        CHECK(page[0] != ',' && page[n - 1] != ',', "page cut mid-item: %s", page);
        if (all[0]) strcat(all, ",");
        strcat(all, page);
    }
    CHECK(strcmp(all, items) == 0, "pages lost something: %s", all);
    CHECK(pages == 3, "pages %d", pages);
    CHECK(dropped == 0, "dropped %d", dropped);

    /* One item that can never fit is skipped, the rest still go. */
    pos = 0; dropped = 0; all[0] = 0;
    items = "a=1,huge=0123456789012345678901234567890,b=2";
    while ((n = xz_page(items, &pos, 10, page, sizeof page, &dropped)) > 0) {
        if (all[0]) strcat(all, ",");
        strcat(all, page);
    }
    CHECK(strcmp(all, "a=1,b=2") == 0, "skip: %s", all);
    CHECK(dropped == 1, "dropped %d", dropped);

    pos = 0;
    CHECK(xz_page("", &pos, 10, page, sizeof page, NULL) == 0, "empty list paged");
}

int main(void)
{
    test_encode();
    test_builder();
    test_paging();
    printf("xz: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
