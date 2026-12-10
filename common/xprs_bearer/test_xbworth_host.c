/* Host test for xb_worth: the cases of the Dart twin's
 * test/xprs_bridge_test.dart "what is worth carrying". */
#include "xb_worth.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static uint32_t s_now = 1000000, s_epoch;

static bool heard(const char *call, const char *bearer, int secs)
{
    (void)secs;
    static const char *const lan[] = { "X3N5K5", "X1EPZ2" };
    static const char *const ble[] = { "X3SEP2", "X1BLE1" };
    const char *const *l = strcmp(bearer, "lan") == 0 ? lan : ble;
    for (int i = 0; i < 2; i++)
        if (strcmp(l[i], call) == 0) return true;
    return false;
}
/* Reached through relays: a LoRa station behind a Bluetooth board. */
static bool heard_any(const char *call, const char *bearer, int secs)
{
    if (strcmp(bearer, "ble") == 0 && strcmp(call, "X3LORA") == 0) return true;
    return heard(call, bearer, secs);
}
static uint32_t now_s(void) { return s_now; }
static uint32_t epoch(void) { return s_epoch; }

static xw_why_t w(const char *wire, const char *from, const char *to)
{
    return xw_worth(wire, (int)strlen(wire), from, to);
}

#define TS "2026-09-02_16:00:00"

int main(void)
{
    const xw_hooks_t h = { heard, heard_any, epoch, now_s };
    xw_init(&h);
    s_epoch = 1788364860;   /* 2026-09-02 16:01:00 UTC */

    /* an ask between two LAN stations stays on the LAN */
    CHECK(w("t:command f:X1EPZ2 d:X3N5K5 ts:" TS " cmd:history", "lan", "ble") == XW_HAD_IT);
    /* an ask or answer for a far station crosses nowhere */
    CHECK(w("t:command f:X1EPZ2 d:X3FAR9 ts:" TS " cmd:history", "lan", "ble") == XW_NOT_THERE);
    CHECK(w("t:result f:X3N5K5 d:X3FAR9 ts:" TS " r:abc123 code:404", "lan", "ble") == XW_NOT_THERE);
    /* an ask for a Bluetooth-only station crosses to Bluetooth */
    CHECK(w("t:command f:X1EPZ2 d:X3SEP2 ts:" TS " cmd:history", "lan", "ble") == XW_OK);
    /* a message always crosses, whoever heard it already */
    CHECK(w("t:message f:X1EPZ2 d:X1BLE1 ts:" TS " m:hi", "lan", "ble") == XW_OK);
    CHECK(w("t:message f:X1BLE1 d:X3N5K5 ts:" TS " m:hi", "lan", "ble") == XW_OK);
    CHECK(w("t:message f:X1EPZ2 d:X1AWAY ts:2020-01-01_00:00:00 m:x", "lan", "ble") == XW_OK);
    /* an ask for a station behind a Bluetooth relay crosses */
    CHECK(w("t:command f:X1EPZ2 d:X3LORA ts:" TS " cmd:history", "lan", "ble") == XW_OK);
    /* posts, events and alerts always cross, even with an old clock */
    CHECK(w("t:event f:X1EPZ2 ts:" TS " title:open m:Ola", "lan", "ble") == XW_OK);
    CHECK(w("t:warning f:X1EPZ2 ts:2020-01-01_00:00:00 m:flood", "lan", "ble") == XW_OK);
    /* every sensor report crosses */
    CHECK(w("t:observation f:X3N5K5 temp:21.5", "lan", "ble") == XW_OK);
    CHECK(w("t:observation f:X3N5K5 temp:21.6", "lan", "ble") == XW_OK);
    CHECK(w("t:observation f:X3SEP2 temp:9.0", "ble", "lan") == XW_OK);
    /* an announcement crosses to Bluetooth once per half hour */
    CHECK(w("t:service f:X3N5K5 serve:archive count:1", "lan", "ble") == XW_OK);
    CHECK(w("t:service f:X3N5K5 serve:archive count:2", "lan", "ble") == XW_TOO_SOON);
    s_now += xw_beacon_every("ble") + 1;
    CHECK(w("t:service f:X3N5K5 serve:archive count:3", "lan", "ble") == XW_OK);
    /* and toward the LAN every ten minutes */
    CHECK(w("t:service f:X3SEP2 serve:archive count:1", "ble", "lan") == XW_OK);
    CHECK(w("t:service f:X3SEP2 serve:archive count:2", "ble", "lan") == XW_TOO_SOON);
    s_now += xw_beacon_every("lan") + 1;
    CHECK(w("t:service f:X3SEP2 serve:archive count:3", "ble", "lan") == XW_OK);
    /* an old replay is not live traffic */
    CHECK(w("t:identity f:X1WDMY ts:2026-08-18_00:41:26 k:npub1abc", "lan", "ble") == XW_STALE);
    /* without a clock nothing is called stale */
    s_epoch = 0;
    CHECK(w("t:identity f:X1WDMY ts:2026-08-18_00:41:26 k:npub1abc", "lan", "ble") == XW_OK);
    s_epoch = 1788364860;
    /* a file piece is station talk, its description is not */
    CHECK(w("t:file f:X1EPZ2 ts:" TS " file:abc size:9 off:0 b:AAAA", "lan", "ble") == XW_NOT_THERE);
    CHECK(w("t:file f:X1EPZ2 ts:" TS " file:abc size:9", "lan", "ble") == XW_OK);
    CHECK(xw_count(XW_STALE) == 1);

    if (fails) { fprintf(stderr, "%d failure(s)\n", fails); return 1; }
    printf("xb_worth: all passed\n");
    return 0;
}
