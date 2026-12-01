/* Host test for xprs_nvs_mirror: the settings copy that rebuilds a station's
 * NVS when it will not open (xprs_nvs_guard.h). Run test_nvs_mirror_host.sh. */
#include "xprs_nvs_mirror.h"
#include <stdio.h>
#include <string.h>

static int g_fails;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fails++; } } while (0)

static xnm_entry_t ent(const char *ns, const char *key, uint8_t type,
                       const void *d, uint16_t n)
{
    xnm_entry_t e = { .type = type, .len = n, .data = d };
    snprintf(e.ns, sizeof e.ns, "%s", ns);
    snprintf(e.key, sizeof e.key, "%s", key);
    return e;
}

int main(void)
{
    static uint8_t img[4096];
    uint8_t key[32], rns[64];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)(i * 7 + 1);
    for (int i = 0; i < 64; i++) rns[i] = (uint8_t)(255 - i);
    uint32_t u = 0xA1B2C3D4u;

    printf("round trip\n");
    memset(img, 0xFF, sizeof img);
    xnm_begin(img, sizeof img);
    xnm_entry_t in[] = {
        ent("nostr",   "privkey", 0x42, key, 32),
        ent("xprsrns", "prv",     0x42, rns, 64),
        ent("xprscfg", "own1",    0x21, "npub1owner", 10),
        ent("xprscfg", "ssid",    0x21, "home", 4),
        ent("xprscfg", "lora_mode", 0x21, "meshtastic", 10),
        ent("xota",    "seq",     0x04, &u, 4),
    };
    for (size_t i = 0; i < sizeof in / sizeof *in; i++) CHECK(xnm_add(img, sizeof img, &in[i]));
    size_t n = xnm_finish(img);
    CHECK(n > XNM_HDR && n < 400);
    CHECK(xnm_check(img, sizeof img) == 6);
    size_t pos = 0;
    xnm_entry_t e;
    int i = 0;
    while (xnm_next(img, &pos, &e)) {
        CHECK(strcmp(e.ns, in[i].ns) == 0);
        CHECK(strcmp(e.key, in[i].key) == 0);
        CHECK(e.type == in[i].type && e.len == in[i].len);
        CHECK(memcmp(e.data, in[i].data, e.len) == 0);
        i++;
    }
    CHECK(i == 6);

    printf("damage is refused, never half-read\n");
    img[XNM_HDR + 20] ^= 0x01;
    CHECK(xnm_check(img, sizeof img) == -1);
    img[XNM_HDR + 20] ^= 0x01;
    CHECK(xnm_check(img, sizeof img) == 6);
    static uint8_t blank[4096];
    memset(blank, 0xFF, sizeof blank);                 /* erased flash */
    CHECK(xnm_check(blank, sizeof blank) == -1);
    memset(blank, 0, sizeof blank);
    CHECK(xnm_check(blank, sizeof blank) == -1);
    CHECK(xnm_check(img, 10) == -1);                   /* shorter than a header */

    printf("a full image stays valid\n");
    static uint8_t big[600];
    xnm_begin(img, 256);
    CHECK(xnm_add(img, 256, &in[0]));
    xnm_entry_t fat = ent("xprscfg", "huge", 0x42, big, 600);
    CHECK(!xnm_add(img, 256, &fat));
    xnm_finish(img);
    CHECK(xnm_check(img, 256) == 1);

    printf("what is worth a mirror\n");
    CHECK(xnm_wanted("nostr", "privkey"));
    CHECK(xnm_wanted("xprsrns", "prv"));
    CHECK(xnm_wanted("xprscfg", "own1"));
    CHECK(xnm_wanted("xprscfg", "pass"));
    CHECK(xnm_wanted("xprswifi", "known"));
    CHECK(!xnm_wanted("xprsmt", "keys"));
    CHECK(!xnm_wanted("xprspwr", "learn"));
    CHECK(!xnm_wanted("phy", "cal_data"));
    CHECK(!xnm_wanted("nvs.net80211", "sta.ssid"));
    CHECK(!xnm_wanted("xprscfg", "bootcnt"));
    CHECK(!xnm_wanted("xprskey", "life_s"));
    CHECK(!xnm_wanted("xprscfg", "acked"));
    CHECK(xnm_wanted("xprsnvs", "rec"));      /* the recovery count survives one */

    if (g_fails) { printf("\n%d FAILED\n", g_fails); return 1; }
    printf("\nall nvs mirror tests passed\n");
    return 0;
}
