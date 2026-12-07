/* Host test for the command gate on relayed commands (XPRS.md 11.4): a
 * command an owner signed is acted on whether it came direct or through
 * relays, its answer is told the reverse path, and a relay can change
 * neither the command nor the path the author asked for. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include "xprs.h"
#include "xprsid.h"
#include "xprssig.h"
#include "bech32.h"
#include "xprs_auth.h"

static char g_npub[80];
static uint32_t g_now = 1796000000u;          /* 2026-12-11 */

const char *xcfg_get(const char *key, const char *def)
{
    return strcmp(key, "own1") == 0 ? g_npub : def;
}
esp_err_t nostr_keys_derive_callsign(const char *npub, char *callsign)
{
    (void)npub; (void)callsign;
    return -1;
}
uint32_t xauth_platform_now(void) { return g_now; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* A command as the owner signs it, [relay] the path asked for ("" none). */
static int signed_command(char *w, int cap, const char *from, const char *relay,
                          const char *cmd, const uint8_t priv[32])
{
    time_t t = (time_t)g_now;
    struct tm tm;
    gmtime_r(&t, &tm);
    char ts[24];
    strftime(ts, sizeof ts, "%Y-%m-%d_%H:%M:%S", &tm);
    int n = snprintf(w, cap, "t:command f:%s d:X3POLE ts:%s%s%s cmd:%s", from, ts,
                     relay[0] ? " relay:" : "", relay, cmd);
    return xprsid_sign(w, n, cap, priv);
}

/* What a relay does: append itself to via: (a new field after the rest). */
static int relayed(char *out, int cap, const char *w, const char *via)
{
    return snprintf(out, cap, "%s via:%s", w, via);
}

static xauth_verdict_t gate(const char *w, char id[8], int *prev)
{
    xprs_t p;
    if (!xprs_parse(w, (int)strlen(w), &p)) return (xauth_verdict_t)-1;
    char from[16];
    return xauth_check(&p, "X3POLE", id, from, prev);
}

int main(void)
{
    uint8_t priv[32], pub[32];
    for (int i = 0; i < 32; i++) priv[i] = (uint8_t)(i * 7 + 3);
    if (!xprssig_public_key(priv, pub)) { printf("no public key\n"); return 1; }
    if (bech32_encode("npub", pub, 32, g_npub, sizeof g_npub) != 0) { printf("bech32\n"); return 1; }
    char call[16];
    snprintf(call, sizeof call, "X1%.4s", g_npub + 5);   /* section 3: the key's first characters */
    for (char *c = call; *c; c++) if (*c >= 'a' && *c <= 'z') *c -= 32;

    char w[256], r[300], id[8];
    int prev = 0;

    /* Direct: acted on, nothing to retrace. */
    signed_command(w, sizeof w, call, "", "zdiag", priv);
    CHECK(gate(w, id, &prev) == XAUTH_OK, "a direct command is acted on");
    CHECK(strcmp(xauth_back(id), "") == 0, "a direct command has no road back: '%s'", xauth_back(id));

    /* Relayed along the path the author named: acted on, answer retraces it. */
    g_now += 1;
    signed_command(w, sizeof w, call, "X1X270,X333SM", "update", priv);
    relayed(r, sizeof r, w, "X1X270,X333SM");
    CHECK(gate(r, id, &prev) == XAUTH_OK, "a relayed command is acted on (%s)", r);
    CHECK(strcmp(xauth_back(id), " relay:X333SM,X1X270") == 0, "the road back: '%s'", xauth_back(id));

    /* The same command by another road is the same command: answered, not
     * acted on twice. */
    xauth_remember(id, 202);
    char id2[8];
    relayed(r, sizeof r, w, "X1X270");
    CHECK(gate(r, id2, &prev) == XAUTH_REPEAT && prev == 202 && strcmp(id, id2) == 0,
          "a second copy by another road is a repeat");

    /* The author heard straight after a relay's copy: the answer goes
     * straight back, not by the relay (a P1-Pro's zdiag answer went through
     * a station the phone never heard back from). */
    g_now += 1;
    signed_command(w, sizeof w, call, "", "zdiag", priv);
    relayed(r, sizeof r, w, "X3SQS6");
    CHECK(gate(r, id, &prev) == XAUTH_OK, "the relayed copy first");
    CHECK(strcmp(xauth_back(id), " relay:X3SQS6") == 0, "answered by the relay for now: '%s'", xauth_back(id));
    xauth_remember(id, 200);
    CHECK(gate(w, id2, &prev) == XAUTH_REPEAT && strcmp(id, id2) == 0, "the direct copy is the same command");
    CHECK(strcmp(xauth_back(id), "") == 0, "and now it is answered straight back: '%s'", xauth_back(id));
    relayed(r, sizeof r, w, "X3SEP2");
    gate(r, id2, &prev);
    CHECK(strcmp(xauth_back(id), "") == 0, "a later relayed copy does not take it back: '%s'", xauth_back(id));

    /* Direct first, relayed after: straight back too. */
    g_now += 1;
    signed_command(w, sizeof w, call, "", "zcore", priv);
    CHECK(gate(w, id, &prev) == XAUTH_OK, "direct first");
    xauth_remember(id, 200);
    relayed(r, sizeof r, w, "X3SQS6");
    gate(r, id2, &prev);
    CHECK(strcmp(xauth_back(id), "") == 0, "the relay's copy after it changes nothing: '%s'", xauth_back(id));

    /* Relayed with no path asked for (section 9 relays): acted on too. */
    g_now += 1;
    signed_command(w, sizeof w, call, "", "zchan", priv);
    relayed(r, sizeof r, w, "X3ARK");
    CHECK(gate(r, id, &prev) == XAUTH_OK, "a command relayed unasked is acted on");
    CHECK(strcmp(xauth_back(id), " relay:X3ARK") == 0, "one hop back: '%s'", xauth_back(id));

    /* A relay that rewrites the path the author asked for breaks the
     * signature: dropped. */
    g_now += 1;
    signed_command(w, sizeof w, call, "X1X270,X333SM", "update", priv);
    char *at = strstr(w, "relay:X1X270");
    memcpy(at + 6, "X1EVIL", 6);
    relayed(r, sizeof r, w, "X1EVIL");
    CHECK(gate(r, id, &prev) == XAUTH_SILENT, "a rewritten relay: does not verify");

    /* Out of the window, relayed or not: 408. */
    signed_command(w, sizeof w, call, "", "update", priv);
    g_now += 301;
    relayed(r, sizeof r, w, "X1X270");
    CHECK(gate(r, id, &prev) == XAUTH_408, "a stale relayed command is 408");

    /* A stranger's signature, relayed: not on the list. */
    uint8_t other[32];
    for (int i = 0; i < 32; i++) other[i] = (uint8_t)(i * 5 + 11);
    signed_command(w, sizeof w, "X1ZZZZ", "", "update", other);
    relayed(r, sizeof r, w, "X1X270");
    CHECK(gate(r, id, &prev) == XAUTH_403, "a relayed stranger is 403");

    printf(fails ? "xauth relay: %d failed\n" : "xauth relay: all good\n", fails);
    return fails ? 1 : 0;
}
