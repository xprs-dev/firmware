/*
 * The XPRS station: the program every board runs, with the board taken out.
 *
 * It beacons on ESP-NOW and the LAN, repeats what it hears, keeps everything
 * in an answerable index, prints every packet with the signal it arrived at,
 * and shows the lot on an eight-panel dashboard. What a board contributes is
 * a screen and a way to press something -- see xprs_app.h.
 *
 * This was models/m5stack-core/firmware/src/main.c until the T-Deck wanted the
 * same station. Nothing here changed in the move except the board seams.
 *
 * THE CHANNEL IS THE WHOLE TRICK. ESP-NOW rides whatever channel the WiFi
 * station is on, and two devices on different channels hear nothing from each
 * other with no error anywhere. So a node associates to the SAME access
 * point as the station it wants to meet, which lands it on the same channel
 * without anybody having to guess one. With no credentials it stays
 * unassociated and pins the channel the board named instead -- fine between
 * two idle boards, useless against one that is associated somewhere else.
 */

#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "xprs.h"
#include "xprsnow.h"
#include "xprslan.h"
/* ESP-NOW is on unless the operator turns it off -- except on a C3 without
 * PSRAM, where it costs ~13 KB of a heap that is ~28 KB without it: measured
 * on X3SQS6 (2026-12-10) at 15 KB free after boot and 1.8 KB at the bottom
 * within three minutes. The owner's call: off there by default; BLE, the
 * LAN, the hotspot and Reticulum stay. `cfg set espnow_on 1` still turns
 * it on. */
#if CONFIG_IDF_TARGET_ESP32C3 && !CONFIG_SPIRAM
#define XPRS_ESPNOW_DEFAULT_ON false
#else
#define XPRS_ESPNOW_DEFAULT_ON true
#endif
/* And the screen's: a board with a panel but no PSRAM cannot pay ~20 KB of
 * heap for it while the XPRS-WiFi radio runs; the owner can still turn it
 * on (cfg set screen_on yes) and give something else up. */
#define XPRS_SCREEN_DEFAULT_ON true
#include "xprsble.h"
#include "xprslora.h"
#include "lr_worth.h"
#include "xb_worth.h"
#include "xprsrns.h"
#include "xprsid.h"
#include "xprssig.h"
#include "xprsseal.h"
#include "xprschan.h"
#include "nostr_keys.h"
#include "bech32.h"

#include "xprs_app.h"
#include "xprs_setup.h"
#include "xapi_send.h"
#include "xapi_rns.h"

/* The board this station is running on. Set once by xapp_run(), read
 * everywhere; never NULL after that. */
static const xapp_board_t *s_board;

/* The credentials actually used: config.ini overrides the board's
 * compiled-in secrets, so a device can be repointed without a rebuild. */
static char s_ssid[33];   /* 32 bytes of 802.11 SSID, and the NUL */
static char s_pass[64];

#include <math.h>
#include <sys/stat.h>
#include <dirent.h>
#include "mbedtls/sha256.h"
#include "driver/gpio.h"
#include "lwip/sockets.h"
#include "xprs_wifi_busy.h"
#if CONFIG_HEAP_TASK_TRACKING
#include "esp_heap_task_info.h"
#endif
#include "xprs_station.h"
#include "xfw.h"
#include "fw_publisher.h"
#include "xprs_ui.h"
#include "xprs_config.h"
#include "xprs_api.h"
#include "xwc.h"
#include "xapi_wc.h"
#include "xprs_health.h"
#include "xprs_diag.h"

/* What this station is supposed to have running (xprs_health.h). One
 * roster, consumed by the boot log, the heartbeat and the OTA rollback
 * self-test alike, so "healthy enough to keep this firmware" and "healthy
 * enough to stop complaining" cannot drift apart. */
#define XH_HTTP  "http api"
#define XH_LAN   "lan bearer"
#define XH_NOW   "esp-now"
#define XH_ADDR  "wifi address"
#define XH_INDEX "archive"

/* An address is owed only by a station that has a network to join. One
 * with WiFi on and no network named runs its hotspot and ESP-NOW and will
 * never be given an address: it was reported DEGRADED for ever, and the
 * same verdict is the OTA self-test's, so every image sent to it over the
 * air was taken back at two minutes as one that "did not come up"
 * (C3 X3K9Y4, 2026-12-19). */
static bool addr_wanted(void)
{
    return xcfg_get_bool("wifi_on", true) && s_ssid[0] != 0;
}

/* What a board is documented to boot with; see docs/esp32.md. The floor
 * catches a step change -- a setting that stopped being applied -- not
 * ordinary drift, so it sits below the transient and above the failure.
 *
 * 6,000 was measured on the M5Stack on 2026-08-21 at
 * CONFIG_SDCARD_MAX_FILES=4: about 12 KB free once the archive had opened
 * its files. It was the only figure here for a while and every board was
 * judged by it, which is wrong in both directions -- a roomier board's
 * regression goes unnoticed and a tighter one is condemned for being
 * itself. A board that knows its own number says so (xprs_app.h); this is
 * what the rest get. */
#define XAPP_HEAP_FLOOR_DEFAULT 6000

static uint32_t heap_floor(void);   /* the board's, or the default above */


#include "xprs_auth.h"
#include "xlease.h"
#include "xprs_ota.h"
#include "xprs_hotspot.h"
#include "xprs_power.h"
#include "xprs_tz.h"
#include "xprsindex.h"
#include "xmailcap.h"
#include "xgossip.h"
#include "xcadence.h"
#include "rns_tcp.h"
#include "esp_vfs_fat.h"
#include "xprs_nvs_guard.h"
#include "wear_levelling.h"
#include "driver/sdmmc_host.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "sdmmc_cmd.h"
#include "soc/soc_caps.h"
#include "esp_sntp.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_task_wdt.h"
#include "esp_core_dump.h"
#include "esp_system.h"
#include "xprs_psram.h"
#include "xprs_vol.h"
#include "esp_app_desc.h"
#include "xprs_core.h"
#include "xcarry.h"

static const char *TAG = "xprs";

/* Released once the config and the publisher key exist; see the call site.
 * Weak so boards without common/xprs_script still link. */
__attribute__((weak)) void xs_app_ready(void) { }

/* One boot-trace line, and it reports INTERNAL memory on purpose.
 *
 * docs/esp32.md's whole heap-by-boot-stage method rests on these marks, and
 * esp_get_free_heap_size() quietly stopped being the right number the day a
 * board grew PSRAM: it counts eight megabytes that a task stack, a DMA
 * buffer, or anything touched while the flash cache is down can never use.
 * The T-Deck proved it by reporting 8,367,348 bytes free while the HTTP
 * server could not get a 6,144-byte stack.
 *
 * So: internal free, internal largest block, internal minimum-ever -- the
 * three numbers that actually decide whether the next subsystem starts --
 * and the PSRAM total alongside, separately, where it cannot be mistaken
 * for headroom it is not. Identical output on a board without PSRAM. */
static uint32_t heap_floor(void)
{
    return s_board->heap_floor ? (uint32_t)s_board->heap_floor
                               : XAPP_HEAP_FLOOR_DEFAULT;
}

static void heap_mark(const char *stage)
{
    unsigned internal = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    unsigned largest  =
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    unsigned min_ever =
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
#if CONFIG_SPIRAM
    unsigned psram = (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "heap %s: internal %u (largest %u, min %u) + psram %u",
             stage, internal, largest, min_ever, psram);
#else
    ESP_LOGI(TAG, "heap %s: internal %u (largest %u, min %u)",
             stage, internal, largest, min_ever);
#endif
}

/* This station. Derived from the MAC so two boards never collide, unless NVS
 * carries one an operator chose. X5 marks it as an experimental station rather
 * than claiming an X1/X3 form that means something. */
static char s_call[XPRS_CALL_LEN];

static void derive_callsign(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    static const char *b32 = "ACDEFGHJKLMNPQRSTUVWXYZ23456789";  /* no B/I/O/1 */
    uint32_t v = ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | mac[5];
    s_call[0] = 'X'; s_call[1] = '5';
    for (int i = 0; i < 4; i++) { s_call[2 + i] = b32[v % 30]; v /= 30; }
    s_call[6] = 0;
}

/* The callsign this station's key derives (section 3), kept here when its
 * owner has given it one an authority issued instead (6.4.2, `call:` in
 * 11.10). Everything goes out under s_call, and this one stays an address:
 * the app answers to both of its names, and so does a station, so an owner
 * whose phone missed the change can still reach the box and undo it. Empty
 * when s_call is the derived one. */
static char s_derived[XPRS_CALL_LEN];

/* One person, compared bare (3.1) and whole (3.0.1): X3ABCD-2 is X3ABCD, and
 * X3AB is not X3ABCD. */
static bool same_base(const char *a, const char *b)
{
    size_t na = strcspn(a, "-"), nb = strcspn(b, "-");
    return na && na == nb && strncasecmp(a, b, na) == 0;
}

/* Is [call] this station, under either of its names? */
static bool is_self(const char *call)
{
    return same_base(call, s_call) || (s_derived[0] && same_base(call, s_derived));
}

/* ── Signing, and whose word we take ────────────────────────────────────── */

/* One key per station we have heard a t:identity from (§9.3), first speaker
 * wins. This existed so §23.7 had somebody it could believe, and four was
 * enough for that -- but the same table decides who is a KNOWN asker and who
 * is a stranger when history is metered (31.2: six replays an hour against
 * two), so on a station that many peers ask, a table this small quietly
 * demotes the fifth onward to a stranger's budget and keeps them there.
 * 36.9.4 asks an always-on archiver to be budgeted for being leaned on;
 * that starts with
 * being able to remember who is asking. 42 bytes an entry. */
#ifdef CONFIG_SPIRAM
#define PEERKEYS_MAX 64
#else
#define PEERKEYS_MAX 32
#endif
/* used_s: uptime of the last lookup, so a full table lets the key nobody
 * has asked about for longest go (peerkey_slot_for) instead of refusing
 * every newcomer -- which is what the 33rd hotspot visitor used to get: a
 * 409 on /api/session for as long as the station stayed up. */
/* lday: the day (Unix days, low 16 bits) this key's lease was last written
 * down, so a holder re-airing its identity every half hour costs the file
 * one write a day and no read in between. */
static struct peerkey_s { char call[XPRS_CALL_LEN]; uint8_t pub[32]; uint32_t used_s; uint16_t lday; } *s_peers;  /* [PEERKEYS_MAX] */
static int peerkey_slot_for(const char *call);      /* with api_is_owner, below */
static int s_peers_n;

/* XPRS.md 6.4.2: who holds a callsign. The table above is what this station
 * is using; the leases behind it are a file (xprs_auth/xlease.c), the
 * authority when an identity arrives and what survives a restart. A key
 * evicted from the table keeps its lease: the next newcomer under that
 * callsign is still refused. */
#define LEASES_PATH "/idx/leases.txt"
#ifdef CONFIG_SPIRAM
#define LEASES_MAX 512
#else
#define LEASES_MAX 128
#endif
static uint32_t s_lease_refused, s_lease_taken;

static uint32_t lease_now(void)
{
    time_t t = time(NULL);
    return t > 1700000000 ? (uint32_t)t : 0;
}

static const uint8_t *peer_key(const char *call)
{
    for (int i = 0; i < s_peers_n; i++) {
        if (strcasecmp(s_peers[i].call, call) == 0) {
            s_peers[i].used_s = (uint32_t)(esp_timer_get_time() / 1000000);
            return s_peers[i].pub;
        }
    }
    return NULL;
}

/* [call] signs with [pub]: its row, replaced if it had one. [used_s] 0 is a
 * key restored from the leases at boot, the first a newcomer displaces. */
static int peer_store(const char *call, const uint8_t pub[32], uint32_t used_s)
{
    int row = -1;
    for (int i = 0; i < s_peers_n; i++)
        if (strcasecmp(s_peers[i].call, call) == 0) { row = i; break; }
    if (row < 0) row = peerkey_slot_for(call);
    if (row < 0) return -1;               /* full of keys worth more than this one */
    snprintf(s_peers[row].call, sizeof s_peers[0].call, "%s", call);
    memcpy(s_peers[row].pub, pub, 32);
    s_peers[row].used_s = used_s;
    s_peers[row].lday = 0;
    return row;
}

static void peer_forget(const char *call)
{
    for (int i = 0; i < s_peers_n; i++) {
        if (strcasecmp(s_peers[i].call, call) != 0) continue;
        s_peers[i] = s_peers[--s_peers_n];
        return;
    }
}

/* After a restart the table is empty and the first speaker would win again:
 * the keys the leases name go back in (used_s 0, so a newcomer displaces
 * them first and the newest leases, last in the file, stay), and hub1 is
 * pinned to its own key. Once, when /idx is up. */
static void lease_seed_one(const char *call, const uint8_t pub[32],
                           uint32_t last, void *ctx)
{
    (void)last; (void)ctx;
    peer_store(call, pub, 0);
}

static void lease_seed(void)
{
    static bool done;
    if (done) return;
    done = true;
    int n = xlease_each(LEASES_PATH, lease_now(), lease_seed_one, NULL);
    peer_store(XLEASE_PRIMARY_CALL, XLEASE_PRIMARY_PUB, 0);
    ESP_LOGI(TAG, "callsign leases: %d read back, %d keys in the table", n, s_peers_n);
}

/* Does [npub] decode to a key other than the one held for [call]? */
static bool not_the_holder(const char *call, const char *npub)
{
    const uint8_t *held = peer_key(call);
    if (!held) return false;
    char hrp[8];
    uint8_t data[64];
    size_t dlen = sizeof data;
    if (bech32_decode(npub, hrp, data, &dlen) != ESP_OK || dlen != 32) return false;
    return memcmp(held, data, 32) != 0;
}

/* Verified against the very key it publishes: a station claiming a key must
 * show it holds it, and the packet is signed with it. */
/*
 * A t:identity is parked here by whichever task heard it and checked on
 * idx_task (identity_apply): the check is a secp256k1 verify, and the
 * bearer callbacks that hear identities include the NimBLE host task, whose
 * stack is trimmed to 5 KB (docs/esp32.md, "The two processors"). The
 * receive path keeps only the tests that cost nothing: a key we do not
 * already hold, room in the table, the shape of the field.
 */
/* A few at a time: a hotspot with several phones introducing themselves
 * in the same second used to keep the first and drop the rest, and a page
 * then proved a key the station had never learned (409, retried). */
#define IDENT_SLOTS 4
static struct {
    char wire[XPRS_MAX_WIRE + 1];
    int  len;
    volatile bool pending;
} s_ident[IDENT_SLOTS];

/* The least stack idx_task has had left, read after a cmd:set and printed
 * on the alive line as idx=. 0 until the first one. */
static uint32_t s_idx_stack_free;

static void identity_heard(const xprs_t *p, const char *wire, int len)
{
    char call[XPRS_CALL_LEN], npub[80];
    if (!xprs_get_str(p, "f", call, sizeof call)) return;
    if (!xprs_get_str(p, "k", npub, sizeof npub)) return;
    if (strncmp(npub, "npub1", 5) != 0) return;
    /* Another key under a callsign this station holds a key for: refused
     * here, at the cost of a decode (6.4.2). The holder itself is let
     * through: its lease moves forward once a day (identity_apply). */
    if (not_the_holder(call, npub)) {
        s_lease_refused++;
        return;
    }
    if (len <= 0 || len > XPRS_MAX_WIRE) return;
    for (int i = 0; i < IDENT_SLOTS; i++) {
        if (s_ident[i].pending) continue;
        memcpy(s_ident[i].wire, wire, (size_t)len);
        s_ident[i].wire[len] = 0;
        s_ident[i].len = len;
        s_ident[i].pending = true;
        return;
    }
}

/* idx_task: the decode, the derivation and the signature. */
static void identity_apply(int slot)
{
    xprs_t p;
    char call[XPRS_CALL_LEN], npub[80];
    if (!xprs_parse(s_ident[slot].wire, s_ident[slot].len, &p)) return;
    if (!xprs_get_str(&p, "f", call, sizeof call)) return;
    if (!xprs_get_str(&p, "k", npub, sizeof npub)) return;

    char hrp[8];
    uint8_t data[64];
    size_t dlen = sizeof data;
    if (bech32_decode(npub, hrp, data, &dlen) != ESP_OK) return;
    if (dlen != 32 || strcmp(hrp, "npub") != 0) return;
    char gave[XPRS_CALL_LEN];
    const uint32_t now = lease_now();
    const uint8_t *held = peer_key(call);
    if (held) {
        if (memcmp(held, data, 32) != 0) return;     /* counted when heard */
        /* The holder heard again: its lease moves forward, written down at
         * most once a day (no signature check: at worst a replay of its
         * own identity, which says the same thing). */
        for (int i = 0; i < s_peers_n; i++) {
            if (strcasecmp(s_peers[i].call, call) != 0) continue;
            uint16_t day = (uint16_t)(now / 86400u);
            if (now && s_peers[i].lday != day && xlease_leased(call)) {
                xlease_claim(LEASES_PATH, call, data, now, LEASES_MAX, gave, sizeof gave);
                s_peers[i].lday = day;
            }
            break;
        }
        return;
    }
    /* An X1 to X4 or X6 callsign derives from its key (section 3), so one
     * that does not is somebody else's key under this name: first speaker
     * wins, and the first speaker must not be a squatter. */
    if (call[0] == 'X' && call[1] >= '1' && call[1] <= '6' && call[1] != '5' &&
        !xauth_call_matches_npub(call, npub)) {
        ESP_LOGW(TAG, "%s published a key it does not derive from", call);
        return;
    }
    if (!xprsid_verify(&p, data)) {
        ESP_LOGW(TAG, "%s does not sign for the key it published", call);
        return;
    }
    /* 6.4.2: the first key heard holds the callsign for a year after it was
     * last heard, whatever this station's table has room for. */
    if (xlease_leased(call)) {
        uint8_t holder[32];
        if (xlease_check(LEASES_PATH, call, data, now, holder) == XLEASE_OTHER) {
            s_lease_refused++;
            ESP_LOGW(TAG, "%s is held by another key: its identity is refused (6.4.2)",
                     call);
            /* The holder's key back in the table: its packets verify, and
             * the newcomer's signed ones fail and are not kept. */
            peer_store(call, holder, (uint32_t)(esp_timer_get_time() / 1000000));
            return;
        }
        if (xlease_claim(LEASES_PATH, call, data, now, LEASES_MAX, gave, sizeof gave))
            s_lease_taken++;
        if (gave[0]) {
            /* One X1 (X2, X3, X4, X6) per key: the new one replaces the old. */
            peer_forget(gave);
            ESP_LOGI(TAG, "%s gave up %s for %s", npub, gave, call);
        }
    }
    int row = peer_store(call, data, (uint32_t)(esp_timer_get_time() / 1000000));
    if (row < 0) return;
    s_peers[row].lday = (uint16_t)(now / 86400u);
    ESP_LOGI(TAG, "learned %s signs with %02x%02x%02x%02x...", call,
             data[0], data[1], data[2], data[3]);
}

/* What a signature costs on the wire: " sig:" and 60 base85 characters
 * (9.1). Anything composing a packet it means to sign has to leave this
 * much, because xprsid_sign declines silently rather than truncating. */
#define SIG_ROOM (5 + XPRSSIG_B85_LEN)

static int sign_wire(char *wire, int len, int cap)
{
    const nostr_keys_t *k = nostr_keys_get();
    return k ? xprsid_sign(wire, len, cap, k->private_key) : len;
}

/* ── The rotating log: every ESP_LOG line, kept for the post-mortem ─────── */

/* The hook runs on WHOEVER logs, so it does only what is free: format into
 * a small buffer and copy into this ring under a spinlock. idx_task -- the
 * only task allowed near the storage -- drains it to /idx/log/cur.txt and
 * rotates to prev.txt at 64 KB, so a freeze or a crash leaves at most two
 * files and the truth of the last minutes on the flash. */
#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
#define LOGRING_N 6144
#else
/* Without PSRAM the ring is internal RAM the radios and the task stacks
 * need: the T-Dongle booted with 5 KB free. Three KB keeps the last
 * minute or so of lines, which is what the log page is read for. */
#define LOGRING_N 3072
#endif
/* Allocated at boot (xprs_big_calloc): on the xwifi boards .bss must stay
 * clear of the RF sample banks, so the big buffers moved to the heap, which
 * may use the DRAM above them. NULL until then -- the hook skips the ring
 * and counts the loss, exactly as it does when the ring is full. */
static char *s_logring;
static volatile int s_logring_w, s_logring_r;
/* Bytes the ring had to refuse. Boot is the noisy part and the storage it
 * drains to is not mounted yet, so this is where a hole appears -- and a
 * hole nobody is told about is the failure that costs a day. */
static volatile uint32_t s_logring_lost;
static portMUX_TYPE s_logring_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_log_orig;
static TaskHandle_t s_idx_task;         /* raised to 3 once the boot ends */
static StackType_t *s_console_stack;   /* claimed at boot for the headless UI task */
static StackType_t *s_ui_stack;        /* claimed at boot for the screen's UI task */

static int log_hook(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int out = s_log_orig ? s_log_orig(fmt, ap) : vprintf(fmt, ap);

    /* Stamp the line: epoch seconds under a synced clock, +ms-since-boot
     * before that -- what makes /api/log machine readable (API-HTTP.md). */
    char line[176];
    int n;
    uint32_t ep = xst_epoch_now();
    if (ep)
        n = snprintf(line, sizeof line, "%lu ", (unsigned long)ep);
    else
        n = snprintf(line, sizeof line, "+%lu ",
                     (unsigned long)(esp_timer_get_time() / 1000));
    int m = vsnprintf(line + n, sizeof line - n, fmt, ap2);
    va_end(ap2);
    if (m <= 0) return out;
    n += m;
    if (n >= (int)sizeof line) {
        /* Truncated: the newline went with the tail. Put one back or the
         * next entry glues itself onto this line in the file. */
        n = sizeof line - 1;
        line[n - 1] = '\n';
    }

    /* The UART likes its colours; a log file does not. Strip the ANSI
     * escapes and carriage returns on the way into the ring. */
    portENTER_CRITICAL(&s_logring_mux);
    if (!s_logring) {                          /* before boot allocated it */
        s_logring_lost += (uint32_t)n;
        portEXIT_CRITICAL(&s_logring_mux);
        xdiag_log_line(line, n);
        return out;
    }
    bool in_esc = false;
    for (int i = 0; i < n; i++) {
        char c = line[i];
        if (in_esc) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
                in_esc = false;
            continue;
        }
        if (c == 0x1b) { in_esc = true; continue; }
        if (c == '\r') continue;
        int nw = (s_logring_w + 1) % LOGRING_N;
        if (nw == s_logring_r) {               /* full: drop the rest */
            s_logring_lost += (uint32_t)(n - i);
            break;
        }
        s_logring[s_logring_w] = c;
        s_logring_w = nw;
    }
    portEXIT_CRITICAL(&s_logring_mux);
    xdiag_log_line(line, n);           /* the RTC tail that outlives a crash */
    return out;
}

/* How full the ring is, read without the lock: idx_task uses it to decide
 * whether to drain early, and an answer one line stale is harmless. */
static int log_fill(void)
{
    int w = s_logring_w, r = s_logring_r;
    return w >= r ? w - r : LOGRING_N - r + w;
}

#define LOG_ROTATE_BYTES       (64 * 1024)
#define LOG_ROTATE_BYTES_SMALL (16 * 1024)
static FILE *s_logfile;
static long  s_log_cap;       /* decided once, from the volume's size */

/* Where the log rotates. Two files of 64 KB were 128 KB of the C3's 800 KB
 * volume, a sixth of it outside the archive's budget (2026-12-10); a volume
 * under 2 MB keeps two of 16 KB, a few hours of a busy station. */
static long log_cap(void)
{
    if (s_log_cap) return s_log_cap;
    uint64_t total = 0, freeb = 0;
    s_log_cap = xprs_vol_info("/idx", &total, &freeb) == ESP_OK && total &&
                total < 2u * 1024u * 1024u ? LOG_ROTATE_BYTES_SMALL : LOG_ROTATE_BYTES;
    return s_log_cap;
}
static long  s_logfile_len;

/* idx_task only. Append what the ring holds, rotate at the cap.
 *
 * [sync] false is the drain that only exists to stop the ring overflowing:
 * it gets the bytes out of RAM and leaves them to the filesystem's own
 * cadence. The periodic drain syncs, so a freeze still leaves the last ten
 * seconds on the flash -- which is the promise this log makes. */
static void log_drain(bool sync)
{
    if (!s_logring) return;        /* no archiver, no ring to drain */
    char chunk[512];
    for (;;) {
        int n = 0;
        portENTER_CRITICAL(&s_logring_mux);
        while (s_logring_r != s_logring_w && n < (int)sizeof chunk) {
            chunk[n++] = s_logring[s_logring_r];
            s_logring_r = (s_logring_r + 1) % LOGRING_N;
        }
        portEXIT_CRITICAL(&s_logring_mux);
        if (n == 0) break;

        if (!s_logfile) {
            s_logfile = fopen("/idx/log/cur.txt", "ab");
            if (!s_logfile) return;
            s_logfile_len = ftell(s_logfile);
        }
        fwrite(chunk, 1, n, s_logfile);
        s_logfile_len += n;
    }
    /* Say what was lost, in the file, where the hole is. */
    uint32_t lost = s_logring_lost;
    if (lost && s_logfile) {
        s_logring_lost -= lost;
        char note[120];
        uint32_t ep = xst_epoch_now();
        /* The line the ring cut short lost its newline with its tail, so
         * start one: without this the note reads as the end of a sentence
         * it has nothing to do with. */
        int n = snprintf(note, sizeof note, "\n");
        n += ep ? snprintf(note + n, sizeof note - n, "%lu ", (unsigned long)ep)
                : snprintf(note + n, sizeof note - n, "+%lu ",
                           (unsigned long)(esp_timer_get_time() / 1000));
        n += snprintf(note + n, sizeof note - n,
                      "W log: %lu bytes never reached this file -- the ring "
                      "filled faster than it drained\n", (unsigned long)lost);
        fwrite(note, 1, (size_t)n, s_logfile);
        s_logfile_len += n;
    }

    if (s_logfile) {
        fflush(s_logfile);
        if (sync) fsync(fileno(s_logfile));
        if (s_logfile_len >= log_cap()) {
            fclose(s_logfile);
            s_logfile = NULL;
            remove("/idx/log/prev.txt");
            rename("/idx/log/cur.txt", "/idx/log/prev.txt");
        }
    }
}

/* ── The index: everything heard, kept and answerable (XPRS 36) ─────────── */

/* The store lives on a wear-levelled FAT partition filling the spare flash.
 * NOTHING here runs on a receive path: hearing a packet only copies it into
 * this ring, and idx_task (core 1) does every write, query and reply --
 * flash work on the radio cores is how stations go deaf. */
/*
 * How many heard packets wait for idx_task. That task also does every card
 * write, and on a T-Deck one gossip bucket close costs seconds, so twelve
 * slots were gone long before it came back: measured on X3HW9U, 662 of ~730
 * packets heard in 145 s were turned away here and 31 reached the archive the
 * hotspot chat reads. Where the board keeps .bss in PSRAM the ring goes there
 * and grows, which also takes its three kilobytes out of internal DRAM;
 * everywhere else it stays twelve slots and costs exactly what it did.
 */
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
#define IDXQ_N 128
#else
#define IDXQ_N 12
#endif
/* Was an XPRS_PSRAM_BSS static; now xprs_big_calloc'd at boot (same PSRAM
 * preference) so .bss stays clear of the RF sample banks on xwifi boards. */
static struct idxq_rec {
    char    wire[XPRSIDX_WIRE_MAX + 1];
    int16_t len;
    int8_t  rssi;
    uint8_t bearer;   /* xprsidx_bearer_t */
    bool    own;      /* we sent it: archived as outgoing, dated now */
} *s_idxq;
static volatile int s_idxq_w, s_idxq_r;   /* single writer set, single reader */
static uint32_t s_idxq_dropped;

static xprsidx_t *s_index;
/* The archive budget the storage takes (10 MB on the default partition, or
 * what the board's storage_mount said), and whether the board said none. */
static uint64_t s_idx_base = 10u * 1024u * 1024u;
static bool s_idx_none;
/* /idx is this board's own "storage" partition, so it may be formatted. */
static bool s_idx_own_flash;
static xprs_api_cfg_t s_api_cfg;    /* filled below; idx_task publishes into it */

/*
 * History asks waiting for idx_task.
 *
 * One replay in flight protects the channel (31.4), and for an ordinary
 * archiver that is still the rule: depth one. But 36.9.4 lists `concurrent`
 * among the things always-on scale commits a station to -- "one replay at a
 * time, with a page taking tens of seconds to air, means the second asker of
 * any minute is refused" -- and a page here takes about 19.5 s. So a station
 * running those budgets queues a few and works through them.
 *
 * The other half matters more than the depth: an ask that does not fit used
 * to be dropped where it arrived, with no answer at all. Silence is the one
 * response the asker cannot act on -- it reads as a dead station, not as a
 * busy one, and 36.10.2's cadence backs off on a 429 and gives up on
 * nothing. So the overflow is remembered and answered 429 on idx_task, which
 * is where this station is allowed to transmit from.
 */
static bool idx_is_always_on(void);    /* defined with the budgets below */

#define ASKQ_MAX 4
struct askq_s {
    char wire[XPRSIDX_WIRE_MAX + 1];
    int  len;
    char bearer[7];
};
static struct askq_s *s_askq;  /* [ASKQ_MAX], big_calloc'd off the .bss */
static struct askq_s s_ask_over;
static volatile uint8_t s_askq_w, s_askq_r, s_askq_n;
static volatile bool s_ask_over_pending;
static volatile bool s_wipe_req;   /* Settings asked for the archive to go */
static const char *volatile s_wipe_why = "wiped";   /* who asked, for the note */
static volatile bool s_idx_repair_req;
static void idx_note_format(const char *why, unsigned long kept);  /* below */
/* The storage report found /idx full of space no file owns (twice running,
 * idx_lost_space): idx_task closes the archive and restarts, and the next
 * boot formats, whatever its own check makes of the volume. A runtime
 * format would pull the volume from under the files other tasks hold open
 * (gossip, the file store, the log). The mark lives in RTC memory, so it
 * survives esp_restart and nothing else. */
#define IDX_LOST_MAGIC 0x1D71057Fu
#define IDX_REPAIR_MAGIC 0x1D7E9A1Au   /* the same, asked by an owner */
static RTC_NOINIT_ATTR uint32_t s_idx_lost_mark;
static volatile bool s_idx_lost_req;
/* An owner's cmd:zstore zd:repair=1: when to restart and format, after the
 * 202 has had four seconds to leave (idx_task). */
static uint32_t s_idx_repair_at_ms;

/* Set when a walk could not read a directory or a file it listed: its sum
 * is then a floor, not a count, and must never decide a format. On the
 * T-Deck X3SEP2 (2026-12-02) one boot's walk came to 100 KB while the
 * previous boot had opened 3.4 MB of archive on the same volume, and the
 * check formatted it. */
static bool s_walk_short;

/* A volume nearly full whose files hold a quarter of it less than is used:
 * clusters the FAT marks taken that no file owns (idx_volume_damaged). */
static bool idx_lost_space(uint64_t total, uint64_t freeb, uint64_t files)
{
    return total && freeb < total / 16u && total - freeb > files + total / 4u;
}

/* Slots of the ring that heard traffic may not take. What this station
 * sends -- a hotspot visitor's message among it -- is said once and never
 * heard again, while a beacon comes round in a minute; when the ring backs up
 * behind slow card work it was the station's own packets that were turned
 * away at the door, and the visitor's message never reached the archive the
 * chat page reads. */
#define IDXQ_OWN_RESERVE 2

/* The store is being opened: no s_index yet, and the ring already there. */
static volatile bool s_idx_opening;

/* May this packet wait in the ring? Once the store is open, every one. While
 * it opens (two minutes on a T-Deck with 38,000 records) the ring takes what
 * people wrote, once each, and idx_task files it when the store is there. It
 * used to take nothing: a letter left with a T-Deck 85 s after it started was
 * heard and lost (2026-12-31). Keys are left out, they come round again and
 * would fill the twelve slots of a small board. */
static bool idx_takes(const char *wire, int len)
{
    if (!xcfg_get_bool("index_on", true)) return false;
    if (s_index) return true;
    if (!s_idx_opening || !xprsindex_wire_is_human(wire, len) ||
        xprs_is_type(wire, len, "identity"))
        return false;
    for (int i = s_idxq_r; i != s_idxq_w; i = (i + 1) % IDXQ_N)
        if (s_idxq[i].len == len && memcmp(s_idxq[i].wire, wire, (size_t)len) == 0)
            return false;
    return true;
}

static void idx_enqueue(const char *wire, int len, int rssi, uint8_t bearer)
{
    if (!idx_takes(wire, len)) return;
    if (len > XPRSIDX_WIRE_MAX) return;
    int w = s_idxq_w, nw = (w + 1) % IDXQ_N;
    int used = (w - s_idxq_r + IDXQ_N) % IDXQ_N;
    if (used >= IDXQ_N - 1 - IDXQ_OWN_RESERVE) {    /* full for heard */
        /* What people wrote takes the place of station talk still waiting
         * (the owner's order, 2026-12-10): on the C3 the twelve slots filled
         * with other stations' history asks while the store was read, and
         * the message behind them was the one turned away. Only slots two
         * or more past the reader's are taken: it works on its own slot
         * alone, and it is waiting on the store while the ring is full. */
        s_idxq_dropped++;
        if (!xprsindex_wire_is_human(wire, len)) return;
        int r = s_idxq_r;
        for (int k = 2; k < used; k++) {
            int v = (r + k) % IDXQ_N;
            if (s_idxq[v].own || xprsindex_wire_is_human(s_idxq[v].wire, s_idxq[v].len))
                continue;
            s_idxq[v].len = 0;                      /* not a packet while it changes */
            memcpy(s_idxq[v].wire, wire, len);
            s_idxq[v].wire[len] = 0;
            s_idxq[v].rssi = (int8_t)(rssi < -127 ? -127 : rssi);
            s_idxq[v].bearer = bearer;
            s_idxq[v].len = (int16_t)len;
            return;
        }
        return;
    }
    memcpy(s_idxq[w].wire, wire, len);
    s_idxq[w].wire[len] = 0;
    s_idxq[w].len = (int16_t)len;
    s_idxq[w].rssi = (int8_t)(rssi < -127 ? -127 : rssi);
    s_idxq[w].bearer = bearer;
    s_idxq[w].own = false;
    s_idxq_w = nw;
}

/* Our own packet, for the archive, the same way: queued for idx_task. It
 * used to be written straight from api_send_wire() on the httpd task, and
 * an index that is mid-replay holds its lock for seconds -- the send door
 * had put the packet on the air in 0.4 s and then sat on the request until
 * the client gave up, and a second request queued behind it never ran. */
static void idx_enqueue_own(const char *wire, int len, uint8_t bearer)
{
    if (!idx_takes(wire, len)) return;
    if (len > XPRSIDX_WIRE_MAX) return;
    int w = s_idxq_w, nw = (w + 1) % IDXQ_N;
    if (nw == s_idxq_r) { s_idxq_dropped++; return; }
    memcpy(s_idxq[w].wire, wire, len);
    s_idxq[w].wire[len] = 0;
    s_idxq[w].len = (int16_t)len;
    s_idxq[w].rssi = 0;
    s_idxq[w].bearer = bearer;
    s_idxq[w].own = true;
    s_idxq_w = nw;
}

/* The hourly limits on other people's mail (xmailcap.h), idx_task only. */
static xmc_t s_mailcap;

/* A directed packet neither from us nor for us: somebody else's mail. Its
 * sender in @p from. */
static bool mail_of_other(const char *wire, int len, char *from, int cap)
{
    xprs_t p;
    char d[XPRS_CALL_LEN] = "";
    if (!xprs_parse(wire, len, &p)) return false;
    if (!xprs_get_str(&p, "d", d, sizeof d) || !d[0] || is_self(d)) return false;
    if (!xprs_get_str(&p, "f", from, cap) || !from[0] || is_self(from)) return false;
    return true;
}

static uint8_t bearer_code(const char *name)
{
    if (strcmp(name, "espnow") == 0) return XI_B_ESPNOW;
    if (strcmp(name, "lan") == 0)    return XI_B_LAN;
    if (strcmp(name, "lora") == 0)   return XI_B_LORA;
    if (strcmp(name, "ble") == 0)    return XI_B_BLE;
    if (strcmp(name, "rns") == 0)    return XI_B_RNS;
    return XI_B_UNKNOWN;
}

/* What the index calls to decide whether a stored packet is really from who
 * it says. Runs on idx_task, never on a radio task. Three answers: 1 checks
 * out, -1 fails against a key we hold, 0 cannot tell. */
static void clock_hint(const char *from, const xprs_t *p);   /* with the clock, below */
/* The key for a callsign: a peer's, or a room this station hosts (its
 * acts are signed by the room's own key, which only the engine holds). */
static const uint8_t *any_key(const char *call)
{
    const uint8_t *k = peer_key(call);
    return k ? k : xwc_room_pub(call);
}

static int index_verifier(const char *wire, int len, const char *from)
{
    const uint8_t *key = any_key(from);
    if (!key) return 0;
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return 0;
    if (!xprsid_verify(&p, key)) return -1;
    clock_hint(from, &p);
    /* A position crosses to Meshtastic only from a packet that verified
     * (XPRS.md 9.11.5): anybody can write pos: under someone else's name. */
    xprslora_mt_offer(wire, len, MT_XPRS_VERIFIED);
    return 1;
}

/* ── What we hear ───────────────────────────────────────────────────────── */

static uint32_t s_heard_count;

static uint32_t s_last_rx_ms;
static char s_last_call[XPRS_CALL_LEN];

/* The flow: the last packets heard, newest first, for the screen. Type and
 * origin only -- the screen never shows message content. */
#define FLOW_MAX 9
typedef struct {
    char     call[XPRS_CALL_LEN];
    char     to[XPRS_CALL_LEN];           /* d: recipient; empty = broadcast */
    char     type[13];
    char     link[7];
    int      rssi;
    uint32_t ms;
    char     text[160];        /* m: payload, or the raw wire for the rest */
} flow_t;
static flow_t *s_flow;  /* [FLOW_MAX], big_calloc'd: off the .bss under the RF bank */
static int s_flow_n;


/* LVGL's FontAwesome glyph bytes, without dragging lvgl.h into main.c:
 * HOME f015, GPS f124, ENVELOPE f0e0, WIFI f1eb -- the same values xprs_ui
 * renders. */
#define LV_SYMBOL_HOME     "\xEF\x80\x95"
#define LV_SYMBOL_WIFI     "\xEF\x87\xAB"
#define LV_SYMBOL_GPS      "\xEF\x84\xA4"
#define LV_SYMBOL_ENVELOPE "\xEF\x83\xA0"


/* The time zone. The offset itself lives in xprs_station (xst_tz), the one
 * every local time on the station reads; what is here is how it is found
 * (tz_tick) and what /api/status says. */
static char    s_tz_str[8] = "+00:00";  /* s_api_cfg.tz points here     */
static char    s_tz_zone[48];           /* "Europe/Berlin" when known   */
static bool    s_tz_has_change;         /* the service named the next   */
static int64_t s_tz_change_utc;         /* daylight-saving change, and  */
static int     s_tz_after;              /* the offset after it          */
static int s_sel[7];      /* per-panel selected row (7 = UI_PANEL_COUNT) */
static int s_list_n;      /* rows the current panel rendered; the key
                           * handlers bound the selection to it, because
                           * "render clamps it later" was never true for
                           * Settings -- see the note at the clamp below */
/* Settings is modal: A stays the Menu key until the arrows dive into the
 * list, then it becomes OK; climbing back out above the top row hands the
 * Menu key back. */
static bool s_set_focus;
/* Touch state. s_compose_focus is the caret: on a keyboard board typing
 * always lands in the composer, this only says whether it is drawn focused.
 * s_rail_room maps a tapped rail row back to a room id (-1 = a heading).
 * s_bar is what each bottom-bar slot DOES on a touch board; on a button
 * board the slots are legends for physical keys and the actions are unused. */
static bool s_compose_focus = true;
static int  s_rail_room[XUI_CHAT_ROOMS];
enum { BAR_NONE = 0, BAR_KEY_HOME, BAR_KEY_NEXT, BAR_KEY_PREV, BAR_KEY_DOWN,
       BAR_OK, BAR_NEXT_PANEL };
static struct { const char *txt; int act; } s_bar[3];
static void set_bar(void);
static void settings_ok(int row);

static void mesh_deliver(const char *wire, int len, bool sign, int rssi,
                         int hops, const char *relay);
static void mesh_heard(const char *call, int rssi, int hops,
                       const char *relay);
static int  mesh_stamp(char *out, int cap, bool to_minute);
static int32_t mesh_tz(bool *known);
static bool mesh_self_pos(char *pos, int cap, uint32_t *acc_m);
static esp_err_t lora_apply_mode(xprslora_mode_t mode);
static bool lora_both_from_cfg(void);
static esp_err_t lora_rotate_apply(const char *list);
static uint32_t lora_rotate_slice_s(void);
static esp_err_t lora_apply_freq(uint32_t hz);
static esp_err_t lora_apply_region(const char *name);

/* The repeater and bridge of whichever network the radio is on, from
 * config. Idempotent: the bearer answers ESP_OK when it is already running,
 * which is what a second switch into this mode gets. */
static void lora_start_bridge(void)
{
    static const xprslora_mt_hooks_t hooks = {
        .deliver = mesh_deliver,
        .heard = mesh_heard,
        .stamp = mesh_stamp,
        .nick_of = NULL,
        .tz_offset = mesh_tz,
        .self_pos = mesh_self_pos,
    };
    const char *v;
    xprslora_mode_t mode = xprslora_mode();
    /* Two independent blocks rather than a chain, because `both` mode runs
     * both of them. Each bridge still refuses to speak unless the running
     * mode serves its network (docs/lora.md rule 15, which the bearer
     * answers now with xprslora_serves rather than an equality), so
     * starting one on a channel that has no use for it cannot happen. */
    if (mode == XPRSLORA_MODE_MESHCORE || mode == XPRSLORA_MODE_BOTH) {
        mc_mesh_cfg_t mc = {
            .repeat = xcfg_get_bool("mc_repeat", true),
            .bridge = xcfg_get_bool("mc_bridge", true),
            .bcast_per_hour = 12,
            .advert_min = 180,
        };
        if ((v = xcfg_get("mc_bcast_hr", NULL)) && v[0])
            mc.bcast_per_hour = (uint16_t)strtoul(v, NULL, 10);
        if ((v = xcfg_get("mc_advert_min", NULL)) && v[0])
            mc.advert_min = (uint16_t)strtoul(v, NULL, 10);
        if (mc.repeat || mc.bridge)
            xprslora_mc_start(&hooks, &mc, xcfg_get("name", ""));
    }
    if (mode == XPRSLORA_MODE_MESHTASTIC || mode == XPRSLORA_MODE_BOTH) {
        mt_mesh_cfg_t mt = {
            .repeat = xcfg_get_bool("mt_repeat", true),
            .bridge = xcfg_get_bool("mt_bridge", true),
            .bcast_per_hour = 12,
            .nodeinfo_min = 180,
        };
        if ((v = xcfg_get("mt_bcast_hr", NULL)) && v[0])
            mt.bcast_per_hour = (uint16_t)strtoul(v, NULL, 10);
        if ((v = xcfg_get("mt_ni_min", NULL)) && v[0])
            mt.nodeinfo_min = (uint16_t)strtoul(v, NULL, 10);
        if ((v = xcfg_get("mt_pos_min", NULL)) && v[0])
            mt.pos_min = (uint16_t)strtoul(v, NULL, 10);
        if (mt.repeat || mt.bridge)
            xprslora_mt_start(&hooks, &mt, xcfg_get("name", ""));
    }
}

/* `cfg lora <mode>` and `cfg survey [seconds]` on the serial console: the
 * two acts that belong to the radio rather than to the config file, and the
 * only way to drive them from a cable. True when the line was one of them. */
static bool lora_console(const char *line)
{
    if (!line || strncmp(line, "cfg ", 4) != 0) return false;
    const char *p = line + 4;
    while (*p == ' ') p++;
    if (strncmp(p, "lora", 4) == 0 && (p[4] == ' ' || p[4] == 0)) {
        const char *w = p + 4;
        while (*w == ' ') w++;
        if (!*w) {
            uint32_t bf; uint8_t bsf, bsy; uint16_t bbw, bpr;
            lora_both_from_cfg();      /* so what it prints is what is set */
            printf("lora mode=%s (xprs, meshtastic, meshcore, both)\n",
                   xprslora_mode_name(xprslora_mode()));
            if (xprslora_both_channel(&bf, &bsf, &bbw, &bsy, &bpr))
                printf("both channel=%lu Hz SF%u/%ukHz sync 0x%02X "
                       "preamble %u\n", (unsigned long)bf, (unsigned)bsf,
                       (unsigned)bbw, bsy, (unsigned)bpr);
            else
                printf("both: unavailable -- %s\n",
                       xprslora_both_why_not());
            return true;
        }
        xprslora_mode_t m;
        if (!xprslora_mode_parse(w, &m)) {
            printf("lora: xprs, meshtastic, meshcore or both\n");
            return true;
        }
        /* `cfg set both_sf 8` only writes NVS, so read the channel again
         * here: an operator who sets the four keys and asks for the mode in
         * the next breath should not be told there is no channel. */
        if (m == XPRSLORA_MODE_BOTH) lora_both_from_cfg();
        if (!xprslora_mode_available(m)) {
            const char *why = m == XPRSLORA_MODE_BOTH
                                  ? xprslora_both_why_not() : NULL;
            if (why) printf("lora: both is not available -- %s\n", why);
            else     printf("lora: %s cannot run on this board\n", w);
        } else {
            esp_err_t e = lora_apply_mode(m);
            printf("lora mode=%s (%s)\n", xprslora_mode_name(m),
                   e == ESP_OK ? "now" : esp_err_to_name(e));
        }
        return true;
    }
    if (strncmp(p, "freq", 4) == 0 && (p[4] == ' ' || p[4] == 0)) {
        const char *w = p + 4;
        while (*w == ' ') w++;
        if (!*w) {
            printf("lora freq=%lu Hz (region %s)\n",
                   (unsigned long)xprslora_freq(), xprslora_region()->name);
            return true;
        }
        /* MHz or Hz, whichever the operator typed: 433.9, 433900000. */
        double v = atof(w);
        uint32_t hz = v > 10000.0 ? (uint32_t)v : (uint32_t)(v * 1000000.0 + 0.5);
        esp_err_t e = lora_apply_freq(hz);
        printf("lora freq=%lu Hz (%s)\n", (unsigned long)xprslora_freq(),
               e == ESP_OK ? "now" : esp_err_to_name(e));
        return true;
    }
    if (strncmp(p, "region", 6) == 0 && (p[6] == ' ' || p[6] == 0)) {
        const char *w = p + 6;
        while (*w == ' ') w++;
        if (!*w) {
            int n = 0;
            const xprslora_region_t *r = xprslora_regions(xprslora_mode(), &n);
            printf("lora region=%s (", xprslora_region()->name);
            for (int i = 0; i < n; i++) printf("%s%s", i ? ", " : "", r[i].name);
            printf(")\n");
            return true;
        }
        esp_err_t e = lora_apply_region(w);
        printf("lora region=%s freq=%lu (%s)\n", xprslora_region()->name,
               (unsigned long)xprslora_freq(),
               e == ESP_OK ? "now" : esp_err_to_name(e));
        return true;
    }
    if (strncmp(p, "survey", 6) == 0 && (p[6] == ' ' || p[6] == 0)) {
        const char *w = p + 6;
        while (*w == ' ') w++;
        uint32_t secs = *w ? (uint32_t)strtoul(w, NULL, 10)
                           : (uint32_t)atoi(xcfg_get("lora_survey_s", "60"));
        esp_err_t e = xprslora_survey_start(secs);
        if (e != ESP_OK) {
            printf("survey: %s\n", esp_err_to_name(e));
        } else {
            printf("survey: started, %lus on each mode, listening only\n",
                   (unsigned long)secs);
        }
        return true;
    }
    if (strncmp(p, "detect", 6) == 0 && (p[6] == ' ' || p[6] == 0)) {
        /* 14.8: the same sweep, but it asks. A network whose nodes are
         * quiet cannot be found by listening, and they are quiet for
         * hours at a time. */
        const char *w = p + 6;
        while (*w == ' ') w++;
        /* No figure means each network's own wait, which is the right
         * default: they answer at different speeds (14.8). */
        uint32_t secs = *w ? (uint32_t)strtoul(w, NULL, 10)
                           : (uint32_t)atoi(xcfg_get("lora_detect_s", "0"));
        esp_err_t e = xprslora_detect_start(secs);
        if (e != ESP_OK) {
            printf("detect: %s\n", esp_err_to_name(e));
        } else if (secs) {
            printf("detect: started, %lus on each mode, one packet asked "
                   "on each mesh\n", (unsigned long)secs);
        } else {
            printf("detect: started, one packet asked on each mesh; each "
                   "mode ends when it answers\n");
        }
        return true;
    }
    if (strncmp(p, "rotate", 6) == 0 && (p[6] == ' ' || p[6] == 0)) {
        const char *w = p + 6;
        while (*w == ' ') w++;
        if (!*w) {
            xprslora_rotate_t r;
            if (!xprslora_rotate_state(&r)) {
                printf("rotate: off (one network at a time). "
                       "`cfg rotate meshtastic,meshcore` takes turns\n");
                return true;
            }
            printf("rotate: on, %lus each at least, %lu turn%s so far, "
                   "%s now (%lus in)\n",
                   (unsigned long)r.slice_s, (unsigned long)r.turns,
                   r.turns == 1 ? "" : "s", xprslora_mode_name(r.now),
                   (unsigned long)(r.in_slice_ms / 1000u));
            return true;
        }
        if (strcasecmp(w, "off") == 0 || strcasecmp(w, "no") == 0) {
            xprslora_rotate_stop();
            xcfg_set("lora_rotate", "");
            printf("rotate: off, staying on %s\n",
                   xprslora_mode_name(xprslora_mode()));
            return true;
        }
        esp_err_t e = lora_rotate_apply(w);
        if (e != ESP_OK) {
            printf("rotate: %s\n", esp_err_to_name(e));
            return true;
        }
        xcfg_set("lora_rotate", w);
        printf("rotate: %s, %lus each at least. One radio: while it is on "
               "one network it hears nothing of the other, and neither "
               "holds messages for a node that was away\n",
               w, (unsigned long)lora_rotate_slice_s());
        return true;
    }
    return false;
}

/* Switch the radio's LoRa mode now (14.8): retune, remember the choice, and
 * start the mode's bridge if it has one and has never run. Called by the
 * console, the Settings panel and an owner's cmd:set, so all three do the
 * same thing and only this one knows the order. */
/* A frequency of the operator's own, now and at the next start (14.8).
 * Zero goes back to the region's channel. */
static esp_err_t lora_apply_freq(uint32_t hz)
{
    if (!s_board->lora) return ESP_ERR_NOT_SUPPORTED;
    esp_err_t err = xprslora_set_freq(hz);
    if (err != ESP_OK) return err;
    char buf[16] = "";
    if (hz) snprintf(buf, sizeof buf, "%lu", (unsigned long)hz);
    xcfg_set("lora_freq_hz", buf);
    return ESP_OK;
}

/* A region preset of the running mode, now and at the next start. */
static esp_err_t lora_apply_region(const char *name)
{
    if (!s_board->lora) return ESP_ERR_NOT_SUPPORTED;
    esp_err_t err = xprslora_set_region(name);
    if (err != ESP_OK) return err;
    xcfg_set("lora_region", name);
    xcfg_set("lora_freq_hz", "");        /* the preset brings its channel */
    return ESP_OK;
}

/*
 * The shared channel `both` mode needs, from config into the bearer.
 *
 * Called at boot AND from `cfg lora`, because `cfg set both_sf 8` only
 * writes NVS: without this the operator would set the four keys, ask for
 * the mode in the next breath and be told there is no channel. Everything
 * else on this radio is taken at once (`cfg lora`, `cfg freq`,
 * `cfg region`) and this is no different.
 *
 * Quiet when the keys are absent -- that is the normal state of a station
 * that does not use the mode -- and loud only when they are there and wrong.
 */
static bool lora_both_from_cfg(void)
{
    const char *v = xcfg_get("both_ch", NULL);
    if (!v || !v[0]) return false;

    /* `<freq>,<bw_khz>,<sf>,<sync>[,<preamble>]`, the order a MeshCore node
     * answers `get radio` with plus the sync word. Frequency in MHz or
     * hertz, whichever was typed, which is the rule `cfg freq` already
     * uses: one channel is not written two ways in one config file. */
    char buf[48];
    snprintf(buf, sizeof buf, "%s", v);
    char *save = NULL;
    const char *f_s  = strtok_r(buf, ",", &save);
    const char *bw_s = strtok_r(NULL, ",", &save);
    const char *sf_s = strtok_r(NULL, ",", &save);
    const char *sy_s = strtok_r(NULL, ",", &save);
    const char *pr_s = strtok_r(NULL, ",", &save);
    if (!f_s || !bw_s || !sf_s || !sy_s) {
        ESP_LOGW(TAG, "[both] channel = \"%s\" is not "
                      "<freq>,<bw_khz>,<sf>,<sync>[,<preamble>]: both mode "
                      "stays unavailable", v);
        return false;
    }
    double mhz = atof(f_s);
    uint32_t hz = mhz > 10000.0 ? (uint32_t)mhz
                                : (uint32_t)(mhz * 1000000.0 + 0.5);
    esp_err_t e = xprslora_set_both(hz,
                                    (uint8_t)strtoul(sf_s, NULL, 10),
                                    (uint16_t)strtoul(bw_s, NULL, 10),
                                    (uint8_t)strtoul(sy_s, NULL, 16),
                                    pr_s ? (uint16_t)strtoul(pr_s, NULL, 10) : 0);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "[both] channel = \"%s\" is not one this radio can "
                      "take (%s): both mode stays unavailable", v,
                 esp_err_to_name(e));
        return false;
    }
    return true;
}

/* Move the radio and bring up whatever speaks on the new channel. [keep]
 * says whether this is the operator's choice, which is remembered, or a
 * turn of the rotation, which is not: `lora_mode` names the mode a station
 * was PUT in, and a rotation that wrote it every slice would be a flash
 * write every half minute for the life of the board. */
static esp_err_t lora_move_mode(xprslora_mode_t mode, bool keep)
{
    if (!s_board->lora) return ESP_ERR_NOT_SUPPORTED;
    esp_err_t err = xprslora_set_mode(mode);
    if (err != ESP_OK) return err;
    if (keep) xcfg_set("lora_mode", xprslora_mode_name(mode));
    /* Entering `both` ends a rotation, and the stored list has to go with
     * it or the next restart reads it and walks the radio off the shared
     * channel (bench, 2026-10-03). */
    if (xprslora_rotate_cleared()) {
        xcfg_set("lora_rotate", "");
        ESP_LOGI(TAG, "lora_rotate cleared: %s does not take turns",
                 xprslora_mode_name(mode));
    }
    if (mode == XPRSLORA_MODE_MESHTASTIC || mode == XPRSLORA_MODE_MESHCORE ||
        mode == XPRSLORA_MODE_BOTH)
        lora_start_bridge();
    return ESP_OK;
}

static esp_err_t lora_apply_mode(xprslora_mode_t mode)
{
    return lora_move_mode(mode, true);
}

/* The shortest turn, in seconds. 25 is not a round number, it is the one
 * the other networks' retry budgets give: a Meshtastic sender airs a DM
 * three times over 15 to 45 s and a MeshCore client three times over 20
 * to 25 s, so an absence longer than that loses the exchange outright
 * (docs/lora.md, "Taking turns on two networks"). */
static uint32_t lora_rotate_slice_s(void)
{
    const char *v = xcfg_get("lora_rotate_s", NULL);
    uint32_t s = v && v[0] ? (uint32_t)strtoul(v, NULL, 10) : 25u;
    return s ? s : 25u;
}

/* Start taking turns over the networks named in [list] ("meshtastic,
 * meshcore"). Each one is VISITED first, because a bridge is brought up
 * by entering its mode and the rotation only moves a radio between
 * networks that already speak. The radio comes back to where it started
 * if the rotation will not run. */
static esp_err_t lora_rotate_apply(const char *list)
{
    if (!s_board->lora) return ESP_ERR_NOT_SUPPORTED;
    if (!list || !list[0]) return ESP_ERR_INVALID_ARG;

    xprslora_mode_t modes[XPRSLORA_MODE_TABLE];
    int n = 0;
    char buf[64];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *tok = strtok(buf, ","); tok && n < XPRSLORA_MODE_TABLE;
         tok = strtok(NULL, ",")) {
        while (*tok == ' ') tok++;
        char *end = tok + strlen(tok);
        while (end > tok && (end[-1] == ' ' || end[-1] == '\r')) *--end = 0;
        xprslora_mode_t m;
        if (!xprslora_mode_parse(tok, &m)) {
            ESP_LOGW(TAG, "rotation: \"%s\" is not a LoRa mode", tok);
            return ESP_ERR_INVALID_ARG;
        }
        if (m == XPRSLORA_MODE_BOTH) {
            /* Refused where it was typed, not silently dropped later: a
             * `rotate` list naming this is an operator who meant one of the
             * two answers and got the other one's word. */
            ESP_LOGW(TAG, "rotation: \"%s\" serves both networks on one "
                          "channel already -- it is the alternative to taking "
                          "turns, not something to take turns with. Set "
                          "[lora] mode = both instead", tok);
            return ESP_ERR_INVALID_ARG;
        }
        modes[n++] = m;
    }
    if (n < 2) return ESP_ERR_INVALID_ARG;

    xprslora_mode_t home = xprslora_mode();
    int up = 0;
    for (int i = 0; i < n; i++) {
        /* false: a turn of the rotation is not the operator's choice of
         * mode, so `lora_mode` keeps naming what they asked for. */
        if (lora_move_mode(modes[i], false) == ESP_OK) up++;
        else ESP_LOGW(TAG, "rotation: %s would not start here",
                      xprslora_mode_name(modes[i]));
    }
    esp_err_t e = up >= 2 ? xprslora_rotate_start(modes, n,
                                                  lora_rotate_slice_s())
                          : ESP_ERR_INVALID_ARG;
    if (e != ESP_OK) {
        lora_move_mode(home, false);
        return e;
    }
    return ESP_OK;
}

/* What a person reads for a mode: what runs on the channel. */
static const char *lora_mode_label(xprslora_mode_t m)
{
    switch (m) {
    case XPRSLORA_MODE_XPRS:       return "XPRS";
    case XPRSLORA_MODE_MESHTASTIC: return "XPRS+Meshtastic";
    case XPRSLORA_MODE_MESHCORE:   return "XPRS+MeshCore";
    /* Not "both" on its own: the cell is narrow and "both" would read as a
     * promise that both networks are reached as they are. They are reached
     * on one channel they were PUT on (docs/lora.md). */
    case XPRSLORA_MODE_BOTH:       return "Both, one channel";
    default:                       return "?";
    }
}

/* What the user must press to change the selected setting. A board with a
 * keyboard says "Enter", because there a trackball click is too easy to make
 * by accident; a board with only buttons says "OK", which is its middle
 * button. The help text under each row has to agree with the bottom bar, or
 * the station is telling the user to press something that does nothing. */
static const char *ok_key(void)
{
    return (s_board && s_board->raw_key) ? "Enter" : "OK";
}
static void lease_tick(void);     /* cmd:zchan's lease, see zapi_chan */
static uint32_t now_ms(void);
static bool s_display_up;   /* the panel and LVGL are alive */

/*
 * Name the step that is starting, on the splash and in the log.
 *
 * Also drains stdin for 'S': ui_task is what normally answers a framedump
 * request, and during boot it does not exist yet -- without this there is no
 * way to photograph the splash WHILE the station is still coming up, which
 * is the only evidence that distinguishes a splash from a picture of a
 * finished boot.
 */
/* The console byte, if one is waiting (the UART is non-blocking). Under
 * QEMU the emulated UART has no console behind it and a getchar() there
 * aborted in newlib's lock or wedged the UI task into the task watchdog
 * mid-run (web chat conformance suite, 2026-11-06): the emulated board
 * reads no console. The HTTP API is its whole keyboard. */
/* Bytes the boot's splash steps read while looking for 'S', kept for the
 * console task: thrown away, they cut a cable's `cfg` line in two and its
 * tail reached the console as single keys. */
static char s_held_in[64];
static int  s_held_n, s_held_at;

static int console_raw_getc(void)
{
#ifdef XPRS_QEMU
    return EOF;
#else
    return getchar();
#endif
}

static int console_getc(void)
{
    if (s_held_at < s_held_n) return (unsigned char)s_held_in[s_held_at++];
    return console_raw_getc();
}

static void splash_step(const char *what)
{
    for (int i = 0; i < 8; i++) {
        int c = console_raw_getc();
        if (c <= 0) break;
        /* A lone S is the screenshot; anything else (an s inside
         * "cfg set ...") is kept whole for the console. */
        if (c == 'S' && s_held_n == 0) { xui_framedump(); continue; }
        if (s_held_n < (int)sizeof s_held_in) s_held_in[s_held_n++] = (char)c;
    }
    ESP_LOGI(TAG, "splash: %s", what);
    xui_splash_status(what);
}

/* Keyboard backlight: lit by a keypress, out after this many ms of none. */
#define KB_LIGHT_MS 5000
static bool     s_kb_lit;
static uint32_t s_kb_off_ms;

/*
 * Battery. The arithmetic moved to common/xprs_power, which learns this
 * cell's real full-to-empty runtime instead of guessing a percentage off a
 * voltage that sags every time the radio transmits. The bench-measured
 * constants that used to live here -- the 4300 mV "that is USB" clamp and the
 * 40 mV trend band -- moved with it unaltered.
 *
 * What is left here is the seam: the board owns the ADC, the gauge owns the
 * meaning, and this reads one from the other.
 */
static bool     s_screen_off;
static bool     s_touch_pressed;      /* a finger went down this tick */
static int      s_bat_pct_shown = -2; /* what the top bar last carried */
static int      s_bat_chg_shown = -1; /* ... and whether it drew the bolt */

/*
 * "1 day, 3 hours". Two units, largest first, and the second one dropped once
 * it is zero -- "2 days" reads better than "2 days, 0 hours".
 */
static void uptime_words(uint32_t secs, char *out, size_t cap)
{
    uint32_t d = secs / 86400, h = (secs / 3600) % 24;
    uint32_t m = (secs / 60) % 60, s = secs % 60;
    if (d)      snprintf(out, cap, h ? "%lu day%s, %lu hour%s" : "%lu day%s",
                         (unsigned long)d, d == 1 ? "" : "s",
                         (unsigned long)h, h == 1 ? "" : "s");
    else if (h) snprintf(out, cap, m ? "%lu hour%s, %lu min" : "%lu hour%s",
                         (unsigned long)h, h == 1 ? "" : "s",
                         (unsigned long)m);
    else if (m) snprintf(out, cap, "%lu min, %lu s",
                         (unsigned long)m, (unsigned long)s);
    else        snprintf(out, cap, "%lu s", (unsigned long)s);
}

static const char *bat_state_name(void)
{
    return xpwr_state_name();
}

static void battery_tick(void)
{
    if (!s_board->battery_mv) return;
    uint32_t now = now_ms();
    if (!xpwr_should_sample(now)) return;
    xpwr_feed(s_board->battery_mv(), now);

    /* The top bar, and only when what it SHOWS has actually changed -- a
     * label rewrite is a full-width redraw of the orange strip.
     *
     * Both halves are compared, not just the number. Watching the percentage
     * alone was wrong in the one case that matters most: plug a full station
     * in and the charge stays at 100 while the state goes to charging, so the
     * bolt never appeared. Caught on the bench, from a screenshot, which is
     * the only place it could have been caught. */
    int pct = xpwr_pct();
    int chg = (xpwr_state() == XPWR_CHARGING);
    if (pct != s_bat_pct_shown || chg != s_bat_chg_shown) {
        s_bat_pct_shown = pct;
        s_bat_chg_shown = chg;
        xui_set_battery(pct, chg);
    }

    char warn[96];
    if (xpwr_warning(warn, sizeof warn)) xui_set_note(warn);
}

static void screen_wake(const char *why)
{
    if (!s_screen_off) return;
    s_screen_off = false;
    if (s_board->screen_power) s_board->screen_power(true);
    xui_flush_enable(true);
    xui_activity();
    ESP_LOGI(TAG, "screen: wake (%s)", why);
}

static void screen_tick(void)
{
    if (!s_board->screen_power) return;

    /*
     * Back on power: light up, the way a phone does when you plug it in.
     *
     * Without this the screen was a one-way door. Blanking is gated on the
     * trend saying "discharging", and the trend is a guess below the USB
     * line -- so a station could take one dip, go dark, be put back on the
     * charger, and stay dark until somebody touched it. Seen on the bench:
     * `"state":"charging"` and `"screen":"off"` in the same /api/status.
     *
     * The board this was found on reads 4276-4366 mV on USB, where the one
     * the 4300 mV clamp was tuned against read 4456-4568. Same model, same
     * firmware, 200 mV apart -- which is the whole argument for not trusting
     * a threshold to be the only way out of a dark screen.
     */
    if (s_screen_off) {
        if (xpwr_state() == XPWR_CHARGING) screen_wake("power");
        return;
    }
    /* 60 s, not 120. The backlight is the single largest load on this board
     * whenever it is lit, and two minutes of lighting an empty room is the
     * cheapest minute in the whole power budget to give back. Still a config
     * key, still 0 for never. */
    int off_s = atoi(xcfg_get("screen_off_s", "60"));
    if (off_s <= 0) return;                         /* 0 = never */
    if (xpwr_state() != XPWR_DISCHARGING) return;   /* on power: stay lit */
    if (xui_idle_ms() < (uint32_t)off_s * 1000u) return;
    s_screen_off = true;
    xui_flush_enable(false);
    s_board->screen_power(false);
    ESP_LOGI(TAG, "screen: off after %d s idle on battery", off_s);
}

static void kb_light_tick(int kb)
{
    if (!s_board->kb_backlight) return;
    uint32_t now = now_ms();
    if (kb > 0) {
        if (!s_kb_lit) { s_board->kb_backlight(true); s_kb_lit = true;
                         ESP_LOGD(TAG, "kbd light 1"); }
        s_kb_off_ms = now + KB_LIGHT_MS;
    } else if (s_kb_lit && (int32_t)(now - s_kb_off_ms) >= 0) {
        s_board->kb_backlight(false); s_kb_lit = false;
        ESP_LOGD(TAG, "kbd light 0");
    }
}

static int s_stats_view;  /* Stats panel: 0 = 10 min, 1 = hour, 2 = day */
/* Rotate: C on the home panel starts a 30 s tour of Home, Stats, Chat;
 * any button ends it and hands the wheel back. */
static bool s_rotate;
static uint64_t s_rotate_next_us;      /* total ever, ring position = s_flow_n % FLOW_MAX */

/*
 * Catching up with other archivers (36.10), one row per peer.
 *
 * What was here was a single parked ask on a fixed ten-minute clock, and it
 * could not page: the ask carried only `since:`, and a `code:206` -- the
 * responder saying "there is more" -- was never acted on anywhere in this
 * firmware. It was only ever SENT. So a board that had been away for a day
 * asked once, was handed twelve records, and stopped; the rest of the hole
 * stayed a hole until somebody power-cycled it into asking again.
 *
 * Now each peer has its own cadence (36.10.2, the ladder in xcadence.c) and
 * its own continuation mark. A 206 is followed with `until:` set to the
 * oldest record the page brought, which walks the window backwards until the
 * peer says 200.
 *
 * `resume` is checked for PROGRESS. A responder that answers the same
 * `until:` with the same page is stalled, not busy, and the difference
 * matters: read as activity it would be asked faster and faster forever,
 * which is the load 36.10.2 exists to prevent. Two pages that do not move
 * the mark end the chain and count as quiet.
 */
/*
 * What makes a peer worth leaning on (XPRS.md 12.9.4), read off its beacon.
 *
 * "None of this is a separate role": an always-on archiver is DEEP, AWAKE and
 * ADDRESSABLE, and every one of those is already on the `t:service` this
 * station receives -- `count:` (13.0.1, records held), `uptime:` (10.5) and
 * the lane it arrived on. Ten thousand records is more than a pocket device
 * or this board will ever hold; a week awake is a machine that is plugged in.
 */
#define ALWAYS_ON_MIN_RECORDS  10000u
#define ALWAYS_ON_MIN_UPTIME_S (7u * 24u * 3600u)

/* `uptime:`/`lifetime:` as seconds. Section 10.5 asks for `26h`, not
 * `94340s` -- "their meaning changes by the hour" -- so a reader that wants a
 * number parses the shorthand. Unknown text is no claim, which is 0. */
static uint32_t xprs_qty_seconds(const char *v)
{
    if (!v || !v[0]) return 0;
    char *end = NULL;
    unsigned long n = strtoul(v, &end, 10);
    if (!end || end == v) return 0;
    switch (*end) {
        case 'd': case 'D': return (uint32_t)(n * 86400u);
        case 'h': case 'H': return (uint32_t)(n * 3600u);
        case 'm': case 'M': return (uint32_t)(n * 60u);
        default:            return (uint32_t)n;   /* bare is seconds */
    }
}

#define CU_PEERS 6
typedef struct {
    char     call[XPRS_CALL_LEN];
    char     bearer[7];
    uint32_t interval_s;      /* what the ladder says, for this peer */
    uint32_t next_ask_s;      /* uptime seconds; 0 = never asked */
    uint32_t last_news_s;     /* uptime when it last had something to say */
    uint32_t since;           /* the window this chain is filling */
    uint32_t resume;          /* the 206 continuation mark, 0 = fresh ask */
    uint32_t oldest_seen;     /* oldest ts of the page now arriving */
    uint32_t ask_at_s;        /* uptime the outstanding ask went out */
    uint16_t rows;            /* records this peer served since the ask */
    uint8_t  stalls;          /* continuations that moved nothing */
    bool     deep;            /* worth leaning on: 12.9.4's qualities */
    bool     await;           /* an ask is out and unanswered */
    bool     used;
} cu_peer_t;
static cu_peer_t s_cu_peers[CU_PEERS];

/* The one ask waiting for idx_task, which owns the signing stack. */
static struct {
    char call[XPRS_CALL_LEN];
    char bearer[7];
    uint32_t since;
    uint32_t until;
    volatile bool pending;
} s_cu;

static cu_peer_t *cu_find(const char *call, bool create)
{
    cu_peer_t *free_row = NULL, *oldest = &s_cu_peers[0];
    for (int i = 0; i < CU_PEERS; i++) {
        cu_peer_t *r = &s_cu_peers[i];
        if (r->used && strcasecmp(r->call, call) == 0) return r;
        if (!r->used && !free_row) free_row = r;
        if (r->used && r->next_ask_s < oldest->next_ask_s) oldest = r;
    }
    if (!create) return NULL;
    cu_peer_t *r = free_row ? free_row : oldest;
    memset(r, 0, sizeof *r);
    snprintf(r->call, sizeof r->call, "%s", call);
    r->interval_s = xcadence_initial();
    r->used = true;
    return r;
}

/*
 * The `since:` a chain starts from.
 *
 * Normally the newest record already on disk when this station booted -- the
 * hole begins where the archive stopped (36.10). But an EMPTY store used to
 * mean "nothing missed", and that is exactly backwards: a station whose
 * archive has just been wiped, or which has never had one, has missed
 * everything there is. It sat next to an always-on archiver holding eighteen
 * thousand records and never asked it a single question.
 *
 * A bounded bootstrap instead: a day back. The peer's budgets and the 206
 * chain decide how fast that arrives, and one day is a hole a board can
 * actually fill rather than a request to replay the world.
 */
#define CU_BOOTSTRAP_SEC (24u * 3600u)

static uint32_t cu_since_floor(void)
{
    const uint32_t newest = s_index ? xprsindex_boot_newest_ts(s_index) : 0;
    const uint32_t now = xst_epoch_now();
    /* A store opened before the clock was set may still carry a newest
     * from the future (xi_ts_future): never ask from there. */
    if (newest && !(now && newest > now)) return newest;
    return now > CU_BOOTSTRAP_SEC ? now - CU_BOOTSTRAP_SEC : 0;
}

/*
 * The peer whose page is arriving, if any.
 *
 * A replay carries the ORIGINAL AUTHOR's `f:`, not the replaying station's --
 * that is the whole point of 36.2, the author's bytes and the author's
 * signature. So rows cannot be attributed by looking at who signed them, and
 * attributing them that way is what made a chain die after one page here: the
 * dongle replayed twenty thousand records written by other stations, none of
 * them counted, `oldest_seen` stayed 0, and the 206 fell through to "nothing
 * new" and ended the chain as quiet. Only one ask is in flight at a time, so
 * there is exactly one peer a page can belong to.
 */
static cu_peer_t *cu_awaiting(void)
{
    for (int i = 0; i < CU_PEERS; i++)
        if (s_cu_peers[i].used && s_cu_peers[i].await) return &s_cu_peers[i];
    return NULL;
}

/* How old a record must be to count as REPLAYED rather than as live traffic
 * that happened to arrive mid-page. The phone uses the same minute. */
#define CU_REPLAY_AGE_SEC 60

/* A board archives whether or not anybody is looking at it, so the phone's
 * hidden floor does not map: what bounds this station is the PEER's budget,
 * never a screen. */
static void cu_answered(cu_peer_t *r, xc_answer_t a, uint32_t now_s)
{
    const uint32_t silent = r->last_news_s ? now_s - r->last_news_s : 0;
    r->interval_s = xcadence_next(r->interval_s, a,
                                  r->deep ? XC_FAST : XC_ORDINARY,
                                  true, silent);
    r->next_ask_s = now_s + xcadence_jitter(r->interval_s, now_s);
    r->await = false;
    r->rows = 0;
    r->oldest_seen = 0;
    if (a == XC_NEWS) r->last_news_s = now_s;
}

/* Marks the room a heard saying belongs to as having something new in it.
 * Defined with the rest of the chat panel, below. */
static void chat_note_unread(const xprs_t *p);

/* The card is the one thing an install must not fight: an erase of the
 * other slot while the index is mid-write is how a station comes back with
 * a corrupt archive on top of a corrupt update. */
/* Stand the station down for the length of an install.
 *
 * Pausing the index writer is not the expensive part. This board reaches
 * steady state with about 7 KB of free heap, and an image it fetches for
 * itself needs an HTTP client, a 2 KB manifest buffer and a socket --
 * docs/device.md puts the floor at roughly 25 KB. The first attempt timed
 * out at eight seconds without the server ever seeing the request.
 *
 * The hotspot looked like the answer and is not. The boot trace says
 * `heap after hotspot: 30,448`, down from 139,440, so the SoftAP and its
 * DHCP server and netif cost about 109 KB -- but dropping to WIFI_MODE_STA
 * gives back only 3,312 of them (measured: 7,628 -> 10,940). The rest was
 * claimed when the interface was created and is not returned by a mode
 * change; freeing it would mean tearing the netif down, which is a
 * different and much more invasive change. Three kilobytes is still worth
 * having for the duration, and the AP comes back afterwards -- including
 * on the failure path, because a refused image must not cost the station
 * its hotspot until someone power-cycles it.
 *
 * It is not enough to fetch with. At about 11 KB free this board is still
 * under the ~25 KB floor in docs/device.md, and esp_https_ota_begin()
 * answers ESP_ERR_NO_MEM. Both shipping boards are therefore given their
 * images rather than fetching them; see device.md 6.2. */
static bool s_ap_stood_down;

static void ota_quiesce(bool quiet)
{
    if (s_index) xprsindex_pause_writes(s_index, quiet);

    unsigned before = (unsigned)esp_get_free_heap_size();
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) == ESP_OK) {
        if (quiet && mode == WIFI_MODE_APSTA) {
            if (esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK) {
                s_ap_stood_down = true;
                ESP_LOGW(TAG, "hotspot down for the install: heap %u -> %u",
                         (unsigned)before,
                         (unsigned)esp_get_free_heap_size());
            }
        } else if (!quiet && s_ap_stood_down) {
            s_ap_stood_down = false;
            if (esp_wifi_set_mode(WIFI_MODE_APSTA) == ESP_OK)
                ESP_LOGI(TAG, "hotspot back up");
        }
    }

    /* And the LoRa bridge's worker, which is six kilobytes of stack doing
     * nothing an install needs (docs/esp32.md, "Quiesce means hand
     * resources back"). */
    xprslora_mc_pause(quiet);

    if (quiet) ESP_LOGW(TAG, "storage paused: an update is being installed");
    else       ESP_LOGI(TAG, "storage resumed");
}

/*
 * XPRS.md 25.9: owning a station, and what the owner sets.
 *
 * Both halves are parked for idx_task, like every other job that verifies a
 * signature or writes configuration: the radio task decides only that this
 * looks like ours to answer.
 */
static struct {
    char wire[XPRS_MAX_WIRE + 1];
    int  len;
    char bearer[8];
    volatile bool pending;
} s_pol;                       /* a cmd:set carrying policy keys */

/*
 * Senders whose cmd:set could not be verified, so the next one from them is
 * not parked at all. A verify is a secp256k1 on idx_task, the task that
 * owns everything else this station does; a stranger who can make it run
 * four times a second by airing junk addressed to us is a stranger who can
 * take the station off the air. An owner's commands verify and earn no
 * strike, however often the phone re-airs them. RAM only, six strikes in
 * ten minutes, four senders remembered.
 */
#define SETBAD_MAX    6
#define SETBAD_WIN_S  600
static struct { char call[12]; uint32_t when[SETBAD_MAX]; } s_setbad[4];

static bool setbad_over(const char *call, uint32_t now_s)
{
    for (int a = 0; a < 4; a++) {
        if (strcasecmp(s_setbad[a].call, call) != 0) continue;
        int n = 0;
        for (int i = 0; i < SETBAD_MAX; i++)
            if (s_setbad[a].when[i] && now_s - s_setbad[a].when[i] < SETBAD_WIN_S) n++;
        return n >= SETBAD_MAX;
    }
    return false;
}

static void setbad_note(const char *call, uint32_t now_s)
{
    int slot = 0;
    for (int a = 0; a < 4; a++) {
        if (strcasecmp(s_setbad[a].call, call) == 0) { slot = a; goto have; }
        if (!s_setbad[a].call[0]) slot = a;
    }
    snprintf(s_setbad[slot].call, sizeof s_setbad[0].call, "%s", call);
    memset(s_setbad[slot].when, 0, sizeof s_setbad[0].when);
have:
    for (int i = 0; i < SETBAD_MAX; i++)
        if (!s_setbad[slot].when[i] || now_s - s_setbad[slot].when[i] >= SETBAD_WIN_S) {
            s_setbad[slot].when[i] = now_s ? now_s : 1;
            break;
        }
}

static struct {
    char to[XPRS_CALL_LEN];
    char bearer[8];
    volatile bool pending;
} s_qpol;                      /* a q:policy to answer */

/* Where the station is: its owners' phones in reach asked (XPRS.md 8,
 * `t:request d:<owner> q:pos`), for the web chat's Location card. A phone
 * answers a station its owner owns, with its own fix, signed and addressed
 * to us (the core's _onPosAsk). The answer is taken only from a phone we
 * asked, within two minutes, signed by its key; the point is then the
 * station's (xwc_pos_found), and what goes out is still the square its
 * administrator chose to share. The same rules as the T1000-E card's. */
#define POSASK_MAX    3
#define POSASK_NEAR_S 180          /* heard directly this recently */
#define POSASK_WAIT_S 120
static struct {
    char to[POSASK_MAX][XPRS_CALL_LEN];
    char bearer[POSASK_MAX][8];
    int n;
    uint32_t at_s;               /* when the asks went out */
    volatile bool pending;       /* asks to send, on idx_task */
} s_posask;
static struct {
    char wire[XPRS_MAX_WIRE + 1];
    int len;
    volatile bool pending;       /* an answer to check, on idx_task */
} s_posans;
static bool api_is_owner(const char *call);

/* The last cmd:set this station answered with a verdict (11.10). A phone's
 * Bluetooth advertisement repeats until the phone stops it, so the same
 * command arrives many times: the radio side drops copies for fifteen
 * seconds, and idx_task answers a later copy with what IS now rather than
 * refusing it as a replay. Written on idx_task only; the radio side reads
 * [id] and [answered_ms] and a torn read costs one extra parse. */
static struct {
    char     id[8];
    uint32_t answered_ms;
} s_cmdset_last;

/* A WiFi join someone is waiting to hear the end of (11.10): who asked, by
 * which command, on which bearer, and until when. The event handler only
 * sets flags; idx_task signs and airs the answer. */
static struct {
    char     to[16];
    char     id[8];
    char     bearer[8];
    uint32_t deadline_ms;
    volatile bool    active;
    volatile bool    got_ip;
    volatile uint8_t fails;
    volatile uint8_t reason;       /* the last disconnect's reason code */
    /* The network that worked before this join, kept until the new one
     * does. A wrong password typed by the owner used to REPLACE the working
     * one, and a station reached over that very network was gone for good:
     * the 500 it aired left by a link it no longer had (T-Dongle over the
     * LAN, 2026-09-12). Now it goes back, and answers from there. */
    char     prev_ssid[33];
    char     prev_pass[64];
    volatile bool    reverting;
    uint8_t  fail_reason;          /* why the NEW network failed */
} s_wjoin;
static void wifi_join_arm(const char *to, const char *id, const char *bearer,
                          const char *old_ssid, const char *old_pass);
/* Joins asked for by a person at the station rather than over the air:
 * the hotspot page (POST /api/wifi, on the HTTP task) or the station's own
 * screen (on the UI task). Parked for idx_task, which owns s_ssid and the
 * NVS writes; the verdict comes back in s_wweb_state/s_wweb_why, and both
 * askers read it from there. WREQ_FORGET is the screen's alone. */
enum { WWEB_IDLE, WWEB_JOINING, WWEB_JOINED, WWEB_FAILED };
enum { WREQ_JOIN = 0, WREQ_JOIN_KNOWN, WREQ_FORGET };
static struct {
    volatile bool pending;      /* the slot is taken (under s_wweb_mux)  */
    volatile bool ready;        /* and filled: idx_task may read it      */
    uint8_t op;
    char ssid[33];
    char pass[64];
} s_wweb_req;
static portMUX_TYPE s_wweb_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint8_t s_wweb_state;
static char s_wweb_why[32];
static volatile uint8_t s_wk_gen;      /* bumped on every save of the list */
/* An owner's ssid: that came without its pass: (11.10, the two-packet
 * case), held here until the pass: arrives. Not in s_ssid: the station
 * stays on the network it has until the new one is joined, and nothing is
 * stored until it has been. Only idx_task touches it. */
static XPRS_PSRAM_BSS char s_wset_ssid[33];
/* A network OFFERED by somebody local who is NOT the owner (11.9.1): over
 * BLE/ESP-NOW/LAN anyone in range may hand the station a way back onto the
 * internet, but a stranger must not be able to pull it off a network that
 * works. So their offer is held here, RAM only, and NOT applied while the
 * station has a working link: wk_tick tries it only after the current
 * network is down and every remembered (known-good) one has failed, and it
 * reaches the persisted list only by then giving an address, like any other
 * (wk_note). Lost on reboot by design -- nothing a stranger said is kept
 * until it has actually worked. */
static XPRS_PSRAM_BSS struct { char ssid[33]; char pass[64]; bool valid; } s_wcand;
static volatile bool s_wk_gotip;       /* set by the event handler */
static volatile bool s_net_up;         /* an address, for rns_net_up: set by the event handlers */
static bool s_wk_inet_noted;
static uint32_t s_wk_noinet_since;     /* ms; 0 while the internet answers */
static uint32_t s_wk_next_ms;          /* no rotation before this */
static int s_wk_rot;                   /* networks tried since one worked */
/* The network search on the settings page (GET/POST /api/wifi/scan). */
#define WSCAN_MAX 12
enum { WSCAN_IDLE, WSCAN_WANT, WSCAN_RUNNING, WSCAN_DONE, WSCAN_FAILED };
typedef struct { char ssid[33]; int8_t rssi; uint8_t open; } wscan_t;
static XPRS_PSRAM_BSS wscan_t s_scan[WSCAN_MAX];
static int s_scan_n;
static volatile uint8_t s_scan_state;
static volatile bool s_scan_event;      /* WIFI_EVENT_SCAN_DONE, from the handler */
static uint32_t s_scan_deadline;
static char s_scan_why[32];

/* The hotspot, switched by an owner, after the answer has gone out on it. */
static volatile int s_ap_want = -1;   /* -1 nothing to do, 0 off, 1 on */
/* Whether Bluetooth was brought up at this start: the radio a ble_on
 * change reaches only at the next one (cmd:zbearers says /restart). */
static bool s_ble_started;

/* A restart an owner's command asked for (11.10), taken once its answer has
 * had the four seconds it needs to leave: a new key, or a new LoRa mode. */
static volatile bool s_rekey_reboot;
static uint32_t      s_rekey_at_ms;
static const char   *s_restart_why = "the new key";



/* A repeat of the command that changed the key, still addressed to the old
 * callsign: the phone re-sends until it hears the 200, and on a weak link the
 * first two can be lost. Answered from the new callsign until the command's
 * window closes (seen_note sets it, idx_task answers). */
static volatile bool s_keyres_repeat;
static char     s_keyres_old[12];
static char     s_keyres_id[8];

#if CONFIG_XPRS_LORA
/* ── A carrier: firmware for another station, delivered for its owner ─────
 *
 * docs/update-carriers.md 2.2, XPRS.md 11.8. The owner signs the TARGET's
 * cmd:update and, for us, `cmd:zcarry to: r: bearer: src: apv:`; we check
 * both and the publisher's approval, fetch the image from the folder we
 * already follow (xfw_errand) into /idx/carry.bin, and xcarry delivers it
 * on XPRS LoRa within its share of the hour. Everything here runs on
 * idx_task; the radio side only queues what it hears for it. */
#define CARRY_RING   4
#define CARRY_IMG    "/idx/carry.bin"
#define CARRY_ST     "/idx/carry.st"
/* The rings the radio's task fills and idx_task drains, and the scratch the
 * verdict needs: one block, claimed at boot on a LoRa board (PSRAM where
 * there is some), so nothing of it sits in internal .bss -- the T-Deck's
 * internal heap is what it runs short of (docs/esp32.md). */
typedef struct {
    struct { char w[XPRS_MAX_WIRE + 1]; int len; } held[CARRY_RING];
    struct { volatile bool pending; char wire[XPRS_MAX_WIRE + 1]; int len; char bearer[12]; } zc;
    /* What the target says back (results) and its XBLOB-L frames. */
    struct { char w[XPRS_MAX_WIRE + 1]; int len; volatile bool used; } res[CARRY_RING];
    struct { uint8_t f[256]; int len; volatile bool used; } frm[8];
    char uw[XPRS_MAX_WIRE + 1], cw[XPRS_MAX_WIRE + 1];
    uint8_t st[XCARRY_SNAP_MAX + 32];
} carry_io_t;
static carry_io_t *s_cio;
static uint8_t s_heldcmd_w;
static portMUX_TYPE s_carry_mux = portMUX_INITIALIZER_UNLOCKED;
static xcarry_t *s_carry;
static FILE *s_carry_f;
static char s_carry_bearer[12], s_carry_zid[8], s_carry_target[16];
static xprslora_mode_t s_carry_home;
static bool s_carry_moved;

static void ota_answer(const char *to, const char *bearer, const char *id,
                       int code, const char *msg);
static bool carry_active(void) { return s_carry && xcarry_busy(s_carry); }

/* The radio's task: a foreign owner command we may be told to deliver, the
 * zcarry itself, and the target's answers while we carry to it. All RAM. */
static void carry_on_wire(const xprs_t *sp, const char *wire, int len, const char *bearer)
{
    if (!s_cio) return;
    char type[16];
    xprs_type(sp, type, sizeof type);
    if (strcmp(type, "command") == 0) {
        char cmd[16] = "", dst[16] = "";
        if (!xprs_get_str(sp, "cmd", cmd, sizeof cmd)) return;
        xprs_get_str(sp, "d", dst, sizeof dst);
        if (strcmp(cmd, "zcarry") == 0) {
            if (!dst[0] || !is_self(dst) || s_cio->zc.pending || len > XPRS_MAX_WIRE) return;
            memcpy(s_cio->zc.wire, wire, (size_t)len); s_cio->zc.wire[len] = 0; s_cio->zc.len = len;
            snprintf(s_cio->zc.bearer, sizeof s_cio->zc.bearer, "%s", bearer);
            s_cio->zc.pending = true;
            return;
        }
        if ((strcmp(cmd, "update") == 0 || strcmp(cmd, "zchan") == 0) && dst[0] && !is_self(dst) &&
            xprs_get(sp, "sig", NULL) && !xprs_get(sp, "via", NULL) && len <= XPRS_MAX_WIRE) {
            portENTER_CRITICAL(&s_carry_mux);
            uint8_t w = s_heldcmd_w;
            memcpy(s_cio->held[w].w, wire, (size_t)len); s_cio->held[w].w[len] = 0; s_cio->held[w].len = len;
            s_heldcmd_w = (uint8_t)((w + 1) % CARRY_RING);
            portEXIT_CRITICAL(&s_carry_mux);
        }
        return;
    }
    if (strcmp(type, "result") == 0 && carry_active()) {
        char from[16] = "";
        if (!xprs_get_str(sp, "f", from, sizeof from) || strcasecmp(from, s_carry_target) != 0) return;
        portENTER_CRITICAL(&s_carry_mux);
        for (int i = 0; i < CARRY_RING; i++) {
            if (s_cio->res[i].used || len > XPRS_MAX_WIRE) continue;
            memcpy(s_cio->res[i].w, wire, (size_t)len); s_cio->res[i].w[len] = 0;
            s_cio->res[i].len = len; s_cio->res[i].used = true;
            break;
        }
        portEXIT_CRITICAL(&s_carry_mux);
    }
}

static void carry_on_blob(const uint8_t *f, int len, int rssi)
{
    (void)rssi;
    if (!s_cio || !carry_active() || len <= 0 || len > 256) return;
    portENTER_CRITICAL(&s_carry_mux);
    for (int i = 0; i < 8; i++) {
        if (s_cio->frm[i].used) continue;
        memcpy(s_cio->frm[i].f, f, (size_t)len); s_cio->frm[i].len = len; s_cio->frm[i].used = true;
        break;
    }
    portEXIT_CRITICAL(&s_carry_mux);
}

/* ── xcarry's world ── */
static uint32_t cy_now_ms(void *c) { (void)c; return now_ms(); }
static uint32_t cy_now_s(void *c) { (void)c; time_t t = time(NULL); return t > 1700000000 ? (uint32_t)t : 0; }
static bool cy_wire(void *c, const char *w, int n) { (void)c; return xprslora_send(w, n); }
static int  cy_frame(void *c, const uint8_t *f, int n)
{
    (void)c;
    int rc = xprslora_send_blob(f, n);
    return rc == 0 ? XBLOB_SEND_OK : rc == -2 ? XBLOB_SEND_BUSY : -1;
}
static uint32_t cy_air(void *c, int n) { (void)c; return xprslora_airtime_ms(n); }
static uint32_t cy_free(void *c)
{
    (void)c;
    xb_duty_report_t r; xprslora_duty(&r);
    return r.budget_ms ? r.free_ms : 0xFFFFFFFFu;
}
static uint32_t cy_budget(void *c) { (void)c; xb_duty_report_t r; xprslora_duty(&r); return r.budget_ms; }
static int cy_read(void *c, uint32_t off, uint8_t *dst, int cap)
{
    (void)c;
    if (!s_carry_f || fseek(s_carry_f, (long)off, SEEK_SET) != 0) return -1;
    return (int)fread(dst, 1, (size_t)cap, s_carry_f);
}
static bool cy_full(void *c) { (void)c; return true; }   /* the folder holds full images */
static void cy_report(void *c, int code, const char *m)
{
    (void)c;
    if (s_carry) ota_answer(s_carry->job.owner, s_carry_bearer, s_carry_zid, code, m);
    ESP_LOGW(TAG, "carry: %d %s", code, m ? m : "");
}
static void cy_save(void *c, const void *st, int len)
{
    (void)c;
    if (!st) {
        remove(CARRY_ST);
        if (s_carry_f && s_carry && !xcarry_busy(s_carry)) { fclose(s_carry_f); s_carry_f = NULL; remove(CARRY_IMG); }
        return;
    }
    FILE *f = fopen(CARRY_ST, "wb");
    if (!f) return;
    fwrite(s_carry_zid, 1, sizeof s_carry_zid, f);
    fwrite(s_carry_bearer, 1, sizeof s_carry_bearer, f);
    fwrite(st, 1, (size_t)len, f);
    fclose(f);
}
static void cy_chan(void *c, bool xprs)
{
    (void)c;
    if (xprs) {
        if (xprslora_mode() == XPRSLORA_MODE_XPRS) return;
        s_carry_home = xprslora_mode();
        s_carry_moved = xprslora_set_mode(XPRSLORA_MODE_XPRS) == ESP_OK;
    } else if (s_carry_moved) {
        xprslora_set_mode(s_carry_home);
        s_carry_moved = false;
    }
}
static const xcarry_ops_t k_carry_ops = {
    NULL, cy_now_ms, cy_now_s, cy_wire, cy_frame, cy_air, cy_free, cy_budget,
    cy_read, cy_full, cy_report, cy_save, cy_chan,
};

/* ── the folder errand's sink: /idx/carry.bin ── */
/* The publisher approved these bytes for this board: as an image
 * (xprsfw1), or as the compressed stream an nRF52 station takes
 * (xprsfwz1, docs/update-carriers.md 2.1). Either may be carried. */
static bool cy_approval_ok(const char *board, const char *ver, uint32_t size, const uint8_t sha[32], const char *sig85)
{
    uint8_t pub[32], digest[32], sig[XPRSSIG_LEN];
    if (!xota_publisher_key(pub)) return false;
    if (xprssig_b85_decode(sig85, strlen(sig85), sig, sizeof sig) != XPRSSIG_LEN) return false;
    char hex[65], line[160];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", sha[i]);
    static const char *const kinds[] = { "xprsfw1", "xprsfwz1" };
    for (int k = 0; k < 2; k++) {
        int n = snprintf(line, sizeof line, "%s %s %s %lu %s", kinds[k], board, ver, (unsigned long)size, hex);
        xprs_sha256((const uint8_t *)line, (size_t)n, digest);
        if (xprssig_verify(digest, sig, pub)) return true;
    }
    return false;
}
static bool ce_begin(const char *board, const char *version, size_t size, const uint8_t sha[32])
{
    if (!s_carry || size != s_carry->job.size || strcmp(version, s_carry->job.ver) != 0 ||
        memcmp(sha, s_carry->job.sha, 32) != 0) return false;
    /* A carrier never sends what it could not install by the same rule
     * (11.8): the publisher's approval for THIS board, version and image. */
    if (!cy_approval_ok(board, version, (uint32_t)size, sha, s_carry->job.sig85)) {
        ESP_LOGW(TAG, "carry: the approval does not verify for %s %s", board, version);
        return false;
    }
    if (s_carry_f) fclose(s_carry_f);
    s_carry_f = fopen(CARRY_IMG, "w+b");
    return s_carry_f != NULL;
}
static bool ce_write(const uint8_t *d, size_t n) { return s_carry_f && fwrite(d, 1, n, s_carry_f) == n; }
static bool ce_finish(void)
{
    if (!s_carry_f || !s_carry) return false;
    fflush(s_carry_f);
    /* The whole file against the digest the owner signed. */
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h); mbedtls_sha256_starts(&h, 0);
    uint8_t buf[512], sha[32];
    fseek(s_carry_f, 0, SEEK_SET);
    size_t got, total = 0;
    while ((got = fread(buf, 1, sizeof buf, s_carry_f)) > 0) { mbedtls_sha256_update(&h, buf, got); total += got; }
    mbedtls_sha256_finish(&h, sha); mbedtls_sha256_free(&h);
    if (total != s_carry->job.size || memcmp(sha, s_carry->job.sha, 32) != 0) return false;
    xcarry_image_ready(s_carry);
    return true;
}
static void ce_abort(void) { if (s_carry_f) { fclose(s_carry_f); s_carry_f = NULL; } remove(CARRY_IMG); }
static void ce_failed(const char *why) { if (s_carry) xcarry_fetch_failed(s_carry, 404, why); }
static const xfw_errand_sink_t k_carry_sink = { ce_begin, ce_write, ce_finish, ce_abort, ce_failed };

/* A held foreign command: by id, signed by [owner], for [to]. */
static bool carry_held(const char *want_cmd, const char *id, const char *owner, const char *to,
                       char *wire_out, xprs_t *out)
{
    for (int i = 0; i < CARRY_RING; i++) {
        char w[XPRS_MAX_WIRE + 1]; int len;
        portENTER_CRITICAL(&s_carry_mux);
        len = s_cio->held[i].len; memcpy(w, s_cio->held[i].w, (size_t)len + 1);
        portEXIT_CRITICAL(&s_carry_mux);
        if (len <= 0) continue;
        xprs_t p;
        if (!xprs_parse(w, len, &p)) continue;
        char cmd[16] = "", f[16] = "", d[16] = "", hid[8];
        xprs_get_str(&p, "cmd", cmd, sizeof cmd);
        xprs_get_str(&p, "f", f, sizeof f);
        xprs_get_str(&p, "d", d, sizeof d);
        if (strcmp(cmd, want_cmd) || strcasecmp(f, owner) || strcasecmp(d, to)) continue;
        xprs_id(&p, hid);
        if (id && id[0] && strcmp(hid, id) != 0) continue;
        uint8_t pub[32];
        if (!xauth_owner_key_of(f, pub) || !xprsid_verify(&p, pub)) continue;
        char ts[24] = "";
        xprs_get_str(&p, "ts", ts, sizeof ts);
        uint32_t e = xauth_ts_epoch(ts), now = cy_now_s(NULL);
        if (!e || !now || (now > e ? now - e : e - now) > XCARRY_WINDOW_S) continue;
        memcpy(wire_out, w, (size_t)len + 1);
        *out = p;
        return true;
    }
    return false;
}

static bool unhex32(const char *h, uint8_t out[32])
{
    if (strlen(h) != 64) return false;
    for (int i = 0; i < 32; i++) { unsigned v; if (sscanf(h + 2 * i, "%2x", &v) != 1) return false; out[i] = (uint8_t)v; }
    return true;
}

static void carry_zcarry(void)
{
    xprs_t z;
    char bearer[12];
    snprintf(bearer, sizeof bearer, "%s", s_cio->zc.bearer);
    bool ok = xprs_parse(s_cio->zc.wire, s_cio->zc.len, &z);
    s_cio->zc.pending = false;
    if (!ok) return;
    char id[8] = "", from[16] = "";
    int prev = 0;
    xauth_verdict_t v = xauth_check(&z, s_call, id, from, &prev);
    if (v == XAUTH_SILENT) return;
    if (v == XAUTH_REPEAT) { ota_answer(from, bearer, id, prev, "repeat"); return; }
    if (v == XAUTH_403) { ota_answer(from, bearer, id, 403, "not on the allow list"); return; }
    if (v == XAUTH_408) { ota_answer(from, bearer, id, 408, NULL); return; }
    if (v == XAUTH_429) { ota_answer(from, bearer, id, 429, "busy"); return; }
    char to[16] = "", r[8] = "", brr[8] = "", src[8] = "", stop[4] = "", apv[72] = "";
    xprs_get_str(&z, "to", to, sizeof to);
    xprs_get_str(&z, "r", r, sizeof r);
    xprs_get_str(&z, "bearer", brr, sizeof brr);
    xprs_get_str(&z, "src", src, sizeof src);
    xprs_get_str(&z, "stop", stop, sizeof stop);
    xprs_get_str(&z, "apv", apv, sizeof apv);
    int code = 202;
    const char *m = NULL;
    char mb[80];
    if (stop[0] == '1') {
        if (carry_active()) { xcarry_stop(s_carry, "stopped by the owner"); code = 200; m = "stopped"; }
        else { code = 404; m = "nothing being carried"; }
    } else if (!s_board->lora) { code = 501; m = "no LoRa on this station"; }
    else if (carry_active()) {
        snprintf(mb, sizeof mb, "already carrying %s to %s", s_carry->job.ver, s_carry->job.target);
        code = 409; m = mb;
    } else if (!to[0] || !r[0] || !brr[0]) { code = 400; m = "need to: r: bearer:"; }
    else if (strcmp(brr, "lora") != 0) { code = 501; m = "this station carries over LoRa only"; }
    else if (src[0] && strcmp(src, "folder") != 0) { code = 501; m = "src:held is not taken by this station yet"; }
    else if (strlen(apv) != XPRSSIG_B85_LEN) { code = 400; m = "need apv: (the publisher's approval)"; }
    else {
        char *uw = s_cio->uw, *cw = s_cio->cw;
        xprs_t up, cp;
        char ver[24] = "", sz[16] = "", sha[72] = "", ts[24] = "";
        if (!carry_held("update", r, from, to, uw, &up)) { code = 400; m = "no cmd:update for r:"; }
        else {
            xprs_get_str(&up, "ver", ver, sizeof ver);
            xprs_get_str(&up, "size", sz, sizeof sz);
            xprs_get_str(&up, "sha", sha, sizeof sha);
            xprs_get_str(&up, "ts", ts, sizeof ts);
            uint32_t size = (uint32_t)strtoul(sz, NULL, 10);
            uint8_t shab[32];
            if (!ver[0] || !size || !unhex32(sha, shab)) { code = 400; m = "the cmd:update lacks ver: size: sha:"; }
            else if (size > XCARRY_MAX_IMAGE) { snprintf(mb, sizeof mb, "image too big for %s", to); code = 413; m = mb; }
            else {
                if (!s_carry) s_carry = xprs_big_calloc(1, sizeof *s_carry);
                if (!s_carry) { code = 507; m = "no memory for a transfer"; }
                else {
                    xcarry_job_t job;
                    memset(&job, 0, sizeof job);
                    snprintf(job.owner, sizeof job.owner, "%s", from);
                    snprintf(job.target, sizeof job.target, "%s", to);
                    snprintf(job.update_id, sizeof job.update_id, "%s", r);
                    snprintf(job.update_wire, sizeof job.update_wire, "%s", uw);
                    job.update_ts = xauth_ts_epoch(ts);
                    if (carry_held("zchan", NULL, from, to, cw, &cp)) {
                        snprintf(job.chan_wire, sizeof job.chan_wire, "%s", cw);
                        xprs_id(&cp, job.chan_id);
                    }
                    snprintf(job.ver, sizeof job.ver, "%s", ver);
                    job.size = size;
                    memcpy(job.sha, shab, 32);
                    memcpy(job.sig85, apv, XPRSSIG_B85_LEN); job.sig85[XPRSSIG_B85_LEN] = 0;
                    job.kind = XBLOB_KIND_FULL;
                    job.psize = size;
                    job.share_div = 2;
                    snprintf(s_carry_bearer, sizeof s_carry_bearer, "%s", bearer);
                    snprintf(s_carry_zid, sizeof s_carry_zid, "%s", id);
                    snprintf(s_carry_target, sizeof s_carry_target, "%s", to);
                    if (!xfw_errand(shab, &k_carry_sink)) { code = 409; m = "the firmware fetch is busy: ask again later"; }
                    else {
                        xprslora_set_blob_cb(carry_on_blob);
                        xcarry_start(s_carry, &k_carry_ops, &job, true);   /* says 202 itself */
                        xauth_remember(id, 202);
                        return;
                    }
                }
            }
        }
    }
    xauth_remember(id, code);
    ota_answer(from, bearer, id, code, m);
}

/* At boot, after /idx mounted: a transfer cut short by a restart goes on. */
static void carry_resume(void)
{
    if (!s_cio) return;
    FILE *f = fopen(CARRY_ST, "rb");
    if (!f) return;
    uint8_t *st = s_cio->st;
    size_t n = 0;
    if (fread(s_carry_zid, 1, sizeof s_carry_zid, f) == sizeof s_carry_zid &&
        fread(s_carry_bearer, 1, sizeof s_carry_bearer, f) == sizeof s_carry_bearer)
        n = fread(st, 1, sizeof s_cio->st, f);
    fclose(f);
    s_carry_zid[sizeof s_carry_zid - 1] = 0;
    s_carry_bearer[sizeof s_carry_bearer - 1] = 0;
    s_carry_f = fopen(CARRY_IMG, "rb");
    if (!n || !s_carry_f || !(s_carry = xprs_big_calloc(1, sizeof *s_carry)) ||
        !xcarry_resume(s_carry, &k_carry_ops, st, (int)n)) {
        if (s_carry_f) { fclose(s_carry_f); s_carry_f = NULL; }
        remove(CARRY_ST);
        return;
    }
    snprintf(s_carry_target, sizeof s_carry_target, "%s", s_carry->job.target);
    xprslora_set_blob_cb(carry_on_blob);
    ESP_LOGW(TAG, "carry: resuming %s for %s", s_carry->job.ver, s_carry->job.target);
}

/* idx_task: the parked zcarry, what the target said, and a tick. */
static void carry_poll(void)
{
    if (!s_cio) return;
    if (s_cio->zc.pending) carry_zcarry();
    if (!s_carry) return;
    for (int i = 0; i < CARRY_RING; i++) {
        if (!s_cio->res[i].used) continue;
        xprs_t p;
        char w[XPRS_MAX_WIRE + 1];
        int len = s_cio->res[i].len;
        memcpy(w, s_cio->res[i].w, (size_t)len + 1);
        s_cio->res[i].used = false;
        if (!xprs_parse(w, len, &p)) continue;
        char r[8] = "", code[8] = "", m[160] = "";
        xprs_get_str(&p, "r", r, sizeof r);
        xprs_get_str(&p, "code", code, sizeof code);
        xprs_get_str(&p, "m", m, sizeof m);
        xcarry_on_result(s_carry, r, atoi(code), m);
    }
    for (int i = 0; i < 8; i++) {
        if (!s_cio->frm[i].used) continue;
        uint8_t f[256];
        int len = s_cio->frm[i].len;
        memcpy(f, s_cio->frm[i].f, (size_t)len);
        s_cio->frm[i].used = false;
        xcarry_on_frame(s_carry, f, len);
    }
    xcarry_tick(s_carry);
}

/* For /api/status: what is being carried, one object. */
static int carry_status_json(char *out, size_t cap)
{
    if (!s_carry || s_carry->phase == XCP_IDLE) return snprintf(out, cap, "\"carry\":null");
    uint32_t d = 0, t = 0, air = 0, share = 0;
    xcarry_progress(s_carry, &d, &t, &air, &share);
    static const char *ph[] = { "idle", "fetch", "chan", "offer", "lane", "text", "query", "blob", "done", "failed" };
    char m[100];
    snprintf(m, sizeof m, "%s", s_carry->final_m);
    for (char *p = m; *p; p++) if (*p == '"' || *p == '\\') *p = '\'';
    return snprintf(out, cap, "\"carry\":{\"to\":\"%s\",\"ver\":\"%s\",\"phase\":\"%s\",\"done\":%lu,"
                    "\"of\":%lu,\"air_s\":%lu,\"share_s\":%lu,\"code\":%d,\"m\":\"%s\"}",
                    s_carry->job.target, s_carry->job.ver, ph[s_carry->phase], (unsigned long)d,
                    (unsigned long)t, (unsigned long)(air / 1000),
                    (unsigned long)(share == 0xFFFFFFFFu ? 0 : share / 1000), s_carry->final_code, m);
}
#else
/* No LoRa radio on this board: nothing to carry over, and none of the
 * carrier's code in an image that is near its slot's end. */
static void carry_on_wire(const xprs_t *sp, const char *wire, int len, const char *bearer)
{ (void)sp; (void)wire; (void)len; (void)bearer; }
static void carry_resume(void) { }
static void carry_poll(void) { }
static bool carry_active(void) { return false; }
static int carry_status_json(char *out, size_t cap) { return snprintf(out, cap, "\"carry\":null"); }
#endif /* CONFIG_XPRS_LORA */

/* A cmd:update waiting for the task that may afford to verify it. */
static struct {
    char wire[XPRSIDX_WIRE_MAX + 1];
    int  len;
    char bearer[8];
    volatile bool pending;
} s_upd;

/* A `q:identity` ask (18.1) waiting for idx_task, which owns the signing
 * stack. Answering costs one advert and saves the asker half an hour of
 * being unable to verify anything this station says -- including the very
 * hears: observations its gossip runs on. */
static volatile bool s_qid_pending;

/* A q:mail we owe an answer to (XPRS.md 13.12.3). Parked for idx_task like
 * every other job that reads the card: counting mail is a query, and the
 * radio task must not wait on the store. One slot -- the answer is a hint,
 * so a second asker inside the same tick is answered on their next ask
 * rather than queued. */
static struct {
    char call[XPRS_CALL_LEN];       /* whose mail was asked about, empty = the total */
    char to[XPRS_CALL_LEN];         /* who asked */
    char bearer[8];
    volatile bool pending;
} s_qmail;

/* A recipient just heard directly, whose held mail idx_task should try to
 * deliver (XPRS.md 36.8.1). Parked like every other job that costs storage
 * or curve time: the radio task decides WHETHER, idx_task does the work. */
static struct {
    char call[XPRS_CALL_LEN];
    char bearer[8];
    volatile bool pending;
} s_rel;

/* A visitor heard through the HTTP API (a message posted, or a key proved
 * on /api/session). The httpd task has 5-6 KB of stack and the gossip
 * component may touch the card, so it parks the callsign and idx_task
 * writes the gossip (36.9.4: our own LAN is its own witness) and touches
 * the served table. One slot: the next post from the same visitor retries. */
static struct {
    char call[XPRS_CALL_LEN];
    volatile bool pending;
} s_apih;
static uint32_t s_via_nofit;     /* visitors' packets aired without via: for want of room */

/* 12.8.3 step 1: a directed packet a served visitor wrote is copied to
 * this station's archivers once nothing has acknowledged it for half a
 * minute -- the browser is the station that leaves, and a retry ladder on
 * a page that was closed cannot help. The copy is the author's bytes with
 * this station in via: (XPRS.md, "What a station passes on for somebody
 * else says so": a deposit for a visitor is named there; unmarked, it put
 * the visitor in reach of the archiver it was left with). Four slots, ~1 KB,
 * claimed with the archive's buffers; a fifth before the first is due
 * takes the oldest's place. */
#define VDEP_N 4
#define VDEP_WAIT_S 30
typedef struct {
    char     wire[XPRS_MAX_WIRE + 1];
    int16_t  len;
    char     id[XPRS_ID_LEN];
    uint32_t due_s;                  /* 0: free */
} vdep_t;
static vdep_t *s_vdep;

static void vdep_park(const char *wire, int len)
{
    if (!s_vdep || len <= 0 || len > XPRS_MAX_WIRE) return;
    uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
    int slot = -1;
    for (int i = 0; i < VDEP_N; i++) {
        if (!s_vdep[i].due_s) { slot = i; break; }
        if (slot < 0 || s_vdep[i].due_s < s_vdep[slot].due_s) slot = i;
    }
    memcpy(s_vdep[slot].wire, wire, (size_t)len);
    s_vdep[slot].wire[len] = 0;
    s_vdep[slot].len = (int16_t)len;
    if (!xprs_id_of(wire, len, s_vdep[slot].id)) s_vdep[slot].id[0] = 0;
    s_vdep[slot].due_s = now_s + VDEP_WAIT_S;
}

static bool acked_has(const char *id);            /* 13.7, below */

/* idx_task: deposit what is due and still unacknowledged. */
static void vdep_tick(void)
{
    if (!s_vdep) return;
    uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
    for (int i = 0; i < VDEP_N; i++) {
        if (!s_vdep[i].due_s || now_s < s_vdep[i].due_s) continue;
        if (!xprsrns_is_up()) continue;          /* keep it until there is a path */
        if (!(s_vdep[i].id[0] && acked_has(s_vdep[i].id))) {
            char dep[XPRS_MAX_WIRE + 1];
            int dl = xprs_carry(s_vdep[i].wire, s_vdep[i].len, s_call,
                                dep, (int)sizeof dep);
            if (dl > 0) xprsrns_deposit(dep, dl);
            ESP_LOGI(TAG, "deposited a visitor's %dB packet with the archivers (12.8.3)",
                     s_vdep[i].len);
        }
        s_vdep[i].due_s = 0;
    }
}

/* ── 13.7: receipts ─────────────────────────────────────────────────────
 *
 * Until this existed the station heard its peers' `t:receipt s:ack` and threw
 * them away, so held mail had no terminal state: the 36.8.1 release was
 * stopped by REL_THROTTLE_SEC, a clock, and re-aired the same packet every
 * ten minutes for as long as it was held. Measured on the bench, one message
 * from 18:27 was re-aired four times in a twenty-minute sample and would have
 * gone on for as long as the board stayed up.
 *
 * Both directions are secp256k1 work -- verifying one, signing one -- so both
 * are PARKED here and done on idx_task, the same discipline cmd:update and
 * the diagnostics asks already follow. The radio task decides whether.
 */

/* Messages whose receipt we have seen and verified: stop holding them.
 *
 * Not a purge of the archive -- 13.3 says the ack "releases carriers still
 * holding a copy", and this station's archive is not its custody queue. The
 * index keeps the packet, as an index should; this ring is what stops it
 * being re-aired at somebody who already has it. */
#define ACKED_MAX 48
struct acked_s {
    char id[XPRS_ID_LEN];
    uint32_t t_ms;
};
static struct acked_s *s_acked;  /* [ACKED_MAX], big_calloc'd off the .bss */
static uint8_t s_acked_pos;

/*
 * The ring outlives a reboot, because the mail does.
 *
 * The archive is on the card and a receipt is not: an acknowledged message
 * stayed acknowledged only until the power blinked, and the station then
 * re-aired mail its recipient had already taken -- at the next sighting, and
 * at every sighting after that. 48 six-character ids is 336 bytes of NVS,
 * written when a receipt is accepted (which is rare) and read once at boot.
 *
 * Ids only. The timestamps are boot-relative (esp_timer) and mean nothing
 * across a restart, so a restored entry starts its life at zero and ages
 * from there; nothing here expires by age today.
 */
static void acked_save(void)
{
    nvs_handle_t h;
    if (nvs_open("xprscfg", NVS_READWRITE, &h) != ESP_OK) return;
    char blob[ACKED_MAX * XPRS_ID_LEN];
    for (int i = 0; i < ACKED_MAX; i++)
        snprintf(blob + i * XPRS_ID_LEN, XPRS_ID_LEN, "%s", s_acked[i].id);
    nvs_set_blob(h, "acked", blob, sizeof blob);
    nvs_set_u8(h, "ackedpos", s_acked_pos);
    nvs_commit(h);
    nvs_close(h);
}

static void acked_load(void)
{
    nvs_handle_t h;
    if (nvs_open("xprscfg", NVS_READONLY, &h) != ESP_OK) return;
    char blob[ACKED_MAX * XPRS_ID_LEN];
    size_t len = sizeof blob;
    if (nvs_get_blob(h, "acked", blob, &len) == ESP_OK && len == sizeof blob) {
        int n = 0;
        for (int i = 0; i < ACKED_MAX; i++) {
            const char *id = blob + i * XPRS_ID_LEN;
            if (!id[0]) continue;
            snprintf(s_acked[i].id, XPRS_ID_LEN, "%.*s", XPRS_ID_LEN - 1, id);
            n++;
        }
        uint8_t pos = 0;
        if (nvs_get_u8(h, "ackedpos", &pos) == ESP_OK && pos < ACKED_MAX)
            s_acked_pos = pos;
        if (n) ESP_LOGI(TAG, "%d acknowledged message(s) remembered", n);
    }
    nvs_close(h);
}

static void acked_note(const char *id)
{
    for (int i = 0; i < ACKED_MAX; i++)
        if (strcmp(s_acked[i].id, id) == 0) return;
    snprintf(s_acked[s_acked_pos].id, XPRS_ID_LEN, "%s", id);
    s_acked[s_acked_pos].t_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_acked_pos = (uint8_t)((s_acked_pos + 1) % ACKED_MAX);
    acked_save();
}

static bool acked_has(const char *id)
{
    for (int i = 0; i < ACKED_MAX; i++)
        if (s_acked[i].id[0] && strcmp(s_acked[i].id, id) == 0) return true;
    return false;
}

/* 13.7.1's one condition: "a direct message has already passed between the two
 * callsigns, in either direction". The first message from a stranger is not
 * acknowledged -- it is what establishes the pair -- and every one after it
 * is. A ring, because a board does not correspond with the world. */
#define EXCH_MAX 12
static char s_exch[EXCH_MAX][XPRS_CALL_LEN];
static uint8_t s_exch_pos;

static bool exchanged_with(const char *call)
{
    for (int i = 0; i < EXCH_MAX; i++)
        if (s_exch[i][0] && strcasecmp(s_exch[i], call) == 0) return true;
    return false;
}

static void exchanged_note(const char *call)
{
    if (exchanged_with(call)) return;
    snprintf(s_exch[s_exch_pos], sizeof s_exch[0], "%s", call);
    s_exch_pos = (uint8_t)((s_exch_pos + 1) % EXCH_MAX);
}

/* Every copy of a message heard used to draw a fresh signed receipt: the
 * station holding it re-airs it, relays repeat it, and on the bench a T-Deck
 * answered one message twice a second for half a minute (2026-12-10). A
 * repeat is still answered (XPRS.md 9.3: its sender may not have the first
 * receipt), backed off per message as the app does (core c69c016): at once,
 * then after 20 s, 2 min and 10 min. Eight messages remembered, RAM only. */
#define ACK_RING 8
static struct { uint32_t h; uint32_t at_s; uint8_t n; } s_ack_ring[ACK_RING];
static uint8_t s_ack_ring_pos;

static bool ack_due(const char *wire, int len)
{
    static const uint16_t k_wait[] = { 20, 120, 600 };
    char id[XPRS_ID_LEN] = "";
    if (!xprs_id_of(wire, len, id)) return true;
    uint32_t h = 2166136261u;
    for (int i = 0; id[i]; i += 1) h = (h ^ (uint8_t)id[i]) * 16777619u;
    if (!h) h = 1;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000000);
    for (int i = 0; i < ACK_RING; i += 1) {
        if (s_ack_ring[i].h != h) continue;
        int k = s_ack_ring[i].n ? s_ack_ring[i].n - 1 : 0;
        if (k > 2) k = 2;
        if (now - s_ack_ring[i].at_s < k_wait[k]) return false;
        s_ack_ring[i].at_s = now;
        if (s_ack_ring[i].n < 255) s_ack_ring[i].n += 1;
        return true;
    }
    s_ack_ring[s_ack_ring_pos].h = h;
    s_ack_ring[s_ack_ring_pos].at_s = now;
    s_ack_ring[s_ack_ring_pos].n = 1;
    s_ack_ring_pos = (uint8_t)((s_ack_ring_pos + 1) % ACK_RING);
    return true;
}

/* One slot each way. A dropped job is not a lost fact: an unacknowledged
 * message is re-sent by its sender's own ladder, and a receipt we missed
 * arrives again with the next copy. A queue would buy nothing but RAM. */
static struct {
    char wire[XPRS_MAX_WIRE + 1];
    int  len;
    char bearer[8];
    volatile bool pending;
} s_rcpt_in, s_rcpt_out;

/*
 * One delivery attempt per recipient per period, however chatty their
 * beacons: the trigger is cheap, the replay is airtime.
 *
 * A backlog needs two periods, not one. A sighting delivers a PAGE (36.8.1
 * is a release, not a flood), so a station with thirty messages waiting used
 * to collect four every ten minutes and get the same four each time -- the
 * query asked for the newest and nothing remembered which newest. Two fields
 * fix that:
 *
 *   until_s  where the next page resumes: mail older than this. Cleared when
 *            a page comes back short, so the round starts again at the newest
 *            and picks up whatever arrived meanwhile.
 *   wait_s   how long before the next attempt: the full period when there is
 *            nothing more to send, a short one while a backlog is draining.
 *
 * Written by the radio task (the sighting) and by idx_task (the result of the
 * page). A torn update costs one early or late attempt, which is the same
 * cost as a missed beacon, so no lock: the alternative is the radio task
 * waiting on the card.
 */
#define REL_THROTTLE_SEC 600
#define REL_MORE_SEC      45     /* while there is more to hand over */
#define REL_PAGE           4     /* messages per sighting */
#define RCPT_MAX_AGE_S (3u * 24u * 3600u)  /* a held receipt's useful life */
static struct {
    char     call[XPRS_CALL_LEN];
    uint32_t at_s;
    uint32_t until_s;
    uint32_t wait_s;
} s_rel_seen[16];

/* The resume mark for a recipient, and where idx_task writes it back. */
static uint32_t rel_resume_of(const char *call)
{
    for (int i = 0; i < 16; i++)
        if (strcasecmp(s_rel_seen[i].call, call) == 0) return s_rel_seen[i].until_s;
    return 0;
}

static void rel_resume_set(const char *call, uint32_t until_s, uint32_t wait_s)
{
    for (int i = 0; i < 16; i++) {
        if (strcasecmp(s_rel_seen[i].call, call) != 0) continue;
        s_rel_seen[i].until_s = until_s;
        s_rel_seen[i].wait_s = wait_s;
        return;
    }
}

/* New mail for @p call was just kept: the next sighting of them is worth a
 * release now, not when the period from their last sighting runs out. The
 * period was armed by every sighting, mail or not, so somebody heard on the
 * way out and back within ten minutes found the station silent about the
 * letter left for them meanwhile (bench, 2026-11-27). idx_task only. */
static void rel_mail_arrived(const char *call)
{
    for (int i = 0; i < 16; i++) {
        if (strncasecmp(s_rel_seen[i].call, call, XPRS_CALL_LEN) != 0) continue;
        s_rel_seen[i].wait_s = 1;     /* the next sighting releases */
        s_rel_seen[i].until_s = 0;
        return;
    }
}

/*
 * XPRS.md 25.3: standing alerts. An alert is a t:warning or t:info with
 * scope:local and until:, and it is archived like everything else heard;
 * there is no store of its own. What lives beside the archive is only what
 * the archive cannot answer: which alerts stand right now (s_alrt, rebuilt
 * on idx_task whenever one is archived, the policy changes, or ten minutes
 * pass) and which callsigns have already had which (s_alrt_given). The radio
 * task compares the two and parks a sighting; the query, the signature
 * checks and the paced re-air happen on idx_task, as held mail does.
 *
 * The given ring is RAM only, so after a restart everybody is given each
 * alert once more. 25.3 says that is acceptable, and it keeps NVS out of a
 * path that runs on every sighting.
 */
#define ALRT_MAX 4                      /* given at one sighting (25.3) */
#if CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
#define ALRT_GIVEN_N 128
#else
#define ALRT_GIVEN_N 16
#endif
/* Written on idx_task, read on the radio tasks. A torn read costs one
 * parked sighting that finds nothing to give, so no lock. Ids are the six
 * hex digits of section 5 as a number, with bit 24 set so that 0 is free. */
static struct {
    volatile uint8_t n;
    uint32_t id[ALRT_MAX];
} s_alrt;
static volatile bool s_alrt_dirty = true;
/* Not before then: the index numbers a record when it is accepted and its
 * writer task puts it on the volume seconds later, so a scan run straight
 * after the add does not see the alert that caused it (measured: standing
 * stayed 0 with the alert archived and verified). */
static uint32_t s_alrt_due_s;
static XPRS_PSRAM_BSS struct {
    uint32_t call;                      /* alrt_hash() of the callsign */
    uint32_t id[ALRT_MAX];              /* what it has had */
} s_alrt_given[ALRT_GIVEN_N];
static uint16_t s_alrt_given_w;
static uint32_t s_alrt_gave;            /* re-airs since boot, for `alerts` */
static struct {
    char call[XPRS_CALL_LEN];
    char bearer[8];
    volatile bool pending;
} s_alrt_give;

static uint32_t alrt_hash(const char *call)
{
    uint32_t h = 2166136261u;           /* FNV-1a, case-folded */
    for (; *call; call++) {
        h ^= (uint8_t)toupper((unsigned char)*call);
        h *= 16777619u;
    }
    return h ? h : 1;
}

static uint32_t alrt_idnum(const char *id)
{
    return (uint32_t)strtoul(id, NULL, 16) | (1u << 24);
}

static int alrt_given_find(uint32_t h)
{
    for (int i = 0; i < ALRT_GIVEN_N; i++)
        if (s_alrt_given[i].call == h) return i;
    return -1;
}

/* Has this callsign had every alert standing now? Radio task, every packet
 * heard directly on a local bearer, so a hash and a few compares. */
static bool alrt_owed(const char *call)
{
    const uint8_t n = s_alrt.n;
    if (!n) return false;
    const int g = alrt_given_find(alrt_hash(call));
    if (g < 0) return true;
    for (int i = 0; i < n && i < ALRT_MAX; i++) {
        bool had = false;
        for (int k = 0; k < ALRT_MAX; k++)
            if (s_alrt_given[g].id[k] == s_alrt.id[i]) had = true;
        if (!had) return true;
    }
    return false;
}

static xprs_reach_t bearer_reach(const char *bearer);
static void tasks_report(void);

/* The internet probe's stack. A board overrides it with
 * -DXPRS_STACK_INET=<bytes> in its build_flags, sized from `cfg tasks`
 * (stack_unused under load) with a quarter left over; every other board
 * keeps this default. */
#ifndef XPRS_STACK_INET
#define XPRS_STACK_INET 4096
#endif

/* A headless board's UI task: the serial console, buttons, battery. A board
 * overrides it with -DXPRS_STACK_UI_HEADLESS=<bytes> in its build_flags,
 * sized from `cfg tasks` (stack_unused under load) with a quarter left
 * over; every other board keeps this default. */
#ifndef XPRS_STACK_UI_HEADLESS
#define XPRS_STACK_UI_HEADLESS 4096
#endif
/* With a screen: what LVGL's render needs. 6 KB overflowed on the T-Dongle,
 * and at 8 KB the task report (-Os, 2026-11-07) showed 44 bytes of headroom
 * on the 160x80 mini UI -- a font away from the same crash. Ten. */
#ifndef XPRS_STACK_UI
#define XPRS_STACK_UI 10240
#endif


/* The cable: `cfg alerts` says what stands and what has been given, and a
 * `cfg set alerts ...` is checked here and made to take effect at once.
 * Reads RAM only, so it is safe from the console's task. */
static bool alrt_console(const char *line)
{
    if (!line || strncmp(line, "cfg ", 4) != 0) return false;
    const char *p = line + 4;
    while (*p == ' ') p++;
    if (strncmp(p, "set alerts", 10) == 0 && (p[10] == ' ' || p[10] == 0)) {
        const char *v = p + 10;
        while (*v == ' ') v++;
        if (strcmp(v, "owner") && strcmp(v, "open")) {
            printf("alerts: owner|open\n");
            return true;
        }
        xcfg_set("alerts", v);
        s_alrt_dirty = true;
        printf("alerts=%s\n", v);
        return true;
    }
    if (strcmp(p, "tasks") == 0) { tasks_report(); return true; }
    if (strcmp(p, "alerts") != 0) return false;
    const uint8_t n = s_alrt.n;
    int known = 0;
    for (int i = 0; i < ALRT_GIVEN_N; i++) if (s_alrt_given[i].call) known++;
    printf("alerts policy=%s standing=%u gave=%lu callsigns=%d clock=%s\n",
           strcmp(xcfg_get("alerts", ""), "open") == 0 ? "open" : "owner",
           (unsigned)n, (unsigned long)s_alrt_gave, known,
           xst_epoch_now() ? "yes" : "no");
    for (int i = 0; i < n && i < ALRT_MAX; i++)
        printf("  %06lx\n", (unsigned long)(s_alrt.id[i] & 0xffffffu));
    return true;
}

/*
 * Gossip (36.9.4): who else heard whom. The store is xprs_gossip, on the same
 * volume as the archive.
 *
 * This was 32 rows of volatile RAM with no layers and no walls -- and, worse,
 * it took an unsigned observation's word for it, so anybody in earshot could
 * write this station's idea of where a callsign lives by beaconing a hears:
 * list nobody signed. The component keeps the L2/L3 split, credits the signer,
 * meters each observer, and survives the reboot that used to empty it.
 */
static xgossip_t *s_goss;
static bool verified(const xprs_t *p);     /* the signature verdict, below */

static int goss_try(const char *call, const char *self, char *out, int cap)
{
    return xgossip_try_candidates(s_goss, call, self, out, cap);
}

/* ── XPRS.md 25.9: ownership and the policy an owner sets ───────────────── */

/* Is [call] named in `first:`? Comma list, whole callsigns (3.0.1). */
static bool pol_is_first(const char *call)
{
    if (!call || !call[0]) return false;
    const char *list = xcfg_get("first", "");
    for (const char *q = list; *q; ) {
        const char *c = q;
        while (*q && *q != ',') q++;
        size_t n = (size_t)(q - c);
        if (n && strlen(call) == n && strncasecmp(c, call, n) == 0) return true;
        if (*q) q++;
    }
    return false;
}

/*
 * 25.9: may [call] originate traffic through this station?
 *
 * `t:sos` and `t:warning` are aired for anybody whatever `use:` says -- a
 * station that would not pass on a call for help from a stranger is worse
 * than no station -- and that exemption is the caller's to apply, because
 * only the caller has the packet.
 */
static bool pol_may_use(const char *call)
{
    const char *use = xcfg_get("use", "all");
    if (strcmp(use, "all") == 0) return true;
    if (strcmp(use, "none") == 0) return false;
    if (xauth_is_owner(call)) return true;
    if (strcmp(use, "listed") == 0) return pol_is_first(call);
    return false;                            /* owners, and anything unknown */
}

/*
 * The bearer's extra priority test (25.9 `first:`).
 *
 * A peek rather than xprs_parse, for the reason xb_is_priority itself
 * gives: an xprs_t is 512 bytes and this runs under the queue's stack.
 */
static bool pol_priority_hook(const char *wire, int len)
{
    if (!xcfg_get("first", "")[0]) return false;
    char call[16];
    if (!xprs_peek_str(wire, len, "f", call, sizeof call)) return false;
    char *dash = strchr(call, '-');           /* a device suffix is the same holder */
    if (dash) *dash = 0;
    return pol_is_first(call);
}

/* Defined below, with the rest of the answering machinery. */
static void ota_answer(const char *to, const char *bearer, const char *id,
                       int code, const char *msg);
static void idx_air(const char *bearer, const char *wire, int len);
static bool gw_result(const xprs_t *sp, const char *rfrom);
static void reply_air(const char *ask_bearer, const char *asker,
                      const char *wire, int len);

/* Is anybody the owner of this station yet? */
static bool pol_owned(void)
{
    for (int i = 0; i < XAUTH_OWNERS_MAX; i++) {
        static const char *const k[XAUTH_OWNERS_MAX] = {
            "own1", "own2", "own3", "own4"
        };
        if (xcfg_get(k[i], "")[0]) return true;
    }
    return false;
}

/* The five keys of 11.9, in the fixed order a result and an observation
 * both carry them. Static buffer: one caller at a time, on idx_task. */
static const char *pol_keys(void)
{
    static char out[288];               /* the five and the place, bounded below */
    char owners[80] = "";
    int o = 0;
    static const char *const k[XAUTH_OWNERS_MAX] = {
        "own1", "own2", "own3", "own4"
    };
    for (int i = 0; i < XAUTH_OWNERS_MAX; i++) {
        const char *npub = xcfg_get(k[i], "");
        if (!npub[0]) continue;
        /* What they claimed with, when we have it. Deriving a callsign from
         * the key would put an X3 on a person: section 3 says the prefix is
         * the holder's choice and only the suffix comes from the key. */
        char call[NOSTR_CALLSIGN_LEN] = "";
        static const char *const kc[XAUTH_OWNERS_MAX] = {
            "own1c", "own2c", "own3c", "own4c"
        };
        const char *claimed = xcfg_get(kc[i], "");
        if (claimed[0])
            snprintf(call, sizeof call, "%s", claimed);
        else if (nostr_keys_derive_callsign(npub, call) != ESP_OK)
            continue;
        o += snprintf(owners + o, sizeof owners - (size_t)o, "%s%s",
                      o ? "," : "", call);
        if (o >= (int)sizeof owners - 1) break;
    }
    const char *first = xcfg_get("first", "");
    const char *serve = xcfg_get("serve", "");
    const char *alerts = xcfg_get("alerts", "");
    int n = snprintf(out, sizeof out,
             "owner:%.79s use:%.15s first:%.31s serve:%.31s alerts:%s",
             o ? owners : "none", xcfg_get("use", "all"),
             first[0] ? first : "none",
             serve[0] ? serve : "archive",
             strcmp(alerts, "open") == 0 ? "open" : "owner");
    /* Where it says it is (15.1/15.2), as everybody hears it: the barred
     * square and its range, or pos:- when it shares none. The owner's
     * Devices page shows it and sets it (cmd:set pos: acc:). */
    char pv[64], add[96] = " pos:-";
    uint32_t acc = 0;
    if (xwc_station_pos(pv, sizeof pv, &acc))
        snprintf(add, sizeof add, " pos:%s acc:%um", pv, (unsigned)acc);
    /* Only while the whole stays a packet: the s:policy answer and the
     * cmd:set result carry this text with a header and a signature (250
     * bytes in all), and four owners leave no room for the place. */
    if (n > 0 && n + strlen(add) <= 150)
        snprintf(out + n, sizeof out - (size_t)n, "%s", add);
    return out;
}

/*
 * A claim, or a change of owner (11.9).
 *
 * The allow-list stores npubs, because a signature is checked against a key
 * and a callsign cannot be turned back into one. The key comes with the
 * claim (`k:`, checked to derive the claimer's callsign) or, for a claim
 * without one, from a t:identity this station already heard. Either way
 * the caller has verified the command against [pub] before this runs.
 */
static bool pol_take_owner(const char *call, const uint8_t pub[32])
{
    char npub[80] = "";
    if (bech32_encode("npub", pub, 32, npub, sizeof npub) != ESP_OK) return false;
    /* Slot 1 is the claim's; a transfer replaces the list (11.9). */
    xcfg_set("own1", npub);
    xcfg_set("own1c", call);          /* what 11.9's owner: reports */
    for (int i = 2; i <= XAUTH_OWNERS_MAX; i++) {
        char key[8];
        snprintf(key, sizeof key, "own%d", i);
        xcfg_set(key, "");
        snprintf(key, sizeof key, "own%dc", i);
        xcfg_set(key, "");
    }
    ESP_LOGW(TAG, "station claimed by %s (11.9)", call);
    return true;
}

/* The replay rule (11.9): a policy or setup command must be strictly newer
 * than the last one accepted, whatever the 300-second window says. Without
 * it a cmd:set owner: recorded today hands the station back next year, and
 * a station being set up has no clock to hold a window against anyway. */
static bool pol_ts_ok(const char *ts)
{
    if (!ts || !ts[0]) return false;
    const char *last = xcfg_get("polts", "");
    if (!last[0]) return true;
    return strcmp(ts, last) > 0;
}

/* Defined with the WiFi and the time zone, below. */
static void time_field(char *out, int cap);
static uint32_t now_ms(void);
static uint32_t boot_epoch(void);
static bool     s_anchor_due;           /* 15.7: say ts: and epoch: once */
static char s_ip_str[20];               /* defined with the WiFi, below */
static int64_t s_tz_next_s;             /* defined with the time zone, below */

/* The keys of 11.9 and 11.10 a cmd:set may carry in the clear. */
static const char *const k_pol_keys[] = { "owner", "use", "first", "serve",
                                          "alerts", "pos", "acc" };
/* The setup keys a cmd:set may carry IN THE CLEAR (11.4): everything but
 * a password and a private key. A key missing from this list is a command
 * the station reads, verifies, and then silently ignores -- which is how
 * `freq:` and `region:` first behaved on the bench, answering nothing at
 * all. Add a key here when it is added to xprs_setup's vocabulary. */
static const char *const k_setup_clear[] = {
    "ssid", "pass", "nsec", "wifi", "nick", "zone", "ap", "key", "lora",
    "freq", "region", "call", "source", "backup", "uplink", "plan"
};

static bool has_any(const xprs_t *p, const char *const *keys, int n)
{
    int vl = 0;
    for (int i = 0; i < n; i++)
        if (xprs_get(p, keys[i], &vl)) return true;
    return false;
}

/* A setting as a field value: "" when it holds a space, which no value
 * but m:'s may (a name typed in the ini file), so the field is left out
 * rather than the packet. */
static const char *cfg_word(const char *key)
{
    const char *v = xcfg_get(key, "");
    return strchr(v, ' ') ? "" : v;
}

/* 11.10: what a station being set up IS, in the order a result carries
 * it. Never the network name or the password. */
static int wifi_state(char *out, int cap)
{
    const char *w;
    if (!xcfg_get_bool("wifi_on", true) || !s_ssid[0]) w = "off";
    else if (s_ip_str[0])                                w = "up";
    else if (s_wjoin.active)                             w = "joining";
    else if (s_wjoin.fails)                              w = "failed";
    else                                                 w = "joining";
    int n = snprintf(out, cap, "wifi:%s", w);
    if (s_ip_str[0] && n < cap)
        n += snprintf(out + n, cap - n, " ip:%s", s_ip_str);
    return n;
}

static int setup_state(char *out, int cap)
{
    int n = wifi_state(out, cap);
    wifi_mode_t mode = WIFI_MODE_NULL;
    bool ap = esp_wifi_get_mode(&mode) == ESP_OK &&
              (mode == WIFI_MODE_APSTA || mode == WIFI_MODE_AP);
    /* `ap:off` is answered before the access point goes, because the answer
     * may be leaving by it (11.10): what was asked is what the answer says. */
    if (s_ap_want >= 0) ap = s_ap_want == 1;
    if (n < cap) n += snprintf(out + n, cap - n, " ap:%s", ap ? "on" : "off");
    /* The LoRa mode (14.8), which is the one running: a change is taken
     * when it is asked for. Before nick: and zone:, which a long result
     * sheds first. */
    if (s_board && s_board->lora && n < cap) {
        n += snprintf(out + n, cap - n, " lora:%s",
                      xprslora_mode_name(xprslora_mode()));
        /* And the channel it is on, in MHz with three decimals: an owner
         * who has just moved a 433 board needs to read back where it
         * landed, not trust that it heard them (14.8). */
        uint32_t hz = xprslora_freq();
        if (hz && n < cap)
            n += snprintf(out + n, cap - n, " freq:%lu.%03luMHz",
                          (unsigned long)(hz / 1000000u),
                          (unsigned long)((hz % 1000000u) / 1000u));
        if (n < cap)
            n += snprintf(out + n, cap - n, " region:%s",
                          xprslora_region()->name);
    }
    const char *nick = cfg_word("name");
    if (nick[0] && n < cap) n += snprintf(out + n, cap - n, " nick:%s", nick);
    const char *tz = cfg_word("tz");
    if (n < cap) n += snprintf(out + n, cap - n, " zone:%s", tz[0] ? tz : "auto");
    return n;
}

/* A signed result to an owner, `code:` then [fields], on the bearer the
 * command came by. The command's own `ts:` dates it when this station has
 * no clock of its own, which is the only time it would not. */
static void cmdset_result(const char *to, const char *bearer, const char *id,
                          const char *ts, int code, const char *fields,
                          const char *msg)
{
    char w[XPRS_MAX_WIRE + 1], tsf[32], cs[12];
    snprintf(cs, sizeof cs, "%d", code);
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "result");
    xprs_put(&p, "f", s_call);
    xprs_put(&p, "d", to);
    if (xst_epoch_now()) {
        time_field(tsf, sizeof tsf);
        xprs_put_fields(&p, tsf);
    } else {
        xprs_put(&p, "ts", ts);
    }
    xprs_put(&p, "r", id);
    xprs_put(&p, "code", cs);
    xprs_put(&p, "relay", xauth_back(id));
    /* What IS, as much of it as fits beside the signature: a 200 that names
     * a new key and an address is close to the limit, and the last two
     * fields are the ones a person least needs right now. */
    int head = p.n;
    xprs_put_fields(&p, fields);
    int end = p.n;
    int n;
    for (;;) {
        p.n = end;
        xprs_put(&p, "m", msg);
        n = xprs_encode(&p, w, sizeof w);
        if (n > 0 && n < (int)sizeof w - SIG_ROOM) break;
        /* The place first (its owner reads it again in s:policy), then
         * what a person least needs right now: everything from there on
         * goes. */
        int cut = xprs_index_of(&p, "pos", head);
        if (cut < 0 || cut >= end) cut = xprs_index_of(&p, "zone", head);
        if (cut < 0 || cut >= end) cut = xprs_index_of(&p, "nick", head);
        if (cut < 0 || cut >= end) {
            ESP_LOGW(TAG, "result %d to %s does not fit (%d bytes): not aired",
                     code, to, n);
            return;
        }
        end = cut;
    }
    n = sign_wire(w, n, sizeof w);
    idx_air(bearer, w, n);
}

/* The npub of a private scalar, for the answer that names a new key. */
static bool npub_of(const uint8_t priv[32], char *npub, size_t cap)
{
    uint8_t x[32];
    if (!xprssig_public_key(priv, x)) return false;
    return bech32_encode("npub", x, 32, npub, cap) == ESP_OK;
}

static void wifi_rejoin(void);          /* with the rest of the WiFi, below */

/*
 * A station with no clock takes its owner's (11.10). The command verified
 * against the owner's key, so its `ts:` is the best guess this box has of
 * the time, and a better one than none: signatures get dated, results carry
 * a real `ts:`, and the owner's zdiag passes the 300 s gate of 11.4. NTP
 * replaces it the moment the station reaches a network, and the ladder in
 * xprs_station says the rest: an owner's later word moves the clock on,
 * never back, and nothing the owner says moves a clock NTP set.
 */
static void clock_from_owner(const char *ts)
{
    if (xst_clock_src() > XST_CLK_OWNER) return;
    uint32_t e = xauth_ts_epoch(ts);
    if (!e) return;
    xst_clock_set(XST_CLK_OWNER, e, "the owner's command");
}

/* Who to tell, and by which command, once the restart a new key or a new
 * callsign takes is over (keyres_step): the command's id, the owner, the
 * bearer it came by, and the callsign it was addressed to. */
static void keyres_note(const char *from, const char *bearer, const char *id)
{
    nvs_handle_t h;
    if (nvs_open("xprskey", NVS_READWRITE, &h) != ESP_OK) return;
    char rec[48];
    snprintf(rec, sizeof rec, "%.7s %.15s %.7s %.11s", id, from, bearer, s_call);
    nvs_set_str(h, "keyres", rec);
    nvs_commit(h);
    nvs_close(h);
}

/*
 * 11.10 `call:`, XPRS.md 6.4.2: transmit under a callsign an authority
 * issued to the owner, or go back to the derived one (`derived`). What the
 * app does when an operator sets one on their profile, done the way a
 * station takes a new key: the name is in the BLE advertisement, the
 * hotspot, the Reticulum announce and every row the station signs, so it is
 * taken at a restart rather than half of it at once. The key does not
 * change. After the restart t:identity binds the new name to it, and the
 * 200 carries k:, so the phone can tell it is the same station.
 *
 * Nothing here can tell whether the callsign was issued to this owner
 * (6.4.2); xsetup_call_refusal turns away only what certainly was not.
 */
static int setup_call(const char *call, const char *from, const char *bearer,
                      const char *id, char *why, int why_cap)
{
    char want[XPRS_CALL_LEN] = "";
    if (strcmp(call, "derived") != 0 &&
        xsetup_call_norm(call, want, sizeof want) <= 0) {
        snprintf(why, why_cap, "call: at most %d characters", XSETUP_CALL_MAX);
        return 400;
    }
    const char *now = s_derived[0] ? s_call : "";
    if (!strcmp(want, now)) return 200;          /* already so: nothing to take */

    nvs_handle_t h;
    if (nvs_open("xprskey", NVS_READWRITE, &h) != ESP_OK) {
        snprintf(why, why_cap, "could not keep the callsign");
        return 500;
    }
    esp_err_t e = want[0] ? nvs_set_str(h, "call", want) : nvs_erase_key(h, "call");
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) {
        snprintf(why, why_cap, "could not keep the callsign: %s", esp_err_to_name(e));
        return 500;
    }
    keyres_note(from, bearer, id);
    s_rekey_at_ms = now_ms() + 4000;
    s_restart_why = "the new callsign";
    s_rekey_reboot = true;
    ESP_LOGW(TAG, "callsign %s taken at the restart in 4 s (6.4.2)",
             want[0] ? want : s_derived);
    return 202;
}

/*
 * 11.10: the setup keys, from the clear fields and the sealed lines alike.
 * Returns the code to answer; the caller answers.
 *
 * Deferred work is flagged rather than done here: switching the hotspot off
 * before the answer leaves by it would lose the answer, and a new key takes
 * a restart, which has to wait until the old key has signed its goodbye.
 */
static int setup_apply(const xsetup_kv_t *kv, int n, bool sealed, bool trusted,
                       const char *from, const char *bearer, const char *id,
                       char *extra, int extra_cap, char *why, int why_cap)
{
    const char *ssid = NULL, *pass = NULL, *nsec = NULL, *wifi = NULL;
    const char *nick = NULL, *zone = NULL, *ap = NULL, *key = NULL;
    const char *lora = NULL, *freq = NULL, *region = NULL, *call = NULL;
    const char *hw[4] = { NULL, NULL, NULL, NULL };   /* source backup uplink plan */
    for (int i = 0; i < n; i++) {
        const char *k = kv[i].key, *v = kv[i].val;
        if (!xsetup_is_key(k)) {
            snprintf(why, why_cap, "%s is not a setup key", k);
            return 400;
        }
        if (xsetup_is_secret(k) && !sealed) {
            /* 11.10: a Bluetooth advertisement is a broadcast. Refused, and
             * not stored: it is already on everybody's screen. */
            snprintf(why, why_cap, "%s goes sealed, in x:", k);
            return 400;
        }
        const char *bad = xsetup_check(k, v);
        if (bad) { snprintf(why, why_cap, "%s", bad); return 400; }
        if      (!strcmp(k, "ssid")) ssid = v;
        else if (!strcmp(k, "pass")) pass = v;
        else if (!strcmp(k, "nsec")) nsec = v;
        else if (!strcmp(k, "wifi")) wifi = v;
        else if (!strcmp(k, "nick")) nick = v;
        else if (!strcmp(k, "zone")) zone = v;
        else if (!strcmp(k, "ap"))   ap = v;
        else if (!strcmp(k, "key"))  key = v;
        else if (!strcmp(k, "lora")) lora = v;
        else if (!strcmp(k, "freq")) freq = v;
        else if (!strcmp(k, "region")) region = v;
        else if (!strcmp(k, "call")) call = v;
        else if (!strcmp(k, "source")) hw[0] = v;
        else if (!strcmp(k, "backup")) hw[1] = v;
        else if (!strcmp(k, "uplink")) hw[2] = v;
        else if (!strcmp(k, "plan"))   hw[3] = v;
    }
    if (nsec && key) { snprintf(why, why_cap, "key:new or nsec:, not both"); return 400; }
    /* A restart cuts short whatever else the command started (a join, a
     * new key), so a new callsign goes on its own. */
    if (call && n > 1) { snprintf(why, why_cap, "call: goes on its own"); return 400; }
    if (call) return setup_call(call, from, bearer, id, why, why_cap);
    /* 14.8, decided before anything is written: a mode this firmware does
     * not have changes nothing and says so. */
    xprslora_mode_t lmode = xprslora_mode();
    if (lora) {
        if (!s_board->lora) {
            snprintf(why, why_cap, "no LoRa radio on this station");
            return 400;
        }
        if (!xprslora_mode_parse(lora, &lmode) || !xprslora_mode_available(lmode)) {
            snprintf(why, why_cap, "%s is not in this firmware", lora);
            return 501;
        }
    }

    if (nick) {
        xcfg_set("name", nick);
        /* The name a bridge wears on the other network is this one, and it
         * is announced, so a change has to reach the bridge rather than
         * wait for a restart (XPRS.md 6.3.1). */
        xprslora_mt_set_nick(nick);
        xprslora_mc_set_nick(nick);
    }
    if (zone) {
        if (!strcmp(zone, "auto")) { xcfg_set("tz", ""); xcfg_set_bool("tz_auto", true); }
        else                        xcfg_set("tz", zone);
        s_tz_next_s = 0;                  /* tz_tick applies it within a minute */
    }
    if (ap) s_ap_want = !strcmp(ap, "on");
    /* What keeps it going (13.0.4), as the owner states it; "-" unstates. */
    static const char *const hwk[4] = { "hw_source", "hw_backup", "hw_uplink", "hw_plan" };
    for (int i = 0; i < 4; i++)
        if (hw[i]) xcfg_set(hwk[i], strcmp(hw[i], "-") ? hw[i] : "");
    /* The mode is taken NOW: the radio retunes, the ledger follows it and
     * the station stays up (14.8). It is true by the time this answer
     * leaves, so the answer is a 200 and says which mode it is. */
    if (lora && lmode != xprslora_mode()) {
        esp_err_t lerr = lora_apply_mode(lmode);
        if (lerr != ESP_OK) {
            snprintf(why, why_cap, "could not switch to %s: %s",
                     xprslora_mode_name(lmode), esp_err_to_name(lerr));
            return 500;
        }
    } else if (lora) {
        xcfg_set("lora_mode", xprslora_mode_name(lmode));
    }

    /* The channel, the same way and in the same breath: a region preset
     * first (it brings its own frequency), then an explicit one if the
     * owner gave both. Not every board is an 868 MHz board (14.8). */
    if ((freq || region) && !s_board->lora) {
        snprintf(why, why_cap, "no LoRa radio on this station");
        return 400;
    }
    if (region) {
        esp_err_t rerr = lora_apply_region(region);
        if (rerr == ESP_ERR_NOT_FOUND) {
            snprintf(why, why_cap, "%s is not a region of %s mode", region,
                     xprslora_mode_name(xprslora_mode()));
            return 501;
        }
        if (rerr != ESP_OK) {
            snprintf(why, why_cap, "could not take region %s: %s", region,
                     esp_err_to_name(rerr));
            return 500;
        }
    }
    if (freq) {
        uint32_t hz = 0;
        if (strcmp(freq, "preset") != 0) {
            double v = atof(freq);
            hz = v > 10000.0 ? (uint32_t)v : (uint32_t)(v * 1000000.0 + 0.5);
        }
        esp_err_t ferr = lora_apply_freq(hz);
        if (ferr != ESP_OK) {
            snprintf(why, why_cap, "could not tune to %s: %s", freq,
                     esp_err_to_name(ferr));
            return ferr == ESP_ERR_INVALID_ARG ? 400 : 500;
        }
    }

    /* Nothing here is stored. The station stays on the network it has, the
     * new one is tried, and only an address from it writes the name and
     * password anywhere (wk_tick, "Remembered networks"). An ssid: on its
     * own is the first half of a pair too long for one packet and waits in
     * s_wset_ssid for its pass:. */
    bool join = (pass != NULL) || (wifi && !strcmp(wifi, "join"));
    if (ssid && !join) {
        snprintf(s_wset_ssid, sizeof s_wset_ssid, "%.32s", ssid);
    }
    if (wifi && !strcmp(wifi, "off")) {
        xcfg_set_bool("wifi_on", false);
        s_wjoin.active = false;
        s_wset_ssid[0] = 0;
        esp_wifi_disconnect();
    }
    if (join) {
        /* The network: named now, named by the packet before, or (a pass:
         * alone, or a bare wifi:join) the one the station is set to. A
         * new network with the last one's password is not a network. */
        const char *to_ssid = ssid ? ssid : s_wset_ssid[0] ? s_wset_ssid : s_ssid;
        const char *to_pass = pass ? pass : (ssid || s_wset_ssid[0]) ? "" : s_pass;
        if (!to_ssid[0]) { snprintf(why, why_cap, "no network: send ssid: first"); return 400; }
        /* Offered by somebody who is not the owner (11.9.1): held, not taken,
         * while a link is up -- a stranger does not get to move the station
         * off a network that works. Applied at once only when there is no
         * working link (the reconnect this is for); otherwise wk_tick tries
         * it after the current network drops and the remembered ones fail. */
        if (!trusted) {
            snprintf(s_wcand.ssid, sizeof s_wcand.ssid, "%.32s", to_ssid);
            snprintf(s_wcand.pass, sizeof s_wcand.pass, "%.63s", to_pass);
            s_wcand.valid = true;
            s_wset_ssid[0] = 0;
            if (s_ip_str[0]) {
                snprintf(extra, extra_cap, "wifi:held ssid:%s", s_wcand.ssid);
                return 202;     /* kept the working link; held as a fallback */
            }
            char os[33], op[64];
            snprintf(os, sizeof os, "%s", s_ssid);
            snprintf(op, sizeof op, "%s", s_pass);
            snprintf(s_pass, sizeof s_pass, "%s", s_wcand.pass);
            snprintf(s_ssid, sizeof s_ssid, "%s", s_wcand.ssid);
            wifi_join_arm(from, id, bearer, os, op);
            memset(op, 0, sizeof op);
            snprintf(extra, extra_cap, "wifi:joining ssid:%s", s_ssid);
            return 202;
        }
        char old_ssid[33], old_pass[64];
        snprintf(old_ssid, sizeof old_ssid, "%s", s_ssid);
        snprintf(old_pass, sizeof old_pass, "%s", s_pass);
        char nssid[33];
        snprintf(nssid, sizeof nssid, "%.32s", to_ssid);
        snprintf(s_pass, sizeof s_pass, "%.63s", to_pass);
        snprintf(s_ssid, sizeof s_ssid, "%s", nssid);
        s_wset_ssid[0] = 0;
        wifi_join_arm(from, id, bearer, old_ssid, old_pass);
        memset(old_pass, 0, sizeof old_pass);
    }

    if (key || nsec) {
        /* The new key goes where a key from config.ini always went: the boot
         * import consumes it, wipes it, and the station comes up under it. */
        uint8_t priv[32];
        char nsecbuf[80];
        if (key) {
            if (!xprssig_generate(priv) ||
                bech32_encode("nsec", priv, 32, nsecbuf, sizeof nsecbuf) != ESP_OK) {
                snprintf(why, why_cap, "could not make a key");
                return 500;
            }
        } else {
            char hrp[8];
            size_t pl = sizeof priv;
            if (bech32_decode(nsec, hrp, priv, &pl) != ESP_OK || pl != 32 ||
                strcmp(hrp, "nsec") != 0) {
                snprintf(why, why_cap, "nsec: not a key");
                return 400;
            }
            snprintf(nsecbuf, sizeof nsecbuf, "%s", nsec);
        }
        char npub[80];
        bool ok = npub_of(priv, npub, sizeof npub);
        memset(priv, 0, sizeof priv);
        if (!ok) { memset(nsecbuf, 0, sizeof nsecbuf); snprintf(why, why_cap, "nsec: not a key"); return 400; }
        xcfg_set("nsec", nsecbuf);
        memset(nsecbuf, 0, sizeof nsecbuf);
        keyres_note(from, bearer, id);
        snprintf(extra, extra_cap, "k:%.77s", npub);
        s_rekey_at_ms = now_ms() + 4000;
        s_restart_why = "the new key";
        s_rekey_reboot = true;
        ESP_LOGW(TAG, "new key %.16s... taken at the restart in 4 s (11.10)", npub);
        return 202;
    }
    return join ? 202 : 200;
}

/*
 * cmd:set, the whole of it: a claim, an owner's policy (11.9), and setting
 * the station up (11.10), in the clear or sealed in `x:`.
 *
 * The order is the gate's, cheap and silent first: not carried, from a
 * local bearer if it is a claim, then the signature against the one key
 * that may make it (the owner's, or for a claim the claimer's own), then
 * the replay rule, and only then anything that decrypts or writes.
 */
static void cmdset_apply(const char *wire, int len, const char *bearer)
{
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return;
    char from[16] = "", id[8] = "", ts[32] = "";
    xprs_get_str(&p, "f", from, sizeof from);
    xprs_get_str(&p, "ts", ts, sizeof ts);
    xprs_id_of(wire, len, id);
    if (!from[0] || !id[0]) return;

    char owner[80] = "";
    bool has_owner = xprs_get_str(&p, "owner", owner, sizeof owner);
    bool owned = pol_owned();

    /* 11.9: only the first claim of a station nobody owns must be heard
     * directly -- a claim made from across the country is not a claim, and
     * `via:` is what says so. An owner's command through other stations is
     * judged like a direct one (11.4) and answered back the way it came. */
    int vl = 0;
    if (xprs_get(&p, "via", &vl)) {
        if (!owned) {
            ESP_LOGW(TAG, "cmd:set from %s ignored: a first claim must be direct", from);
            return;
        }
        xauth_note_back(&p);
    }
    bool local = !strcmp(bearer, "ble") || !strcmp(bearer, "lan") ||
                 !strcmp(bearer, "espnow");

    /* The key this command must verify under. An owner's is the one on the
     * allow-list, never a key learned from the air, which is where an
     * attacker is. A claim brings its own `k:`, checked to derive `f:`. */
    uint8_t pub[32];
    bool have = false;
    if (owned) have = xauth_owner_key_of(from, pub);
    if (!have) {
        char k[80] = "", hrp[8];
        size_t kl = sizeof pub;
        uint8_t buf[64];
        if (xprs_get_str(&p, "k", k, sizeof k) && xauth_call_matches_npub(from, k) &&
            bech32_decode(k, hrp, buf, &kl) == ESP_OK && kl == 32 &&
            !strcmp(hrp, "npub")) {
            memcpy(pub, buf, 32);
            have = true;
        } else {
            const uint8_t *pk = peer_key(from);
            if (pk) { memcpy(pub, pk, 32); have = true; }
        }
    }
    if (!have) {
        /* A claim nobody can check. Said out loud to a station that is
         * asking to be claimed, because a phone that left out k: should
         * learn why; to anybody else, nothing (11.4). */
        if (!owned && has_owner && local)
            ota_answer(from, bearer, id, 403, "no key for you: claim with k:");
        setbad_note(from, now_ms() / 1000);
        return;
    }
    if (!xprsid_verify(&p, pub)) {
        if (xprssig_last_result() == XPRSSIG_NO_MEM) {
            ota_answer(from, bearer, id, 429, "no memory to check that, ask again");
        } else {
            ESP_LOGW(TAG, "cmd:set claiming %s does not verify -- discarded", from);
            setbad_note(from, now_ms() / 1000);
        }
        return;
    }

    /* The command this station answered last, heard again: answered again
     * with what IS now, and not refused as a replay (11.10). */
    if (s_cmdset_last.id[0] && !strcmp(id, s_cmdset_last.id)) {
        char st[160];
        if (xprs_get(&p, "x", &vl) || has_any(&p, k_setup_clear,
                                                (int)(sizeof k_setup_clear /
                                                      sizeof k_setup_clear[0])))
            setup_state(st, sizeof st);
        else
            snprintf(st, sizeof st, "%s", pol_keys());
        cmdset_result(from, bearer, id, ts, 200, st, NULL);
        s_cmdset_last.answered_ms = now_ms();
        return;
    }
    if (!pol_ts_ok(ts)) {
        ota_answer(from, bearer, id, 408, "not newer than the last cmd:set");
        return;
    }

    /* What is being set: in the clear, or sealed (11.4). The fields live
     * in one static owned by this task rather than 592 bytes of its stack. */
    /* idx_task only. Lazy off the .bss: on the xwifi boards a static here
     * grows toward the RF bank; a board set up once pays it once, kept. */
    static xsetup_kv_t *kv;
    if (!kv) { kv = calloc(XSETUP_KV_MAX, sizeof *kv); if (!kv) return; }
    int nkv = 0;
    bool sealed = false;
    char xval[XPRSSEAL_X_MAX + 1] = "";
    if (xprs_get_str(&p, "x", xval, sizeof xval)) {
        /* Sealed to THIS station's key, so only it can open it; the sender is
         * already verified. The owner may set anything sealed; a non-owner on
         * a local bearer may set WiFi (11.9.1), enforced after the body is
         * read. A sealed command from off a local bearer is nobody's business
         * here. */
        if (!local) {
            ota_answer(from, bearer, id, 403, "sealed setup is for a local bearer");
            return;
        }
        /* Opened in place: the plaintext is shorter than the base64 it came
         * as, and xprsseal_open reads all of x: before it writes a byte. */
        const nostr_keys_t *mk = nostr_keys_get();
        int pl = mk ? xprsseal_open(mk->private_key, pub, xval, strlen(xval),
                                    (uint8_t *)xval, sizeof xval) : -1;
        if (pl < 0) {
            memset(xval, 0, sizeof xval);
            ota_answer(from, bearer, id, 400, "x: does not open: sealed to another key?");
            return;
        }
        nkv = xsetup_lines(xval, kv, XSETUP_KV_MAX);
        memset(xval, 0, sizeof xval);
        if (nkv < 0) {
            memset(kv, 0, XSETUP_KV_MAX * sizeof *kv);
            ota_answer(from, bearer, id, 400, "sealed body is not cmd:set lines");
            return;
        }
        sealed = true;
    } else {
        for (int i = 0; i < (int)(sizeof k_setup_clear / sizeof k_setup_clear[0]); i++) {
            if (nkv < XSETUP_KV_MAX &&
                xprs_get_str(&p, k_setup_clear[i], kv[nkv].val, sizeof kv[nkv].val)) {
                snprintf(kv[nkv].key, sizeof kv[nkv].key, "%s", k_setup_clear[i]);
                nkv++;
            }
        }
    }
    bool policy = has_any(&p, k_pol_keys,
                          (int)(sizeof k_pol_keys / sizeof k_pol_keys[0]));
    if (policy && nkv > 0) {
        memset(kv, 0, XSETUP_KV_MAX * sizeof *kv);
        ota_answer(from, bearer, id, 400, "policy and setup keys go separately");
        return;
    }

    /* 11.9.1: anyone within local range may hand the station a WiFi network,
     * owner or not, so a station whose router changed can be put back on the
     * air without a cable and without the owner present. Only WiFi, only
     * sealed (the password is not for the air), and held conservatively
     * (setup_apply, s_wcand): a stranger cannot move the station off a network
     * that works, nor set anything else. */
    bool wifi_only = nkv > 0 && !has_owner && !policy;
    for (int i = 0; wifi_only && i < nkv; i++) {
        const char *k = kv[i].key;
        if (strcmp(k, "ssid") && strcmp(k, "pass") && strcmp(k, "wifi"))
            wifi_only = false;
    }
    bool is_owner = owned && xauth_is_owner(from);
    bool trusted = true;    /* the owner's and the claim path's word is final */

    if (!owned) {
        /* Unowned: the first verified claim that names its own sender, heard
         * directly on a local bearer (11.9) -- or a local WiFi offer, so an
         * unclaimed board found off its network can still be reached. */
        bool is_claim = has_owner && strncasecmp(owner, from, strlen(from)) == 0 &&
                        nkv == 0;
        if (is_claim) {
            if (!local) {
                ESP_LOGW(TAG, "claim from %s on %s ignored: not a local bearer", from, bearer);
                return;
            }
            pol_take_owner(from, pub);
        } else if (local && wifi_only && sealed) {
            trusted = false;
        } else {
            memset(kv, 0, XSETUP_KV_MAX * sizeof *kv);
            ota_answer(from, bearer, id, 403, "unowned: claim with owner:you");
            return;
        }
    } else if (!is_owner) {
        if (local && wifi_only && sealed) {
            trusted = false;        /* a local stranger, WiFi only (11.9.1) */
        } else {
            memset(kv, 0, XSETUP_KV_MAX * sizeof *kv);
            ota_answer(from, bearer, id, 403,
                       (nkv > 0 && !wifi_only) ? "a non-owner may set only WiFi"
                       : (wifi_only && !sealed) ? "a WiFi offer must be sealed in x:"
                       : "not the owner");
            return;
        }
    } else if (has_owner) {
        /* A transfer names somebody, whose key this station must hold. */
        char first_call[16] = "";
        for (int i = 0; owner[i] && i < (int)sizeof first_call - 1; i++) {
            if (owner[i] == ',') break;
            first_call[i] = owner[i];
            first_call[i + 1] = 0;
        }
        if (first_call[0] && strcasecmp(first_call, from) != 0) {
            const uint8_t *tk = peer_key(first_call);
            if (!tk) {
                ota_answer(from, bearer, id, 403, "no key held for that callsign");
                return;
            }
            pol_take_owner(first_call, tk);
        }
    }

    /* The owner's word is the best clock a clockless station will get. A
     * stranger's is not: it never moves the clock. */
    if (trusted) clock_from_owner(ts);

    /* Remember what this owner calls themselves, if they are slot 1's key.
     * A key does not say whether its holder is a person or a station (3),
     * so the callsign has to be learned rather than derived. */
    if (trusted) {
        const char *np1 = xcfg_get("own1", "");
        char d1[NOSTR_CALLSIGN_LEN] = "";
        if (np1[0] && nostr_keys_derive_callsign(np1, d1) == ESP_OK &&
            strcasecmp(d1 + 2, from + 2) == 0 &&
            strcasecmp(xcfg_get("own1c", ""), from) != 0) {
            xcfg_set("own1c", from);
        }
    }

    int code = 200;
    char fields[208] = "", why[64] = "";
    if (nkv > 0) {
        char extra[80] = "";
        code = setup_apply(kv, nkv, sealed, trusted, from, bearer, id,
                           extra, sizeof extra, why, sizeof why);
        memset(kv, 0, XSETUP_KV_MAX * sizeof *kv);
        if (code >= 400) {
            ota_answer(from, bearer, id, code, why);
            return;
        }
        if (extra[0]) {
            snprintf(fields, sizeof fields, "%s", extra);   /* 202 k:<new npub> */
        } else {
            setup_state(fields, sizeof fields);
        }
        ESP_LOGW(TAG, "set up by %s: %s", from, fields);
    } else {
        char v[64];
        /* Every value is checked before any is written: a 400 must leave
         * the policy as it was, not half of the command applied. */
        if (xprs_get_str(&p, "alerts", v, sizeof v) &&
            strcmp(v, "owner") && strcmp(v, "open")) {
            ota_answer(from, bearer, id, 400, "alerts: owner|open");
            return;
        }
        /* The station's place from its owner's phone (15.1, 15.2): pos:-
         * stops sharing it; a point comes with the range it is shared to
         * (acc:, metres, 100 km when absent). Checked here, written below. */
        char pos[48] = "", accv[16] = "";
        uint32_t range = 100000;
        bool has_pos = xprs_get_str(&p, "pos", pos, sizeof pos);
        if (xprs_get_str(&p, "acc", accv, sizeof accv)) {
            char *end = NULL;
            double a = strtod(accv, &end);
            if (end && (!strcmp(end, "km"))) a *= 1000;
            else if (end && *end && strcmp(end, "m")) a = -1;
            if (a < 1 || a > 20000000) {
                ota_answer(from, bearer, id, 400, "acc: a distance, e.g. acc:10000m");
                return;
            }
            range = (uint32_t)a;
        }
        if (has_pos && strcmp(pos, "-")) {
            double la, lo;
            if (sscanf(pos, "%lf,%lf", &la, &lo) != 2 || la < -90 || la > 90 ||
                lo < -180 || lo > 180) {
                ota_answer(from, bearer, id, 400, "pos: lat,lon or -");
                return;
            }
        }
        if (xprs_get_str(&p, "use", v, sizeof v)) {
            if (strcmp(v, "all") && strcmp(v, "listed") && strcmp(v, "owners") &&
                strcmp(v, "none")) {
                ota_answer(from, bearer, id, 400, "use: all|listed|owners|none");
                return;
            }
            xcfg_set("use", v);
        }
        if (xprs_get_str(&p, "first", v, sizeof v))
            xcfg_set("first", strcmp(v, "none") == 0 ? "" : v);
        if (xprs_get_str(&p, "serve", v, sizeof v))
            xcfg_set("serve", strcmp(v, "none") == 0 ? "none" : v);
        if (xprs_get_str(&p, "alerts", v, sizeof v)) {
            xcfg_set("alerts", v);
            s_alrt_dirty = true;            /* whose alerts stand changed */
        }
        if (has_pos && !xwc_pos_set(pos, range)) {
            ota_answer(from, bearer, id, 500, "pos: not kept");
            return;
        }
        /* 11.7: the result states what IS, all five of them. */
        snprintf(fields, sizeof fields, "%s", pol_keys());
        ESP_LOGW(TAG, "policy set by %s: %s", from, fields);
    }
    xcfg_set("polts", ts);
    cmdset_result(from, bearer, id, ts, code, fields, NULL);
    snprintf(s_cmdset_last.id, sizeof s_cmdset_last.id, "%s", id);
    s_cmdset_last.answered_ms = now_ms();
}

/* One answer to a command, on the bearer it arrived on -- a reply aired
 * somewhere else is a reply the asker never hears. Signed, because a
 * result is evidence and an unsigned one proves nothing (9.1). */
static void ota_answer(const char *to, const char *bearer, const char *id,
                       int code, const char *msg)
{
    if (!to || !to[0] || !id || !id[0]) return;
    char ts[24] = "";
    time_t t = time(NULL);
    if (t > 1700000000) {
        struct tm tmv;
        gmtime_r(&t, &tmv);
        strftime(ts, sizeof ts, "%Y-%m-%d_%H:%M:%S", &tmv);
    }
    char w[XPRSIDX_WIRE_MAX + 1], cs[12];
    snprintf(cs, sizeof cs, "%d", code);
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "result");
    xprs_put(&p, "f", s_call);
    xprs_put(&p, "d", to);
    xprs_put(&p, "ts", ts);
    xprs_put(&p, "r", id);
    xprs_put(&p, "code", cs);
    xprs_put(&p, "relay", xauth_back(id));
    xprs_put(&p, "m", msg);
    int n = xprs_encode(&p, w, sizeof w);
    if (n <= 0) return;
    n = sign_wire(w, n, sizeof w);
    /* Every bearer idx_air knows, Bluetooth included: a phone setting a
     * station up over Bluetooth is listening there and nowhere else, and a
     * refusal sent to the LAN instead was a refusal it never heard. */
    reply_air(bearer, to, w, n);
}

static void seen_note_ex(const char *wire, int len, const char *bearer,
                         int rssi, int hops_more, const char *relay);
static void seen_note(const char *wire, int len, const char *bearer, int rssi)
{
    seen_note_ex(wire, len, bearer, rssi, 0, "");
}

/* [hops_more]: hops via: cannot express (a Meshtastic node's own relays)
 * and [relay] the last of them when it could be named
 * (xst_ingest_parsed_ex); 0 and "" everywhere but the bridge's
 * translations. */
static void seen_note_ex(const char *wire, int len, const char *bearer,
                         int rssi, int hops_more, const char *relay)
{
    xprs_t sp;
    char call[XPRS_CALL_LEN];
    if (!xprs_parse(wire, len, &sp)) return;
    if (!xprs_get_str(&sp, "f", call, sizeof call)) return;
    if (strcasecmp(call, s_call) == 0) return;   /* our own echo */

    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    s_last_rx_ms = now;
    snprintf(s_last_call, sizeof s_last_call, "%s", call);

    /* Every heard packet is offered to the index; ping/pong and duplicates
     * are its problem to refuse, not ours to guess. */
    idx_enqueue(wire, len, rssi, bearer_code(bearer));
    /* And to the firmware fetch, which cares about two shapes only. */
    xfw_on_wire(&sp, wire, len);

    /* A history ask addressed to us (or to the whole channel) is copied for
     * idx_task; everything with a cost happens there. */
    do {
        char type[16], cmd[16], dst[16];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "command") != 0) break;
        if (!xprs_get_str(&sp, "cmd", cmd, sizeof cmd) ||
            strcmp(cmd, "history") != 0) break;
        if (xprs_get_str(&sp, "d", dst, sizeof dst) && !is_self(dst)) break;
        const int depth = idx_is_always_on() ? ASKQ_MAX : 1;
        if (s_askq_n >= depth) {
            /* Full. Keep the newest for a 429 rather than saying nothing;
             * an earlier overflow still waiting is simply overwritten,
             * because one honest refusal per busy spell is the point. */
            memcpy(s_ask_over.wire, wire, len);
            s_ask_over.wire[len] = 0;
            s_ask_over.len = len;
            snprintf(s_ask_over.bearer, sizeof s_ask_over.bearer, "%s", bearer);
            s_ask_over_pending = true;        /* published last */
            break;
        }
        const uint8_t w = s_askq_w;
        memcpy(s_askq[w].wire, wire, len);
        s_askq[w].wire[len] = 0;
        s_askq[w].len = len;
        snprintf(s_askq[w].bearer, sizeof s_askq[w].bearer, "%s", bearer);
        s_askq_w = (uint8_t)((w + 1) % ASKQ_MAX);
        s_askq_n++;                           /* published last */
    } while (0);

    /* An update command (25.8). It is an actuation, so it goes through the
     * gate before anything else: unsigned or unverifiable dies here without
     * an answer, and a stranger we can identify gets a refusal rather than
     * silence. Everything that costs time happens on the updater's task. */
    do {
        char type[16], cmd[16];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "command") != 0) break;
        if (!xprs_get_str(&sp, "cmd", cmd, sizeof cmd) ||
            strcmp(cmd, "update") != 0) break;

        /* Park it, verify it on idx_task. A signature check is secp256k1:
         * kilobytes of stack and milliseconds of work, and this runs on a
         * bearer callback. esp32.md has a section on exactly this mistake
         * -- the receive task decides WHETHER (parse, dedupe: all RAM) and
         * a core-1 task does the signature and the reply. */
        char dst[16] = "";
        if (!xprs_get_str(&sp, "d", dst, sizeof dst) || !dst[0]) break;
        if (!is_self(dst)) break;
        if (s_upd.pending) break;
        memcpy(s_upd.wire, wire, len);
        s_upd.wire[len] = 0;
        s_upd.len = len;
        snprintf(s_upd.bearer, sizeof s_upd.bearer, "%s", bearer);
        s_upd.pending = true;
        ESP_LOGW(TAG, "cmd:update parked from %s", bearer);
    } while (0);

    /* A carrier's: cmd:zcarry for us, the foreign commands it may be told
     * to deliver, and its target's answers (docs/update-carriers.md). */
    carry_on_wire(&sp, wire, len, bearer);

    /* The diagnostics asks (cmd:zdiag/zcore/zlog, xprs_diag): parked the
     * same way, verified and answered on idx_task. */
    xdiag_park_parsed(&sp, wire, len, bearer);

    /* 13.7: a receipt heard. Park it -- the signature decides whether it
     * means anything, and that is curve work for idx_task. An unverifiable
     * one changes nothing, which is the whole reason it must be checked:
     * 13.7.1 calls a forged ack "a way to delete a message the attacker
     * never held". */
    do {
        char type[16], r[XPRS_ID_LEN];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "receipt") != 0) break;
        if (!xprs_get_str(&sp, "r", r, sizeof r) || !r[0]) break;
        if (s_rcpt_in.pending) break;
        memcpy(s_rcpt_in.wire, wire, len);
        s_rcpt_in.wire[len] = 0;
        s_rcpt_in.len = len;
        s_rcpt_in.pending = true;
    } while (0);

    /* 13.7.1: a direct message addressed to us, from a station we have
     * corresponded with, is acknowledged without anybody asking. The
     * exclusions are the table in that section -- no `d:` is a broadcast, a
     * receipt would never terminate, and a stranger has agreed to neither
     * the airtime nor the disclosure that answering costs. */
    do {
        char type[16], dst[16];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "message") != 0) break;
        if (!xprs_get_str(&sp, "d", dst, sizeof dst) || !dst[0]) break;
        if (!is_self(dst)) break;             /* not ours to acknowledge */

        if (exchanged_with(call) && !s_rcpt_out.pending &&
            ack_due(wire, len)) {
            memcpy(s_rcpt_out.wire, wire, len);
            s_rcpt_out.wire[len] = 0;
            s_rcpt_out.len = len;
            snprintf(s_rcpt_out.bearer, sizeof s_rcpt_out.bearer, "%s", bearer);
            s_rcpt_out.pending = true;
        }
        /* Recorded AFTER the test, so the first message establishes the pair
         * and the second is the first one acknowledged. */
        exchanged_note(call);
    } while (0);

    /* q:mail (13.12.3): how much mail is held, for the callsign in only:.
     * One packet, where cmd:history only:X would replay the mail itself. */
    do {
        char type[16], q[12], dst[16];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "request") != 0 && strcmp(type, "command") != 0) break;
        if (!xprs_get_str(&sp, "q", q, sizeof q) || strcmp(q, "mail") != 0)
            break;
        if (xprs_get_str(&sp, "d", dst, sizeof dst) &&
            !is_self(dst)) break;
        if (s_qmail.pending) break;              /* one at a time */
        char asker[XPRS_CALL_LEN] = "";
        if (!xprs_get_str(&sp, "f", asker, sizeof asker) || !asker[0]) break;
        snprintf((char *)s_qmail.to, sizeof s_qmail.to, "%s", asker);
        snprintf((char *)s_qmail.bearer, sizeof s_qmail.bearer, "%s", bearer);
        s_qmail.call[0] = 0;
        xprs_get_str(&sp, "only", (char *)s_qmail.call, sizeof s_qmail.call);
        s_qmail.pending = true;                  /* published last */
    } while (0);

    /* q:policy (25.9): what this station's owner has set. Answered to
     * anybody -- a phone needs to know whether it may talk through this
     * station before it spends airtime finding out. */
    do {
        char type[16], q[12], dst[16];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "request") != 0 && strcmp(type, "command") != 0) break;
        if (!xprs_get_str(&sp, "q", q, sizeof q) || strcmp(q, "policy") != 0)
            break;
        if (xprs_get_str(&sp, "d", dst, sizeof dst) &&
            !is_self(dst)) break;
        if (s_qpol.pending) break;
        char asker[XPRS_CALL_LEN] = "";
        if (!xprs_get_str(&sp, "f", asker, sizeof asker) || !asker[0]) break;
        snprintf((char *)s_qpol.to, sizeof s_qpol.to, "%s", asker);
        snprintf((char *)s_qpol.bearer, sizeof s_qpol.bearer, "%s", bearer);
        s_qpol.pending = true;
    } while (0);

    /* s:pos from a phone we asked where it is: parked whole, the signature
     * is checked on idx_task. */
    do {
        char type[16], sv[24], dst[16], f[XPRS_CALL_LEN];
        if (!s_posask.at_s || s_posans.pending || len > XPRS_MAX_WIRE) break;
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "observation") != 0) break;
        if (!xprs_get_str(&sp, "d", dst, sizeof dst) || !is_self(dst)) break;
        if (!xprs_get_str(&sp, "s", sv, sizeof sv) || !strstr(sv, "pos")) break;
        if (!xprs_get_str(&sp, "f", f, sizeof f)) break;
        bool asked = false;
        for (int i = 0; i < s_posask.n; i++) asked |= same_base(s_posask.to[i], f);
        if (!asked) break;
        memcpy(s_posans.wire, wire, len);
        s_posans.wire[len] = 0;
        s_posans.len = len;
        s_posans.pending = true;
    } while (0);

    /* cmd:set carrying a policy key (11.9) or a setup key (11.10), or a
     * command to us sealed in x:, which can only be a setup one. Parked
     * whole: the verdict needs a signature check, which is curve work and
     * belongs on idx_task exactly as cmd:update's does. */
    do {
        char type[16], cmd[12], dst[16];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "command") != 0) break;
        if (!xprs_get_str(&sp, "d", dst, sizeof dst)) break;
        if (!is_self(dst)) break;
        int vl = 0;
        bool has_cmd = xprs_get_str(&sp, "cmd", cmd, sizeof cmd);
        bool sealed = !has_cmd && xprs_get(&sp, "x", &vl);
        if (!sealed) {
            if (!has_cmd || strcmp(cmd, "set") != 0) break;
            if (!has_any(&sp, k_pol_keys, (int)(sizeof k_pol_keys / sizeof k_pol_keys[0])) &&
                !has_any(&sp, k_setup_clear,
                                                        (int)(sizeof k_setup_clear /
                                                              sizeof k_setup_clear[0])))
                break;                  /* a device cmd:set, not ours */
        }
        if (len > XPRS_MAX_WIRE) break;
        /* A relayed copy is judged like a direct one (11.4, cmdset_apply);
         * the copies of one command are the same identifier, which the
         * replay rule below and s_cmdset_last answer once. */
        /* A phone's advertisement repeats until the phone stops it: the
         * copies of a command just answered are not news. */
        char id[8];
        /* Nor is the command a restart was taken for: keyres_step answers
         * it, and the replay rule would only add a 408 beside the 200. */
        if (s_keyres_id[0] && xprs_id_of(wire, len, id) && !strcmp(id, s_keyres_id))
            break;
        if (s_cmdset_last.id[0] && xprs_id_of(wire, len, id) &&
            strcmp(id, s_cmdset_last.id) == 0 &&
            (uint32_t)(esp_timer_get_time() / 1000) - s_cmdset_last.answered_ms < 15000)
            break;
        if (s_pol.pending) break;
        /* Six unverifiable ones from the same callsign: not parked. */
        if (setbad_over(call, now / 1000)) break;
        memcpy((char *)s_pol.wire, wire, (size_t)len);
        s_pol.wire[len] = 0;
        s_pol.len = len;
        snprintf((char *)s_pol.bearer, sizeof s_pol.bearer, "%s", bearer);
        s_pol.pending = true;
        ESP_LOGW(TAG, "cmd:set parked from %s", bearer);
    } while (0);

    /* The command that changed our key, re-sent to the callsign we had:
     * answered from this one (keyres_step). */
    do {
        if (!s_keyres_old[0] || !s_keyres_id[0]) break;
        char type[16], dst[16], id[8];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "command") != 0) break;
        if (!xprs_get_str(&sp, "d", dst, sizeof dst) || strcasecmp(dst, s_keyres_old) != 0) break;
        if (!xprs_id_of(wire, len, id) || strcmp(id, s_keyres_id) != 0) break;
        s_keyres_repeat = true;
    } while (0);

    /* q:identity (6.3): publish the key binding on request, asked as a
     * t:request the way section 8 spells it or inside a t:command. */
    do {
        char type[16], q[12], dst[16];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "command") != 0 && strcmp(type, "request") != 0) break;
        if (!xprs_get_str(&sp, "q", q, sizeof q) ||
            strcmp(q, "identity") != 0) break;
        if (xprs_get_str(&sp, "d", dst, sizeof dst) &&
            !is_self(dst)) break;
        s_qid_pending = true;
    } while (0);

    /* ── 36.8.1: deliver held mail the moment its recipient is heard ────
     * The trigger is the packet itself, never a poll. Cheap here (a ring
     * compare); the index query and the paced re-air run on idx_task. */
    do {
        /* XPRS_CALL_LEN wide, as the ring rows are: a callsign longer than
         * that is past any shape section 3 gives -- truncate at parse, not
         * at copy. */
        char from[XPRS_CALL_LEN] = "", via[8];
        if (!xprs_get_str(&sp, "f", from, sizeof from) || !from[0]) break;
        if (strcasecmp(from, s_call) == 0) break;
        if (xprs_get_str(&sp, "via", via, sizeof via)) break; /* direct only */
        uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);

        /* Our own radio is its own witness (36.9.4): no via:, no signature
         * needed, and it is what makes a callsign this station's business
         * at all. Debounced inside the component -- every beacon from every
         * neighbour arrives here. Only when composed in the last ten
         * minutes: an older build replays its archive unmarked, and a replay
         * says what its author said, not that its author is in front of
         * this radio (XPRS.md, "Being told about a packet is not hearing its
         * author"). The 36.8.1 release below keeps its own gate (no via:):
         * a recipient whose clock is off must still get its mail. */
        {
            char ts[24];
            uint32_t ep = xst_epoch_now();
            bool stale = false;
            if (ep && xprs_get_str(&sp, "ts", ts, sizeof ts)) {
                uint32_t said = xauth_ts_epoch(ts);
                stale = said && (ep > said ? ep - said : said - ep) > 600;
            }
            if (!stale) xgossip_note_direct(s_goss, from, s_call, bearer, now_s);
        }
        /* A browser visitor's packet echoed back off the LAN socket: their
         * mail is handed over through the page (api_heard), and a re-air on
         * the LAN would reach every station but them. */
        if (xst_dev_is_api(from, bearer)) break;
        int free_slot = 0;
        bool throttled = false;
        for (int i = 0; i < 16; i++) {
            if (strcasecmp(s_rel_seen[i].call, from) == 0) {
                uint32_t wait = s_rel_seen[i].wait_s ? s_rel_seen[i].wait_s
                                                     : REL_THROTTLE_SEC;
                throttled = now_s - s_rel_seen[i].at_s < wait;
                free_slot = i;
                break;
            }
            if (s_rel_seen[i].at_s <= s_rel_seen[free_slot].at_s) free_slot = i;
        }
        if (throttled || s_rel.pending) break;
        if (strcasecmp(s_rel_seen[free_slot].call, from) != 0) {
            /* A slot taken over by somebody else starts its own round. */
            snprintf(s_rel_seen[free_slot].call,
                     sizeof s_rel_seen[free_slot].call, "%s", from);
            s_rel_seen[free_slot].until_s = 0;
            s_rel_seen[free_slot].wait_s = REL_THROTTLE_SEC;
        }
        s_rel_seen[free_slot].at_s = now_s;
        snprintf(s_rel.call, sizeof s_rel.call, "%s", from);
        snprintf(s_rel.bearer, sizeof s_rel.bearer, "%s", bearer);
        s_rel.pending = true;                 /* published last */
    } while (0);

    /* ── 25.3: a newcomer is given the standing alerts, once ───────────
     * Heard directly on a local bearer, which is the room the alerts are
     * about; LoRa and the internet are not. One slot: a sighting that
     * finds it taken is retried by the next packet from the same caller. */
    do {
        if (!s_alrt.n || s_alrt_give.pending) break;
        if (bearer_reach(bearer) != XPRS_REACH_LOCAL) break;
        char via[8];
        if (xprs_get_str(&sp, "via", via, sizeof via)) break;
        if (!alrt_owed(call)) break;
        snprintf(s_alrt_give.call, sizeof s_alrt_give.call, "%s", call);
        snprintf(s_alrt_give.bearer, sizeof s_alrt_give.bearer, "%s", bearer);
        s_alrt_give.pending = true;           /* published last */
    } while (0);

    /* Where to write to a neighbour over Reticulum (3.1.1).
     * Its beacon's `lx:`, handed to the bearer, which asks the hub for the
     * path on its own task. Nothing here waits on the network. */
    do {
        char type[16], from[XPRS_CALL_LEN], lx[40];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "observation") != 0) break;
        if (!xprs_get_str(&sp, "lx", lx, sizeof lx)) break;
        if (!xprs_get_str(&sp, "f", from, sizeof from) || !from[0]) break;
        if (strcasecmp(from, s_call) == 0) break;
        /* Off the internet (an archiver's replay, 12.12.1) only a signed
         * claim names where to write: anybody can type an lx:. A beacon
         * heard on the radio is the sender in person, signed or not. */
        if (bearer_reach(bearer) != XPRS_REACH_LOCAL && !verified(&sp)) break;
        xprsrns_note_address(from, lx);
    } while (0);

    /* ── How far the neighbours' neighbours are ───────────────────────
     * An observation's hears: with its zhq: digits (observation_beacon) is
     * a relay's own reading of each station it hears: the far leg of a
     * relayed row's distance (xst_dev_path). Believed from a neighbour in
     * person, like the devices table itself, or from a signed copy that
     * travelled; nothing is written for a bare claim from the internet.
     * Cheap and unquota'd: it is a table of 24 digits, not gossip. */
    do {
        char type[16], from[XPRS_CALL_LEN], hears[208], q[XST_SEEN_MAX + 2];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "observation") != 0) break;
        if (!xprs_get_str(&sp, "zhq", q, sizeof q)) break;
        if (!xprs_get_str(&sp, "hears", hears, sizeof hears)) break;
        if (!xprs_get_str(&sp, "f", from, sizeof from) || !from[0]) break;
        if (strcasecmp(from, s_call) == 0) break;
        bool direct = xprs_get(&sp, "via", NULL) == NULL &&
                      bearer_reach(bearer) == XPRS_REACH_LOCAL;
        if (!direct && !verified(&sp)) break;
        int i = 0;
        for (char *tok = hears; tok && *tok && q[i]; i++) {
            char *next = strchr(tok, ',');
            if (next) *next = 0;
            if (q[i] >= '0' && q[i] <= '9') xst_far_note(from, tok, q[i] - '0');
            tok = next ? next + 1 : NULL;
        }
    } while (0);

    /* ── Gossip intake (36.9.4): who else heard whom ───────────────────
     * hears: is directly-heard-only by 10.6.3, so each listed callsign
     * pairs with the OBSERVER as its gateway.
     *
     * The quota is checked BEFORE the signature. A verify is a curve
     * operation on whichever radio task heard the packet, a neighbour
     * beacons its observation every few seconds, and the quota admits one
     * per interval anyway -- so verifying the ones it is about to refuse is
     * heat bought for nothing. Same argument, same order, as the phone's
     * ingest funnel. */
    do {
        /* 208 and 25, not 96 and 8: 10.6.3 says "about twenty-five callsigns
         * fit a packet", and this is the intake for exactly such a packet.
         * At 96 bytes a busy neighbour's list was cut to a third before the
         * gossip store ever saw it -- the truncation happened HERE, silently,
         * after the sender had already paid to transmit the whole thing.
         * Matches the render buffer at the beacon end, which is 208. */
        char type[16], from[XPRS_CALL_LEN], hears[208], link[8];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "observation") != 0) break;
        if (!xprs_get_str(&sp, "f", from, sizeof from) || !from[0]) break;
        if (strcasecmp(from, s_call) == 0) break;
        if (!xprs_get_str(&sp, "hears", hears, sizeof hears)) break;
        uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
        if (!xgossip_would_accept(s_goss, from, now_s)) break;

        /* link: names the radio the claim is about (10.6.1). Without one,
         * the bearer it reached us on is the honest guess -- but only a
         * short-range bearer writes the durable layer either way. */
        if (!xprs_get_str(&sp, "link", link, sizeof link))
            snprintf(link, sizeof link, "%s", bearer);

        const char *list[XST_HEARS_MAX];
        char *tok = hears, *next;
        int n = 0;
        while (tok && *tok && n < XST_HEARS_MAX) {
            next = strchr(tok, ',');
            if (next) *next = 0;
            if (*tok) list[n++] = tok;
            tok = next ? next + 1 : NULL;
        }
        /* An unsigned or unverifiable claim feeds nothing: the component
         * counts the refusal so /api can show it being refused. */
        xgossip_note_hears(s_goss, from, list, n, link, verified(&sp), now_s);
    } while (0);

    /* A serve:archive announcement from a station that was away: ask it
     * for the window we missed (XPRS.md 36.10), before ingesting makes it
     * look freshly heard. A meeting is DIRECT -- a relayed announcement is
     * not a peer in range. The reply is ordinary heard traffic. */
    do {
        char type[16];
        xprs_type(&sp, type, sizeof type);
        if (strcmp(type, "service") != 0) break;
        char sv[40];
        if (!xprs_get_str(&sp, "serve", sv, sizeof sv)) break;
        if (!strstr(sv, "archive")) break;
        if (xprs_get(&sp, "via", NULL) != NULL) break;
        if (!xst_epoch_now()) break;              /* no clock, no since: */
        const uint32_t newest = cu_since_floor();
        if (!newest) break;                        /* no clock, no window */

        cu_peer_t *r = cu_find(call, true);
        if (!r) break;
        /*
         * What earns the fast floor: only raised budgets can serve a fast
         * caller (36.9.4), and asking an ordinary peer faster steals its
         * whole cross-caller allowance.
         *
         * This used to read `strstr(sv, "super")` -- a word section 13 does
         * not have, which only this project aired, so a genuinely deep
         * archiver from any other implementation was rated ordinary however
         * much it held. 12.9.4's qualities are on the beacon already:
         * DEEP is `count:` (records held, 13.0.1), AWAKE is `uptime:`
         * (10.5), and ADDRESSABLE is the lane it reached us on -- a station
         * you have to stand next to is not one to lean on while away.
         */
        uint32_t peer_count = 0;
        char qty[16];
        if (xprs_get_str(&sp, "count", qty, sizeof qty))
            peer_count = (uint32_t)strtoul(qty, NULL, 10);
        uint32_t peer_up = 0;
        if (xprs_get_str(&sp, "uptime", qty, sizeof qty))
            peer_up = xprs_qty_seconds(qty);
        const bool addressable =
            strcmp(bearer, "rns") == 0 || strcmp(bearer, "lan") == 0;
        if (!r->deep)                       /* a named peer stays named */
            r->deep = addressable &&
                      (peer_count >= ALWAYS_ON_MIN_RECORDS ||
                       peer_up >= ALWAYS_ON_MIN_UPTIME_S);
        snprintf(r->bearer, sizeof r->bearer, "%s", bearer);

        const uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
        if (r->await) break;                    /* one chain per peer */
        if (r->next_ask_s && now_s < r->next_ask_s) break;
        if (!r->next_ask_s && !xst_catchup_due(call, 600)) break;

        /* Park it. Signing is several KB of secp256k1 stack and this runs
         * on the 5 KB bearer task -- the first build here PANIC'd xprslan.
         * idx_task (8 KB) builds and airs the ask. */
        if (s_cu.pending) break;
        if (!r->resume) r->since = newest;
        snprintf(s_cu.call, sizeof s_cu.call, "%s", call);
        snprintf(s_cu.bearer, sizeof s_cu.bearer, "%s", bearer);
        s_cu.since = r->since;
        s_cu.until = r->resume;
        s_cu.pending = true;
        r->await = true;
        r->ask_at_s = now_s;
        r->rows = 0;
        r->oldest_seen = 0;
    } while (0);

    /* ── The other half of 36.10: what came back ───────────────────────
     * A replay arrives as ordinary heard traffic -- the author's wires, not
     * the peer's -- so what marks it as OUR page is that the peer we asked
     * is still awaiting an answer. Count the rows and keep the oldest ts:
     * that ts is the `until:` a 206 continues from. */
    do {
        char rfrom[XPRS_CALL_LEN];
        if (!xprs_get_str(&sp, "f", rfrom, sizeof rfrom) || !rfrom[0]) break;
        const uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);

        char rtype[16];
        xprs_type(&sp, rtype, sizeof rtype);
        if (strcmp(rtype, "result") == 0) {
            /* The answer to our own ask, addressed to us. */
            char rto[XPRS_CALL_LEN], code[8];
            if (xprs_get_str(&sp, "d", rto, sizeof rto) && is_self(rto) &&
                gw_result(&sp, rfrom))
                break;
            cu_peer_t *r = cu_find(rfrom, false);
            if (!r || !r->await) break;
            if (!xprs_get_str(&sp, "d", rto, sizeof rto)) break;
            if (!is_self(rto)) break;
            if (!xprs_get_str(&sp, "code", code, sizeof code)) break;
            const int c = atoi(code);
            if (c == 202) break;                /* "starting": not an answer */

            if (c == 429) {
                ESP_LOGI(TAG, "catch-up: %s refused us (429)", rfrom);
                r->resume = 0;
                r->stalls = 0;
                cu_answered(r, XC_REFUSED, now_s);
                break;
            }
            if (c == 206 && r->oldest_seen) {
                /* A continuation must MAKE PROGRESS (25.2.1). A responder
                 * that answers the same window with the same page is
                 * stalled, and reading that as a busy room would have us
                 * ask it faster and faster forever. */
                if (r->resume && r->oldest_seen >= r->resume) {
                    ESP_LOGW(TAG, "catch-up: %s made no progress at %lu - "
                             "ending the chain", rfrom,
                             (unsigned long)r->resume);
                    r->resume = 0;
                    r->stalls++;
                    cu_answered(r, XC_QUIET, now_s);
                    break;
                }
                r->resume = r->oldest_seen;
                r->stalls = 0;
                /* More is held: come straight back for it rather than
                 * waiting out the cadence. The cadence paces CHAINS, not
                 * the pages inside one. */
                r->last_news_s = now_s;
                r->await = false;
                r->rows = 0;
                r->oldest_seen = 0;
                r->next_ask_s = now_s;
                ESP_LOGI(TAG, "catch-up: %s has more, continuing until %lu",
                         rfrom, (unsigned long)r->resume);
                break;
            }
            /* 200 with rows, 200 empty, 404, or a 206 that brought nothing. */
            const bool news = r->rows > 0;
            r->resume = 0;
            cu_answered(r, news ? XC_NEWS : XC_QUIET, now_s);
            ESP_LOGI(TAG, "catch-up: %s answered %d with %u row(s); "
                     "next in %lus", rfrom, c, (unsigned)(news ? r->rows : 0),
                     (unsigned long)r->interval_s);
            break;
        }

        cu_peer_t *r = cu_awaiting();
        if (!r) break;
        char tsbuf[24];
        if (!xprs_get_str(&sp, "ts", tsbuf, sizeof tsbuf)) break;
        const uint32_t ts = xprsindex_ts_to_epoch(tsbuf, (int)strlen(tsbuf));
        if (!ts) break;
        /* Live traffic arriving mid-page is not part of the page. */
        const uint32_t ep = xst_epoch_now();
        if (ep && ep - ts < CU_REPLAY_AGE_SEC) break;
        if (r->rows < 0xFFFF) r->rows++;
        if (!r->oldest_seen || ts < r->oldest_seen) r->oldest_seen = ts;
    } while (0);

    /* Chat ring + rx/device stats + devices list live in xprs_station now,
     * shared with every board that has a screen. */
    xst_ingest_parsed_ex(&sp, bearer, rssi, hops_more, relay);
    chat_note_unread(&sp);

    flow_t *fl = &s_flow[s_flow_n % FLOW_MAX];
    snprintf(fl->call, sizeof fl->call, "%s", call);
    if (!xprs_get_str(&sp, "d", fl->to, sizeof fl->to)) fl->to[0] = 0;
    xprs_type(&sp, fl->type, sizeof fl->type);
    /* What the Flow panel shows when the row is selected: the message text
     * when there is one, the raw packet for everything else. */
    if (!xprs_get_str(&sp, "m", fl->text, sizeof fl->text))
        snprintf(fl->text, sizeof fl->text, "%.*s",
                 len > 150 ? 150 : len, wire);
    snprintf(fl->link, sizeof fl->link, "%s", bearer);
    fl->rssi = rssi;
    fl->ms = now;
    s_flow_n++;

}

/* ── Network state the UI shows ─────────────────────────────────────────── */

static char s_ip_str[20];                 /* empty until GOT_IP */

/*
 * What the power policy is allowed to switch off on this station.
 *
 * The gauge decides WHEN (it is the only thing that knows the cell is
 * draining); these decide WHAT, because they are the only things that know
 * what this station is for. A board that cannot do one of them leaves the
 * hook NULL and simply saves nothing there.
 */
static bool s_pwr_scan_low;              /* the gauge asked for the short window */
static int  pwr_ap_clients(void);        /* with the power policy, below */

/*
 * Which scan window Bluetooth listens with, decided in one place.
 *
 * A board that asks for the short window (xapp_board_t.ble_scan_light) asks
 * for it on its WiFi link's behalf, so it is taken only while there is a
 * link to protect. With none, Bluetooth is how the station is reached at all,
 * and a freshly flashed one above everything: its owner's claim and setup
 * arrive as adverts (11.9, 11.10). On the C3, with no WiFi, the short
 * window from boot heard about 4 Bluetooth frames a minute and the long one
 * about 22 (ESP-NOW on, 2026-09-11). The gauge's saving still wins when the
 * cell is draining.
 */
static void ble_duty_apply(void)
{
    /* The short window whenever WiFi has somebody to serve: a link to the
     * router, or a phone on the hotspot reading the chat page (which is
     * what the window was shortened for, docs/esp32.md). Neither, and
     * Bluetooth listens the whole time. */
    bool serving = s_ip_str[0] || pwr_ap_clients() > 0;
    bool low = s_pwr_scan_low ||
               (s_board && s_board->ble_scan_light && serving);
    xprsble_scan_duty(low);
    /* And Bluetooth steps back while WiFi serves a person: a visitor's
     * Reticulum link, a page from the web server (xprs_wifi_busy.h). On a C3
     * its controller's memory is what WiFi runs out of under a visitor's
     * traffic, and the station went deaf for minutes (docs/esp32.md,
     * 2026-11-11). Nearby stations sync over Bluetooth, so it comes back once
     * WiFi has been quiet for BLE_BACK_QUIET_MS; a radio that could not come
     * back is tried again every BLE_BACK_RETRY_S. */
    {
        /* A minute: the page polls every 15 s, and every restart is a risk
         * (xprsble_step_back), so a visit is one step back, not one a poll.
         *
         * A phone still on the hotspot is somebody WiFi serves even between
         * requests. Bluetooth came back a minute after the last one, took
         * 28 KB, left 4 KB with a largest block of 1.5 KB, and the hotspot
         * could not send the phone its DHCP answer: it joined and left every
         * 18 s, never made a request again, so nothing ever sent Bluetooth
         * back, and only a restart ended it (C3, 2026-12-19, twice). So with
         * a phone on the hotspot Bluetooth comes back only if WiFi keeps
         * BLE_WIFI_ROOM after it (its cost measured at each step back), and
         * if the heap still falls under BLE_WIFI_FLOOR it steps back again. */
        enum { BLE_BACK_QUIET_MS = 60000, BLE_BACK_RETRY_S = 30,
               BLE_WIFI_ROOM = 16 * 1024, BLE_WIFI_FLOOR = 8 * 1024,
               BLE_COST_DEFAULT = 28 * 1024 };
        static bool s_back;
        static uint32_t s_back_tried_s;
        static size_t s_ble_cost = BLE_COST_DEFAULT;
        uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
        size_t free_now = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        bool guests = pwr_ap_clients() > 0;
        bool starved = guests && free_now < BLE_WIFI_FLOOR;
        if (xprs_wifi_is_busy() || starved) {
            if (!s_back) {
                s_back = xprsble_step_back(true);
                if (s_back) {
                    size_t after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                    if (after > free_now) s_ble_cost = after - free_now;
                    s_back_tried_s = now_s;
                    if (starved)
                        ESP_LOGW(TAG, "Bluetooth stepped back: %u B left for the "
                                      "hotspot's guests, %u B now",
                                 (unsigned)free_now, (unsigned)after);
                }
            }
        } else if (s_back && xprs_wifi_busy_since_ms() > BLE_BACK_QUIET_MS &&
                   (!s_back_tried_s || now_s - s_back_tried_s >= BLE_BACK_RETRY_S)) {
            s_back_tried_s = now_s;
            if (guests && free_now < s_ble_cost + BLE_WIFI_ROOM) {
                /* Said once per stay, not every half minute. */
                static uint32_t s_said_s;
                if (!s_said_s || now_s - s_said_s >= 600) {
                    s_said_s = now_s;
                    ESP_LOGI(TAG, "Bluetooth waits while a phone is on the hotspot: "
                                  "%u B free, it needs %u and WiFi keeps %u",
                             (unsigned)free_now, (unsigned)s_ble_cost,
                             (unsigned)BLE_WIFI_ROOM);
                }
            } else if (xprsble_step_back(false)) { s_back = false; s_back_tried_s = 0; }
            else ESP_LOGW(TAG, "Bluetooth did not come back after WiFi; again in %d s",
                          BLE_BACK_RETRY_S);
        }
    }
}

static void pwr_ble_scan_duty(bool low)
{
    s_pwr_scan_low = low;
    ble_duty_apply();
}

static bool pwr_sta_up(void)
{
    /* Not "the driver is in APSTA" -- "somebody can reach us". The AP is only
     * ever stood down when this is true, so the station stays answerable on
     * the LAN instead of disappearing to save power. */
    return s_ip_str[0] != 0;
}

static int pwr_ap_clients(void)
{
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) != ESP_OK) return -1;
    if (mode != WIFI_MODE_AP && mode != WIFI_MODE_APSTA) return 0;
    wifi_sta_list_t list;
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) return -1;
    return list.num;
}

/*
 * The SoftAP beacons at 20 dBm whether or not anybody is listening, and an
 * access point is the one radio role that can never sleep -- it has to be
 * awake for its own beacon interval, forever.
 *
 * This is the same mechanism ota_quiesce() already uses, and it defers to it:
 * while an install has the AP down, this leaves it alone in both directions.
 * Fighting over one wifi mode from two places is how a station ends up with
 * no hotspot and nobody knowing which half took it.
 */
static bool pwr_ap_stand_down(bool down)
{
    if (s_ap_stood_down) return false;          /* an install owns it */
    if (!xcfg_get_bool("ap_on", true)) return false;
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) != ESP_OK) return false;

    if (down) {
        if (mode != WIFI_MODE_APSTA) return false;
        if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK) return false;
        ESP_LOGI(TAG, "hotspot down: on battery with nobody on it");
        return true;
    }
    if (mode != WIFI_MODE_STA) return false;
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) return false;
    ESP_LOGI(TAG, "hotspot back up");
    return true;
}

static const xpwr_hooks_t k_pwr_hooks = {
    .ble_scan_duty = pwr_ble_scan_duty,
    .ap_stand_down = pwr_ap_stand_down,
    .ap_clients    = pwr_ap_clients,
    .sta_up        = pwr_sta_up,
};

static volatile bool s_inet_up;           /* last probe verdict */
static volatile bool s_inet_known;        /* at least one probe finished */

/*
 * THE CAROUSEL: the last ten messages, said again while nobody is talking.
 *
 * A relay only helps whoever was listening at the time. Bluetooth is tens
 * of metres and a phone walks; the packet that crossed the room two minutes
 * ago never reached the person who has just come within range, and nothing
 * in a flood asks for it again. So this station keeps the ten most recent
 * packets worth hearing and repeats one whenever a bearer has been quiet
 * for a while -- verbatim, via: and all, so a station that already relayed
 * it is in its own path and stays silent while a new arrival hears it for
 * the first time.
 *
 * PRIORITY IS THE POINT. Live traffic is never delayed by this: an echo
 * only goes out on a bearer that has heard and said nothing for
 * ECHO_QUIET_MS, xb_echo() refuses when the packet is already queued, and
 * the re-air queue is drained before anything here is considered. New
 * packets go out first and then join the ring, at the front.
 *
 * What is worth repeating is what a person would miss: messages, and the
 * two shouts. Beacons, observations and identities are said again by their
 * authors on a timer anyway, and repeating those would be a station talking
 * about itself instead of carrying somebody else's words.
 */
#define ECHO_N          10
#define ECHO_QUIET_MS   12000u   /* a bearer this silent has room     */
#define ECHO_GAP_MS     20000u   /* and this long between our echoes  */

/* Was an XPRS_PSRAM_BSS static; xprs_big_calloc'd at boot like s_idxq. */
static struct echo_rec {
    char     wire[XPRS_MAX_WIRE + 1];
    int      len;
    char     id[XPRS_ID_LEN];
} *s_echo;
static int s_echo_n;             /* how many slots are filled   */
static int s_echo_w;             /* next slot to overwrite      */
static int s_echo_cursor;        /* where the carousel is       */

static bool echo_worth_repeating(const char *wire, int len)
{
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return false;
    char t[16] = "";
    xprs_type(&p, t, sizeof t);
    return strcmp(t, "message") == 0 || strcmp(t, "sos") == 0 ||
           strcmp(t, "warning") == 0;
}

static void echo_keep(const char *wire, int len)
{
    if (len <= 0 || len > XPRS_MAX_WIRE) return;
    if (!echo_worth_repeating(wire, len)) return;

    char id[XPRS_ID_LEN];
    if (!xprs_id_of(wire, len, id)) return;
    for (int i = 0; i < s_echo_n; i++)
        if (strcmp(s_echo[i].id, id) == 0) return;      /* already held */

    /* Kept as it will be aired again: somebody else's packet with this
     * station in via: (XPRS.md, "What a station passes on for somebody
     * else says so"). Aired as heard, an echo made every listener read the
     * author as standing next to it. */
    int kl = xprs_carry(wire, len, s_call, s_echo[s_echo_w].wire,
                        (int)sizeof s_echo[s_echo_w].wire);
    if (kl <= 0) return;
    s_echo[s_echo_w].len = kl;
    snprintf(s_echo[s_echo_w].id, sizeof s_echo[s_echo_w].id, "%s", id);
    s_echo_w = (s_echo_w + 1) % ECHO_N;
    if (s_echo_n < ECHO_N) s_echo_n++;
}

static xprs_reach_t lora_reach(void);
static bool lora_worth(const char *wire, int len);

/* One step of the carousel, called about once a second from status_task. */
static void echo_tick(void)
{
    if (!s_echo_n || !xcfg_get_bool("echo_on", true)) return;

    /* Both thresholds are the operator's: a bench with four stations on it
     * is never quiet for twelve seconds and the carousel correctly never
     * speaks, which is also how you prove it works -- `cfg set
     * echo_quiet_ms 2000` and it does. */
    const char *q = xcfg_get("echo_quiet_ms", NULL);
    const char *g = xcfg_get("echo_gap_ms", NULL);
    uint32_t quiet = q && q[0] ? (uint32_t)atoi(q) : ECHO_QUIET_MS;
    uint32_t gap   = g && g[0] ? (uint32_t)atoi(g) : ECHO_GAP_MS;

    uint32_t now = now_ms();
    static uint32_t next_ms[4];          /* lan, espnow, lora, ble */
    struct {
        uint32_t (*idle)(uint32_t);
        void     (*echo)(const char *, int);
    } bearers[4] = {
        { xprslan_idle_ms,  xprslan_echo  },
        { xprsnow_idle_ms,  xprsnow_echo  },
        { xprslora_idle_ms, xprslora_echo },
        { xprsble_idle_ms,  xprsble_echo  },
    };

    for (int i = 0; i < 4; i++) {
        if ((int32_t)(now - next_ms[i]) < 0) continue;
        if (bearers[i].idle(now) < quiet) continue;

        /* Oldest first, so the ring is walked rather than the newest
         * repeated forever; the newest is also the one most likely to have
         * just been heard by everybody present. */
        int slot = s_echo_cursor % s_echo_n;
        s_echo_cursor = (s_echo_cursor + 1) % s_echo_n;
        /* 9.11: a Local-room packet heard on Bluetooth is not LoRa's to
         * repeat -- the carousel re-aired one onto the radio band twenty
         * seconds after boot (2026-09-19, heard back through a Meshtastic
         * router) because only bridge_out knew the rule. Every bearer asks
         * its own class now; the ring holds only packets heard in range. */
        xprs_reach_t sc = xprs_scope_reach_wire(s_echo[slot].wire, s_echo[slot].len);
        if (!xprs_reach_admits(sc, i == 2 ? lora_reach() : XPRS_REACH_LOCAL) ||
            (i == 2 && !lora_worth(s_echo[slot].wire, s_echo[slot].len)))
            continue;
        static const char *const names[4] = { "lan", "espnow", "lora", "ble" };
        ESP_LOGI(TAG, "echo   %6s %3dB  %s", names[i], s_echo[slot].len,
                 s_echo[slot].wire);
        bearers[i].echo(s_echo[slot].wire, s_echo[slot].len);
        next_ms[i] = now + gap;
    }
}

/*
 * THE BRIDGE, in one place.
 *
 * A station with more than one radio exists to join them: what arrives on
 * any bearer is offered to every OTHER bearer it has, and re-aired on the
 * one it came from when this station is a digipeater. That is what carries
 * a phone's beacon from Bluetooth onto LoRa, over a valley, and back onto
 * Bluetooth beside somebody else's phone -- the leg that was missing until
 * 2026-08-31, when a packet that had come a kilometre reached the LAN and
 * ESP-NOW and stopped, one hop short of the phones it was for.
 *
 * Nothing here decides whether a packet SHOULD travel: xb_offer() refuses a
 * packet already in this bearer's heard ring, one that already carries this
 * station in via:, and one whose hop budget (13.1) is spent, and the
 * duplicate rings on every station downstream do the rest. The switches
 * below are the operator's, not the protocol's:
 *
 *   bridge_on  (default yes) carry between bearers -- what this is
 *   igate_on   (default yes) the LAN leg specifically, because that one
 *              reaches the internet and is the one an operator may want
 *              shut without going deaf on the radios
 *   digi_on    (default yes) re-air on the medium it was heard on
 *   digi_ble_on(default yes) the same for Bluetooth, kept separate because
 *              BLE is cheap and local where LoRa is duty-cycled
 */
/* A Meshtastic message the LoRa bridge translated does not come through
 * here: it is the gateway's own packet, and leaves by mesh_out. */
typedef enum { FROM_LAN, FROM_NOW, FROM_LORA, FROM_BLE, FROM_RNS } from_t;

/*
 * Where each station last spoke from on the LAN, so an answer to it also
 * goes there directly. A broadcast is the LAN bearer's wire (docs/lan.md),
 * but it is sent at the lowest rate, never acknowledged, and leaves by the
 * default route: a phone on this station's hotspot stopped hearing any of
 * them once the station had joined another network, and every answer to its
 * setup was lost (C3, 2026-09-11). Only packets heard directly are noted, so
 * the address is the station's own, and the sender's callsign is its key.
 */
#define LANPEER_MAX 4      /* a hotspot has a phone on it, not a crowd */
static struct { char call[12]; uint32_t ip; uint32_t ms; } s_lanpeer[LANPEER_MAX];

static void lan_peer_note(const char *wire, int len, uint32_t ip)
{
    if (!ip) return;
    char f[12] = "";
    if (!xprs_peek_str(wire, len, "f", f, sizeof f) || !f[0] ||
        xprs_peek(wire, len, "via", NULL)) return;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    int slot = 0;
    for (int i = 0; i < LANPEER_MAX; i++) {
        if (strcmp(s_lanpeer[i].call, f) == 0) { slot = i; break; }
        if (s_lanpeer[i].ms < s_lanpeer[slot].ms) slot = i;
    }
    snprintf(s_lanpeer[slot].call, sizeof s_lanpeer[slot].call, "%s", f);
    s_lanpeer[slot].ip = ip;
    s_lanpeer[slot].ms = now ? now : 1;
}

/* The address the station a wire is addressed to (`d:`) last spoke from, if
 * within ten minutes; 0 otherwise. */
static uint32_t lan_peer_of(const char *wire, int len)
{
    char d[12] = "";
    if (!xprs_peek_str(wire, len, "d", d, sizeof d) || !d[0]) return 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    for (int i = 0; i < LANPEER_MAX; i++)
        if (s_lanpeer[i].ip && strcmp(s_lanpeer[i].call, d) == 0 &&
            now - s_lanpeer[i].ms < 600000)
            return s_lanpeer[i].ip;
    return 0;
}

/* A t:command addressed to this station: ours to act on or refuse, and
 * nobody else's to hear. Bridged, a sealed setup command went out onto the
 * LAN and the internet it was sent past (XPRS.md 11.4: commands are never
 * carried). A peek, not a parse: this runs for every packet heard. */
static bool command_to_us(const char *wire, int len)
{
    /* Under either name: a command to the derived callsign of a station
     * that transmits under an issued one is still a command to it. */
    char d[XPRS_CALL_LEN + 4];
    return xprs_is_type(wire, len, "command") &&
           xprs_peek_str(wire, len, "d", d, sizeof d) && is_self(d);
}

/* XPRS.md 9.11: the class of each bearer this station has. LoRa is
 * regional, and local too where the operator says so ([lora] local). */
static xprs_reach_t lora_reach(void)
{
    return xcfg_get_bool("lora_local", false) ? XPRS_REACH_LOCAL : XPRS_REACH_REGIONAL;
}

static xprs_reach_t bearer_reach(const char *bearer)
{
    if (!bearer) return XPRS_REACH_LOCAL;
    if (!strcmp(bearer, "lora")) return lora_reach();
    if (!strcmp(bearer, "rns") || !strcmp(bearer, "tcp")) return XPRS_REACH_GLOBAL;
    return XPRS_REACH_LOCAL;            /* ble, lan, espnow */
}

/* What deserves LoRa airtime when it is not our own:
 * common/xprs_bearer_lora/lr_worth.c, shared with the nRF52 cards so the
 * rule is one rule. On XPRS's own channel (`lora_mode xprs`) LoRa carries
 * everything. */

static bool lora_worth(const char *wire, int len)
{
    return lr_worth(wire, len, xprslora_mode() == XPRSLORA_MODE_XPRS);
}

/* The LoRa radio's QoS.md gate asks the station three things (xb_qos.h):
 * is a destination heard directly on LoRa, was it heard directly on a
 * cheaper bearer (then the packet reached it already), and the time. */
static bool qos_here(const char *call)
{
    return xst_heard_direct(call, "lora", 600);
}

static bool qos_cheaper(const char *call)
{
    return xst_heard_direct(call, "ble", 600) || xst_heard_direct(call, "lan", 600) ||
           xst_heard_direct(call, "espnow", 600);
}

static uint32_t qos_epoch(void)
{
    return xst_epoch_now();
}

/* The iGate rule (xb_worth.h): what the bearer [to] is missing of a packet
 * heard on [from]. Asked for Bluetooth, the LAN and ESP-NOW; LoRa has its
 * own (lr_worth, xb_qos). */
static uint32_t xw_now_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }

static bool bridge_worth(const char *wire, int len, from_t from, const char *to)
{
    static bool s_xw_ready;
    if (!s_xw_ready) {
        const xw_hooks_t h = { xst_heard_direct, xst_heard_on, xst_epoch_now,
                                xw_now_s };
        xw_init(&h);
        s_xw_ready = true;
    }
    static const char *const names[] = { "lan", "espnow", "lora", "ble", "rns" };
    const xw_why_t why = xw_worth(wire, len, names[from], to);
    if (why != XW_OK) {
        static const char *const whys[] = { "ok", "stale", "had it", "not there",
                                            "too soon" };
        ESP_LOGD(TAG, "bridge %s->%s: not carried (%s)", names[from], to, whys[why]);
    }
    return why == XW_OK;
}

static void bridge_out(const char *wire, int len, from_t from)
{
    if (command_to_us(wire, len)) return;
    /* 9.11: a scope binds at both ends of a hop. A packet heard on a bearer
     * wider than its scope -- scope:local off Reticulum, scope:regional
     * off the internet -- has already left its range, and goes no further
     * from here; nor does one whose scope word this station does not know.
     * The archive keeps it (seen_note), marked out of range. */
    xprs_reach_t scope = xprs_scope_reach_wire(wire, len);
    xprs_reach_t heard = from == FROM_LORA ? lora_reach()
                       : from == FROM_RNS  ? XPRS_REACH_GLOBAL : XPRS_REACH_LOCAL;
    if (!xprs_reach_admits(scope, heard)) return;
    echo_keep(wire, len);

    bool bridge = xcfg_get_bool("bridge_on", true);
    bool igate  = xcfg_get_bool("igate_on", true);
    /* And on the way out, each bearer by its class: local names Bluetooth,
     * WiFi, ESP-NOW and a local network; regional adds LoRa; only global
     * reaches Reticulum. This was not checked here at all until Meshtastic
     * traffic arrived with it: a node that did not consent to MQTT is
     * scope:local in XPRS, and must not reach Reticulum through this
     * station. */
    bool local = !xprs_reach_admits(scope, XPRS_REACH_GLOBAL);
    bool lora_ok = xprs_reach_admits(scope, lora_reach()) && lora_worth(wire, len);

    /* Onto the other bearers. */
    if (from != FROM_LAN  && igate && bridge_worth(wire, len, from, "lan"))
        xprslan_offer(wire, len);
    if (from != FROM_NOW  && bridge && bridge_worth(wire, len, from, "espnow"))
        xprsnow_offer(wire, len);
    if (from != FROM_LORA && bridge && lora_ok)
        xprslora_offer(wire, len);
    if (from != FROM_BLE  && bridge && bridge_worth(wire, len, from, "ble"))
        xprsble_offer(wire, len);
    if (from != FROM_RNS  && bridge && !local) {
        /* Relayed like on every other bearer: with this station in via:
         * (section 9). The radio legs append it in xb_offer; this one sent
         * the wire as heard, and a station behind the internet read a board's
         * neighbours as heard first-hand. Refused (a loop, a spent budget,
         * our own heard back) is not bridged at all, as on the radios. */
        char rel[XPRS_MAX_WIRE + 1];
        int rn = xprs_append_via(wire, len, s_call, rel, (int)sizeof rel);
        if (rn > 0 && rn <= XPRS_MAX_WIRE) xprsrns_send(rel, rn);
    }
    /* And to the other network on this radio, whichever it is: each
     * decides for itself what it can carry (a message, not sealed, not
     * local) and never takes back what came from it. Only the running
     * mode's bridge is listening. */
    xprslora_mt_offer(wire, len, MT_XPRS_HEARD);
    xprslora_mc_offer(wire, len, MC_XPRS_HEARD);

    /* And again on the one it came from, for stations past the sender's
     * reach but inside ours. */
    if (from == FROM_NOW  && xcfg_get_bool("digi_on", true))
        xprsnow_digipeat(wire, len);
    if (from == FROM_LORA && xcfg_get_bool("digi_on", true) && lora_ok)
        xprslora_digipeat(wire, len);
    if (from == FROM_BLE  && xcfg_get_bool("digi_ble_on", true))
        xprsble_digipeat(wire, len);
}

static void on_espnow(const char *wire, int len, const uint8_t mac[6], int rssi)
{
    s_heard_count++;
    seen_note(wire, len, "espnow", rssi);
    xprs_t p;
    if (xprs_parse(wire, len, &p)) {
        char type[16];
        xprs_type(&p, type, sizeof type);
        if (strcmp(type, "identity") == 0) identity_heard(&p, wire, len);
        /* §23.7 is handled in heard_espnow(), not here — see the note there. */
        if (strcmp(type, "channel") == 0 || strcmp(type, "receipt") == 0) return;
    }
    ESP_LOGI(TAG, "espnow %02x:%02x:%02x:%02x:%02x:%02x %4d dBm %3dB  %s",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], rssi, len, wire);
    bridge_out(wire, len, FROM_NOW);
}

/* Every hearing on ESP-NOW, duplicates included.
 *
 * §23.7's step 4 is the same signed acceptance aired a second time on the
 * working channel, and the ordinary receive path drops a packet whose
 * identifier it has already heard. This callback is the one that does not. */
static void heard_espnow(const char *id, const char *wire, int len)
{
    (void)id;
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return;
    char type[16];
    xprs_type(&p, type, sizeof type);
    if (strcmp(type, "channel") == 0 || strcmp(type, "receipt") == 0) {
        xprschan_on_packet(&p, wire, len);
    }
}


static void on_lan(const char *wire, int len, uint32_t ip)
{
    lan_peer_note(wire, len, ip);
    seen_note(wire, len, "lan", 0);
    /* A key published on the LAN is as good as one published on a radio, and
     * a station we only ever meet here -- a desktop, typically -- had no other
     * way to tell us how it signs. Leaving this out made every one of its
     * packets unverifiable while its identity sat in the log unread. */
    xprs_t lp;
    if (xprs_parse(wire, len, &lp)) {
        char ltype[16];
        xprs_type(&lp, ltype, sizeof ltype);
        if (strcmp(ltype, "identity") == 0) identity_heard(&lp, wire, len);
    }
    ESP_LOGI(TAG, "lan    %u.%u.%u.%u %3dB  %s",
             (unsigned)(ip & 0xFF), (unsigned)((ip >> 8) & 0xFF),
             (unsigned)((ip >> 16) & 0xFF), (unsigned)((ip >> 24) & 0xFF),
             len, wire);
    bridge_out(wire, len, FROM_LAN);
}

/*
 * One frame off the BLE5 air (docs/ble5.md §2). Subtypes other than XPRS on
 * this radio belong to other software -- Reticulum 0x55, the compact APRS
 * frame 0x41, the route beacon 0x4D -- and are not this station's business.
 *
 * Runs on xb_rx_task (xprsble.c), not on the controller's task: queue_ad()
 * copies the AD and posts it, so this side has a 6144-byte stack of its own
 * and may verify a signature or hand a wire to another bearer. Offering is
 * cheap in any case -- xb_offer() dedups, appends via: and copies into a
 * preallocated slot; the transmit happens later on the owning bearer's tick.
 */
/* Whether this BLE frame is worth a log line: once per 30 s per frame. An
 * advertising set repeats its data every few hundred milliseconds until the
 * sender rotates it, so one digipeated observation was logged three times a
 * second for as long as the neighbour kept it up -- most of the console on a
 * bench of two stations (2026-11-08). The frame is still offered, counted and
 * bridged every time; only the line is spared. */
#define BLE_LOG_SLOTS 8
static bool ble_log_fresh(const char *wire, int len)
{
    static uint32_t hash[BLE_LOG_SLOTS], when[BLE_LOG_SLOTS];
    static uint8_t next;
    uint32_t h = 2166136261u;                       /* FNV-1a */
    for (int i = 0; i < len; i++) { h ^= (uint8_t)wire[i]; h *= 16777619u; }
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000000);
    for (int i = 0; i < BLE_LOG_SLOTS; i++)
        if (hash[i] == h && now - when[i] < 30) return false;
    hash[next] = h;
    when[next] = now;
    next = (uint8_t)((next + 1) % BLE_LOG_SLOTS);
    return true;
}

static void on_ble(uint8_t subtype, const uint8_t *payload, int len, int rssi)
{
    if (subtype != XPRSBLE_SUB_XPRS || len <= 0 || len > XPRS_MAX_WIRE) return;
    char wire[XPRS_MAX_WIRE + 1];
    memcpy(wire, payload, (size_t)len);
    wire[len] = 0;

    s_heard_count++;
    seen_note(wire, len, "ble", rssi);
    xprs_t p;
    if (xprs_parse(wire, len, &p)) {
        char type[16];
        xprs_type(&p, type, sizeof type);
        if (strcmp(type, "identity") == 0) identity_heard(&p, wire, len);
    }
    if (ble_log_fresh(wire, len))
        ESP_LOGI(TAG, "ble    %19d dBm %3dB  %s", rssi, len, wire);
    /* iGate: what arrived on the BLE air goes toward the LAN and whatever
     * internet sits behind it -- the same rule ESP-NOW and LoRa already
     * follow. Whether it may be relayed at all is xprs_append_via's call
     * inside the bearer: it refuses when we are already in via: (13.2) or
     * the type's hop budget is spent (13.1).
     *
     * Without this a Bluetooth-only station is unreachable from anywhere
     * else, because BLE is the one bearer this station hears and never
     * repeats -- see docs/diagrams/relay-gateway-flow.md. */
    bridge_out(wire, len, FROM_BLE);
}

/* A wire off the Reticulum uplink (xprsrns.h). Same funnel as every radio;
 * an internet byte has no signal strength to report. */
static void on_rns(const char *wire, int len)
{
    s_heard_count++;
    seen_note(wire, len, "rns", 0);
    /* Same as the LAN: a peer met only over the internet must still be able
     * to publish the key it signs with (36.12.2's identity lane is the one
     * thing guaranteed to cross a shared transport). */
    xprs_t rp;
    if (xprs_parse(wire, len, &rp)) {
        char rtype[16];
        xprs_type(&rp, rtype, sizeof rtype);
        if (strcmp(rtype, "identity") == 0) identity_heard(&rp, wire, len);
    }
    /* An internet byte reaches the radios like any other. */
    bridge_out(wire, len, FROM_RNS);
}

/* The last LoRa packet, for the strip's top bar: a board with a radio and
 * three lines of screen is one somebody points an antenna with, and the
 * number that tells them whether they pointed it right is not otherwise
 * visible without a laptop. */
static int      s_lora_rssi;
static uint32_t s_lora_rssi_ms;

static void on_lora(const char *wire, int len, int rssi)
{
    s_heard_count++;
    s_lora_rssi = rssi;
    s_lora_rssi_ms = now_ms();
    seen_note(wire, len, "lora", rssi);
    xprs_t p;
    if (xprs_parse(wire, len, &p)) {
        char type[16];
        xprs_type(&p, type, sizeof type);
        if (strcmp(type, "identity") == 0) identity_heard(&p, wire, len);
    }
    ESP_LOGI(TAG, "lora   %19d dBm %3dB  %s", rssi, len, wire);
    /* What arrived over kilometres goes to every other bearer this station
     * has -- the LAN, ESP-NOW, Bluetooth -- and back onto LoRa itself when
     * this station digipeats. */
    bridge_out(wire, len, FROM_LORA);
}

/* ── Meshtastic, through the LoRa bridge (xprs_meshtastic) ──────────────
 *
 * A translation arrives on the bearer task, like on_lora's packets, and
 * reaches the index and the chat the same way; it leaves on the other
 * bearers as this gateway's own packet (mesh_out). Nothing of that happens
 * here: mesh_deliver runs inside mt_mesh_on_frame, on the LoRa task and
 * under the bridge's mutex, and the bearers' sends can wait (Reticulum's
 * for up to 2.5 s on its lock, then its pace). Every other bearer's task
 * waits on that same mutex to offer the bridge a packet, the Bluetooth host
 * among them. So a translation is parked, like a gateway receipt (which also
 * needs a secp256k1 signature), and idx_task, on core 1, does the rest
 * (docs/esp32.md, the receive path parks). */
#define MESHQ_N 3
struct meshq_s {
    volatile bool full;
    bool sign;
    int len;
    int rssi;                 /* the frame's, as the radio measured it */
    int hops;                 /* that network's relays it came through */
    char relay[12];           /* the last of them, when it could be named */
    char wire[XPRS_MAX_WIRE + 1];
};
static struct meshq_s *s_meshq;  /* [MESHQ_N], big_calloc'd off the .bss */

/* A translation is this gateway's own composition: XPRS.md 9.11.5 has its
 * `via:` name the gateway. The relay path (bridge_out, xb_offer) refuses a
 * wire whose `via:` already names this station, as a packet it has relayed
 * before, so it dropped every translation on the station that made it; the
 * only copies that got anywhere were the echo carousel's, minutes later
 * (2026-09-19, a DM from the Meshtastic phone app that the bridge acked and
 * nobody on XPRS ever saw). So it leaves the way our own packets leave, on
 * the same gates bridge_out applies: never onto LoRa as XPRS (every LoRa
 * station translates for itself), never back to Meshtastic, and scope:local
 * never onto the internet. idx_task only. */
static void mesh_out(const char *wire, int len)
{
    echo_keep(wire, len);
    bool bridge = xcfg_get_bool("bridge_on", true);
    bool local = !xprs_reach_admits(xprs_scope_reach_wire(wire, len), XPRS_REACH_GLOBAL);
    if (xcfg_get_bool("igate_on", true)) xprslan_send(wire, len);
    if (bridge && xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON)) xprsnow_send(wire, len);
    if (bridge && xprsble_is_active()) xprsble_send(wire, len);
    if (bridge && !local && xprsrns_is_up()) xprsrns_send(wire, len);
}

/* The LoRa task, under the bridge's mutex: a node of the other network was
 * heard. The devices table takes a sighting from any task (one critical
 * section), so this is the whole of it: the node on lora at its frame's
 * signal, or behind its own network's relays with no signal. */
static void mesh_heard(const char *call, int rssi, int hops,
                       const char *relay)
{
    xst_dev_note_hops(call, "lora", rssi, hops, relay);
}

/* The LoRa task, under the bridge's mutex: a copy and a flag, nothing else. */
static void mesh_deliver(const char *wire, int len, bool sign, int rssi,
                         int hops, const char *relay)
{
    if (len <= 0 || len > XPRS_MAX_WIRE) return;
    for (int i = 0; i < MESHQ_N; i++) {
        if (s_meshq[i].full) continue;
        memcpy(s_meshq[i].wire, wire, (size_t)len);
        s_meshq[i].wire[len] = 0;
        s_meshq[i].len = len;
        s_meshq[i].sign = sign;
        s_meshq[i].rssi = rssi;
        s_meshq[i].hops = hops;
        snprintf(s_meshq[i].relay, sizeof s_meshq[i].relay, "%s",
                 relay ? relay : "");
        s_meshq[i].full = true;            /* last: idx_task reads the rest */
        return;
    }
    ESP_LOGW(TAG, "mesh: %s dropped, %d still waiting to go out",
             sign ? "receipt" : "translation", MESHQ_N);
}

/* The time field for a translation. To the minute, so two bridges hearing
 * the same Meshtastic frame compose the same packet and the same section 5
 * identifier; a station with no clock says epoch:, which cannot be shared
 * and does not need to be (docs/lora.md). */
static int mesh_stamp(char *out, int cap, bool to_minute)
{
    time_field(out, cap);
    int n = (int)strlen(out);
    if (to_minute && strncmp(out, "ts:", 3) == 0 && n == 22) {
        out[20] = '0';
        out[21] = '0';
    }
    return n;
}

static bool api_send_wire(const char *wire, int len, const char *bearer,
                          char *took, size_t took_cap);

/* idx_task: send what mesh_deliver parked; sign a gateway receipt first. */
static void mesh_drain(void)
{
    for (int i = 0; i < MESHQ_N; i++) {
        if (!s_meshq[i].full) continue;
        char w[XPRS_MAX_WIRE + 1];
        int n = s_meshq[i].len;
        bool sign = s_meshq[i].sign;
        int rssi = s_meshq[i].rssi, hops = s_meshq[i].hops;
        char relay[12];
        memcpy(relay, s_meshq[i].relay, sizeof relay);
        memcpy(w, s_meshq[i].wire, (size_t)n + 1);
        s_meshq[i].full = false;
        if (!sign) {
            s_heard_count++;
            /* The frame's signal, its own network's hops and the repeater
             * it was heard from: the translation's via: names this
             * gateway, which the devices table does not count as a hop
             * (xst_ingest_parsed_ex). */
            seen_note_ex(w, n, "lora", rssi, hops, relay);
            ESP_LOGI(TAG, "mesh   %3dB  %s", n, w);
            mesh_out(w, n);
            continue;
        }
        if (n + SIG_ROOM <= XPRS_MAX_WIRE) n = sign_wire(w, n, sizeof w);
        if (n > 0 && n <= XPRS_MAX_WIRE && api_send_wire(w, n, NULL, NULL, 0))
            ESP_LOGI(TAG, "mesh: gateway receipt %.60s", w);
    }
}

/* ── What we say ────────────────────────────────────────────────────────── */

/* What board this is rides every observation as kind:<board id> (XPRS.md
 * 15.5: the catalogue id, `heltec-v3`), so a phone lists it as
 * "X3SQS6 (Heltec V3)" with its picture, owner or not.
 *
 * t:observation f:<call> link:espnow peers:<n> — §10.6, and §10.6.1's rule that
 * a reading belongs to the bearer it names, which is why this says espnow and
 * the LAN beacon below says lan. */
/* One beacon body, per bearer: peers: is the FULL count of directly-heard
 * CALLSIGNS on that bearer (the corrected quantity -- the address count the
 * bearers keep is a different number wearing the same name), and hears:
 * lists as many of them as fit (10.6.3, truncation per 10.6.4). hears: is
 * what makes this station's gossip (36.9.4) worth listening to.
 *
 * `zhq:` rides beside it when there is room: one digit a neighbour, same
 * order, same count, 9 loud to 0 barely there. It is private vocabulary under
 * the z prefix (4.9) until the packets have been shown and agreed, and it is
 * the first thing dropped when the packet gets tight -- a cut list of names is
 * worth more than a full list of signal nobody can name.
 *
 * [sign_room] is the bytes a signature will want afterwards, and it is not
 * optional arithmetic: `xprsid_sign` returns the wire UNSIGNED when it will
 * not fit, silently, and 36.9.4 says an unsigned claim feeds no gossip. A
 * beacon that grew past the room for its own signature used to become a
 * statement nobody was allowed to believe. */
static uint32_t lifetime_s(void);       /* with the rest of 15.5, below */
static int      s_mail_held;            /* the last count, for the beacons */

static int observation_beacon(const char *bearer, char *out, int cap,
                              int sign_room, bool *heard)
{
    if (heard) *heard = false;
    if (!s_call[0]) return 0;
    int room = (cap - 1 < XPRS_MAX_WIRE) ? cap - 1 : XPRS_MAX_WIRE;

    /* What the header costs, before it is written. peers: is charged three
     * digits because the count is not known until the list has been built,
     * and one spare byte is cheaper than rendering twice. */
    /* 15.5's stability account rides every beacon, so a station screen
     * has it without asking: the spec's own example is
     * `t:observation f:X3RLY7 link:ble peers:4 mail:3 uptime:26h lifetime:38day`. */
    char up[12], life[12], mail[12] = "";
    xdiag_qty_word((uint32_t)(esp_timer_get_time() / 1000000), up, sizeof up);
    xdiag_qty_word(lifetime_s(), life, sizeof life);
    if (s_mail_held > 0) snprintf(mail, sizeof mail, "%d", s_mail_held);
    /* Where to write to this station over Reticulum (3.1.1: the device's own
     * name on the wire). A public hub passes almost none of a station's
     * announces (xprs_bearer_rns), so a phone learns the destination here,
     * asks the hub for the path, and the path answer carries the key. */
    char lxh[33];
    if (!xprsrns_dest_hex(lxh)) lxh[0] = 0;
    /* 15.7: a station that has just obtained the time says, once, both
     * forms -- ts: and this boot's epoch: -- so every receiver in range can
     * date what it aired before it had a clock, and what it will air if it
     * loses one. The beacon is the packet every station sends anyway. */
    char tsf[40] = "", ep[24] = "";
    bool anchor = s_anchor_due && xst_epoch_now();
    if (anchor) {
        time_field(tsf, sizeof tsf);
        snprintf(ep, sizeof ep, "%u.%u", (unsigned)boot_epoch(),
                 (unsigned)(esp_timer_get_time() / 1000000ULL));
    }
    /* Where the station says it is, when its administrator set it from the
     * page (XPRS.md 15.1: pos: as given, acc: in metres). */
    char pv[24] = "", accs[12] = "";
    {
        uint32_t acc = 0;
        if (!xwc_station_pos(pv, sizeof pv, &acc)) pv[0] = 0;
        else if (acc) snprintf(accs, sizeof accs, "%lu", (unsigned long)acc);
    }
    /* What keeps it going (13.0.4), as its owner stated it: on the
     * station's own observation, never on t:service (it would push an
     * archiver's announcement past 250 bytes). */
    static const char *const hwk[4] = { "hw_source", "hw_backup", "hw_uplink", "hw_plan" };
    static const char *const hww[4] = { "source", "backup", "uplink", "plan" };
    const char *hwv[4];
    for (int i = 0; i < 4; i++) hwv[i] = cfg_word(hwk[i]);
    if (!strcmp(hwv[2], "none")) hwv[3] = "";
    /* peers: is charged three digits while the budget is worked out,
     * because the count is not known until the list has been built. */
    char peers[12] = "999";
    xprs_t p;
#define OBS_HEAD() do { \
        xprs_init(&p); \
        xprs_put(&p, "t", "observation"); \
        xprs_put(&p, "f", s_call); \
        xprs_put(&p, "link", bearer); \
        xprs_put(&p, "kind", s_board ? s_board->board_id : ""); \
        xprs_put(&p, "peers", peers); \
        xprs_put(&p, "uptime", up); \
        xprs_put(&p, "lifetime", life); \
        xprs_put(&p, "mail", mail); \
        xprs_put(&p, "pos", pv); \
        if (pv[0]) xprs_put(&p, "acc", accs); \
        for (int i = 0; i < 4; i++) xprs_put(&p, hww[i], hwv[i]); \
        xprs_put(&p, "lx", lxh); \
        if (anchor) { xprs_put_fields(&p, tsf); xprs_put(&p, "epoch", ep); } \
    } while (0)
    OBS_HEAD();
    int fixed = xprs_encode(&p, out, cap);
    if (fixed <= 0) return 0;
    int budget = room - fixed - sign_room;

    char hears[208];
    char q[XST_SEEN_MAX + 1];
    int total = 0;
    int hn = xst_hears_render(bearer, 600, budget, hears, sizeof hears,
                              &total, q, sizeof q);

    snprintf(peers, sizeof peers, "%d", total);
    OBS_HEAD();
#undef OBS_HEAD
    if (hn > 0) {
        xprs_put(&p, "hears", hears);
        xprs_put(&p, "zhq", q);
    }
    int n = xprs_encode(&p, out, cap);
    if (n <= 0) return 0;
    if (heard) *heard = hn > 0;
    if (anchor) {
        s_anchor_due = false;
        ESP_LOGI(TAG, "clock: epoch %u anchored on %s (%s)", (unsigned)boot_epoch(),
                 bearer, xst_clock_src_name());
    }
    ESP_LOGI(TAG, "obs %s: peers=%d hn=%d zhq=%s bytes=%d budget=%d", bearer,
             total, hn, q[0] ? q : "-", n, budget);
    return n;
}

/* The bearers' own beacons are not signed (xb_beacon_tick airs what it is
 * handed), so all of the packet is theirs to fill. */
static int espnow_beacon(char *out, int cap)
{
    return observation_beacon("espnow", out, cap, 0, NULL);
}

static int lan_beacon(char *out, int cap)
{
    return observation_beacon("lan", out, cap, 0, NULL);
}


/*
 * The BLE5 beacon, aired from the status tick rather than by the bearer.
 *
 * ESP-NOW and the LAN each own a task with a beacon timer in it; the BLE
 * component is the radio and nothing else, deliberately, so the cadence lives
 * with the station. §10.6.1's rule still holds -- a reading belongs to the
 * bearer it names -- so this says link:ble and no other beacon may.
 *
 * This is the one a phone hears. Nothing else this station transmits reaches a
 * device with no access point and no pairing.
 */
static void air_ble_beacon(void)
{
    if (!s_call[0] || !xprsble_is_active()) return;
    char wire[XPRS_MAX_WIRE + 1];
    /* An advert holds less than a packet does, so the beacon is composed to
     * the radio's limit rather than the format's. */
    int n = observation_beacon("ble", wire, XPRSBLE_WIRE_MAX + 1, SIG_ROOM, NULL);
    if (n <= 0 || n > XPRS_MAX_WIRE) return;
    n = sign_wire(wire, n, (int)sizeof wire);
    if (!xprsble_send(wire, n))
        ESP_LOGW(TAG, "BLE5 beacon refused by the radio");
}

/* A SIGNED observation per wired bearer, from the status task -- the one
 * task sized for the signature (see its 6 KB note). The bearers' own
 * unsigned beacons keep their job (they pump the re-air queues); these are
 * the copies whose hears: a stranger's gossip may believe (36.9.4: an
 * unsigned claim feeds nothing). Every minute, and only when there is
 * something to claim -- an empty hears: signed is airtime for nobody. */
static void air_signed_observations(void)
{
    if (!s_call[0]) return;

    /*
     * Cadence by density, because the payload was never the problem: this
     * function airs one observation PER BEARER over EVERY lane, so nine
     * signed packets can leave per turn before any of them grows a byte.
     * Multiply that by everybody in a busy street and the reachability
     * claims cost more airtime than they inform.
     *
     * So a station in a crowd speaks less often -- and it is the one whose
     * claim is least surprising, since a dozen neighbours all hear each
     * other. A station alone on a hill keeps the full minute, which is where
     * the news actually is. Sixty seconds a turn, one turn per four
     * neighbours, never slower than eight minutes.
     */
    static int s_wait;                     /* turns still to sit out */
    if (s_wait > 0) { s_wait--; return; }
    int mult = 1 + xst_devices_in_range(600) / 4;
    if (mult > 8) mult = 8;
    s_wait = mult - 1;
    /* One observation PER BEARER (link: names the radio the claim is
     * about, 10.6.1) -- and each is fanned over EVERY transmit lane,
     * because a reachability claim is gossip (36.9.4) and gossip travels:
     * the worked example of 36.6 is exactly a ble observation fetched over
     * the internet. Without the fan-out, "X3R8XX hears X1A67X on ble" was
     * a fact only other BLE listeners could ever learn. */
    /* lora too: what the bridge hears there (a Meshtastic node is a
     * neighbour on that radio, at the frame's signal) is the one reading
     * of the node anybody has, and the leg a station behind us needs to
     * place it (xst_dev_path). An empty lora list costs nothing below. */
    static const char *k_bearers[] = { "ble", "lan", "espnow", "lora" };
    bool deposited = false;
    for (int i = 0; i < 4; i++) {
        char wire[XPRS_MAX_WIRE + 1];
        bool heard = false;
        int n = observation_beacon(k_bearers[i], wire, (int)sizeof wire,
                                   SIG_ROOM, &heard);
        if (n <= 0 || n > XPRS_MAX_WIRE) continue;
        /* One signed observation a turn goes to this station's archivers
         * even with nobody heard (12.12.2: what it publishes is pushed, an
         * addressed copy each). It carries lx:, so it is how a station on
         * the far side of the internet finds where to write to us: it asks
         * an archiver about our callsign (12.12.1's miss path). */
        if (!heard && (deposited || !xprsrns_is_up())) continue;
        n = sign_wire(wire, n, (int)sizeof wire);
        if (!deposited && xprsrns_is_up()) {
            xprsrns_deposit(wire, n);
            deposited = true;
        }
        if (!heard) continue;
        xprslan_send(wire, n);
        xprsnow_send(wire, n);
        if (xprsrns_is_up()) xprsrns_send(wire, n);
    }
}

/* ── Meeting on a working channel (§23.7) ───────────────────────────────── */

/*
 * ts: under a synced clock, `epoch:<boots>.<uptime>` otherwise (10.7).
 *
 * The comment here used to say this board had no SNTP. It has had it for some
 * time -- esp_sntp.h is included above and wifi_up() starts it -- so the
 * everyday form is now a real timestamp, and epoch: is what covers the
 * minutes before the first sync and the times there is no network at all.
 *
 * The boot counter is the half that was missing. 10.7 dates a clockless
 * station's packets by <boots>.<uptime> precisely so a receiver can ORDER
 * them: without the boots ordinal every reboot restarts the uptime and
 * yesterday's packet and today's are indistinguishable. This sent a hardcoded
 * zero, so every packet this station ever aired without a clock claimed to be
 * from the same boot as every other. The dongle has kept the counter in NVS
 * all along; this is the same thing, in the same shape.
 */
static uint32_t s_boot_epoch;

static void boot_epoch_init(void)
{
    nvs_handle_t h;
    if (nvs_open("xprscfg", NVS_READWRITE, &h) == ESP_OK) {
        nvs_get_u32(h, "bootcnt", &s_boot_epoch);       /* absent -> 0 */
        s_boot_epoch++;
        nvs_set_u32(h, "bootcnt", s_boot_epoch);
        nvs_commit(h);
        nvs_close(h);
    } else {
        s_boot_epoch = 1;
    }
}

static void time_field(char *out, int cap)
{
    const uint32_t ep = xst_epoch_now();
    if (ep) {
        struct tm tmv;
        time_t t = (time_t)ep;
        gmtime_r(&t, &tmv);
        char ts[24];
        strftime(ts, sizeof ts, "%Y-%m-%d_%H:%M:%S", &tmv);
        snprintf(out, cap, "ts:%s", ts);
        return;
    }
    snprintf(out, cap, "epoch:%u.%u", (unsigned)s_boot_epoch,
             (unsigned)(esp_timer_get_time() / 1000000ULL));
}

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static int32_t mesh_tz(bool *known) { return xst_tz(known); }
/* What the station publishes as its place (the page's shared position, the
 * same barred value its beacon carries), for its Meshtastic node. */
static bool mesh_self_pos(char *pos, int cap, uint32_t *acc_m)
{
    return cap > 0 && xwc_station_pos(pos, (size_t)cap, acc_m);
}

/* ── The clock: where it comes from, and who may not set it ──────────────
 * The ladder itself is xprs_station's (xst_clock_set). Here: NTP's arrival,
 * the 15.7 anchor when a clock appears, and the neighbours' hint. */

/* SNTP wrote the time itself (lwip's thread): record the source. */
static void on_sntp_sync(struct timeval *tv)
{
    xst_clock_from_ntp();
    ESP_LOGW(TAG, "clock: ntp set %lu UTC", tv ? (unsigned long)tv->tv_sec : 0UL);
}

/* Once a minute, with the time zone: a clock that appeared since last time
 * is announced, and the next beacon carries the anchor (15.7). */
static void clock_tick(void)
{
    static xst_clock_src_t seen;
    xst_clock_src_t src = xst_clock_src();
    if (src == seen) return;
    seen = src;
    if (src != XST_CLK_NONE && xst_epoch_now()) {
        s_anchor_due = true;
        ESP_LOGI(TAG, "clock: now from %s -- the next beacon anchors epoch %u",
                 xst_clock_src_name(), (unsigned)boot_epoch());
    }
}

/*
 * A neighbours' hint, OFF unless the owner sets `clock_hint` (11.10): a
 * station with no clock at all, no network and no owner in range takes the
 * time several verified identities agree on. Several, because one key is
 * free to mint and a single stranger must not date this station; verified,
 * because an unsigned ts: is anybody's; agree, because the median of three
 * within ten minutes is not one liar's number. It fills a void only -- the
 * ladder refuses it once anything better has spoken -- and never moves a
 * clock back. Called on idx_task for every packet that verified.
 */
#define HINT_N         6
#define HINT_NEED      3
#define HINT_WINDOW_MS 60000u
#define HINT_AGREE_S   600u
static struct { char call[12]; uint32_t epoch, ms; } s_hint[HINT_N];
static portMUX_TYPE s_hint_mux = portMUX_INITIALIZER_UNLOCKED;

static void clock_hint(const char *from, const xprs_t *p)
{
    if (!from || !from[0] || xst_clock_src() != XST_CLK_NONE) return;
    if (!xcfg_get_bool("clock_hint", false)) return;
    int tn;
    const char *tv = xprs_get(p, "ts", &tn);
    if (!tv || tn != 19) return;
    char ts[20];
    memcpy(ts, tv, 19);
    ts[19] = 0;
    uint32_t e = xauth_ts_epoch(ts);
    if (!e) return;
    uint32_t now = now_ms();
    uint32_t v[HINT_N];
    int n = 0;
    portENTER_CRITICAL(&s_hint_mux);
    int slot = -1, oldest = 0;
    for (int i = 0; i < HINT_N; i++) {
        if (s_hint[i].call[0] && strcmp(s_hint[i].call, from) == 0) { slot = i; break; }
        if (!s_hint[i].call[0]) { if (slot < 0) slot = i; }
        else if (now - s_hint[i].ms > now - s_hint[oldest].ms) oldest = i;
    }
    if (slot < 0) slot = oldest;
    snprintf(s_hint[slot].call, sizeof s_hint[slot].call, "%s", from);
    s_hint[slot].epoch = e;
    s_hint[slot].ms = now;
    for (int i = 0; i < HINT_N; i++)
        if (s_hint[i].call[0] && now - s_hint[i].ms <= HINT_WINDOW_MS) v[n++] = s_hint[i].epoch;
    portEXIT_CRITICAL(&s_hint_mux);
    if (n < HINT_NEED) return;
    for (int i = 1; i < n; i++) {                 /* small: insertion sort */
        uint32_t x = v[i];
        int j = i;
        while (j > 0 && v[j - 1] > x) { v[j] = v[j - 1]; j--; }
        v[j] = x;
    }
    uint32_t med = v[n / 2];
    int agree = 0;
    for (int i = 0; i < n; i++)
        if (v[i] + HINT_AGREE_S >= med && v[i] <= med + HINT_AGREE_S) agree++;
    if (agree < HINT_NEED) return;
    xst_clock_set(XST_CLK_HINT, med, "neighbours that agreed");
}
/* The boots ordinal of 10.7, for whatever asks the ops table for it. Zero
 * until boot_epoch_init() has read NVS, which happens before anything airs. */
static uint32_t boot_epoch(void) { return s_boot_epoch; }

static bool verified(const xprs_t *p)
{
    char from[XPRS_CALL_LEN];
    if (!xprs_get_str(p, "f", from, sizeof from)) return false;
    const uint8_t *k = peer_key(from);
    return k && xprsid_verify(p, k);
}

static bool may_move(void) { return true; }   /* this board gateways nothing */
static void air_identity(void);               /* defined below, used by the ops */

static void on_working(const char *peer, uint8_t channel, bool lr)
{
    ESP_LOGW(TAG, "on channel %u with %s%s", channel, peer,
             lr ? " (long range)" : "");
}

static void on_home(const char *peer, bool worked)
{
    ESP_LOGW(TAG, "home again after %s (%s)", peer[0] ? peer : "nobody",
             worked ? "the pair met" : "nothing happened");
}

static const xc_ops_t k_chan_ops = {
    .sign = sign_wire,
    .verified = verified,
    .air = xprsnow_send,
    .now_ms = now_ms,
    .time_field = time_field,
    .epoch = boot_epoch,
    .hold_reconnect = NULL,      /* handled in the event handler above */
    .announce_identity = air_identity,
    .may_move = may_move,
    .settle = xprsnow_settle,
    .trace = xprsnow_set_trace,
    .on_working = on_working,
    .on_home = on_home,
};

/* The identity on every bearer that carries one (see air_identity). */
static void air_identity_wire(const char *wire, int n)
{
    xprsnow_send(wire, n);
    if (xprsble_is_active()) xprsble_send(wire, n);
    xprslan_send(wire, n);
    if (xprsrns_is_up()) {
        xprsrns_send(wire, n);
        xprsrns_deposit(wire, n);
    }
}

/* The decoration (XPRS.md 6.3.2) this board has: its place, `pos:` and
 * `acc:` as its administrator set it from the page (15.1), with its name.
 * A decoration is rare by design: on a change, and once a day. `pos:-` once
 * when the place is cleared, so the removal travels like a change. */
static void air_decoration(void)
{
    static char s_last[64];
    static int64_t s_at;
    static bool s_had;
    char pv[24], accs[12] = "", body[40];
    uint32_t acc = 0;
    if (xwc_station_pos(pv, sizeof pv, &acc)) {
        if (acc) snprintf(accs, sizeof accs, "%lu", (unsigned long)acc);
    } else if (s_had) {
        snprintf(pv, sizeof pv, "-");
    } else {
        return;
    }
    snprintf(body, sizeof body, "%s %s", pv, accs);   /* what changed, if anything */
    int64_t now = esp_timer_get_time();
    if (!strcmp(body, s_last) && s_at && now - s_at < 24LL * 3600 * 1000000) return;
    char wire[XPRS_MAX_WIRE + 1], ts[24];
    time_field(ts, sizeof ts);
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "identity");
    xprs_put(&p, "f", s_call);
    xprs_put_fields(&p, ts);
    xprs_put(&p, "nick", cfg_word("name"));
    xprs_put(&p, "pos", pv);
    xprs_put(&p, "acc", accs);
    int n = xprs_encode(&p, wire, sizeof wire);
    if (n <= 0 || n > XPRS_MAX_WIRE - 70) return;      /* room for sig: */
    n = sign_wire(wire, n, (int)sizeof wire);
    if (n <= 0) return;
    air_identity_wire(wire, n);
    snprintf(s_last, sizeof s_last, "%s", body);
    s_at = now;
    s_had = strcmp(pv, "-") != 0;
    ESP_LOGI(TAG, "decoration: pos:%s acc:%s", pv, accs[0] ? accs : "-");
}

/* §9.3: publish the key, or nobody can check a thing we say — including the
 * acceptance §23.7 leans on. */
static void air_identity(void)
{
    const char *npub = nostr_keys_get_npub();
    if (!npub || !npub[0]) return;
    char wire[XPRS_MAX_WIRE + 1], ts[24];
    time_field(ts, sizeof ts);
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "identity");
    xprs_put(&p, "f", s_call);
    xprs_put_fields(&p, ts);
    xprs_put(&p, "k", npub);
    int n = xprs_encode(&p, wire, sizeof wire);
    if (n <= 0) return;
    n = sign_wire(wire, n, (int)sizeof wire);
    xprsnow_send(wire, n);
    /* And on BLE, or a phone can never check a signature of ours and meters us
     * as a stranger for good -- two history replays an hour instead of six.
     * The same argument is why this goes out on the LAN and on Reticulum: a
     * peer that only ever meets this station over the internet had no way at
     * all to learn its key, so every ask it made was metered as a stranger's
     * and every reply it got was unverifiable. */
    if (xprsble_is_active()) xprsble_send(wire, n);
    xprslan_send(wire, n);
    if (xprsrns_is_up()) {
        xprsrns_send(wire, n);
        /* The key every signature of ours verifies against, with our
         * archivers, so what they hand out on our behalf can be checked
         * (12.12.1: the keys ride the same page). */
        xprsrns_deposit(wire, n);
    }
    /* And keep it as the hello the bearer airs the moment it (re)connects to
     * a hub: 36.12.2's identity-announcement lane is the one thing guaranteed
     * to cross a shared transport, and a peer that joins after us would
     * otherwise wait for our next ordinary wire to learn we exist. */
    xprsrns_set_hello(wire, n);
    air_decoration();
}

/* ── Status, every 15 s, the same shape the dongle prints ───────────────── */

/* Every task's unused stack (its lowest free point since it started) and
 * the internal heap, in one block: `cfg tasks` on the cable, and every 30 s
 * on a build made with XPRS_TASK_REPORT (the QEMU one). Stacks are set by
 * hand, and on a board whose stacks, static data and heap all come out of
 * one SRAM (the C3) a stack nobody measured is heap nobody can use. Needs
 * configUSE_TRACE_FACILITY; without it, the heap line alone. */
static void tasks_report(void)
{
    printf("heap internal free=%u min=%u largest=%u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
#if configUSE_TRACE_FACILITY
    UBaseType_t n = uxTaskGetNumberOfTasks();
    TaskStatus_t *ts = malloc(sizeof(TaskStatus_t) * (n + 2));
    if (!ts) return;
    n = uxTaskGetSystemState(ts, n + 2, NULL);
    for (UBaseType_t i = 0; i < n; i++)
        printf("task %-16s prio=%2u stack_unused=%5u\n", ts[i].pcTaskName,
               (unsigned)ts[i].uxCurrentPriority,
               (unsigned)ts[i].usStackHighWaterMark);
    free(ts);
#endif
}

/* What a file of [b] bytes takes on /idx: whole 4 KB clusters. Byte sizes
 * left a quarter of a C3's volume unaccounted for (2026-11-14). */
static uint64_t on_idx(uint64_t b) { return (b + 4095u) & ~(uint64_t)4095u; }

/* Space under [path], files and subdirectories, by walking it (FAT keeps
 * no totals), in clusters. [depth] bounds the walk; a C3's /idx is two
 * levels deep. */
static uint64_t s_walk_cap;   /* the volume's size while storage_report walks */

static uint64_t du(const char *path, int depth)
{
    DIR *d = opendir(path);
    if (!d) { if (errno != ENOENT) s_walk_short = true; return 0; }
    uint64_t sum = 0;
    struct dirent *e;
    char p[160];
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        int k = snprintf(p, sizeof p, "%s/%s", path, e->d_name);
        if (k < 0 || k >= (int)sizeof p) { s_walk_short = true; continue; }  /* too deep to name */
        struct stat st;
        if (stat(p, &st) != 0) { s_walk_short = true; continue; }
        if (S_ISDIR(st.st_mode)) { if (depth > 0) sum += 4096u + du(p, depth - 1);  /* a directory is a cluster too */ }
        else if (s_walk_cap && (uint64_t)st.st_size > s_walk_cap) s_walk_short = true;  /* an 0xFF entry: 4 GB */
        else sum += on_idx((uint64_t)st.st_size);
    }
    closedir(d);
    return sum;
}

/* What the station's volume holds, by top-level entry, with its total and
 * free: a full volume stops the archive rolling a segment (docs/esp32.md),
 * and only this says which store grew into the archive's room. */
static void storage_report(void)
{
    uint64_t total = 0, freeb = 0;
    if (xprs_vol_info("/idx", &total, &freeb) != ESP_OK || !total) return;
    char line[256];
    int n = snprintf(line, sizeof line, "storage /idx: %lluK total, %lluK free:",
                     (unsigned long long)(total / 1024), (unsigned long long)(freeb / 1024));
    DIR *d = opendir("/idx");
    if (!d) return;
    s_walk_short = false;
    s_walk_cap = total;
    struct dirent *e;
    char p[160];
    uint64_t files = 4096;   /* the root directory */
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        int k = snprintf(p, sizeof p, "/idx/%s", e->d_name);
        if (k < 0 || k >= (int)sizeof p) { s_walk_short = true; continue; }
        struct stat st;
        if (stat(p, &st) != 0) { s_walk_short = true; continue; }
        if (!S_ISDIR(st.st_mode) && (uint64_t)st.st_size > total) { s_walk_short = true; continue; }
        uint64_t b = S_ISDIR(st.st_mode) ? 4096u + du(p, 3) : on_idx((uint64_t)st.st_size);
        files += b;
        if (n < (int)sizeof line - 24)
            n += snprintf(line + n, sizeof line - n, " %s=%lluK", e->d_name,
                          (unsigned long long)((b + 1023) / 1024));
    }
    closedir(d);
    ESP_LOGW(TAG, "%s", line);

    /* The boot check, again at run time: a C3's boot once let lost
     * clusters through (2026-11-14) and the station ran on a full volume
     * until the next reset. Twice running, ten minutes apart, so a file
     * being written (clusters taken, size not yet on disk) is not it. */
    static int lost_seen;
    s_walk_cap = 0;
    /* A short walk is judged too (idx_volume_damaged says why); twice, ten
     * minutes apart, is what keeps a file being written from looking lost. */
    /* FAT only: LittleFS has no clusters to lose, and its blocks are not
     * the 4 KB the walk counts in. */
    if (s_idx_own_flash && !xprs_vol_is_littlefs("/idx") &&
        idx_lost_space(total, freeb, files)) {
        ESP_LOGE(TAG, "storage: %lluK used, files hold %lluK -- the FAT has "
                      "lost the rest%s",
                 (unsigned long long)((total - freeb) / 1024),
                 (unsigned long long)(files / 1024),
                 lost_seen ? "; restarting to format" : "; looking again in 10 min");
        if (++lost_seen >= 2) s_idx_lost_req = true;
    } else {
        lost_seen = 0;
    }

    /* And the archive's directory by kind of file: what holds the room. */
    static const char *const kinds[] = { "seg_", "g_", "zone", "t", "" };
    uint64_t sum[5] = {0};
    int cnt[5] = {0};
    d = opendir("/idx/xprs");
    if (!d) return;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        int k = snprintf(p, sizeof p, "/idx/xprs/%s", e->d_name);
        if (k < 0 || k >= (int)sizeof p) continue;
        struct stat st;
        if (stat(p, &st) != 0) continue;
        uint64_t b2 = S_ISDIR(st.st_mode) ? du(p, 2) : on_idx((uint64_t)st.st_size);
        int i = 0;
        while (kinds[i][0] && strncmp(e->d_name, kinds[i], strlen(kinds[i])) != 0) i++;
        sum[i] += b2; cnt[i]++;
        if (!kinds[i][0]) ESP_LOGW(TAG, "storage /idx/xprs other: %s %lluK", e->d_name,
                                   (unsigned long long)((b2 + 1023) / 1024));
    }
    closedir(d);
    ESP_LOGW(TAG, "storage /idx/xprs: segments %d=%lluK gossip %d=%lluK zone=%lluK types=%lluK other %d=%lluK",
             cnt[0], (unsigned long long)(sum[0] / 1024), cnt[1], (unsigned long long)(sum[1] / 1024),
             (unsigned long long)(sum[2] / 1024), (unsigned long long)(sum[3] / 1024),
             cnt[4], (unsigned long long)(sum[4] / 1024));
}

static void status_task(void *arg)
{
    (void)arg;
    int n = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        /* §23.7's deadline: the one thing that guarantees a station that moved
         * comes back. Cheap, so it runs on the fast tick, not the log's. */
        xprschan_tick();
        /* cmd:zchan's lease ends here, whatever happens to the transfer. */
        lease_tick();
        /* And the carousel, which only ever speaks into a silence. */
        echo_tick();
        /*
         * Section 18.1: "every 30 minutes is a reasonable interval on a quiet
         * channel". This was every 60 s, and because each announcement carries
         * a fresh ts:/epoch: every one was a NEW record in every archive that
         * heard it -- measured on a bench station, 120 of the newest 200
         * records were one neighbour's identity and not one was a message. A
         * key binding does not change; saying so once a minute buys nothing
         * and costs everybody's store.
         *
         * First airing stays early (n small) so a station that just came up is
         * findable without a half-hour wait -- it is exactly the one its
         * neighbours have not heard of.
         */
        n++;
        if (n == 60 || n % 3600 == 0) air_identity();     /* 30 s, then 30 min */
        /* The BLE5 beacon, every 30 s. A phone scans in bursts and a station it
         * has not heard is a station it cannot ask, so this is the one cadence
         * that decides whether an off-grid device catches up at all. */
        if (n % 60 == 0) air_ble_beacon();
        /* The signed hears: observations, same cadence, same task. */
        if (n % 120 == 60) air_signed_observations();
#ifdef XPRS_TASK_REPORT
        if (n % 60 == 30) tasks_report();
#endif

        /* Rollback self-test (25.8). A new image is on probation until it
         * has held together for two minutes: the API listening, a bearer
         * up, an address when WiFi is wanted, storage mounted, and no panic
         * behind us. Two minutes rather than thirty seconds because "the
         * radios came up and then the heap ran out on the first signature"
         * is exactly the failure this exists to catch. */
        if (n == 240) {
            /* One definition, not a second copy of the same predicate:
             * the roster below is what the log and the heartbeat judge
             * too. A panic behind us is the one extra condition, because
             * it is about the boot rather than about what is running. */
            bool healthy = xh_all_ok() && esp_reset_reason() != ESP_RST_PANIC;
            if (healthy) xota_mark_healthy();
            else         xota_mark_unhealthy();
        }
        if (n % 30) continue;                     /* the rest every 15 s */

        uint32_t rx = 0, tx = 0, cancelled = 0, dropped = 0;
        uint32_t issued = 0, done = 0, failed = 0;
        xprsnow_stats(&rx, &tx, &cancelled, &dropped);
        /* `tx` counts what this station decided to say; `done`/`fail` count what
         * the radio actually did with it. They were the same number until the
         * send callback existed, and the difference is where a rendezvous that
         * "sent" its acceptance and was not heard shows up. */
        xprsnow_tx_stats(&issued, &done, &failed);
        /* Re-read the parts that can die after boot, not only fail to
         * start. Then say so only when the picture changes. */
        xh_set(XH_HTTP, xprs_api_httpd() != NULL);
        xh_set(XH_LAN, xprslan_is_active() || !xcfg_get_bool("wifi_on", true));
        xh_set(XH_NOW, xprsnow_is_active() || !xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON));
        xh_set(XH_ADDR, !addr_wanted() || s_ip_str[0] != 0);
        xh_set(XH_INDEX, s_index != NULL || s_idx_none ||
               !xcfg_get_bool("index_on", true));
        xh_report(false);
        xh_heap_floor(heap_floor());

        /* The BLE half of the same question. `xprsble_scan_results` and
         * `xprsble_ad_dropped` have existed since the receive path was written
         * and had NO caller anywhere in the tree, so the one fault they were
         * added to tell apart -- this station is deaf, versus nobody is
         * talking -- was undiagnosable from the console. It cost a full bench
         * session: the phone beside it reported thousands of beacons sent,
         * this log said nothing about BLE at all, and only an independent
         * scanner settled which end was at fault.
         *
         *   rx    adverts the radio delivered, before any filtering
         *   drop  adverts thrown away because the rx queue was full
         *   quiet seconds since the last one; -1 = never heard anything */
        ESP_LOGW(TAG, "alive %us heap=%u/%u call=%s ch=%u espnow rx=%u tx=%u "
                      "cancel=%u drop=%u sent=%u/%u fail=%u peers=%d heard=%u "
                      "ble rx=%u drop=%u chain=%u/%u quiet=%ds idx=%u "
                      "mailcap=%u/%u",
                 (unsigned)(esp_timer_get_time() / 1000000ULL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 s_call,
                 xprsnow_channel(), (unsigned)rx, (unsigned)tx,
                 (unsigned)cancelled, (unsigned)dropped,
                 (unsigned)done, (unsigned)issued, (unsigned)failed,
                 xprsnow_peer_count(600), (unsigned)s_heard_count,
                 (unsigned)xprsble_scan_results(), (unsigned)xprsble_ad_dropped(),
                 (unsigned)xprsble_chained(), (unsigned)xprsble_chain_lost(),
                 xprsble_silent_for(), (unsigned)s_idx_stack_free,
                 /* mail refused: one sender's hour full / everybody's */
                 (unsigned)s_mailcap.refused_sender, (unsigned)s_mailcap.refused_all);
        {
            static int64_t s_storage_at;
            int64_t up = esp_timer_get_time();
            if (up > 60000000LL && (!s_storage_at || up - s_storage_at > 600000000LL)) {
                s_storage_at = up;
                storage_report();
            }
        }
        /* Sockets with input nobody has read yet. On WiFi a packet waiting in
         * a socket's queue keeps a whole receive buffer (~1.6 KB) allocated
         * whatever its size, and a board has a dozen: a task that stops
         * reading one socket leaves the radio deaf with the heap looking
         * merely low. Each entry: local port, u(dp)/t(cp), bytes queued. */
        {
            char q[160];
            int qn = 0, held = 0;
            for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++) {
                int avail = 0, type = 0;
                socklen_t tl = sizeof type;
                if (lwip_ioctl(fd, FIONREAD, &avail) != 0 || avail <= 0) continue;
                getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl);
                struct sockaddr_in sa;
                socklen_t sl = sizeof sa;
                unsigned port = getsockname(fd, (struct sockaddr *)&sa, &sl) == 0 ? ntohs(sa.sin_port) : 0;
                held += avail;
                if (qn < (int)sizeof q - 24)
                    qn += snprintf(q + qn, sizeof q - qn, " %u%c:%d", port,
                                   type == SOCK_DGRAM ? 'u' : 't', avail);
            }
            if (held) ESP_LOGW(TAG, "unread socket input %d B:%s", held, q);
        }
#if CONFIG_HEAP_TASK_TRACKING
        /* The heap diagnostic build (env c3diag): the internal heap each task
         * holds, largest first. "-" is memory allocated before the scheduler
         * ran or by a task that has since ended. */
        {
            static heap_task_totals_t tot[24];
            static size_t ntot;
            heap_task_info_params_t hp = {
                .caps = { MALLOC_CAP_INTERNAL }, .mask = { MALLOC_CAP_INTERNAL },
                .totals = tot, .num_totals = &ntot, .max_totals = 24,
            };
            ntot = 0;
            heap_caps_get_per_task_info(&hp);
            char h[220];
            int hn = 0;
            for (int k = 0; k < 8; k++) {
                int best = -1;
                for (size_t i = 0; i < ntot; i++)
                    if (tot[i].size[0] && (best < 0 || tot[i].size[0] > tot[best].size[0])) best = (int)i;
                if (best < 0) break;
                const char *nm = tot[best].task ? pcTaskGetName(tot[best].task) : "-";
                hn += snprintf(h + hn, sizeof h - hn, " %s:%u/%u", nm,
                               (unsigned)tot[best].size[0], (unsigned)tot[best].count[0]);
                tot[best].size[0] = 0;
                if (hn >= (int)sizeof h - 24) break;
            }
            ESP_LOGW(TAG, "heap by task (bytes/blocks):%s", h);
            /* Once, a minute in: the archive task's blocks of 512 B or more,
             * with the caller that took each (return address). */
            static bool s_listed;
            TaskHandle_t it = xTaskGetHandle("idx");
            if (!s_listed && it && esp_timer_get_time() > 60000000LL) {
                s_listed = true;
                static heap_task_block_t blk[48];
                TaskHandle_t want[1] = { it };
                heap_task_info_params_t bp = {
                    .caps = { MALLOC_CAP_INTERNAL }, .mask = { MALLOC_CAP_INTERNAL },
                    .tasks = want, .num_tasks = 1,
                    .num_totals = &ntot,  /* read even when no totals are asked */
                    .blocks = blk, .max_blocks = 48,
                };
                ntot = 0;
                size_t nblk = heap_caps_get_per_task_info(&bp);
                ESP_LOGW(TAG, "idx blocks: %u; the archive's own state is at %p", (unsigned)nblk, (void *)s_index);
                for (size_t i = 0; i < nblk; i++)
                    if (blk[i].size >= 512)
                        ESP_LOGW(TAG, "idx block %u B at %p", (unsigned)blk[i].size, blk[i].address);
            }
        }
#endif
        {
            uint32_t v = 0, sf = 0, ws = 0, wd = 0;
            xprsnow_window_stats(&v, &sf, &ws, &wd);
            uint32_t sk = 0, ul = 0, up = 0;
            xprsnow_window_busy(&sk, &ul, &up);
            ESP_LOGW(TAG, "espnow home=%u %s window visits=%u switch_fail=%u "
                          "sent=%u dropped=%u put_off=%u wifi_rx=%u/s peak=%u",
                     xprsnow_home_channel(), xprsnow_long_range() ? "lr" : "1m",
                     (unsigned)v, (unsigned)sf, (unsigned)ws, (unsigned)wd,
                     (unsigned)sk, (unsigned)ul, (unsigned)up);
        }
    }
}

/* ── WiFi ───────────────────────────────────────────────────────────────── */

/*
 * Reconnecting, without taking the hotspot down with it.
 *
 * Every esp_wifi_connect() is a scan across all channels, and this is one
 * radio: while the station looks for an access point that is not there, the
 * SoftAP keeps leaving its own channel, and a phone on the hotspot sees it
 * drop in and out. Retrying every two seconds forever meant the hotspot was
 * least usable exactly when it was most needed, with no LAN in range.
 *
 * So the first few retries are quick (a router rebooting comes back fast),
 * and after that, only while the hotspot is up, the station asks once a
 * minute, or once every five while somebody is on the hotspot. Without a
 * hotspot there is nothing to protect and the two-second retry stays.
 *
 * The wait is a timer, not a vTaskDelay: this handler runs on the default
 * event loop, and sleeping in it held up every other WiFi and IP event for
 * the length of the sleep.
 */
#define STA_QUICK_TRIES   5
static esp_timer_handle_t s_sta_retry;
static int s_sta_fails;

static void sta_retry_cb(void *arg)
{
    (void)arg;
    /* A network forgotten on the screen leaves no name: a connect now would
     * be a scan for nothing (see STA_START). */
    if (s_ssid[0]) esp_wifi_connect();
}

static uint32_t sta_retry_ms(void)
{
    wifi_mode_t mode;
    bool ap = esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA;
    /* Somebody is standing there waiting to hear whether it joined. */
    if (s_wjoin.active) return 2000;
    if (!ap || s_sta_fails <= STA_QUICK_TRIES) return 2000;
    return pwr_ap_clients() > 0 ? 300000 : 60000;
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id,
                          void *data)
{
    (void)arg; (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* Only with a network to join. With none, a connect is a scan for
         * an empty name, and while it runs the channel cannot be set: the
         * set in wifi_up() failed, ESP_ERROR_CHECK aborted, and a freshly
         * flashed station, the one that has no network by definition,
         * restarted every half second (seen on the C3, 2026-09-11). */
        if (s_ssid[0]) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        s_scan_event = true;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* Leaving the access point's channel on purpose (§23.7) looks exactly
         * like losing the link. Reconnecting here would drag us home before the
         * far side arrives, which is what it did the first time. */
        if (xprschan_busy()) return;
        s_ip_str[0] = 0;
        s_sta_fails++;
        /* 11.10: why, for the owner who asked. Leaving on purpose (8) is
         * wifi_rejoin() switching networks, not a failure to join one. */
        if (s_wjoin.active && data) {
            uint8_t r = ((wifi_event_sta_disconnected_t *)data)->reason;
            if (r != WIFI_REASON_ASSOC_LEAVE) {
                s_wjoin.reason = r;
                s_wjoin.fails++;
            }
        }
        uint32_t wait = sta_retry_ms();
        ESP_LOGW(TAG, "wifi disconnected, retrying in %lu s",
                 (unsigned long)(wait / 1000));
        if (!s_sta_retry) {
            const esp_timer_create_args_t ta = { .callback = sta_retry_cb,
                                                 .name = "sta_retry" };
            if (esp_timer_create(&ta, &s_sta_retry) != ESP_OK) {
                ESP_LOGE(TAG, "wifi retry timer refused: reconnecting now");
                esp_wifi_connect();
                return;
            }
        }
        esp_timer_stop(s_sta_retry);            /* harmless when idle */
        if (esp_timer_start_once(s_sta_retry, (uint64_t)wait * 1000) != ESP_OK) {
            ESP_LOGE(TAG, "wifi retry timer would not start: reconnecting now");
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_sta_fails = 0;
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        snprintf(s_ip_str, sizeof s_ip_str, IPSTR, IP2STR(&e->ip_info.ip));
        if (s_wjoin.active) s_wjoin.got_ip = true;
        s_wk_gotip = true;
        s_net_up = true;
        /* The public rooms' moderators are read from xprs.dev when it may
         * be in reach, which is now (XPRS.md 10.10.3). */
        xapi_wc_net_up();
        ESP_LOGI(TAG, "wifi up on channel %u, ip %s", xprsnow_channel(),
                 s_ip_str);
    }
}

/*
 * Join the network an owner just set (11.10), now, without a restart.
 *
 * Connected to another network: leave it, and the disconnect handler comes
 * back in two seconds with the new configuration, because a join is being
 * watched. Not connected: connect. Either way the long backoff a hotspot
 * earns is cancelled, or the next try could be five minutes away while the
 * person who asked stands there.
 */
static void wifi_rejoin(void)
{
    if (s_sta_retry) esp_timer_stop(s_sta_retry);
    s_sta_fails = 0;
    wifi_config_t wc = {0};
    memcpy(wc.sta.ssid, s_ssid, strnlen(s_ssid, sizeof wc.sta.ssid));
    snprintf((char *)wc.sta.password, sizeof wc.sta.password, "%s", s_pass);
    bool was_up = s_ip_str[0] != 0;
    if (was_up) esp_wifi_disconnect();
    esp_err_t e = esp_wifi_set_config(WIFI_IF_STA, &wc);
    memset(&wc, 0, sizeof wc);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "wifi: new network not taken: %s", esp_err_to_name(e));
        return;
    }
    ESP_LOGW(TAG, "joining \"%s\"", s_ssid);
    if (!was_up) esp_wifi_connect();
}

/* 11.10's reason for a join that failed, in the words a person needs. */
static const char *wifi_fail_word(uint8_t reason)
{
    switch (reason) {
    case 2:     /* AUTH_EXPIRE */
    case 15:    /* 4WAY_HANDSHAKE_TIMEOUT: the classic wrong passphrase */
    case 202:   /* AUTH_FAIL */
    case 204:   /* HANDSHAKE_TIMEOUT */
        return "wrong password";
    case 201:   /* NO_AP_FOUND */
    case 210:   /* NO_AP_FOUND_W_COMPATIBLE_SECURITY */
    case 211:   /* NO_AP_FOUND_IN_AUTHMODE_THRESHOLD */
    case 212:   /* NO_AP_FOUND_IN_RSSI_THRESHOLD */
        return "no network by that name";
    default:
        return "could not join";
    }
}

/*
 * Remembered networks.
 *
 * Every network the station has joined is kept (NVS "xprswifi"), and when
 * the one it is on cannot be reached the next is tried, most recently
 * working first. A network goes on the list only by working: a name and
 * password that never gave the station an address are not written
 * anywhere, from the page, from an owner's cmd:set or from the screen.
 *
 * Nothing takes one off it but room, with one exception: the person
 * holding the station can forget a network on its own screen (wk_forget).
 * There is no delete from the page or over the air, so somebody on the
 * hotspot, and an owner far away, can add a network but cannot take the
 * station's way to the internet away. When the list is full the one that
 * worked longest ago makes room.
 *
 * Read from NVS when needed rather than held: ten entries are 1,050 bytes,
 * and the boards without PSRAM have none to spare for a list that is
 * consulted a few times a day.
 */
#define WK_MAX 10
typedef struct {
    char     ssid[33];
    char     pass[64];
    uint8_t  inet;         /* reached the internet through it, at least once */
    uint8_t  pad[2];
    uint32_t rank;         /* higher: worked more recently */
} wk_t;

static int wk_load(wk_t *out)
{
    nvs_handle_t h;
    if (nvs_open("xprswifi", NVS_READONLY, &h) != ESP_OK) return 0;
    size_t len = sizeof(wk_t) * WK_MAX;
    int n = 0;
    if (nvs_get_blob(h, "known", out, &len) == ESP_OK) n = (int)(len / sizeof(wk_t));
    nvs_close(h);
    return n;
}

static void wk_save(const wk_t *in, int n)
{
    nvs_handle_t h;
    if (nvs_open("xprswifi", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "wifi: remembered networks not saved");
        return;
    }
    esp_err_t e = n > 0 ? nvs_set_blob(h, "known", in, sizeof(wk_t) * (size_t)n)
                        : nvs_erase_key(h, "known");
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;     /* nothing to erase */
    if (e != ESP_OK || nvs_commit(h) != ESP_OK)
        ESP_LOGE(TAG, "wifi: remembered networks not saved");
    nvs_close(h);
    s_wk_gen++;                 /* the screen's copy of the names is stale */
}

/* Most recently working first. */
static void wk_sort(wk_t *k, int n)
{
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && k[j].rank > k[j - 1].rank; j--) {
            wk_t t = k[j]; k[j] = k[j - 1]; k[j - 1] = t;
        }
}

/* The network just worked: put it first, with the password it worked with. */
static void wk_note(const char *ssid, const char *pass, bool inet)
{
    if (!ssid || !ssid[0]) return;
    wk_t *k = calloc(WK_MAX, sizeof(wk_t));
    if (!k) return;
    int n = wk_load(k);
    uint32_t top = 0;
    int at = -1;
    for (int i = 0; i < n; i++) {
        if (k[i].rank > top) top = k[i].rank;
        if (!strcmp(k[i].ssid, ssid)) at = i;
    }
    bool changed = true;
    if (at < 0) {
        wk_sort(k, n);
        at = n < WK_MAX ? n++ : WK_MAX - 1;     /* full: the stalest goes */
        memset(&k[at], 0, sizeof k[at]);
        snprintf(k[at].ssid, sizeof k[at].ssid, "%s", ssid);
        ESP_LOGW(TAG, "wifi: \"%s\" remembered (%d known)", ssid, n);
    } else if (!strcmp(k[at].pass, pass ? pass : "") && k[at].rank == top &&
               (k[at].inet || !inet)) {
        changed = false;            /* first already, nothing new: no write */
    }
    if (changed) {
        snprintf(k[at].pass, sizeof k[at].pass, "%s", pass ? pass : "");
        if (inet) k[at].inet = 1;
        if (k[at].rank != top || top == 0) k[at].rank = top + 1;
        wk_sort(k, n);
        wk_save(k, n);
    }
    memset(k, 0, sizeof(wk_t) * WK_MAX);
    free(k);
}

/* The password a remembered network worked with, for a join asked for by
 * name alone (the screen's Connect). False when it is not remembered. */
static bool wk_pass_of(const char *ssid, char *pass, size_t cap)
{
    wk_t *k = calloc(WK_MAX, sizeof(wk_t));
    if (!k) return false;
    int n = wk_load(k);
    bool found = false;
    for (int i = 0; i < n && !found; i++)
        if (!strcmp(k[i].ssid, ssid)) {
            snprintf(pass, cap, "%s", k[i].pass);
            found = true;
        }
    memset(k, 0, sizeof(wk_t) * WK_MAX);
    free(k);
    return found;
}

/* The one way a network leaves the list before room pushes it off: the
 * person at the station's own screen forgets it. On idx_task, which owns
 * s_ssid. Forgetting the network the station is on leaves it, and the
 * down-branch of wk_tick moves to the next remembered one. */
static void wk_forget(const char *ssid)
{
    wk_t *k = calloc(WK_MAX, sizeof(wk_t));
    if (!k) return;
    int n = wk_load(k), w = 0;
    for (int i = 0; i < n; i++)
        if (strcmp(k[i].ssid, ssid)) k[w++] = k[i];
    if (w != n) {
        wk_save(k, w);
        ESP_LOGW(TAG, "wifi: \"%s\" forgotten on the screen (%d known)", ssid, w);
    }
    memset(k, 0, sizeof(wk_t) * WK_MAX);
    free(k);
    /* The boot network too, or a restart would bring it back. */
    if (!strcmp(xcfg_get("ssid", ""), ssid)) {
        xcfg_set("ssid", "");
        xcfg_set("pass", "");
    }
    if (!strcmp(s_ssid, ssid)) {
        s_ssid[0] = 0;
        memset(s_pass, 0, sizeof s_pass);
        if (s_sta_retry) esp_timer_stop(s_sta_retry);
        wifi_config_t wc = {0};
        esp_wifi_disconnect();
        esp_wifi_set_config(WIFI_IF_STA, &wc);
        s_wk_next_ms = 0;          /* the next remembered one, now */
    }
}

static void wifi_join_arm(const char *to, const char *id, const char *bearer,
                          const char *old_ssid, const char *old_pass)
{
    xcfg_set_bool("wifi_on", true);
    snprintf(s_wjoin.to, sizeof s_wjoin.to, "%s", to ? to : "");
    snprintf(s_wjoin.id, sizeof s_wjoin.id, "%s", id ? id : "");
    snprintf(s_wjoin.bearer, sizeof s_wjoin.bearer, "%s", bearer ? bearer : "");
    s_wjoin.fails = 0;
    s_wjoin.reason = 0;
    s_wjoin.got_ip = false;
    s_wjoin.reverting = false;
    /* What to go back to if this does not work: a network that was up,
     * or nothing. */
    bool had = old_ssid[0] && s_ip_str[0] &&
               (strcmp(old_ssid, s_ssid) != 0 || strcmp(old_pass, s_pass) != 0);
    snprintf(s_wjoin.prev_ssid, sizeof s_wjoin.prev_ssid, "%s", had ? old_ssid : "");
    snprintf(s_wjoin.prev_pass, sizeof s_wjoin.prev_pass, "%s", had ? old_pass : "");
    s_wjoin.deadline_ms = now_ms() + 30000;
    s_wjoin.active = true;
    wifi_rejoin();
}

/* POST /api/wifi, on the HTTP task: check and park, nothing more. Anybody
 * who can reach the page may ask; see the note above wk_load for why that
 * is safe to allow. */
static int wifi_park(uint8_t op, const char *ssid, const char *pass,
                     char *why, size_t cap)
{
    const char *bad = xsetup_check("ssid", ssid);
    if (!bad && pass && pass[0]) bad = xsetup_check("pass", pass);
    if (bad) { snprintf(why, cap, "%s", bad); return 400; }
    /* Two askers on two tasks: the slot is taken under the lock, filled
     * outside it, and only idx_task empties it. */
    bool busy;
    taskENTER_CRITICAL(&s_wweb_mux);
    busy = s_wweb_req.pending || s_wjoin.active;
    if (!busy) s_wweb_req.pending = true;
    taskEXIT_CRITICAL(&s_wweb_mux);
    if (busy) {
        snprintf(why, cap, "a join is already running");
        return 409;
    }
    snprintf(s_wweb_req.ssid, sizeof s_wweb_req.ssid, "%s", ssid);
    snprintf(s_wweb_req.pass, sizeof s_wweb_req.pass, "%s", pass ? pass : "");
    if (op != WREQ_FORGET) {
        s_wweb_state = WWEB_JOINING;
        s_wweb_why[0] = 0;
    }
    s_wweb_req.op = op;
    s_wweb_req.ready = true;              /* last: idx_task reads the rest */
    return 0;
}

/* Online for POST /api/wifi's rule: an address, and the internet not known
 * to be down (unknown counts as up: a visitor does not get the benefit). */
static bool api_internet_up(void)
{
    return s_ip_str[0] && !(s_inet_known && !s_inet_up);
}

static int api_wifi_join(const char *ssid, const char *pass, char *why, size_t cap)
{
    return wifi_park(WREQ_JOIN, ssid, pass, why, cap);
}

/* GET /api/wifi, on the HTTP task: the network, the verdict of the last
 * join asked for here, and the names the station knows. Never a password. */
static int api_wifi_json(char *buf, size_t cap)
{
    static const char *const st[] = { "idle", "joining", "joined", "failed" };
    char e1[72], e2[72];
    xapi_jesc(e1, sizeof e1, s_ssid, (int)strlen(s_ssid));
    xapi_jesc(e2, sizeof e2, s_wweb_why, (int)strlen(s_wweb_why));
    int n = snprintf(buf, cap,
        "\"ssid\":\"%s\",\"up\":%s,\"internet\":%s,\"join\":\"%s\",\"why\":\"%s\","
        "\"known\":[",
        e1, s_ip_str[0] ? "true" : "false",
        !s_inet_known || !s_ip_str[0] ? "null" : (s_inet_up ? "true" : "false"),
        st[s_wweb_state & 3], e2);
    wk_t *k = calloc(WK_MAX, sizeof(wk_t));
    int kn = k ? wk_load(k) : 0;
    for (int i = 0; i < kn && n > 0 && n < (int)cap - 80; i++) {
        xapi_jesc(e1, sizeof e1, k[i].ssid, (int)strlen(k[i].ssid));
        n += snprintf(buf + n, cap - n, "%s{\"ssid\":\"%s\",\"internet\":%s}",
                      i ? "," : "", e1, k[i].inet ? "true" : "false");
    }
    if (k) { memset(k, 0, sizeof(wk_t) * WK_MAX); free(k); }
    if (n > 0 && n < (int)cap - 1) n += snprintf(buf + n, cap - n, "]");
    return n;
}

/* POST /api/wifi/scan, on the HTTP task: ask; idx_task runs it. */
static int api_wifi_scan_start(char *why, size_t cap)
{
    if (s_scan_state == WSCAN_WANT || s_scan_state == WSCAN_RUNNING) return 0;
    if (s_wjoin.active) { snprintf(why, cap, "a join is running"); return 409; }
    s_scan_why[0] = 0;
    s_scan_state = WSCAN_WANT;
    return 0;
}

/* GET /api/wifi/scan: what the last search found, strongest first. */
static int api_wifi_scan_json(char *buf, size_t cap)
{
    static const char *const st[] = { "idle", "scanning", "scanning", "done", "failed" };
    char e[72];
    xapi_jesc(e, sizeof e, s_scan_why, (int)strlen(s_scan_why));
    int n = snprintf(buf, cap, "\"state\":\"%s\",\"why\":\"%s\",\"nets\":[",
                     st[s_scan_state % 5], e);
    if (s_scan_state == WSCAN_DONE) {
        wk_t *k = calloc(WK_MAX, sizeof(wk_t));
        int kn = k ? wk_load(k) : 0;
        for (int i = 0; i < s_scan_n && n > 0 && n < (int)cap - 100; i++) {
            bool known = false;
            for (int j = 0; j < kn; j++) if (!strcmp(k[j].ssid, s_scan[i].ssid)) known = true;
            xapi_jesc(e, sizeof e, s_scan[i].ssid, (int)strlen(s_scan[i].ssid));
            n += snprintf(buf + n, cap - n,
                          "%s{\"ssid\":\"%s\",\"rssi\":%d,\"open\":%s,\"known\":%s}",
                          i ? "," : "", e, s_scan[i].rssi,
                          s_scan[i].open ? "true" : "false", known ? "true" : "false");
        }
        if (k) { memset(k, 0, sizeof(wk_t) * WK_MAX); free(k); }
    }
    if (n > 0 && n < (int)cap - 1) n += snprintf(buf + n, cap - n, "]");
    return n;
}

/* On idx_task: start the search, then collect it. Asked for by a person on
 * the page, so it runs when asked; like every connect it is a scan that
 * takes the hotspot off its channel for a second or two. */
static void wscan_tick(uint32_t now)
{
    if (s_scan_state == WSCAN_WANT) {
        wifi_scan_config_t sc = { .show_hidden = false,
                                  .scan_type = WIFI_SCAN_TYPE_ACTIVE };
        sc.scan_time.active.min = 50;
        sc.scan_time.active.max = 120;
        s_scan_event = false;
        esp_err_t err = esp_wifi_scan_start(&sc, false);
        if (err != ESP_OK) {
            snprintf(s_scan_why, sizeof s_scan_why, "%s",
                     err == ESP_ERR_WIFI_STATE ? "busy connecting, try again"
                                               : esp_err_to_name(err));
            s_scan_state = WSCAN_FAILED;
            return;
        }
        s_scan_deadline = now + 12000;
        s_scan_state = WSCAN_RUNNING;
        return;
    }
    if (s_scan_state != WSCAN_RUNNING) return;
    if (!s_scan_event) {
        if ((int32_t)(now - s_scan_deadline) >= 0) {
            esp_wifi_scan_stop();
            snprintf(s_scan_why, sizeof s_scan_why, "no answer from the radio");
            s_scan_state = WSCAN_FAILED;
        }
        return;
    }
    s_scan_event = false;
    uint16_t got = 24;
    wifi_ap_record_t *r = malloc(sizeof(wifi_ap_record_t) * got);
    if (!r) {
        esp_wifi_clear_ap_list();
        snprintf(s_scan_why, sizeof s_scan_why, "out of memory");
        s_scan_state = WSCAN_FAILED;
    } else {
        if (esp_wifi_scan_get_ap_records(&got, r) != ESP_OK) got = 0;
        s_scan_n = 0;
        for (int i = 0; i < got && s_scan_n < WSCAN_MAX; i++) {     /* strongest first */
            const char *ss = (const char *)r[i].ssid;
            if (!ss[0]) continue;
            bool dup = false;
            for (int j = 0; j < s_scan_n; j++) if (!strcmp(s_scan[j].ssid, ss)) dup = true;
            if (dup) continue;
            snprintf(s_scan[s_scan_n].ssid, sizeof s_scan[0].ssid, "%s", ss);
            s_scan[s_scan_n].rssi = r[i].rssi;
            s_scan[s_scan_n].open = r[i].authmode == WIFI_AUTH_OPEN;
            s_scan_n++;
        }
        free(r);
        s_scan_state = WSCAN_DONE;
        ESP_LOGI(TAG, "wifi: search found %d network(s)", s_scan_n);
    }
    /* A connect asked for while the search ran was refused; ask again. */
    if (!s_ip_str[0] && s_ssid[0]) esp_wifi_connect();
}

/* Switch to the next remembered network after @p cur, best first. */
static bool wk_rotate(bool want_inet, const char *because)
{
    wk_t *k = calloc(WK_MAX, sizeof(wk_t));
    if (!k) return false;
    int n = wk_load(k);
    wk_sort(k, n);
    int cur = -1;
    for (int i = 0; i < n; i++) if (!strcmp(k[i].ssid, s_ssid)) cur = i;
    int pick = -1;
    for (int step = 1; step <= n && pick < 0; step++) {
        int i = (cur + step + n) % n;
        if (i == cur || (want_inet && !k[i].inet)) continue;
        pick = i;
    }
    if (pick >= 0) {
        ESP_LOGW(TAG, "wifi: \"%s\" %s; trying \"%s\"", s_ssid, because, k[pick].ssid);
        snprintf(s_ssid, sizeof s_ssid, "%s", k[pick].ssid);
        snprintf(s_pass, sizeof s_pass, "%s", k[pick].pass);
        wifi_rejoin();
    }
    memset(k, 0, sizeof(wk_t) * WK_MAX);
    free(k);
    return pick >= 0;
}

/* On idx_task, every pass. */
/* The Reticulum uplink and the visitor API on links to it (spec/API-HTTP.md,
 * "The same API over a Reticulum link": a browser reaches this station
 * through a gateway at https://xprs.dev/in/<callsign>), started at the first
 * address rather than at boot: before one they reach nobody and held about
 * 13 KB of the heap (xprsrns_net_up). Each API call is made to our own httpd
 * over the loopback, so only where that runs. */
static void rns_net_up(void)
{
    static bool s_api_on;
    if (!s_net_up) return;
    s_net_up = false;
    xprsrns_net_up();
    if (!s_api_on && xprs_api_httpd() && !xcfg_long_range()) {
        xapi_rns_start();
        s_api_on = true;
    }
}

static void wk_tick(void)
{
    rns_net_up();
    uint32_t now = now_ms();
    wscan_tick(now);

    if (s_wweb_req.ready && !s_wjoin.active) {
        uint8_t op = s_wweb_req.op;
        if (op == WREQ_FORGET) {
            wk_forget(s_wweb_req.ssid);
            s_wweb_req.ready = false;
            s_wweb_req.pending = false;
            return;
        }
        char old_ssid[33], old_pass[64];
        snprintf(old_ssid, sizeof old_ssid, "%s", s_ssid);
        snprintf(old_pass, sizeof old_pass, "%s", s_pass);
        bool ok = true;
        if (op == WREQ_JOIN_KNOWN)
            ok = wk_pass_of(s_wweb_req.ssid, s_wweb_req.pass, sizeof s_wweb_req.pass);
        if (ok) {
            snprintf(s_ssid, sizeof s_ssid, "%s", s_wweb_req.ssid);
            snprintf(s_pass, sizeof s_pass, "%s", s_wweb_req.pass);
        }
        memset(s_wweb_req.pass, 0, sizeof s_wweb_req.pass);
        s_wweb_req.ready = false;
        s_wweb_req.pending = false;
        if (!ok) {
            snprintf(s_wweb_why, sizeof s_wweb_why, "not remembered");
            s_wweb_state = WWEB_FAILED;
            return;
        }
        /* Not written to the settings here: wk_tick does that once the
         * network has given an address, and a join that never does leaves
         * nothing behind (see "Remembered networks"). */
        ESP_LOGW(TAG, "wifi: asked at the station for \"%s\"", s_ssid);
        wifi_join_arm("", "", "", old_ssid, old_pass);
        memset(old_pass, 0, sizeof old_pass);
        return;
    }

    if (s_wk_gotip) {
        s_wk_gotip = false;
        s_wk_inet_noted = false;
        s_wk_noinet_since = 0;
        s_wk_rot = 0;
        s_wk_next_ms = 0;
        wk_note(s_ssid, s_pass, false);
        /* A stranger's offer that has now given an address is no longer just
         * an offer: wk_note has put it on the remembered list, so the held
         * candidate has done its job and is dropped. */
        if (s_wcand.valid && !strcmp(s_ssid, s_wcand.ssid)) s_wcand.valid = false;
        /* The network that works is the one to start on after a restart. */
        if (strcmp(xcfg_get("ssid", ""), s_ssid) || strcmp(xcfg_get("pass", ""), s_pass)) {
            xcfg_set("ssid", s_ssid);
            xcfg_set("pass", s_pass);
        }
    }
    if (s_wjoin.active || !xcfg_get_bool("wifi_on", true)) return;

    if (s_ip_str[0] && s_inet_known) {
        if (s_inet_up) {
            s_wk_noinet_since = 0;
            if (!s_wk_inet_noted) {
                s_wk_inet_noted = true;
                wk_note(s_ssid, s_pass, true);
            }
        } else if (!s_wk_noinet_since) {
            s_wk_noinet_since = now ? now : 1;
        } else if (now - s_wk_noinet_since > 10u * 60u * 1000u) {
            /* Up, and no internet for ten minutes, on a network that never
             * had any: move to one that did, if the station knows one. A
             * network that has had internet keeps its place through an
             * outage, and one with none is left alone when nothing better
             * is known -- a LAN with no way out is a station's whole job in
             * some places. */
            s_wk_noinet_since = 0;
            wk_t *k = calloc(WK_MAX, sizeof(wk_t));
            bool never = true;
            int n = k ? wk_load(k) : 0;
            for (int i = 0; i < n; i++)
                if (!strcmp(k[i].ssid, s_ssid) && k[i].inet) never = false;
            free(k);
            if (never) wk_rotate(true, "has no internet");
        }
        return;
    }

    /* Down: three tries on this network, then the next one. Once every
     * remembered network has had its turn, the round starts again five
     * minutes later rather than at once: each try is a scan that takes the
     * hotspot off its channel. */
    if (!s_ip_str[0] && (!s_ssid[0] || s_sta_fails >= 3) &&
        (int32_t)(now - s_wk_next_ms) >= 0) {
        if (!wk_rotate(false, s_ssid[0] ? "cannot be reached" : "is not set")) {
            /* The remembered (known-good) networks are exhausted. Only now is
             * a stranger's held offer worth trying: the known ones come
             * first, so a local offer is a last resort, never a way to pull
             * the station off a network that works. It reaches the list only
             * by then giving an address (the got_ip branch above). */
            if (s_wcand.valid && strcmp(s_ssid, s_wcand.ssid)) {
                ESP_LOGW(TAG, "wifi: remembered networks failed; trying offered \"%s\"",
                         s_wcand.ssid);
                snprintf(s_ssid, sizeof s_ssid, "%s", s_wcand.ssid);
                snprintf(s_pass, sizeof s_pass, "%s", s_wcand.pass);
                wifi_rejoin();
            }
            s_wk_next_ms = now + 300000;
            return;
        }
        wk_t *k = calloc(WK_MAX, sizeof(wk_t));
        int n = k ? wk_load(k) : 0;
        free(k);
        if (++s_wk_rot >= n) { s_wk_rot = 0; s_wk_next_ms = now + 300000; }
    }
}

#ifdef XPRS_QEMU
#include "esp_eth.h"
static void qemu_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id;
    ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
    snprintf(s_ip_str, sizeof s_ip_str, IPSTR, IP2STR(&e->ip_info.ip));
    ESP_LOGI(TAG, "QEMU ethernet up, ip %s", s_ip_str);
    s_net_up = true;            /* the Reticulum uplink, from wk_tick */
    xapi_wc_net_up();           /* as the WiFi branch does (10.10.3) */
}

static void qemu_eth_up(void)
{
    esp_netif_config_t ncfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *nif = esp_netif_new(&ncfg);
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.autonego_timeout_ms = 100;
    esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_dp83848(&phy_cfg);
    esp_eth_config_t ecfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t h = NULL;
    if (esp_eth_driver_install(&ecfg, &h) != ESP_OK) {
        ESP_LOGE(TAG, "QEMU ethernet: driver install failed");
        return;
    }
    esp_netif_attach(nif, esp_eth_new_netif_glue(h));
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                        qemu_got_ip, NULL, NULL);
    esp_eth_start(h);
}
#endif

static void wifi_up(void)
{
    /* Both are claimed at the top of xapp_run() now, while the internal heap
     * is whole (the event loop's task stack cannot come from PSRAM, and on an
     * xwifi board it is out of internal RAM by this point). Harmless if that
     * did not run: esp_netif_init is idempotent and the loop tolerates the
     * already-created state. */
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t lp = esp_event_loop_create_default();
    if (lp != ESP_OK && lp != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(lp);
#ifdef XPRS_QEMU
    /* Espressif's QEMU has no radio. The station gets the emulated
     * OpenCores Ethernet instead, so the API, the hotspot page and the
     * Reticulum hub link can be loaded from the host (-nic user). What a
     * measurement here leaves out is WiFi's own memory, which the board
     * tables already give. */
    ESP_LOGW(TAG, "QEMU build: no WiFi driver, OpenCores Ethernet instead");
    qemu_eth_up();
    return;
#endif
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    /* The driver would otherwise copy every set_config into its own NVS,
     * a network that never worked included. What is remembered is the
     * settings and the list of networks that worked, nothing else. */
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    /* ESP-NOW as the profile has it (docs/profiles.md). Default: on the
     * WiFi channel at 1 Mbps (espnow_ch, the board's fallback, only with no
     * router). Long range: its own channel, espnow_ch (13), the long-range
     * PHY, and espnow_win (80 ms a second) on it while on a router.
     * wifi_country (DE) decides whether 13 is allowed. */
    {
        bool lr = xcfg_long_range();
        char fb[4];
        snprintf(fb, sizeof fb, "%d", s_board->espnow_channel);
        const char *ch = xcfg_get("espnow_ch", lr ? "13" : fb);
        const char *win = xcfg_get("espnow_win", "80");
        xprsnow_configure((uint8_t)atoi(ch ? ch : fb), lr,
                          (uint32_t)atoi(win ? win : "80"));
        xprsnow_wifi_prepare(xcfg_get("wifi_country", "DE"));
        ESP_LOGI(TAG, "profile: %s", lr ? "long range (a repeater and archiver)" : "default");
    }

    if (s_ssid[0]) {
        wifi_config_t wc = {0};
        /* memcpy: a 32-byte SSID fills the field and has no room for a NUL,
         * which snprintf would take from the name's last character. */
        memcpy(wc.sta.ssid, s_ssid, strnlen(s_ssid, sizeof wc.sta.ssid));
        snprintf((char *)wc.sta.password, sizeof wc.sta.password, "%s", s_pass);
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
        ESP_LOGI(TAG, "associating to \"%s\" — this is what puts us on the "
                      "other station's channel", s_ssid);
    } else {
        ESP_LOGW(TAG, "no WiFi credentials: staying on ESP-NOW's home "
                      "channel %u", xprsnow_home_channel());
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    if (!s_ssid[0]) {
        /* Not ESP_ERROR_CHECK: a channel that did not take is a station on
         * another channel, not a reason to restart. */
        esp_err_t ce = esp_wifi_set_channel(xprsnow_home_channel(),
                                            WIFI_SECOND_CHAN_NONE);
        if (ce != ESP_OK)
            ESP_LOGW(TAG, "channel %u not set: %s", xprsnow_home_channel(),
                     esp_err_to_name(ce));
    }
}

/* ── The time zone ──────────────────────────────────────────────────────── */

/*
 * Local time on every station, in every country, without anybody typing an
 * offset: the station asks a time service which zone it is in
 * (common/xprs_tz), keeps the answer, and follows daylight saving.
 *
 * In order of precedence: `tz` in the config pins an offset and nothing is
 * looked up; `tz_auto = no` declines the lookup (the services see the
 * station's public address); otherwise the station asks once it reaches
 * the internet, which is also the only time it has a clock to show.
 *
 * When to ask again: at the daylight-saving change the service announced
 * (worldtimeapi.org names it), applied on time even if the internet is gone
 * by then; otherwise just after each full UTC hour, because that is when a
 * change can happen; never later than a day. A failure waits five minutes,
 * doubling to an hour.
 */
static int64_t  s_tz_next_s;           /* uptime seconds of the next lookup */
static uint32_t s_tz_backoff_s = 300;
static bool     s_tz_failing;
enum { TZ_PINNED, TZ_AUTO, TZ_OFF };
static int      s_tz_mode = -1;         /* the mode the last pass was in    */

static void tz_apply(int off, const char *zone, const char *why)
{
    bool was_known;
    int was = xst_tz(&was_known);
    xst_set_tz(off, true);
    xtz_format_offset(off, s_tz_str, sizeof s_tz_str);
    bool zone_changed = strcmp(s_tz_zone, zone ? zone : "") != 0;
    if (zone) snprintf(s_tz_zone, sizeof s_tz_zone, "%s", zone);
    if (!was_known || was != off || zone_changed)
        ESP_LOGI(TAG, "timezone %s%s%s (%s)", s_tz_str,
                 s_tz_zone[0] ? " " : "", s_tz_zone, why);
}

/* "+02:00 Europe/Berlin": the last answer, so the first minutes after a
 * reboot, or after a pinned zone is taken away, are not UTC while the
 * lookup waits for the internet. */
static bool tz_last_found(void)
{
    int off;
    const char *seen = xcfg_get("tz_seen", "");
    if (!seen || !seen[0] || !xtz_parse_offset(seen, &off)) return false;
    const char *sp = strchr(seen, ' ');
    tz_apply(off, sp ? sp + 1 : "", "last found");
    return true;
}

static void tz_unknown(void)
{
    xst_set_tz(0, false);
    snprintf(s_tz_str, sizeof s_tz_str, "+00:00");
    s_tz_zone[0] = 0;
}

/* The mode is read from the config on every pass, so `cfg set tz`, `cfg del
 * tz` and `cfg set tz_auto no` need no restart, and entering a mode is
 * where it takes over: a pinned offset does not linger once it is removed. */
static void tz_mode(void)
{
    int off;
    const char *pin = xcfg_get("tz", "");
    int mode = pin && pin[0] ? TZ_PINNED
             : xcfg_get_bool("tz_auto", true) ? TZ_AUTO : TZ_OFF;
    if (mode == TZ_PINNED) {
        static char bad[16];
        if (xtz_parse_offset(pin, &off)) {
            tz_apply(off, "", "pinned in the config");
        } else if (strncmp(bad, pin, sizeof bad - 1) != 0) {
            snprintf(bad, sizeof bad, "%s", pin);
            ESP_LOGW(TAG, "tz = %s is not an offset such as +01:00; ignored", pin);
        }
    }
    if (mode == s_tz_mode) return;
    s_tz_mode = mode;
    s_tz_has_change = false;
    if (mode == TZ_AUTO) {
        if (!tz_last_found()) tz_unknown();
        s_tz_next_s = 0;                     /* and ask at the first chance */
        s_tz_backoff_s = 300;
    } else if (mode == TZ_OFF) {
        tz_unknown();
        ESP_LOGI(TAG, "timezone: not looked up (tz_auto = no), showing UTC");
    }
}

static void tz_boot(void)
{
    tz_mode();
}

static void tz_tick(bool inet_up)
{
    tz_mode();
    if (s_tz_mode != TZ_AUTO) return;

    time_t now = time(NULL);
    bool clock = now > 1704067200;          /* NTP has answered */
    if (s_tz_has_change && clock && now >= s_tz_change_utc) {
        s_tz_has_change = false;
        tz_apply(s_tz_after, NULL, "daylight saving");
        s_tz_next_s = 0;                     /* and learn the next change */
    }
    if (!inet_up) return;
    int64_t up_s = esp_timer_get_time() / 1000000;
    if (up_s < s_tz_next_s) return;

    xtz_t r;
    if (!xtz_lookup(&r)) {
        s_tz_next_s = up_s + s_tz_backoff_s;
        if (!s_tz_failing)
            ESP_LOGW(TAG, "timezone: no time service answered; asking again "
                          "in %u s", (unsigned)s_tz_backoff_s);
        s_tz_failing = true;
        s_tz_backoff_s = s_tz_backoff_s * 2 > 3600 ? 3600 : s_tz_backoff_s * 2;
        return;
    }
    static bool measured;
    if (!measured) {
        measured = true;
        ESP_LOGI(TAG, "timezone: first lookup done, inet stack %u free",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
    s_tz_failing = false;
    s_tz_backoff_s = 300;
    tz_apply(r.off_s, r.zone, r.source);
    s_tz_has_change = r.has_change;
    s_tz_change_utc = r.change_utc;
    s_tz_after = r.off_after;

    char seen[64];
    snprintf(seen, sizeof seen, "%s %s", s_tz_str, r.zone);
    if (strcmp(seen, xcfg_get("tz_seen", "")) != 0) xcfg_set("tz_seen", seen);

    int64_t wait = 24 * 3600;
    if (clock && r.has_change && r.change_utc > now)
        wait = r.change_utc - now + 60;
    else if (clock)
        wait = 3600 - (now % 3600) + 60;
    if (wait > 24 * 3600) wait = 24 * 3600;
    if (wait < 60) wait = 60;
    s_tz_next_s = up_s + wait;
}

/* ── Internet probe ─────────────────────────────────────────────────────── */

/* "Internet: up" means a TCP handshake to a stable public address completed
 * just now — not that WiFi has an IP, which only proves the access point
 * exists. Once a minute, 3 s timeout, and only while an address is held. */
static void inet_probe_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_ip_str[0]) {
            s_inet_known = false;
            tz_tick(false);     /* an announced change still happens on time */
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        bool up = false;
        if (fd >= 0) {
            struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            struct sockaddr_in dst = {
                .sin_family = AF_INET,
                .sin_port = htons(443),
            };
            dst.sin_addr.s_addr = inet_addr("1.1.1.1");
            up = connect(fd, (struct sockaddr *)&dst, sizeof dst) == 0;
            close(fd);
        }
        s_inet_up = up;
        s_inet_known = true;
        tz_tick(up);
        clock_tick();
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}

/* ── The screen ─────────────────────────────────────────────────────────── */

/* The T-Dongle's dashboard, on a bigger panel: same bands, same rule —
 * metadata only, never message content. What moves through it is the
 * board's XAPP_KEY_* intents (xprs_app.h), not any particular button. */
/* Seven panels, in the order a person reaches for them: the scope first,
 * then talking, then the numbers, then the lists, then the machine itself.
 * (Traffic's raw counters left the rotation -- /api/status still has them.) */
#define UI_PANEL_COUNT 7
/* The UI is told which of these is up, and a screen with fewer views
 * than there are panels folds them by that number. Both sides have to
 * be counting the same panels. */
_Static_assert(UI_PANEL_COUNT == XUI_PANEL_COUNT,
               "panel numbering must match xprs_ui.h");
#define UI_INRANGE_SEC 300

static int s_panel;

/* ── The chat panel: rooms, what is typed, and what leaves ───────────────
 *
 * Only for a board that offers raw_key -- see xprs_app.h. Everything here
 * is the station's own web page rendered natively, including the rooms:
 * Local is scope:local, Regional is scope:regional, Global is the default
 * scope (XPRS.md 9.11), Social is t:status, and a callsign is a 1:1
 * addressed with d:.
 */
typedef enum { RM_LOCAL = 0, RM_REGIONAL, RM_GLOBAL, RM_SOCIAL, RM_FIXED } room_kind_t;

/* Five, because the rail holds twelve rows and three headings and the four
 * fixed rooms have already taken seven of them. A peer that cannot be shown
 * cannot be chosen either, so there is no point remembering more. */
#define CHAT_PEERS_MAX 5

static bool chat_active(void)   /* the interactive panel, not the table */
{
    return s_panel == 1 && s_board && s_board->raw_key;
}

static int  s_room;                       /* 0..3 fixed, else a peer index */
static char s_peer[CHAT_PEERS_MAX][XPRS_CALL_LEN];   /* callsigns offered for a 1:1  */
static int  s_peer_n;
/* The open conversation, remembered BY CALLSIGN, not by index -- an index
 * into a list that is rebuilt names a different person the moment the list
 * changes, which is the "callsigns keep moving under me" bug. Empty when a
 * fixed room is open. While it is set the peer list is frozen: nothing is
 * added, moved or taken away under the person being read. */
static char s_open_call[XPRS_CALL_LEN];
/* A 1:1 arrived from someone not on the (frozen) rail: the bell goes on the
 * PEOPLE heading until the list is next rebuilt and they appear. */
static bool s_people_unread;

/* ONE scratch copy of the chat ring, shared by everything on the UI task
 * that needs to walk it -- the rail's peer list and the bubbles.
 *
 * Forty rows is 6.5 KB. On the stack it overflowed ui_task; as two separate
 * function statics it was 13 KB of a board whose whole free heap is under
 * twenty, and the M5Stack answered ESP_ERR_HTTPD_TASK and drew a black
 * screen for want of it. The UI is a single task, so one copy is all there
 * has ever been a need for. */
static void *s_chat_scratch;   /* xst_chat_t[XST_CHAT_MAX], render_scratch() */
static void *s_msg_scratch;    /* xui_msg_t[XUI_CHAT_MSGS], render_scratch() */
static bool s_room_unread[RM_FIXED + CHAT_PEERS_MAX];
static char s_compose[121];               /* what has been typed          */
static int  s_compose_n;

/* One slot, filled by the UI task and drained by idx_task. Signing is
 * several KB of secp256k1 stack and ui_task has 6 KB, which is the same
 * trap that once PANIC'd the bearer task -- so the UI composes the text
 * and somebody with room to stand signs it. */
static struct {
    volatile bool full;
    char text[121];
    char to[XPRS_CALL_LEN];        /* empty unless a 1:1 */
    uint8_t kind;       /* room_kind_t for the fixed rooms, RM_FIXED = dm */
} s_outbox;

/* The base callsign: X1A67X-2 and X1A67X are one person, and a rail that
 * listed both would be lying about how many conversations there are. */
static void base_call(const char *in, char *out, int cap)
{
    int i = 0;
    for (; in[i] && in[i] != '-' && i < cap - 1; i++) out[i] = in[i];
    out[i] = 0;
}

/* Which room a stored saying belongs to, or -1 for somebody else's 1:1 --
 * which is not ours to show. Mirrors roomOf() in the web page. */
static int room_of(const xst_chat_t *c)
{
    if (c->kind == 3) return RM_SOCIAL;
    if (c->kind == 2) {
        char me[XPRS_CALL_LEN], f[XPRS_CALL_LEN], t[XPRS_CALL_LEN];
        base_call(s_call, me, sizeof me);
        base_call(c->from, f, sizeof f);
        base_call(c->to, t, sizeof t);
        const char *peer = NULL;
        if (strcasecmp(t, me) == 0) peer = f;
        else if (strcasecmp(f, me) == 0) peer = t;
        if (!peer || !peer[0]) return -1;
        for (int i = 0; i < s_peer_n; i++)
            if (strcasecmp(s_peer[i], peer) == 0) return RM_FIXED + i;
        return -1;
    }
    return c->kind == 1 ? RM_LOCAL : c->kind == 4 ? RM_REGIONAL : RM_GLOBAL;
}

/* Remember which conversation is open BY CALLSIGN (empty for a fixed room),
 * so a rebuilt, reordered rail cannot slide the selection onto someone else. */
static void chat_sync_open(void)
{
    if (s_room >= RM_FIXED && s_room - RM_FIXED < s_peer_n)
        snprintf(s_open_call, sizeof s_open_call, "%s", s_peer[s_room - RM_FIXED]);
    else
        s_open_call[0] = 0;
}

/* The rail's peers: the people we have a 1:1 history with, alphabetical so a
 * later beacon never reorders them. The library owns the rule (xst_chat_peers);
 * this only copies the result and clears the PEOPLE-heading bell, since a
 * rebuild is where a newly-heard sender finally gets its own row. */
static void chat_refresh_peers(void)
{
    s_peer_n = xst_chat_peers(s_call, s_peer, CHAT_PEERS_MAX);
    s_people_unread = false;
}


/* Something arrived. Which room it landed in decides which rail row grows
 * a dot -- except the room being read, where arriving and being read are
 * the same event. */
static void chat_note_unread(const xprs_t *p)
{
    if (!s_board || !s_board->raw_key) return;   /* no rail to mark */
    char type[16];
    xprs_type(p, type, sizeof type);
    bool status = strcmp(type, "status") == 0;
    if (!status && strcmp(type, "message") != 0) return;

    xst_chat_t c;
    memset(&c, 0, sizeof c);
    if (!xprs_get_str(p, "f", c.from, sizeof c.from)) return;
    char dst[16], sc[12];
    bool direct = xprs_get_str(p, "d", dst, sizeof dst) && dst[0] != '#';
    if (direct) snprintf(c.to, sizeof c.to, "%.11s", dst);
    c.kind = status ? 3 : direct ? 2
           : (xprs_get_str(p, "scope", sc, sizeof sc) &&
              strcmp(sc, "local") == 0) ? 1 : 0;

    int r = room_of(&c);
    if (r < 0) {
        /* A 1:1 whose peer is not on the rail right now (the list is frozen
         * while a conversation is open, or they are new). Mark the PEOPLE
         * heading; the row appears when the list is next rebuilt. */
        if (c.kind == 2) s_people_unread = true;
        return;
    }
    if (r >= (int)(sizeof s_room_unread / sizeof s_room_unread[0])) return;
    if (chat_active() && r == s_room) return;
    s_room_unread[r] = true;
}

/* Airs a wire on every bearer and spools it; defined with the HTTP API,
 * which was its first caller. The chat panel is its second. */
static bool api_send_wire(const char *wire, int len, const char *bearer,
                          char *took, size_t took_cap);

/* Hand what was typed to whoever has the stack to sign it. Returns false
 * when the slot is still full -- the previous saying has not left yet, and
 * dropping this one is better than overwriting that one. */
static bool chat_queue_send(void)
{
    if (s_outbox.full || !s_compose_n) return false;
    snprintf(s_outbox.text, sizeof s_outbox.text, "%s", s_compose);
    if (s_room >= RM_FIXED) {
        snprintf(s_outbox.to, sizeof s_outbox.to, "%s",
                 s_peer[s_room - RM_FIXED]);
        s_outbox.kind = RM_FIXED;
    } else {
        s_outbox.to[0] = 0;
        s_outbox.kind = (uint8_t)s_room;
    }
    s_outbox.full = true;         /* last: idx_task reads the rest first */
    s_compose[0] = 0;
    s_compose_n = 0;
    return true;
}

/* One keystroke while the chat panel is up. Returns true when it was
 * consumed, which is what keeps the console commands from seeing it. */
static bool chat_key(int ch)
{
    if (ch == 0x1b) {                        /* escape: drop the draft, go home */
        s_compose[0] = 0;
        s_compose_n = 0;
        s_panel = 0;
        return true;
    }
    if (ch == 0x0d || ch == '\n') {          /* enter: send */
        if (!s_compose_n) return true;
        if (!chat_queue_send())
            ESP_LOGW(TAG, "chat: the last message has not gone out yet");
        return true;
    }
    if (ch == 0x08 || ch == 0x7f) {          /* backspace */
        if (s_compose_n) s_compose[--s_compose_n] = 0;
        return true;
    }
    if (ch >= 0x20 && ch < 0x7f) {           /* printable ASCII */
        if (s_compose_n < (int)sizeof s_compose - 1) {
            s_compose[s_compose_n++] = (char)ch;
            s_compose[s_compose_n] = 0;
        }
        return true;
    }
    return false;
}


/*
 * Scratch that only the screen's render path uses, taken from the heap the
 * first time it is needed instead of sitting in .bss from boot.
 *
 * A board with no screen never renders, so it never pays: on the ESP32-C3,
 * which has no PSRAM and whose heap ran out under a 22 KB page with BLE up,
 * that is 26 KB back (the table rows, and the two chat copies). And the
 * four panels that each kept their own table rows now share one, because
 * only one panel is drawn at a time and every UI copies what it is given:
 * 10 KB back on the boards that do have a screen and no PSRAM. PSRAM first
 * where there is some, as XPRS_PSRAM_BSS did.
 */
static void *render_scratch(void **slot, size_t bytes)
{
    if (!*slot) {
        *slot = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!*slot) *slot = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL |
                                                    MALLOC_CAP_8BIT);
        static bool said;
        if (!*slot && !said) {
            said = true;
            ESP_LOGE(TAG, "render scratch: %u bytes refused", (unsigned)bytes);
        }
    }
    return *slot;
}

/* ── The WiFi screen ─────────────────────────────────────────────────────
 *
 * Settings' first row opens it, on a board with a keyboard (a password has
 * to be typed somewhere): the networks the station remembers, a search for
 * the ones in range, a password, Connect and Forget. Everything that
 * changes anything is parked for idx_task through wifi_park(), the hotspot
 * page's own path, so the UI task never writes NVS or touches s_ssid, and
 * a network is remembered only once it has worked, as from anywhere else.
 *
 * Forget is here and nowhere else: only the person holding the station can
 * take a network off its list ("Remembered networks").
 *
 * The state is one block from the heap, PSRAM first, taken the first time
 * the screen opens: a board that never opens it pays a pointer. The typed
 * password is wiped on every way out (Back, Esc, Join, another panel, the
 * screen going to sleep).
 */
enum { WV_OFF = 0, WV_LIST, WV_FOUND, WV_PASS, WV_SAVED };
static uint8_t s_wv;              /* the WiFi view that is up; WV_OFF: none */
typedef struct {
    char    ssid[33];             /* the network being joined or managed */
    char    pass[64];             /* typed here; wiped on every way out  */
    uint8_t pass_n;
    uint8_t open;                 /* an open network: nothing to type    */
    uint8_t asked;                /* a join from here: show its verdict  */
    uint8_t fresh;                /* the names below have been read      */
    uint8_t gen;                  /* ... at this s_wk_gen                */
    uint8_t kn;
    uint8_t kinet[WK_MAX];
    char    known[WK_MAX][33];
    int     back_sel;             /* the Settings row to come back to    */
    char    note[40];             /* the last refusal, said once         */
} wui_t;
static wui_t *s_wui;

static bool wui_can(void)
{
    return s_board && s_board->raw_key && s_display_up;
}

static bool wui_typing(void)
{
    return s_panel == 6 && s_wv == WV_PASS && s_wui && !s_wui->open &&
           !s_wui->asked;
}

static void wui_wipe(void)
{
    if (!s_wui) return;
    memset(s_wui->pass, 0, sizeof s_wui->pass);
    s_wui->pass_n = 0;
}

static void wui_to(uint8_t view, int sel)
{
    if (s_wv == WV_PASS || view == WV_PASS) wui_wipe();
    if (s_wui && view != s_wv) s_wui->note[0] = 0;
    s_wv = view;
    s_sel[6] = sel;
    s_set_focus = true;
}

static void wui_open(void)
{
    if (!s_wui) {
        s_wui = heap_caps_calloc(1, sizeof *s_wui, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_wui) s_wui = heap_caps_calloc(1, sizeof *s_wui,
                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_wui) { ESP_LOGE(TAG, "wifi screen: no memory"); return; }
    }
    s_wui->back_sel = s_sel[6];
    s_wui->fresh = 0;
    s_wui->asked = 0;
    wui_to(WV_LIST, 0);
    ESP_LOGI(TAG, "wifi screen: open");
}

static void wui_close(void)
{
    if (!s_wv) return;
    wui_wipe();
    s_wv = WV_OFF;
    if (s_wui) s_sel[6] = s_wui->back_sel;
    ESP_LOGI(TAG, "wifi screen: closed");
}

/* The remembered names, read again only when the list was saved since. */
static void wui_names(wui_t *w)
{
    uint8_t gen = s_wk_gen;
    if (w->fresh && w->gen == gen) return;
    wk_t *k = calloc(WK_MAX, sizeof(wk_t));
    if (!k) return;
    int n = wk_load(k);
    wk_sort(k, n);
    w->kn = 0;
    for (int i = 0; i < n && i < WK_MAX; i++) {
        snprintf(w->known[w->kn], sizeof w->known[0], "%s", k[i].ssid);
        w->kinet[w->kn++] = k[i].inet;
    }
    memset(k, 0, sizeof(wk_t) * WK_MAX);
    free(k);
    w->fresh = 1;
    w->gen = gen;
}

static bool wui_known(const wui_t *w, const char *ssid)
{
    for (int i = 0; i < w->kn; i++) if (!strcmp(w->known[i], ssid)) return true;
    return false;
}

/* What became of the join asked for here: a cell and its detail. */
static void wui_verdict(const wui_t *w, char *cell, size_t ccap,
                        char *det, size_t dcap)
{
    if (w->note[0]) {
        snprintf(cell, ccap, "Not now");
        snprintf(det, dcap, "%s.", w->note);
        return;
    }
    if (!w->asked) { snprintf(cell, ccap, "--"); det[0] = 0; return; }
    switch (s_wweb_state) {
    case WWEB_JOINED:
        snprintf(cell, ccap, "Connected, saved");
        snprintf(det, dcap, "Joined and remembered: it is tried again "
                 "whenever it is in range.");
        break;
    case WWEB_FAILED:
        snprintf(cell, ccap, "Failed");
        snprintf(det, dcap, "Could not join: %s. Nothing was saved.",
                 s_wweb_why[0] ? s_wweb_why : "no answer");
        break;
    default:
        snprintf(cell, ccap, "Joining...");
        snprintf(det, dcap, "Waiting for an address, up to 30 s. The station "
                 "stays on the network it has until this one works.");
        break;
    }
}

/* Ask idx_task for a join (or a forget). False, with the reason kept for
 * the screen, when the slot is taken or the name will not do. */
static bool wui_ask(uint8_t op, const char *pass)
{
    char why[40];
    int rc = wifi_park(op, s_wui->ssid, pass, why, sizeof why);
    wui_wipe();
    if (rc) {
        snprintf(s_wui->note, sizeof s_wui->note, "%s", why);
        return false;
    }
    s_wui->note[0] = 0;
    if (op != WREQ_FORGET) s_wui->asked = 1;
    ESP_LOGI(TAG, "wifi screen: %s \"%s\"",
             op == WREQ_FORGET ? "forget" : "join", s_wui->ssid);
    return true;
}

static void wui_back(void)
{
    if (s_wv == WV_LIST) wui_close();
    else if (s_wv == WV_PASS) wui_to(WV_FOUND, 0);
    else wui_to(WV_LIST, 0);
}

/* A key while the WiFi screen is up. True when it was taken. Only the
 * password view takes typing; elsewhere only Esc, which steps back. */
static bool wui_key(int ch)
{
    if (!s_wv || s_panel != 6 || !s_wui) return false;
    if (ch == 0x1b) { wui_back(); return true; }
    if (!wui_typing()) return false;
    wui_t *w = s_wui;
    if (ch == 0x0d || ch == '\n') {
        if (w->pass_n >= 8) wui_ask(WREQ_JOIN, w->pass);
        else snprintf(w->note, sizeof w->note, "a WPA password has 8 or more characters");
        s_sel[6] = 2;
        return true;
    }
    w->note[0] = 0;
    if (ch == 0x08 || ch == 0x7f) {
        if (w->pass_n) w->pass[--w->pass_n] = 0;
        return true;
    }
    if (ch >= 0x20 && ch < 0x7f) {
        if (w->pass_n < sizeof w->pass - 1) {
            w->pass[w->pass_n++] = (char)ch;
            w->pass[w->pass_n] = 0;
        }
        return true;
    }
    return false;
}

/* OK (Enter, the second tap, the serial K) on a row of the WiFi screen. */
static void wui_ok(int row)
{
    wui_t *w = s_wui;
    if (!w) return;
    char why[40];
    switch (s_wv) {
    case WV_LIST:
        if (row == 0) {
            xcfg_set_bool("wifi_on", !xcfg_get_bool("wifi_on", true));
        } else if (row == 1) {
            if (api_wifi_scan_start(why, sizeof why))
                snprintf(w->note, sizeof w->note, "%s", why);
            else
                wui_to(WV_FOUND, 0);
        } else if (row - 2 < w->kn) {
            /* Both live in *w: a plain copy, which the compiler can see
             * does not overlap (snprintf's restrict contract cannot). */
            memcpy(w->ssid, w->known[row - 2], sizeof w->ssid);
            w->ssid[sizeof w->ssid - 1] = 0;
            w->asked = 0;
            wui_to(WV_SAVED, 1);
        } else {
            wui_close();
        }
        break;
    case WV_FOUND: {
        int n = s_scan_state == WSCAN_DONE ? s_scan_n : 0;
        if (row == 0) {
            if (api_wifi_scan_start(why, sizeof why))
                snprintf(w->note, sizeof w->note, "%s", why);
            else
                w->note[0] = 0;
        } else if (row - 1 < n) {
            const wscan_t *sc = &s_scan[row - 1];
            snprintf(w->ssid, sizeof w->ssid, "%s", sc->ssid);
            w->open = sc->open;
            w->asked = 0;
            wui_to(WV_PASS, w->open ? 2 : 1);
            if (w->open) wui_ask(WREQ_JOIN, "");
            else if (wui_known(w, w->ssid)) wui_ask(WREQ_JOIN_KNOWN, "");
        } else {
            wui_to(WV_LIST, 1);
        }
        break;
    }
    case WV_PASS:
        if (row == 2 && !w->asked && !w->open) wui_key(0x0d);
        else if (row == 2 && w->asked && s_wweb_state == WWEB_FAILED && !w->open) {
            w->asked = 0;              /* try again: type it anew */
            s_sel[6] = 1;
        } else if (row == 3) wui_back();
        break;
    case WV_SAVED:
        if (row == 1) wui_ask(WREQ_JOIN_KNOWN, "");
        else if (row == 2) { if (wui_ask(WREQ_FORGET, "")) wui_to(WV_LIST, 0); }
        else if (row == 3) wui_back();
        break;
    default:
        break;
    }
}

#define WROW(c0, c1, ...) do { \
    snprintf(tr[nr].cell[0], sizeof tr[nr].cell[0], "%.25s", c0); \
    snprintf(tr[nr].cell[1], sizeof tr[nr].cell[1], "%.25s", c1); \
    snprintf(tr[nr].detail, sizeof tr[nr].detail, __VA_ARGS__); \
    nr++; } while (0)

/* The rows of the view that is up. Returns how many. */
static int wui_render(xui_row_t *tr)
{
    static const char *const hdr[2] = { "Network", "State" };
    static const int cw[2] = { 180, 140 };
    xui_table_setup(2, hdr, cw);
    wui_t *w = s_wui;
    int nr = 0;
    char c1[26], det[160];
    wui_names(w);
    switch (s_wv) {
    case WV_LIST: {
        bool on = xcfg_get_bool("wifi_on", true);
        WROW("WiFi / LAN", on ? "On" : "Off",
             "Join the WiFi network and speak XPRS over the LAN. "
             "%s toggles; applies after restart.", ok_key());
        bool busy = s_scan_state == WSCAN_WANT || s_scan_state == WSCAN_RUNNING;
        if (w->note[0])
            WROW("Search for networks", "Not now", "%s.", w->note);
        else
            WROW("Search for networks", busy ? "Searching..." : "--",
                 "Find the networks in range and join one. The hotspot "
                 "pauses for the few seconds it takes.%s",
                 w->kn ? "" : " No network is remembered yet.");
        for (int i = 0; i < w->kn; i++) {
            bool cur = !strcmp(w->known[i], s_ssid) && s_ip_str[0];
            const char *st = cur ? (s_inet_known && s_inet_up ? "Connected, internet"
                                                              : "Connected")
                                 : w->kinet[i] ? "Saved, internet" : "Saved";
            WROW(w->known[i], st,
                 "%s. Remembered because it worked, and joined again "
                 "whenever it is in range. %s for Connect or Forget.",
                 w->known[i], ok_key());
        }
        WROW("Back", "--", "Back to Settings.");
        xui_set_title("WiFi");
        break;
    }
    case WV_FOUND: {
        int st = s_scan_state;
        if (w->note[0]) snprintf(c1, sizeof c1, "Not now");
        else if (st == WSCAN_WANT || st == WSCAN_RUNNING) snprintf(c1, sizeof c1, "Searching...");
        else if (st == WSCAN_FAILED) snprintf(c1, sizeof c1, "Failed");
        else if (st == WSCAN_DONE) snprintf(c1, sizeof c1, "%d found", s_scan_n);
        else snprintf(c1, sizeof c1, "--");
        if (w->note[0]) snprintf(det, sizeof det, "%s.", w->note);
        else if (st == WSCAN_FAILED) snprintf(det, sizeof det, "The search failed: %s.", s_scan_why);
        else snprintf(det, sizeof det, "Search again. The strongest twelve are listed.");
        WROW("Search again", c1, "%s", det);
        int n = st == WSCAN_DONE ? s_scan_n : 0;
        for (int i = 0; i < n && nr < XUI_TAB_ROWS - 1; i++) {
            const wscan_t *sc = &s_scan[i];
            bool kn = wui_known(w, sc->ssid);
            /* Locked is the rule; only the exceptions are named, or the
             * column wraps. */
            snprintf(c1, sizeof c1, "%d dBm%s%s", sc->rssi,
                     sc->open ? ", open" : "", kn ? ", saved" : "");
            WROW(sc->ssid, c1, "%.32s: %s. %s %s.", sc->ssid,
                 sc->open ? "open, no password" : "needs a password",
                 ok_key(), kn ? "joins with the password it worked with"
                         : sc->open ? "joins" : "asks for the password");
        }
        WROW("Back", "--", "Back to the remembered networks.");
        xui_set_title("WiFi: found");
        break;
    }
    case WV_PASS: {
        WROW("Network", w->ssid, "The network to join: %s.", w->ssid);
        if (w->open) {
            WROW("Password", "none", "An open network: anybody may join it.");
        } else if (w->asked) {
            WROW("Password", "(sent)", "The password went to the join and "
                 "was wiped from the screen.");
        } else {
            /* Masked, but the last character shows, so a typo is seen. */
            char m[26];
            int from = w->pass_n > 23 ? w->pass_n - 23 : 0, j = 0;
            for (int i = from; i < w->pass_n; i++)
                m[j++] = i == w->pass_n - 1 ? w->pass[i] : '*';
            m[j++] = '_';
            m[j] = 0;
            WROW("Password", m, "Type it on the keyboard: Enter joins, Esc "
                 "goes back. %d characters.", w->pass_n);
        }
        wui_verdict(w, c1, sizeof c1, det, sizeof det);
        if (!w->asked && !w->note[0])
            snprintf(det, sizeof det, "Join with this password. Only a "
                     "network that works is saved.");
        if (w->asked && s_wweb_state == WWEB_FAILED && !w->open)
            snprintf(det + strlen(det), sizeof det - strlen(det),
                     " %s to type it again.", ok_key());
        WROW("Join", c1, "%s", det);
        WROW("Back", "--", "Back to the networks in range.");
        xui_set_title("WiFi: join");
        break;
    }
    case WV_SAVED: {
        WROW("Network", w->ssid, "Remembered: %s.", w->ssid);
        wui_verdict(w, c1, sizeof c1, det, sizeof det);
        if (!w->asked && !w->note[0])
            snprintf(det, sizeof det, "Join it now, with the password it "
                     "worked with.");
        WROW("Connect", c1, "%s", det);
        WROW("Forget", "no undo",
             "Take it off this station's list. Only possible here, on the "
             "station itself: not from the hotspot page, not from a phone.");
        WROW("Back", "--", "Back to the remembered networks.");
        xui_set_title("WiFi: saved");
        break;
    }
    default:
        break;
    }
    return nr;
}
#undef WROW

/* "12s", "5m", "3h": an age that fits a narrow column. One shape for the
 * Reachable panel and the chat list, the same as the UI's Traffic table
 * (xui_flow_rows); Reachable used to print raw seconds, "3600s". */
static void fmt_age(char *out, size_t cap, uint32_t age)
{
    if (age < 60)
        snprintf(out, cap, "%lus", (unsigned long)age);
    else if (age < 3600)
        snprintf(out, cap, "%lum", (unsigned long)(age / 60));
    else
        snprintf(out, cap, "%luh", (unsigned long)(age / 3600));
}

static void ui_render(void)
{
    char body[720];
    int list_n = 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    static void *tr_slot;
    xui_row_t *tr_all = render_scratch(&tr_slot, sizeof(xui_row_t) * XUI_TAB_ROWS);
    if (!tr_all) return;                /* said once, in render_scratch() */

    /* Bank transmitted-packet deltas into the hourly ring on every render
     * tick, whichever panel is up -- the bearers stay untouched and the
     * Stats panel never misses what happened while it was not looking. */
    {
        uint32_t issued = 0, done = 0, failed = 0;
        uint32_t lrx = 0, ltx = 0, lcancel = 0;
        xprsnow_tx_stats(&issued, &done, &failed);
        xprslan_stats(&lrx, &ltx, &lcancel);
        xst_tx_total(done + ltx);
    }

    body[0] = 0;
    xui_show_home(s_panel == 0);
    xui_show_table(s_panel != 0 && s_panel != 2 && !chat_active());
    xui_show_stats(s_panel == 2);
    xui_show_chat(chat_active());

    switch (s_panel) {
    case 0: {   /* Radar: the scope, and who is in reach on which link */
        /* Two questions, two lists. The link rows ("ESP-NOW 2, LAN 3") are
         * per bearer, because a station on two links honestly counts on
         * both. The scope and the station count are per STATION: the table
         * underneath keys on (callsign, bearer) for the beacon's sake, and
         * reading it raw here put the same phone on the radar three times. */
        xst_dev_t devs[XST_SEEN_MAX];       /* one buffer, filled twice */
        int nl = xst_devices_links(devs, XST_SEEN_MAX, UI_INRANGE_SEC);
        int n_now = 0, n_lan = 0, n_lora = 0, n_inet = 0;
        for (int i = 0; i < nl; i++) {
            if (strcmp(devs[i].bearer, "espnow") == 0) n_now++;
            else if (strcmp(devs[i].bearer, "lora") == 0) n_lora++;
            else if (strcmp(devs[i].bearer, "lan") == 0) {
                /* A LAN packet wearing via: was carried onto our network by
                 * a gateway -- the nearest thing this station has to "heard
                 * from the internet" until an internet bearer exists. */
                if (devs[i].hops > 0) n_inet++;
                else n_lan++;
            }
        }
        int nb = xst_devices(devs, XST_SEEN_MAX, UI_INRANGE_SEC);

        /* A count, and nothing else: the dot already says whether the link
         * is up, and the addresses and channel numbers that used to sit
         * under each name live on the This-device panel. A link the board
         * does not have takes no row at all -- an empty name hides it. */
        char d[8], note[24];
        int row = 0;
        snprintf(d, sizeof d, "%d", n_now);
        /* The channel is what decides whether two ESP-NOW stations can hear
         * each other at all, so it belongs where the link does. */
        snprintf(note, sizeof note, "channel %u", xprsnow_channel());
        xui_home_row(row++, "ESP-NOW", xprsnow_is_active(), d,
                     xprsnow_is_active() ? note : NULL);

        /* The address under the name: the one fact from this link somebody
         * actually needs off the screen -- to open the chat page, or to
         * curl the API -- and hunting it on the This-device panel while
         * standing at the board was the wrong trade. */
        snprintf(d, sizeof d, "%d", n_lan);
        xui_home_row(row++, "WiFi / LAN", s_ip_str[0] != 0,
                     s_ip_str[0] ? d : "",
                     s_ip_str[0] ? s_ip_str
                                 : (s_ssid[0] ? "joining..." : NULL));

        snprintf(d, sizeof d, "%d", n_inet);
        xui_home_row(row++, "Internet", s_inet_known && s_inet_up,
                     s_inet_known && s_inet_up ? d : "", NULL);

        /* Only a board with the radio says anything about it. */
        if (s_board->lora) {
            snprintf(d, sizeof d, "%d", n_lora);
            /* The band, for the same reason as the channel above: two
             * radios on different frequencies are simply deaf to each
             * other, and nothing else on the screen would say so. */
            /* What the radio is tuned to NOW, not what the board asked
             * for at boot: the mode, and with it the channel, changes
             * while this screen is up. */
            uint32_t hz = xprslora_freq();
            xb_duty_report_t dr;
            xprslora_duty(&dr);
            if (dr.budget_ms)
                /* The number an operator wants: how much of the hour is
                 * left for ordinary traffic. */
                snprintf(note, sizeof note, "%u.%u MHz %u%%",
                         (unsigned)(hz / 1000000u),
                         (unsigned)((hz % 1000000u) / 100000u),
                         (unsigned)(dr.free_ms * 100u /
                                    (dr.budget_ms - dr.reserve_ms ?
                                     dr.budget_ms - dr.reserve_ms : 1u)));
            else
                snprintf(note, sizeof note, "%u.%u MHz",
                         (unsigned)(hz / 1000000u),
                         (unsigned)((hz % 1000000u) / 100000u));
            xui_home_row(row++, "LoRa", xprslora_is_active(), d,
                         xprslora_is_active() ? note : NULL);
        }
        for (; row < XUI_HOME_ROWS; row++)
            xui_home_row(row, "", false, "", NULL);

        xui_home_counts(nb, s_heard_count);

        /* The scope: everybody in reach, at their estimated distance. */
        xui_blip_t blips[XUI_BLIP_MAX];
        int nblip = nb > XUI_BLIP_MAX ? XUI_BLIP_MAX : nb;
        for (int i = 0; i < nblip; i++) {
            snprintf(blips[i].label, sizeof blips[i].label, "%.11s",
                     devs[i].call);
            xst_path_t pt;
            xst_dev_path(&devs[i], UI_INRANGE_SEC, &pt);
            /* The whole way when known, else as far as IS known: a blip
             * at the repeater it was heard from beats no blip. */
            int bm = pt.total_m >= 0 ? pt.total_m : pt.floor_m;
            blips[i].meters = bm < 0 ? -1.0f : (float)bm;
        }
        xui_radar_blips(blips, nblip);
        xui_set_title("Radar 1/7");
        break;
    }
    case 4: {   /* Traffic: the packets going past, newest first */
        xui_flow_t rows[XUI_FLOW_ROWS];
        int nr = 0;
        for (int i = 0; i < FLOW_MAX && nr < XUI_FLOW_ROWS; i++) {
            int idx = (s_flow_n - 1 - i);
            if (idx < 0) break;
            flow_t *fl = &s_flow[idx % FLOW_MAX];
            if (!fl->call[0]) continue;
            xui_flow_t *r = &rows[nr++];
            snprintf(r->from, sizeof r->from, "%s", fl->call);
            snprintf(r->to, sizeof r->to, "%s", fl->to);
            snprintf(r->type, sizeof r->type, "%s", fl->type);
            snprintf(r->link, sizeof r->link, "%s", fl->link);
            r->dist_m = fl->rssi ? xst_est_distance_m(fl->rssi) : -1.0f;
            r->age_s = (now - fl->ms) / 1000;
            snprintf(r->text, sizeof r->text, "%s", fl->text);
        }
        xui_flow_rows(rows, nr);
        list_n = nr;
        xui_set_title("Traffic 5/7");
        break;
    }
    case 3: {   /* Devices: everyone in reach, detail on selection */
        static const char *const hdr[4] = { "Call", "Link", "Dist", "When" };
        /* The call column fits a bridged Meshtastic name, "MT" and eight hex
         * digits (86 px at the table's 12 px, plus padding): at 80 it broke
         * them over two lines, "MTBA3CFB / 90". The room comes from When,
         * which holds "59s". */
        static const int cw[4] = { 102, 66, 60, 92 };
        xui_table_setup(4, hdr, cw);

        xui_row_t *tr = tr_all;          /* render_scratch() */
        xst_dev_t devs[XUI_TAB_ROWS];
        int nr = xst_devices(devs, XUI_TAB_ROWS, UI_INRANGE_SEC);
        for (int i = 0; i < nr; i++) {
            uint32_t age = (now - devs[i].last_ms) / 1000;
            xui_row_t *r = &tr[i];
            snprintf(r->cell[0], sizeof r->cell[0], "%.11s", devs[i].call);
            snprintf(r->cell[1], sizeof r->cell[1], "%s", devs[i].bearer);
            xst_path_t pt;
            xst_dev_path(&devs[i], UI_INRANGE_SEC, &pt);
            if (devs[i].hops) {
                /* Carried here by a relay: the whole way when every leg
                 * has been said, else what IS known as a floor -- for a
                 * node behind a Meshtastic repeater, the measured distance
                 * to that repeater. */
                const char *who = pt.relay[0] ? pt.relay : "a repeater";
                if (pt.total_m >= 0)
                    snprintf(r->cell[2], sizeof r->cell[2], "~%dm", pt.total_m);
                else if (pt.floor_m >= 0)
                    snprintf(r->cell[2], sizeof r->cell[2], ">%dm", pt.floor_m);
                else
                    snprintf(r->cell[2], sizeof r->cell[2], "-");
                if (pt.total_m >= 0)
                    snprintf(r->detail, sizeof r->detail,
                             "%.11s through %s: about %d m to %s and %d m "
                             "beyond it, %d m in all. Heard %lu s ago.",
                             devs[i].call, who, pt.near_m, who,
                             pt.far_m, pt.total_m, (unsigned long)age);
                else if (pt.floor_m >= 0)
                    snprintf(r->detail, sizeof r->detail,
                             "%.11s heard through %s about %d m away, %u hop%s; "
                             "how far it is beyond that nobody has said. "
                             "Heard %lu s ago.",
                             devs[i].call, who, pt.floor_m,
                             (unsigned)devs[i].hops, devs[i].hops > 1 ? "s" : "",
                             (unsigned long)age);
                else
                    snprintf(r->detail, sizeof r->detail,
                             "%.11s through %s, %u hop%s away; no signal on "
                             "this path. Heard %lu s ago.",
                             devs[i].call, who, (unsigned)devs[i].hops,
                             devs[i].hops > 1 ? "s" : "", (unsigned long)age);
            } else if (pt.total_m >= 0) {
                int m = pt.total_m;
                snprintf(r->cell[2], sizeof r->cell[2], "~%dm", m);
                snprintf(r->detail, sizeof r->detail,
                         "%.11s via %.6s: %d dBm, about %d m away. "
                         "Heard %lu s ago.",
                         devs[i].call, devs[i].bearer,
                         devs[i].rssi, m, (unsigned long)age);
            } else {
                snprintf(r->cell[2], sizeof r->cell[2], "-");
                snprintf(r->detail, sizeof r->detail,
                         "%.11s via %.6s: distance unknown on this link. "
                         "Heard %lu s ago.",
                         devs[i].call, devs[i].bearer,
                         (unsigned long)age);
            }
            fmt_age(r->cell[3], sizeof r->cell[3], age);
        }
        xui_table_rows(tr, nr);
        list_n = nr;
        xui_set_title("Reachable 4/7");
        break;
    }
    case 5: {   /* This device: the station's facts, full values on selection */
        static const char *const hdr[2] = { "Item", "Value" };
        static const int cw[2] = { 110, 210 };
        xui_table_setup(2, hdr, cw);

        xui_row_t *tr = tr_all;          /* render_scratch() */
        int nr = 0;
        #define NROW(c0, val, det) do { \
            snprintf(tr[nr].cell[0], sizeof tr[nr].cell[0], "%s", c0); \
            snprintf(tr[nr].cell[1], sizeof tr[nr].cell[1], "%s", val); \
            snprintf(tr[nr].detail, sizeof tr[nr].detail, "%s", det); \
            nr++; } while (0)
        char val[26], det[160];   /* val matches the table cell size */

        if (s_derived[0]) {
            snprintf(det, sizeof det,
                     "Issued callsign its owner set, bound to the signing key by "
                     "this station's t:identity. The key derives %s, which "
                     "still reaches it.", s_derived);
            NROW("Callsign", s_call, det);
        } else {
            NROW("Callsign", s_call,
                 "Station callsign, derived from the signing key so a receiver "
                 "can re-derive and check it.");
        }

        const char *npub = nostr_keys_get_npub();
        if (npub && npub[0]) {
            snprintf(val, sizeof val, "%.12s...", npub);
            NROW("Key", val, npub);
        } else {
            NROW("Key", "none", "No signing key: packets go out unsigned.");
        }

        /*
         * Words, not a stopwatch. This row said "%02lu:%02lu:%02lu" over
         * up/3600, which never rolled into days: a station up for a week
         * reported "168:23:14", and counting hours in your head is not what
         * this row is for. The two largest units that are non-zero is how
         * long anybody actually describes an uptime.
         */
        uint32_t up = now / 1000;
        uptime_words(up, val, sizeof val);
        NROW("Uptime", val, "Time since this station booted.");

        unsigned heap = (unsigned)esp_get_free_heap_size();
        snprintf(val, sizeof val, "%u KB", heap / 1024);
        snprintf(det, sizeof det, "%u bytes of internal RAM free.", heap);
        NROW("Heap", val, det);
        if (s_board->battery_mv) {
            int bpct = xpwr_pct(), bmv = xpwr_mv(), left = xpwr_secs_left();
            if (bpct >= 0) snprintf(val, sizeof val, "%d%%  %d mV", bpct, bmv);
            else           snprintf(val, sizeof val, "--");

            /* The row says what the gauge knows AND what it does not. A
             * confidence of zero means it has never watched this cell run
             * down and the number is a curve's opinion; saying so is the
             * difference between a gauge and a decoration. */
            char rest[72];
            if (left >= 0)
                snprintf(rest, sizeof rest, " About %dh%02dm left, learned "
                         "from %u discharge%s.", left / 3600,
                         (left % 3600) / 60, (unsigned)xpwr_cycles(),
                         xpwr_cycles() == 1 ? "" : "s");
            else
                snprintf(rest, sizeof rest,
                         " No runtime learned yet; voltage only.");
            /* %.4s on a config value: xcfg hands back up to 80 bytes and
             * the row's detail is 160, so an unbounded %s here is a
             * truncation the compiler is right to refuse. Four digits is
             * every screen timeout anybody will ever set. */
            snprintf(det, sizeof det, "%s.%s Screen blanks after %.4s s idle.",
                     bat_state_name()[0] == 'c' ? "Charging" :
                     bat_state_name()[0] == 'd' ? "Discharging" : "Trend unknown",
                     rest, xcfg_get("screen_off_s", "60"));
            NROW("Battery", val, det);
        }

        NROW("Rendezvous", xprschan_busy() ? "Busy" : "Idle",
             xprschan_busy()
                 ? "Off the home channel for an agreed working-channel "
                   "meeting (XPRS 23.7)."
                 : "Listening on the home channel; no working-channel "
                   "meeting under way.");

        snprintf(val, sizeof val, "%d", s_peers_n);
        NROW("Peer keys", val,
             "Public keys learned from identity packets; they verify "
             "signatures and address private traffic.");

        snprintf(val, sizeof val, "%lu", (unsigned long)s_lease_refused);
        NROW("Impostors", val,
             "Identities refused because another key holds the callsign "
             "(XPRS 6.4.2).");

        NROW("IP", s_ip_str[0] ? s_ip_str : "none",
             s_ip_str[0] ? "Address on the local WiFi network."
                         : "No WiFi address yet.");
        #undef NROW
        xui_table_rows(tr, nr);
        list_n = nr;
        xui_set_title("This device 6/7");
        break;
    }
    case 6: {   /* Settings: OK (button A) toggles the selected row */
        if (s_wv && s_wui) {         /* the WiFi screen, opened from row 0 */
            list_n = wui_render(tr_all);
            xui_table_rows(tr_all, list_n);
            break;
        }
        static const char *const hdr[2] = { "Setting", "State" };
        static const int cw[2] = { 170, 150 };
        xui_table_setup(2, hdr, cw);

        xui_row_t *tr = tr_all;          /* render_scratch() */
        int nr = 0;
        #define SROW(c0, val, det) do { \
            snprintf(tr[nr].cell[0], sizeof tr[nr].cell[0], "%s", c0); \
            snprintf(tr[nr].cell[1], sizeof tr[nr].cell[1], "%s", val); \
            snprintf(tr[nr].detail, sizeof tr[nr].detail, "%s", det); \
            nr++; } while (0)
        /* Same, but the detail is a format -- the help has to name the key
         * that actually acts on THIS board, and that is only known at run
         * time (ok_key()). */
        #define SROWF(c0, val, ...) do { \
            snprintf(tr[nr].cell[0], sizeof tr[nr].cell[0], "%s", c0); \
            snprintf(tr[nr].cell[1], sizeof tr[nr].cell[1], "%s", val); \
            snprintf(tr[nr].detail, sizeof tr[nr].detail, __VA_ARGS__); \
            nr++; } while (0)

        char wv[26];
        snprintf(wv, sizeof wv, "%.25s", !xcfg_get_bool("wifi_on", true) ? "Off"
                                         : s_ip_str[0] ? s_ssid : "Not connected");
        if (wui_can())
            SROWF("WiFi / LAN", wv,
                 "The WiFi networks: search, join, and the ones this "
                 "station remembers. %s opens them.", ok_key());
        else
            SROWF("WiFi / LAN", xcfg_get_bool("wifi_on", true) ? "On" : "Off",
                 "Join the WiFi network and speak XPRS over the LAN. "
                 "%s toggles; applies after restart.", ok_key());
        SROWF("ESP-NOW", xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON) ? "On" : "Off",
             "The 2.4 GHz radio link between nearby stations. "
             "%s toggles; applies after restart.", ok_key());
        SROWF("Digipeater", xcfg_get_bool("digi_on", true) ? "On" : "Off",
             "Re-air packets heard on ESP-NOW back onto ESP-NOW, for "
             "stations past our reach. %s toggles; applies at once.", ok_key());
        SROWF("Bridge", xcfg_get_bool("bridge_on", true) ? "On" : "Off",
             "Carry LAN traffic onto the ESP-NOW radio. "
             "%s toggles; applies at once.", ok_key());
        SROWF("iGate", xcfg_get_bool("igate_on", true) ? "On" : "Off",
             "Carry ESP-NOW traffic onto the LAN, toward the internet "
             "side. %s toggles; applies at once.", ok_key());
        char idet[160];
        if (s_index) {
            xprsidx_stats_t ist;
            xprsindex_stats(s_index, &ist);
            snprintf(idet, sizeof idet,
                     "Keep every packet heard, answer cmd:history, hold "
                     "mail. Holding %lu packet%s. %s toggles.",
                     (unsigned long)ist.count, ist.count == 1 ? "" : "s",
                     ok_key());
        } else {
            snprintf(idet, sizeof idet,
                     "Keep every packet heard, answer cmd:history, hold "
                     "mail. Storage not mounted. %s toggles.", ok_key());
        }
        SROW("Archive", xcfg_get_bool("index_on", true) ? "On" : "Off", idet);
        char det[160];
        if (xcfg_share_running())
            snprintf(det, sizeof det,
                     "Serving now: open http://%s/ in a browser to edit "
                     "config.ini (WiFi, name, nsec). %s turns it off.",
                     s_ip_str[0] ? s_ip_str : "<ip>", ok_key());
        else
            snprintf(det, sizeof det,
                     "Off. %s starts a browser editor for config.ini "
                     "(WiFi, name, nsec)%s.",
                     ok_key(), s_ip_str[0] ? "" : " -- needs WiFi first");
        SROW("Config share", xcfg_share_running() ? "On" : "Off", det);
        SROWF("Hotspot", xcfg_get_bool("ap_on", true) ? "On" : "Off",
             "The walk-up WiFi: an open network whose sign-in page is the "
             "chat. %s toggles; applies after restart.", ok_key());
        {
            /* 14.8: which LoRa network the radio shares a channel with.
             * Always a row, so the rows below keep their numbers on a board
             * without a radio. */
            char lval[sizeof tr[0].cell[1]];
            xprslora_rotate_t lrot;
            if (!s_board->lora)                 snprintf(lval, sizeof lval, "No radio");
            else if (xprslora_survey_active())  snprintf(lval, sizeof lval, "Surveying");
            else if (xprslora_rotate_state(&lrot))
                snprintf(lval, sizeof lval, "Turns %lus: %s",
                         (unsigned long)lrot.slice_s,
                         lora_mode_label(lrot.now));
            else snprintf(lval, sizeof lval, "%s", lora_mode_label(xprslora_mode()));
            SROWF("LoRa mode", lval,
                  "Which network this radio is on. %s steps them. Turns: "
                  "each mesh about half the time. Both, one channel: at "
                  "once, reaching only nodes moved onto it.",
                  ok_key());
            {   /* 14.8: the channel. Not every board is an 868 MHz board
                 * -- the same chip is sold matched for 433 and 915 -- so
                 * this row walks the running mode's presets, each taken at
                 * once, and an exact frequency comes from config or from
                 * an owner's cmd:set freq:. */
                char fval[sizeof tr[0].cell[1]];
                char fdet[160];
                if (!s_board->lora) {
                    snprintf(fval, sizeof fval, "--");
                    snprintf(fdet, sizeof fdet, "No LoRa radio on this board.");
                } else {
                    uint32_t hz = xprslora_freq();
                    snprintf(fval, sizeof fval, "%lu.%03lu %s",
                             (unsigned long)(hz / 1000000u),
                             (unsigned long)((hz % 1000000u) / 1000u),
                             xprslora_region()->name);
                    snprintf(fdet, sizeof fdet,
                             "The channel, in MHz, and the preset it came "
                             "from. %s takes the next preset of this mode; "
                             "an exact frequency is cfg freq or an owner's "
                             "cmd:set freq:.", ok_key());
                }
                SROW("LoRa channel", fval, fdet);
            }
            {   /* Who is out there, before choosing: a listen-only sweep. */
                char sval[sizeof tr[0].cell[1]];
                char sdet[160];
                if (!s_board->lora) {
                    snprintf(sval, sizeof sval, "--");
                    snprintf(sdet, sizeof sdet, "No LoRa radio on this board.");
                } else if (xprslora_survey_active()) {
                    snprintf(sval, sizeof sval, "Running");
                    snprintf(sdet, sizeof sdet,
                             "Going round the modes; only the probe is "
                             "transmitted until it ends.");
                } else {
                    char js[256];
                    int jn = xprslora_survey_json(js, sizeof js);
                    snprintf(sval, sizeof sval, "%s", jn > 0 ? "Done" : "--");
                    snprintf(sdet, sizeof sdet,
                             "Which networks are reachable: one small "
                             "packet asked on each mesh, each mode ending "
                             "as soon as a repeater answers. %s starts "
                             "it.", ok_key());
                }
                SROW("LoRa auto-detect", sval, sdet);
            }
        }
        SROW("Name", xcfg_get("name", "--"),
             "The device's friendly name. Set it through the config "
             "share above.");
        {
            uint32_t tep = xst_epoch_now();
            char tval[26];
            bool tzk;
            int tzo = xst_tz(&tzk);
            if (tep) {
                time_t lt = (time_t)((int64_t)tep + tzo);
                struct tm tmv;
                gmtime_r(&lt, &tmv);
                snprintf(tval, sizeof tval, "%02d:%02d UTC%s",
                         tmv.tm_hour, tmv.tm_min, tzk ? s_tz_str : "");
            } else {
                snprintf(tval, sizeof tval, "No sync");
            }
            snprintf(det, sizeof det,
                     "NTP: %s. Zone: %s. Found automatically unless tz is "
                     "set in config.ini.",
                     xcfg_get("ntp", "pool.ntp.org"),
                     !tzk ? "unknown, showing UTC"
                          : s_tz_zone[0] ? s_tz_zone : s_tz_str);
            SROW("Time", tval, det);
        }
        {
            char wdet[160];
            if (s_index) {
                xprsidx_stats_t wst;
                xprsindex_stats(s_index, &wst);
                snprintf(wdet, sizeof wdet,
                         "Delete every packet this station holds -- the "
                         "chats it hosts included. %lu held now. %s wipes "
                         "at once; there is no undo.",
                         (unsigned long)wst.count, ok_key());
            } else {
                snprintf(wdet, sizeof wdet,
                         "Delete every packet this station holds. "
                         "Storage not mounted.");
            }
            SROW("Wipe archive", "--", wdet);
        }
        SROWF("Restart", "--",
             "%s restarts the station so pending changes take effect.", ok_key());
        #undef SROW
        xui_table_rows(tr, nr);
        list_n = nr;
        xui_set_title("Settings 7/7");
        break;
    }
    case 1: if (chat_active()) {
        /* The interactive chat: rooms down the left, the conversation as
         * bubbles, and a composer. Only reached on a board that can type.
         *
         * The peer list is rebuilt ONLY when no conversation is open. While
         * one is (`s_open_call` set), the rail is frozen -- nothing is added,
         * reordered or removed under the person being read, which is the
         * whole of feedback (1). A newly-heard sender waits on the PEOPLE
         * bell until the reader steps back to a room. */
        if (!s_open_call[0]) chat_refresh_peers();
        /* Re-resolve the open conversation to its (possibly new) index by
         * CALLSIGN. If it is somehow no longer listed, fall back rather than
         * point the header and the composer's d: at a different person. */
        if (s_open_call[0]) {
            int at = -1;
            for (int i = 0; i < s_peer_n; i++)
                if (strcasecmp(s_peer[i], s_open_call) == 0) { at = i; break; }
            if (at >= 0) s_room = RM_FIXED + at;
            else { s_open_call[0] = 0; s_room = RM_GLOBAL; }
        }
        if (s_room >= RM_FIXED + s_peer_n) { s_room = RM_GLOBAL; s_open_call[0] = 0; }

        static xui_room_t rr[XUI_CHAT_ROOMS];
        int rn = 0, sel = 0;
        static const char *const fixed[RM_FIXED] = { "Local", "Regional",
                                                     "Global", "Social" };
        for (int i = 0; i < XUI_CHAT_ROOMS; i++) s_rail_room[i] = -1;
        snprintf(rr[rn].name, sizeof rr[rn].name, "ROOMS");
        rr[rn].heading = true; rr[rn].unread = false; rn++;
        for (int i = 0; i < RM_FIXED && rn < XUI_CHAT_ROOMS; i++) {
            if (i == RM_SOCIAL) {
                snprintf(rr[rn].name, sizeof rr[rn].name, "FEED");
                rr[rn].heading = true; rr[rn].unread = false; rn++;
                if (rn >= XUI_CHAT_ROOMS) break;
            }
            snprintf(rr[rn].name, sizeof rr[rn].name, "%s", fixed[i]);
            rr[rn].heading = false;
            rr[rn].unread = s_room_unread[i];
            if (s_room == i) sel = rn;
            s_rail_room[rn] = i;
            rn++;
        }
        if (s_peer_n && rn < XUI_CHAT_ROOMS) {
            snprintf(rr[rn].name, sizeof rr[rn].name, "PEOPLE");
            rr[rn].heading = true; rr[rn].unread = s_people_unread; rn++;
        }
        for (int i = 0; i < s_peer_n && rn < XUI_CHAT_ROOMS; i++) {
            snprintf(rr[rn].name, sizeof rr[rn].name, "%.11s", s_peer[i]);
            rr[rn].heading = false;
            rr[rn].unread = s_room_unread[RM_FIXED + i];
            /* Green when this station has been heard on any bearer inside the
             * five-minute window, grey when it is a name we have talked to
             * but cannot reach right now (feedback 3). */
            rr[rn].presence = xst_heard(s_peer[i], UI_INRANGE_SEC) ? 2 : 1;
            if (s_room == RM_FIXED + i) sel = rn;
            s_rail_room[rn] = RM_FIXED + i;
            rn++;
        }
        xui_chat_rooms(rr, rn, sel);

        /* The conversation. xst_chat gives newest first; a thread reads
         * the other way, so it is walked backwards into the array. */
        xui_msg_t *mm = render_scratch(&s_msg_scratch,
                                       sizeof(xui_msg_t) * XUI_CHAT_MSGS);
        xst_chat_t *rows = render_scratch(&s_chat_scratch,
                                          sizeof(xst_chat_t) * XST_CHAT_MAX);
        if (!mm) return;                    /* said once, in render_scratch() */
        int cn = rows ? xst_chat(rows, XST_CHAT_MAX) : 0;
        uint32_t nowep = xst_epoch_now();
        char me[XPRS_CALL_LEN];
        base_call(s_call, me, sizeof me);
        int mn = 0;
        /* The NEWEST XUI_CHAT_MSGS of this room, drawn oldest first. Walking
         * from the old end and stopping at the cap drew the oldest ones
         * instead, so once a room held more than fit, nothing new ever
         * appeared on the panel: on X3HW9U a message from the C61 reached
         * the store, the archive and the dongle's screen, and not its own. */
        int start = -1;
        for (int i = 0, seen = 0; i < cn && seen < XUI_CHAT_MSGS; i++) {
            if (room_of(&rows[i]) != s_room) continue;
            start = i;
            seen++;
        }
        for (int i = start; i >= 0 && mn < XUI_CHAT_MSGS; i--) {
            if (room_of(&rows[i]) != s_room) continue;
            xui_msg_t *m = &mm[mn++];
            char f[XPRS_CALL_LEN];
            base_call(rows[i].from, f, sizeof f);
            m->outgoing = strcasecmp(f, me) == 0;
            snprintf(m->from, sizeof m->from, "%s", rows[i].from);
            snprintf(m->text, sizeof m->text, "%s", rows[i].text);
            if (rows[i].ep && nowep && nowep >= rows[i].ep) {
                uint32_t age = nowep - rows[i].ep;
                unsigned h = (unsigned)(age / 3600);
                /* "now", not "7s": a seconds counter changes every render,
                 * and the changing text is what forces the bubble rebuild
                 * the fragmentation guard below exists to avoid. */
                if (age < 60)
                    snprintf(m->when, sizeof m->when, "now");
                else if (age < 3600)
                    snprintf(m->when, sizeof m->when, "%um",
                             (unsigned)(age / 60));
                else if (h < 100)
                    snprintf(m->when, sizeof m->when, "%uh", h);
                else
                    snprintf(m->when, sizeof m->when, "%ud", h / 24);
            } else {
                m->when[0] = 0;
            }
        }
        s_room_unread[s_room] = false;   /* looking at it IS reading it */

        const char *head = s_room == RM_LOCAL    ? "Local"
                         : s_room == RM_REGIONAL ? "Regional"
                         : s_room == RM_GLOBAL   ? "Global"
                         : s_room == RM_SOCIAL ? "Social"
                                               : s_peer[s_room - RM_FIXED];

        /* Rebuild the bubbles only when the conversation actually changed.
         * A rebuild frees and reallocates every bubble from LVGL's pool,
         * and doing that every two seconds for hours fragments the pool
         * until an allocation fails -- which in LVGL is not a failure but
         * an endless spin, i.e. the hang this line exists to prevent. */
        static uint32_t last_sig;
        uint32_t sig = 2166136261u;
        for (const unsigned char *b = (const unsigned char *)mm;
             b < (const unsigned char *)(mm + mn); b++)
            sig = (sig ^ *b) * 16777619u;
        for (const char *c = head; *c; c++)
            sig = (sig ^ (unsigned char)*c) * 16777619u;
        sig ^= (uint32_t)mn;
        if (sig != last_sig) {
            last_sig = sig;
            xui_chat_msgs(mm, mn, head);
        }

        xui_chat_input(s_compose, s_compose_focus);

        xui_set_title("Chat 2/7");
        break;
    } else {
        static const char *const hdr[3] = { "From", "Message", "When" };
        static const int cw[3] = { 68, 176, 76 };
        xui_table_setup(3, hdr, cw);

        xui_row_t *tr = tr_all;          /* render_scratch() */
        xst_chat_t rows[XUI_TAB_ROWS];
        int nr = xst_chat(rows, XUI_TAB_ROWS);
        uint32_t nowep = xst_epoch_now();
        for (int i = 0; i < nr; i++) {
            xst_chat_t *c = &rows[i];
            xui_row_t *r = &tr[i];
            snprintf(r->cell[0], sizeof r->cell[0], "%.11s", c->from);
            /* The room at a glance (XPRS.md 9.11): a house for scope:local,
             * the air for scope:regional, a pin for the global default, an
             * envelope for a 1:1. */
            const char *ric = c->kind == 1 ? LV_SYMBOL_HOME
                              : c->kind == 4 ? LV_SYMBOL_WIFI
                              : c->kind == 2 ? LV_SYMBOL_ENVELOPE
                                             : LV_SYMBOL_GPS;
            if (c->r[0]) {
                /* A reply, compactly: @who-it-answers, then the text. The
                 * parent's callsign when this ring still holds it, its
                 * section 5 id otherwise -- same rule as the spec's "marked
                 * as answering a message it does not hold". */
                xst_chat_t parent;
                const char *pfrom =
                    xst_chat_find(c->r, &parent) ? parent.from : c->r;
                snprintf(r->cell[1], sizeof r->cell[1], "%s @%.7s %.9s",
                         ric, pfrom, c->text);
            } else {
                snprintf(r->cell[1], sizeof r->cell[1], "%s %.19s",
                         ric, c->text);
            }
            if (c->ep && nowep) {
                fmt_age(r->cell[2], sizeof r->cell[2], nowep - c->ep);
            } else {
                r->cell[2][0] = 0;
            }
            if (c->r[0]) {
                xst_chat_t parent;
                int have = xst_chat_find(c->r, &parent);
                const char *pfrom = have ? parent.from : c->r;
                const char *ptext = have ? parent.text : NULL;
                if (ptext)
                    snprintf(r->detail, sizeof r->detail,
                             "%.11s replying to %.11s (\"%.30s\"): %.86s",
                             c->from, pfrom, ptext, c->text);
                else
                    snprintf(r->detail, sizeof r->detail,
                             "%.11s replying to %.11s: %.120s",
                             c->from, pfrom, c->text);
            } else {
                snprintf(r->detail, sizeof r->detail, "%.11s: %.119s",
                         c->from, c->text);
            }
        }
        xui_table_rows(tr, nr);
        list_n = nr;
        xui_set_title("Chat 2/7");
        break;
    }
    /* falls out of the else: both chat forms end here */
    default: {  /* Stats: 10-minute, hourly or daily bars; arrows switch */
        uint16_t dev[XST_SBDAY_N], rxv[XST_SBDAY_N], txv[XST_SBDAY_N];
        int np = xst_stats_series(s_stats_view, dev, rxv, txv, XST_SBDAY_N);
        const char *suffix = !np ? " (waiting for time)"
                             : s_stats_view == 0 ? " / 10 min (4 h)"
                             : s_stats_view == 1 ? " / hour (24 h)"
                                                 : " / day (30 d)";
        char t0[48], t1[48], t2[48];
        snprintf(t0, sizeof t0, "Devices heard%s", suffix);
        snprintf(t1, sizeof t1, "Packets received%s", suffix);
        snprintf(t2, sizeof t2, "Packets sent%s", suffix);
        xui_stats_set(0, t0, dev, np);
        xui_stats_set(1, t1, rxv, np);
        xui_stats_set(2, t2, txv, np);
        list_n = 0;
        xui_set_title("Stats 3/7");
        break;
    }
    }
    xui_set_body(body);
    xui_set_device_count(xst_devices_in_range(UI_INRANGE_SEC));
    /* Last, and after every setter: a screen too small for seven panels
     * folds them into the views it has, and the panel is the only thing
     * that tells a chat table from a device table (xprs_ui.h). The
     * seven-panel implementation ignores this. */
    xui_set_panel(s_panel);

    /* Every list panel keeps its own selection: clamp it to what is on the
     * screen, and take the first row when rows appear after the panel was
     * visited empty. */
    /* Settings (6) was excluded here for a long time, which made the two
     * lines below that mention it unreachable: on that panel nothing ever
     * moved the highlight or scrolled the table, rows past the fifth could
     * be selected but never seen, and the selection grew without bound
     * until settings_ok() hit its default case and did nothing. Every
     * board had it. */
    s_list_n = list_n;
    if (s_panel != 0 && !chat_active()) {
        if (s_sel[s_panel] >= list_n) s_sel[s_panel] = list_n - 1;
        if (s_sel[s_panel] < 0 && list_n > 0) s_sel[s_panel] = 0;
        if (s_panel == 6 && !s_set_focus)
            xui_table_select(-1);   /* nothing armed until the arrows dive in */
        else
            xui_table_select(s_sel[s_panel]);
    }

    /* The bottom bar tells the user what the three buttons under it do:
     * A cycles the menus (long press goes home), B and C move the selection
     * on the panels that have one. */
    set_bar();
}

/* The bottom bar. On a board with buttons the three slots are legends for
 * the physical keys under them and nothing here changes -- those strings
 * are byte-for-byte what the M5Stack has always shown. On a board with a
 * touch panel there are no buttons to label, so each slot names what a TAP
 * does, and s_bar[].act is what touch_events() performs. */
#define BAR(i, t, a) do { s_bar[i].txt = (t); s_bar[i].act = (a); } while (0)
static void set_bar(void)
{
    if (!s_board->touch_read) {
        if (chat_active())
            /* The ball picks the room; the keyboard does everything else. */
            xui_set_keys("Menu", XUI_KEY_UP, XUI_KEY_DOWN);
        else if (s_panel == 6)
            xui_set_keys(s_set_focus ? "OK" : "Menu", XUI_KEY_UP, XUI_KEY_DOWN);
        else if (s_panel != 0)
            xui_set_keys("Menu", XUI_KEY_UP, XUI_KEY_DOWN);
        else
            xui_set_keys("Menu", "", s_rotate ? "Stop" : "Rotate");
        return;
    }
    BAR(0, "Home", BAR_KEY_HOME);
    if (s_panel == 0) {
        BAR(1, s_rotate ? "Stop" : "Rotate", BAR_KEY_DOWN);
        BAR(2, "Next", BAR_KEY_NEXT);
    } else if (s_panel == 6 && s_set_focus) {
        BAR(1, s_board->raw_key ? "Enter" : "OK", BAR_OK);
        BAR(2, "Next", BAR_NEXT_PANEL);
    } else {
        BAR(1, "Prev", BAR_KEY_PREV);
        BAR(2, "Next", BAR_KEY_NEXT);
    }
    xui_set_keys(s_bar[0].txt, s_bar[1].txt, s_bar[2].txt);
}

/* Drain the touch ring. Bar taps and swipes come back as the key they mean,
 * so they flow through the same state machine as the ball and the buttons;
 * row, room and composer taps act here, because they name a target the
 * keys never could. Returns the key to process this tick, if any. */
static xapp_key_t touch_events(xapp_key_t key, bool *force)
{
    xui_ev_t ev;
    while (xui_ev_pop(&ev)) {
        switch (ev.type) {
        case XUI_EV_PRESS:
            s_touch_pressed = true;     /* the wake signal; see ui_task */
            break;
        case XUI_EV_BAR: {
            int act = ev.arg >= 0 && ev.arg < 3 ? s_bar[ev.arg].act : BAR_NONE;
            ESP_LOGI(TAG, "touch: bar %d (%s)", ev.arg,
                     ev.arg >= 0 && ev.arg < 3 && s_bar[ev.arg].txt ? s_bar[ev.arg].txt : "?");
            if (key != XAPP_KEY_NONE) break;       /* a real key wins */
            switch (act) {
            case BAR_KEY_HOME: key = XAPP_KEY_HOME; break;
            case BAR_KEY_NEXT: key = XAPP_KEY_NEXT; break;
            case BAR_KEY_PREV: key = XAPP_KEY_PREV; break;
            case BAR_KEY_DOWN: key = XAPP_KEY_DOWN; break;
            case BAR_OK:       settings_ok(s_sel[6]); *force = true; break;
            case BAR_NEXT_PANEL: s_set_focus = false; key = XAPP_KEY_NEXT; break;
            default: break;
            }
            break;
        }
        case XUI_EV_SWIPE_LEFT:
            ESP_LOGI(TAG, "touch: swipe left");
            if (key == XAPP_KEY_NONE) { s_set_focus = false; key = XAPP_KEY_NEXT; }
            break;
        case XUI_EV_SWIPE_RIGHT:
            ESP_LOGI(TAG, "touch: swipe right");
            if (key == XAPP_KEY_NONE) { s_set_focus = false; key = XAPP_KEY_PREV; }
            break;
        case XUI_EV_ROW:
            ESP_LOGI(TAG, "touch: row %d", ev.arg);
            if (s_panel == 6) {
                /* First tap selects; a second tap on the selected row acts. */
                if (s_set_focus && s_sel[6] == ev.arg) settings_ok(ev.arg);
                else { s_set_focus = true; s_sel[6] = ev.arg; }
            } else if (s_panel != 0 && s_panel != 2 && !chat_active()) {
                s_sel[s_panel] = ev.arg;
            }
            *force = true;
            break;
        case XUI_EV_ROOM:
            if (ev.arg >= 0 && ev.arg < XUI_CHAT_ROOMS && s_rail_room[ev.arg] >= 0) {
                ESP_LOGI(TAG, "touch: room %d -> %d", ev.arg, s_rail_room[ev.arg]);
                s_room = s_rail_room[ev.arg];
                chat_sync_open();
                s_compose_focus = false;
                *force = true;
            }
            break;
        case XUI_EV_COMPOSER:
            ESP_LOGI(TAG, "touch: composer");
            s_compose_focus = true;
            *force = true;
            break;
        default:
            break;
        }
    }
    return key;
}

/* ── idx_task: the archiver's writer, announcer and replayer (core 1) ────── */

/*
 * 12.12.1's miss path. A station asked us over Reticulum and we cannot
 * address it: its announces do not cross the hub and we never heard its
 * beacon. Its archivers hold its signed observation, lx: included, so we
 * ask one: `cmd:history kind:identity,observation only:<it>`. The replay
 * comes back through the ordinary receive path, its lx: is handed to the
 * bearer, the bearer asks the hub for the path, and the asker's next repeat
 * (the courier repeats at 30, 60, 100 and 160 s) is answered. One callsign
 * at a time, each at most once in ten minutes; idx_task only.
 */
static struct {
    char     call[16];
    bool     pending;
    char     last[16];
    uint32_t last_s;
    uint32_t asked;
} s_miss;

static void miss_note(const char *call)
{
    uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
    xprsrns_want(call);
    if (s_miss.pending) return;
    if (strcasecmp(s_miss.last, call) == 0 && now_s - s_miss.last_s < 600)
        return;
    snprintf(s_miss.call, sizeof s_miss.call, "%s", call);
    s_miss.pending = true;
}

/* An archiver we can address now: one the operator named first, then any
 * whose serve:archive put it in the catch-up table. */
static bool miss_archiver(char *out, size_t cap)
{
    const char *list = xcfg_get("archivers", "");
    if (!list[0]) list = xcfg_get("supers", "");
    char one[XPRS_CALL_LEN];
    int w = 0;
    for (const char *c = list; ; c++) {
        if (*c && *c != ',' && *c != ' ' && w < (int)sizeof one - 1) {
            one[w++] = *c;
            continue;
        }
        one[w] = 0;
        if (w && xprsrns_can_address(one)) {
            snprintf(out, cap, "%s", one);
            return true;
        }
        w = 0;
        if (!*c) break;
    }
    for (int i = 0; i < CU_PEERS; i++) {
        if (s_cu_peers[i].used && xprsrns_can_address(s_cu_peers[i].call)) {
            snprintf(out, cap, "%s", s_cu_peers[i].call);
            return true;
        }
    }
    return false;
}

static void miss_pump(void)
{
    if (!s_miss.pending) return;
    s_miss.pending = false;
    snprintf(s_miss.last, sizeof s_miss.last, "%s", s_miss.call);
    s_miss.last_s = (uint32_t)(esp_timer_get_time() / 1000000);
    char arch[XPRS_CALL_LEN];
    if (!xst_epoch_now() || !miss_archiver(arch, sizeof arch)) {
        ESP_LOGW(TAG, "miss: cannot address %s and no archiver to ask",
                 s_miss.call);
        return;
    }
    char ts[24];
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    strftime(ts, sizeof ts, "%Y-%m-%d_%H:%M:%S", &tmv);
    char ask[XPRSIDX_WIRE_MAX + 1];
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "command");
    xprs_put(&p, "f", s_call);
    xprs_put(&p, "d", arch);
    xprs_put(&p, "ts", ts);
    xprs_put(&p, "cmd", "history");
    xprs_put(&p, "kind", "identity,observation");
    xprs_put(&p, "only", s_miss.call);
    int an = xprs_encode(&p, ask, sizeof ask);
    if (an <= 0) return;
    an = sign_wire(ask, an, sizeof ask);
    if (xprsrns_send_to(arch, ask, an)) s_miss.asked++;
    ESP_LOGI(TAG, "miss: asked %s where %s can be written to", arch,
             s_miss.call);
}

/*
 * A group a visitor reads on this station's page is fetched from those who
 * hold it (2026-12-10), as the app does for a group it opens and the Dart
 * station does for its page (WebChatApi.onGroupRead): the page reads only
 * what this station keeps, and a group heard nowhere near it stayed empty
 * here however many archivers held it.
 *
 * The page asks every few seconds, so a group is acted on at most once in
 * ten minutes; each time the next holder in the list is asked, so a holder
 * that has nothing does not stand in for all of them. The ask is a month
 * of the group (the app's window for a group opened the first time): its
 * members' identities, the acts that make its roster, its words and likes.
 * The replay comes in as heard traffic and is kept like any. The httpd task
 * parks it; idx_task signs and sends it, as with the miss path above.
 */
#define GW_SEEN       4
#define GW_AGAIN_S    600
#define GW_WINDOW_SEC (30u * 24u * 3600u)

static struct {
    char group[17];
    uint8_t turn;              /* which holder in the list to ask */
    char to[XPRS_CALL_LEN];    /* a continuation: this peer, ... */
    char until[24];            /* ... older than this (its 206's until:) */
    uint32_t not_before_s;     /* a next page waits for this (uptime) */
    char busy[XPRS_CALL_LEN];  /* said 429 last time: another holder first */
    volatile bool pending;
} s_gw;

/* A page every 25 s: a board writing a burst while its page reads the
 * store drops what arrives meanwhile, the C3 most (it holds the store for
 * seconds per read). Eight pages take three minutes. */
#define GW_PAGE_GAP_S 25

/* The group ask out now: a 206 to it is followed (25.2.1), a page at a
 * time, at most GW_PAGES pages. */
#define GW_PAGES 8
static struct {
    char id[XPRS_ID_LEN];
    char group[17];
    uint8_t pages;
} s_gw_ask;

/* What the group fetch did, for /api/xprs/peers: the log ring turns over
 * in seconds on a busy LAN. */
static struct {
    uint32_t asks, busy, unasked, done, lost;
    char group[17], to[XPRS_CALL_LEN];
    int last_code;
    uint32_t at_s;
} s_gw_stat;

static struct {
    char group[17];
    uint32_t at_s;             /* last read that asked (uptime) */
    uint32_t again_s;          /* not asked again before this (uptime) */
    char until[24];            /* the pages stopped here: go on from it */
    char busy[XPRS_CALL_LEN];  /* the holder that last said 429 */
    uint32_t since;            /* this sweep's floor (epoch); 0 = none yet */
    bool full;                 /* a sweep reached its floor: only newer next */
    uint8_t turn;
} s_gw_seen[GW_SEEN];

static void api_group_read(const char *group)
{
    if (!group || !group[0] || s_gw.pending) return;
    const uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
    /* One group ask at a time: a holder serves one replay per asker, and
     * the answer is matched to the ask out now, so a second group's ask
     * would orphan the first one's pages. Two minutes, then it is given
     * up (a holder that never answers holds nothing back for long). */
    if (s_gw_ask.id[0] && now_s - s_gw_stat.at_s < 120 &&
        strcmp(s_gw_ask.group, group) != 0)
        return;
    /* An ask two minutes unanswered is lost (its answer may have gone a
     * way this board does not hear): the group may be asked again now,
     * from where its pages got to. */
    if (s_gw_ask.id[0] && now_s - s_gw_stat.at_s >= 120) {
        for (int i = 0; i < GW_SEEN; i++)
            if (strcmp(s_gw_seen[i].group, s_gw_ask.group) == 0)
                s_gw_seen[i].again_s = now_s;
        s_gw_ask.id[0] = 0;
        s_gw_stat.lost++;
    }
    int slot = -1, oldest = 0;
    for (int i = 0; i < GW_SEEN; i++) {
        if (s_gw_seen[i].group[0] && strcmp(s_gw_seen[i].group, group) == 0) {
            slot = i;
            break;
        }
        if (s_gw_seen[i].at_s < s_gw_seen[oldest].at_s) oldest = i;
    }
    if (slot >= 0) {
        if (now_s < s_gw_seen[slot].again_s) return;
        s_gw_seen[slot].turn++;
    } else {
        slot = oldest;
        snprintf(s_gw_seen[slot].group, sizeof s_gw_seen[0].group, "%s", group);
        s_gw_seen[slot].turn = 0;
        s_gw_seen[slot].until[0] = 0;
        s_gw_seen[slot].busy[0] = 0;
        s_gw_seen[slot].since = 0;
        s_gw_seen[slot].full = false;
    }
    s_gw_seen[slot].at_s = now_s;
    s_gw_seen[slot].again_s = now_s + GW_AGAIN_S;
    snprintf(s_gw.group, sizeof s_gw.group, "%s", group);
    s_gw.turn = s_gw_seen[slot].turn;
    s_gw.to[0] = 0;
    s_gw.not_before_s = 0;
    snprintf(s_gw.until, sizeof s_gw.until, "%s", s_gw_seen[slot].until);
    snprintf(s_gw.busy, sizeof s_gw.busy, "%s", s_gw_seen[slot].busy);
    s_gw_ask.pages = 0;
    s_gw.pending = true;
}

static void gw_unasked(const char *group);

/* A t:result to us: if it answers the group ask with a 206, the next page
 * is parked for idx_task. True when it was ours (the catch-up leaves it). */
static bool gw_result(const xprs_t *sp, const char *rfrom)
{
    char rr[XPRS_ID_LEN], code[8], until[24];
    if (!s_gw_ask.id[0] || !xprs_get_str(sp, "r", rr, sizeof rr) ||
        strcmp(rr, s_gw_ask.id) != 0)
        return false;
    if (!xprs_get_str(sp, "code", code, sizeof code)) return true;
    const int c = atoi(code);
    s_gw_stat.last_code = c;
    if (c == 202) return true;
    s_gw_ask.id[0] = 0;
    for (int i = 0; c != 429 && i < GW_SEEN; i++)   /* it answers again */
        if (strcasecmp(s_gw_seen[i].busy, rfrom) == 0) s_gw_seen[i].busy[0] = 0;
    if (c == 429) {
        s_gw_stat.busy++;
        /* One replay per asker at a time (the catch-up's may be running
         * there): asked again at a read a minute on, another holder
         * first. */
        for (int i = 0; i < GW_SEEN; i++)
            if (strcmp(s_gw_seen[i].group, s_gw_ask.group) == 0)
                snprintf(s_gw_seen[i].busy, sizeof s_gw_seen[0].busy, "%s", rfrom);
        gw_unasked(s_gw_ask.group);
        return true;
    }
    if (c == 206 && xprs_get_str(sp, "until", until, sizeof until) &&
        s_gw_ask.pages < GW_PAGES && !s_gw.pending) {
        snprintf(s_gw.group, sizeof s_gw.group, "%s", s_gw_ask.group);
        snprintf(s_gw.to, sizeof s_gw.to, "%s", rfrom);
        snprintf(s_gw.until, sizeof s_gw.until, "%s", until);
        for (int i = 0; i < GW_SEEN; i++)      /* progress, if a page is lost */
            if (strcmp(s_gw_seen[i].group, s_gw_ask.group) == 0)
                snprintf(s_gw_seen[i].until, sizeof s_gw_seen[0].until, "%s", until);
        s_gw.not_before_s = (uint32_t)(esp_timer_get_time() / 1000000) + GW_PAGE_GAP_S;
        s_gw.pending = true;
    } else {
        /* Stopped at the page limit with more held: the next round goes
         * on from here, not from the newest again. Any other end: done. */
        const bool more = c == 206 &&
                          xprs_get_str(sp, "until", until, sizeof until);
        for (int i = 0; i < GW_SEEN; i++)
            if (strcmp(s_gw_seen[i].group, s_gw_ask.group) == 0) {
                snprintf(s_gw_seen[i].until, sizeof s_gw_seen[0].until, "%s",
                         more ? until : "");
                if (!more) {                /* the sweep reached its floor */
                    s_gw_seen[i].full = true;
                    s_gw_seen[i].since = 0;
                }
            }
        s_gw_stat.done++;
    }
    return true;
}

/* Adds [call] to the comma list [out] unless it is us or already there. */
static void gw_add(char *out, size_t cap, const char *call, int len)
{
    char one[XPRS_CALL_LEN];
    if (len <= 0 || len >= (int)sizeof one) return;
    memcpy(one, call, (size_t)len);
    one[len] = 0;
    if (same_base(one, s_call)) return;
    for (const char *q = out; *q; ) {
        const char *c = q;
        while (*q && *q != ',') q++;
        if ((int)(q - c) == len && strncasecmp(c, one, (size_t)len) == 0) return;
        if (*q) q++;
    }
    size_t n = strlen(out);
    if (n + (size_t)len + 2 > cap) return;
    snprintf(out + n, cap - n, "%s%s", n ? "," : "", one);
}

/* Sends [ask] to [call] the way the catch-up reaches it: addressed on
 * Reticulum when it can be, else on the lane it was heard on. */
static const char *gw_send(const char *call, const char *ask, int an)
{
    if (xprsrns_can_address(call) && xprsrns_send_to(call, ask, an)) return "rns";
    cu_peer_t *r = cu_find(call, false);
    if (!r || !r->bearer[0]) return NULL;
    if (strcmp(r->bearer, "espnow") == 0) { xprsnow_send(ask, an); return "espnow"; }
    if (strcmp(r->bearer, "lan") == 0)    { xprslan_send(ask, an); return "lan"; }
    return NULL;
}

/* Nobody could be asked for [group] (just booted: no archiver met yet).
 * That read does not count against the ten minutes: the next read a minute
 * on tries again. */
static void gw_unasked(const char *group)
{
    const uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
    s_gw_stat.unasked++;
    for (int i = 0; i < GW_SEEN; i++)
        if (strcmp(s_gw_seen[i].group, group) == 0)
            s_gw_seen[i].again_s = now_s + 60;
}

/* The newest ts: (epoch) among the records it is shown, for the sweep's
 * floor. The last stored is not the newest said: a replay stores old ones
 * last. */
static bool gw_newest_cb(const xprsidx_rec_t *rec, void *ctx)
{
    if (rec->ts > *(uint32_t *)ctx) *(uint32_t *)ctx = rec->ts;
    return true;
}

static void gw_pump(void)
{
    if (!s_gw.pending) return;
    if ((uint32_t)(esp_timer_get_time() / 1000000) < s_gw.not_before_s) return;
    char group[17], cont_to[XPRS_CALL_LEN], until[24], busy[XPRS_CALL_LEN];
    snprintf(group, sizeof group, "%s", s_gw.group);
    snprintf(busy, sizeof busy, "%s", s_gw.busy);
    snprintf(cont_to, sizeof cont_to, "%s", s_gw.to);
    snprintf(until, sizeof until, "%s", s_gw.until);
    const uint8_t turn = s_gw.turn;
    s_gw.pending = false;
    const uint32_t now = xst_epoch_now();
    if (!now || !s_call[0]) { gw_unasked(group); return; }

    /* Who may hold it: those the gossip heard carry it (12.9), the
     * archivers the operator named, then the archivers met here. A peer
     * whose catch-up page is arriving is left alone: a second ask from us
     * would end that replay at the peer (architecture.md, "Two askers,
     * one gate"). */
    char list[96] = "";
    char goss[48] = "";
    if (goss_try(group, s_call, goss, sizeof goss) > 0)
        for (char *t = strtok(goss, ","); t; t = strtok(NULL, ","))
            gw_add(list, sizeof list, t, (int)strlen(t));
    const char *named = xcfg_get("archivers", "");
    if (!named[0]) named = xcfg_get("supers", "");
    for (const char *q = named; *q; ) {
        while (*q == ',' || *q == ' ') q++;
        const char *c = q;
        while (*q && *q != ',' && *q != ' ') q++;
        gw_add(list, sizeof list, c, (int)(q - c));
    }
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < CU_PEERS; i++) {
            cu_peer_t *r = &s_cu_peers[i];
            if (r->used && r->deep == (pass == 0))
                gw_add(list, sizeof list, r->call, (int)strlen(r->call));
        }
    char cand[8][XPRS_CALL_LEN];
    int n = 0;
    if (cont_to[0]) {                  /* the next page, from the same peer */
        snprintf(cand[n++], XPRS_CALL_LEN, "%s", cont_to);
        list[0] = 0;
    }
    for (char *t = strtok(list, ","); t && n < 8; t = strtok(NULL, ",")) {
        cu_peer_t *r = cu_find(t, false);
        if (r && r->await) continue;
        snprintf(cand[n++], XPRS_CALL_LEN, "%s", t);
    }
    if (!n) {
        gw_unasked(group);
        return;
    }
    /* The holder that was busy goes last, if anybody else may hold it. */
    for (int i = 0; busy[0] && n > 1 && i < n - 1; i++)
        if (strcasecmp(cand[i], busy) == 0) {
            char b[XPRS_CALL_LEN];
            memcpy(b, cand[i], sizeof b);
            memmove(cand[i], cand[i + 1], (size_t)(n - 1 - i) * sizeof cand[0]);
            memcpy(cand[n - 1], b, sizeof b);
            break;
        }

    /* The sweep's floor, the same for every page of it: the whole window
     * the first time, then only what is newer than the newest message held
     * (a minute of slack for clocks). Asking the window again replays
     * what is held, and the index knows a repeat only while its id is in
     * the recent ring: a T-Deck kept LISBOA's messages up to five times. */
    int sl = -1;
    for (int i = 0; i < GW_SEEN; i++)
        if (strcmp(s_gw_seen[i].group, group) == 0) sl = i;
    uint32_t floor_s = now - GW_WINDOW_SEC;
    if (sl >= 0 && s_gw_seen[sl].since && until[0]) {
        floor_s = s_gw_seen[sl].since;
    } else if (sl >= 0 && s_gw_seen[sl].full && s_index) {
        uint32_t held = 0;
        xprsidx_query_t nq = {
            .type = -1,
            .types = xprsidx_type_mask("message"),
            .only = group,
            .limit = 64,
            .newest_first = true,
            .trusted = true,
        };
        xprsindex_query(s_index, &nq, gw_newest_cb, &held);
        if (held > 60 && held - 60 > floor_s) floor_s = held - 60;
    }
    if (sl >= 0) s_gw_seen[sl].since = floor_s;

    char since[24], ts[24];
    struct tm tmv;
    time_t t0 = (time_t)floor_s;
    gmtime_r(&t0, &tmv);
    strftime(since, sizeof since, "%Y-%m-%d_%H:%M:%S", &tmv);
    time_t t1 = (time_t)now;
    gmtime_r(&t1, &tmv);
    strftime(ts, sizeof ts, "%Y-%m-%d_%H:%M:%S", &tmv);
    for (int k = 0; k < n; k++) {
        const char *to = cand[((busy[0] && n > 1 ? 0 : turn) + k) % n];
        char ask[XPRSIDX_WIRE_MAX + 1];
        xprs_t p;
        xprs_init(&p);
        xprs_put(&p, "t", "command");
        xprs_put(&p, "f", s_call);
        xprs_put(&p, "d", to);
        xprs_put(&p, "ts", ts);
        xprs_put(&p, "cmd", "history");
        xprs_put(&p, "kind", "identity,moderate,message,reaction");
        xprs_put(&p, "only", group);
        xprs_put(&p, "since", since);
        if (until[0]) xprs_put(&p, "until", until);
        int an = xprs_encode(&p, ask, sizeof ask);
        if (an <= 0) return;
        an = sign_wire(ask, an, sizeof ask);
        const char *lane = gw_send(to, ask, an);
        if (lane) {
            if (xprs_parse(ask, an, &p)) xprs_id(&p, s_gw_ask.id);
            snprintf(s_gw_ask.group, sizeof s_gw_ask.group, "%s", group);
            s_gw_ask.pages++;
            s_gw_stat.asks++;
            s_gw_stat.last_code = 0;
            s_gw_stat.at_s = (uint32_t)(esp_timer_get_time() / 1000000);
            snprintf(s_gw_stat.group, sizeof s_gw_stat.group, "%s", group);
            snprintf(s_gw_stat.to, sizeof s_gw_stat.to, "%s", to);
            ESP_LOGI(TAG, "group %s: asked %s on %s", group, to, lane);
            return;
        }
    }
    gw_unasked(group);
}

/* Sends one wire on the bearer an ask arrived on; announcements go on both. */
static void idx_air(const char *bearer, const char *wire, int len)
{
    /* One line per replayed packet: a replay that airs nothing is the
     * failure mode that costs a day, and a page is at most a handful. */
    ESP_LOGI(TAG, "replay on %s: %.*s", bearer, len > 70 ? 70 : len, wire);
    if (strcmp(bearer, "espnow") == 0)    xprsnow_send(wire, len);
    else if (strcmp(bearer, "lora") == 0) xprslora_send(wire, len);
    else if (strcmp(bearer, "ble") == 0)  xprsble_send(wire, len);
    else if (strcmp(bearer, "rns") == 0) {
        /* Answer the way we were asked, and prefer the lane that crosses.
         *
         * A reply carries `d:` -- it is for the one station that asked -- and
         * on Reticulum the broadcast lane is an ANNOUNCE, which the public
         * hubs do not cross-forward between their own clients. So a reply
         * aired that way reached whoever shared our uplink and nobody else,
         * which is the same as not answering. Addressed first; the broadcast
         * remains the fallback for a peer we have never heard announce, where
         * it is still better than silence. */
        xprs_t rp;
        char to[16] = "";
        if (xprs_parse(wire, len, &rp)) xprs_get_str(&rp, "d", to, sizeof to);
        if (to[0] && !xprsrns_can_address(to)) miss_note(to);
        if (!to[0] || !xprsrns_send_to(to, wire, len)) xprsrns_send(wire, len);
    }
    else {
        xprslan_send(wire, len);
        /* And straight to the station it answers, when that station spoke
         * from an address we know: see lan_peer_note(). */
        uint32_t ip = lan_peer_of(wire, len);
        if (ip) xprslan_unicast(ip, wire, len);
    }
}

/* The ESP-NOW counters the alive line prints, for cmd:zdiag. */
static void app_stats(uint32_t out[8])
{
    uint32_t rx = 0, tx = 0, cancel = 0, drop = 0, issued = 0, done = 0, fail = 0;
    xprsnow_stats(&rx, &tx, &cancel, &drop);
    xprsnow_tx_stats(&issued, &done, &fail);
    out[0] = rx; out[1] = tx; out[2] = cancel; out[3] = drop;
    out[4] = issued; out[5] = done; out[6] = fail;
    out[7] = (uint32_t)xprsnow_peer_count(600);
}

static void idx_result_m(const char *bearer, const char *to,
                         const char *cmdid, int code, const char *m);

static void idx_result(const char *bearer, const char *to, const char *cmdid,
                       int code)
{
    idx_result_m(bearer, to, cmdid, code, NULL);
}

/* As idx_result, with an optional m: tail -- the 404's `m:try <peers>`
 * redirect of 36.9: a miss is not a dead end when gossip knows who has
 * what was asked for. */
static void idx_result_m(const char *bearer, const char *to,
                         const char *cmdid, int code, const char *m)
{
    char w[XPRSIDX_WIRE_MAX + 1], ts[24] = "", cs[12];
    time_t t = time(NULL);
    if (t > 1700000000) {              /* clock synced: say when */
        struct tm tm;
        gmtime_r(&t, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%d_%H:%M:%S", &tm);
    }
    snprintf(cs, sizeof cs, "%d", code);
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "result");
    xprs_put(&p, "f", s_call);
    xprs_put(&p, "d", to);
    xprs_put(&p, "ts", ts);
    xprs_put(&p, "r", cmdid);
    xprs_put(&p, "code", cs);
    xprs_put(&p, "relay", xauth_back(cmdid));
    int n = xprs_encode(&p, w, sizeof w);
    if (n <= 0) return;
    if (m && m[0]) {
        /* The tail when it fits; the code alone when it does not. */
        xprs_put(&p, "m", m);
        int nm = xprs_encode(&p, w, sizeof w);
        if (nm > 0) n = nm;
        else { p.n--; n = xprs_encode(&p, w, sizeof w); }
    }
    n = sign_wire(w, n, sizeof w);
    reply_air(bearer, to, w, n);
}

/* Where a directed answer goes (XPRS.md 12.0): the bearer the ask arrived
 * on is "a sound default, not a constraint", and the station answers on
 * every bearer when it cannot tell which path reaches the asker.
 *
 * Measured at home, 2026-10-25: a phone asked this T-Deck for the rooms'
 * history over Bluetooth; the C3 beside it relayed the ask over ESP-NOW and
 * that copy arrived FIRST, so the twelve-packet replay and every result code
 * went out on ESP-NOW, a radio no phone has, and the phone heard silence
 * while its Bluetooth copies of the same ask were dropped as repeats. So:
 * the arrival bearer, plus the local bearer this station last heard the
 * ASKER itself on (the device table, in range), and when the asker is not
 * in the table at all, every local bearer. LoRa and Reticulum keep their
 * own lane -- airtime there is dear and a Reticulum answer is addressed.
 * Duplicates dedup on the section 5 identifier. idx_task only. */
#define REPLY_LANES 3
static bool same_base_call(const char *a, const char *b)
{
    while (*a && *a != '-' && *b && *b != '-') {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return false;
        a++; b++;
    }
    return (!*a || *a == '-') && (!*b || *b == '-');
}

static int reply_lanes(const char *ask_bearer, const char *asker,
                       char out[REPLY_LANES][7])
{
    int n = 0;
    snprintf(out[n++], 7, "%s", ask_bearer ? ask_bearer : "ble");
    if (bearer_reach(ask_bearer) != XPRS_REACH_LOCAL) return n;
    static xst_dev_t devs[XST_SEEN_MAX];
    const char *heard_on = NULL;
    int nd = xst_devices(devs, XST_SEEN_MAX, 600);
    for (int i = 0; i < nd; i++)
        if (asker && same_base_call(devs[i].call, asker)) { heard_on = devs[i].bearer; break; }
    if (heard_on && bearer_reach(heard_on) == XPRS_REACH_LOCAL) {
        if (strcmp(heard_on, out[0]) != 0) snprintf(out[n++], 7, "%s", heard_on);
        return n;
    }
    static const char *const k_local[] = { "ble", "espnow", "lan" };
    for (int i = 0; i < 3 && n < REPLY_LANES; i++)
        if (strcmp(k_local[i], out[0]) != 0) snprintf(out[n++], 7, "%s", k_local[i]);
    return n;
}

static void reply_air(const char *ask_bearer, const char *asker,
                      const char *wire, int len)
{
    char lanes[REPLY_LANES][7];
    int n = reply_lanes(ask_bearer, asker, lanes);
    for (int i = 0; i < n; i++) idx_air(lanes[i], wire, len);
}

/* Does this station run at always-on scale (XPRS.md 12.9.4, 36.9.4)?
 *
 * Nothing here reaches the air. This used to gate the word `super` in
 * `serve:`, which section 13's vocabulary does not contain: a claim only this
 * project could make and only this project could read. What it gates now is
 * what it should always have gated -- the LOCAL budgets this station spends
 * on other people: how many replays it queues, how many asks an hour it will
 * answer, how much gossip it keeps. A peer works out for itself whether this
 * station is worth leaning on, from the `count:` and `uptime:` already on
 * every beacon.
 *
 * The config key is therefore permission to SPEND, and 36.9.4's warning
 * survives it: a station that cannot back the depth should not behave as
 * though it could, "because every humble node that believes it will route its
 * asks nowhere". What is checkable is DEEP: "a spool measured in RECORDS, not
 * in whatever the board's flash happened to have spare." This board's archive
 * is internal flash -- about 28k records -- so it declines, and says so once
 * rather than every ten minutes.
 *
 * Reach still gets a warning of its own: a deep station whose only lanes are
 * ESP-NOW and the LAN is an archiver for the room it is standing in, which is
 * worth being, and is not what 36.12.2 leans on. The remaining commitments --
 * budgeted, concurrent, complete, awake -- are properties of the code, and are
 * what the rest of this file has to earn.
 */
#define ALWAYS_ON_MIN_BYTES  (64u * 1024u * 1024u)   /* ~200k records */
static uint64_t s_idx_budget;

static xprsidx_t *idx_open(void);

/* The most the archive may be given on this volume: four fifths of it, as
 * xprsindex_budget says, and never past its ceiling. What an owner's limit
 * (cmd:zstore zd:limit=) is checked against. */
static uint64_t idx_budget_max(void)
{
    uint64_t m = xprsindex_budget("/idx", UINT64_MAX, false);
    if (m == UINT64_MAX) return 0;                   /* the volume is not there */
    return m < XPRSIDX_BUDGET_MAX ? m : XPRSIDX_BUDGET_MAX;
}

/* The archive's budget: what the board and the volume give it
 * (xprsindex_budget), or the owner's own limit when one is set: `index_kb`,
 * in KB, which cmd:zstore zd:limit= writes and `cfg set index_kb` too. */
static uint64_t idx_budget_now(void)
{
    uint64_t b = xprsindex_budget("/idx", s_idx_base,
                                  xcfg_get_bool("index_always_on",
                                      xcfg_get_bool("index_super", false)));
    uint64_t kb = strtoull(xcfg_get("index_kb", ""), NULL, 10);
    if (kb) {
        uint64_t max = idx_budget_max();
        b = kb * 1024u;
        if (max && b > max) b = max;
    }
    return b;
}

/* Mine, for the archive (xprsindex_set_mine): this station and its owners.
 * RAM only -- the allow-list is the config cache. */
static bool idx_is_ours(const char *from)
{
    return is_self(from) || xauth_is_owner(from);
}

/* ── The owner's station API, this board's half (docs/station-api.md) ────
 * xprs_diag answers zcaps and znet and pages everything; what only this
 * file knows -- the web port, the store, the restart -- is here. */

static void zapi_net_more(xz_t *z)
{
    /* The page and the API, on the one httpd (xprs_api.c). Reticulum is
     * dialled out to a hub, never listened for, so there is no rns port. */
    if (xprs_api_httpd()) {
        xz_item(z, "port");
        xz_part(z, "web");
        xz_num(z, 80);
        xz_close(z);
    }
}

/* cmd:zchan for this station itself (update-carriers.md 2.3): the owner
 * leases the LoRa radio to the `xprs` transfer channel for a transfer that
 * passes through here -- a relay on a named route (XPRS.md 13.2.2) between
 * the sender and a target that was leased the same way. Live, nothing
 * written: back to the channel it was on at until:, after ten minutes with
 * no route naming this station, or at any restart, whichever comes first.
 * The deadline is local and taken at the move, so a station with no clock
 * still comes home; until: can only shorten it. */
#define LEASE_MAX_MS  (2u * 3600u * 1000u)
#define LEASE_IDLE_MS (10u * 60u * 1000u)
static struct {
    volatile bool on, due;
    xprslora_mode_t home;
    uint32_t move_at_ms, since_ms, end_ms;
} s_lease;

static int zapi_chan(const char *lora, uint32_t until_s, bool act, char *m, int mcap)
{
    if (!s_board->lora) { snprintf(m, mcap, "no LoRa here"); return 409; }
    if (strcmp(lora, "xprs") != 0) { snprintf(m, mcap, "lora:xprs is the only lease"); return 400; }
    if (carry_active()) { snprintf(m, mcap, "carrying: the carrier moves itself"); return 409; }
    uint32_t now = now_ms();
    if (!act) {
        snprintf(m, mcap, "%s", s_lease.on || s_lease.due ? "leased to xprs" : "on its own channel");
        return 200;
    }
    uint32_t len_ms = LEASE_MAX_MS;
    uint32_t ep = xst_epoch_now();
    if (until_s && ep) {
        if (until_s <= ep) { snprintf(m, mcap, "until: has passed"); return 400; }
        uint64_t ask = (uint64_t)(until_s - ep) * 1000u;
        if (ask < len_ms) len_ms = (uint32_t)ask;
    }
    if (!s_lease.on && !s_lease.due && xprslora_mode() == XPRSLORA_MODE_XPRS) {
        snprintf(m, mcap, "already on xprs by configuration");
        return 200;
    }
    s_lease.since_ms = now;
    s_lease.end_ms = now + len_ms;
    if (!s_lease.on) {
        /* After the answer has left on the channel it was asked on. */
        s_lease.move_at_ms = now + 3000;
        s_lease.due = true;
    }
    snprintf(m, mcap, "on xprs for %lu min", (unsigned long)(len_ms / 60000u));
    return 200;
}

static void lease_tick(void)
{
    uint32_t now = now_ms();
    if (s_lease.due && (int32_t)(now - s_lease.move_at_ms) >= 0) {
        s_lease.due = false;
        s_lease.home = xprslora_mode();
        if (xprslora_set_mode(XPRSLORA_MODE_XPRS) == ESP_OK) {
            s_lease.on = true;
            ESP_LOGW(TAG, "LoRa leased to xprs for %lu s (cmd:zchan)",
                     (unsigned long)((s_lease.end_ms - now) / 1000u));
        } else {
            ESP_LOGW(TAG, "cmd:zchan: the radio would not move to xprs");
        }
    }
    if (!s_lease.on) return;
    uint32_t last = xb_named_relay_ms();
    uint32_t busy = last && (int32_t)(last - s_lease.since_ms) > 0 ? last : s_lease.since_ms;
    const char *why = (int32_t)(now - s_lease.end_ms) >= 0 ? "the lease ran out"
                    : now - busy >= LEASE_IDLE_MS            ? "ten minutes without a route through here"
                    : NULL;
    if (!why) return;
    s_lease.on = false;
    xprslora_set_mode(s_lease.home);
    ESP_LOGW(TAG, "LoRa back to %s: %s", xprslora_mode_name(s_lease.home), why);
}

static void zapi_restart(void)
{
    /* The path cmd:set's new key takes: the 202 gets four seconds to leave. */
    s_rekey_at_ms = now_ms() + 4000;
    s_restart_why = "cmd:zrestart";
    s_rekey_reboot = true;
}

/* cmd:zbearers (xdiag_cfg_t.zbearers): the owner's usage profile, which
 * bearers this station keeps on. Reported for every one it has; switched
 * for the ones that take a switch: Bluetooth (from the next start, where
 * the controller is brought up), ESP-NOW, WiFi and its own hotspot (at
 * once). LoRa's mode stays a cmd:set lora: (14.8). Never cuts the bearer
 * the ask came on without force=1: the owner would lose the station. */
static int zapi_bearers(const char *zd, const char *bearer, xz_t *z, char *m, int mcap)
{
    static const char *const known[] = { "ble", "espnow", "wifi", "ap", "force", NULL };
    char bad[24], v[8];
    if (xz_unknown(zd, known, bad, sizeof bad)) {
        snprintf(m, (size_t)mcap, "unknown %s", bad);
        return 400;
    }
    const char *keys[4] = { "ble", "espnow", "wifi", "ap" };
    int want[4] = { -1, -1, -1, -1 };
    for (int i = 0; i < 4; i++) {
        if (!xz_get(zd, keys[i], v, sizeof v)) continue;
        if (strcmp(v, "on") && strcmp(v, "off")) {
            snprintf(m, (size_t)mcap, "%s=on|off", keys[i]);
            return 400;
        }
        want[i] = !strcmp(v, "on");
    }
    if (want[0] >= 0 && !s_board->ble) {
        snprintf(m, (size_t)mcap, "no Bluetooth on this station");
        return 501;
    }
    bool force = xz_get(zd, "force", v, sizeof v) && !strcmp(v, "1");
    const char *b = bearer ? bearer : "";
    bool cuts = (want[0] == 0 && !strcmp(b, "ble")) ||
                (want[1] == 0 && !strcmp(b, "espnow")) ||
                ((want[2] == 0 || want[3] == 0) && (!strcmp(b, "lan") || !strcmp(b, "rns")));
    if (cuts && !force) {
        snprintf(m, (size_t)mcap, "that is the bearer this ask came on: force=1");
        return 409;
    }
    if (want[0] >= 0) xcfg_set_bool("ble_on", want[0] == 1);
    if (want[1] >= 0) xcfg_set_bool("espnow_on", want[1] == 1);
    if (want[2] == 0) {
        xcfg_set_bool("wifi_on", false);
        s_wjoin.active = false;
        esp_wifi_disconnect();
    } else if (want[2] == 1 && !xcfg_get_bool("wifi_on", true)) {
        xcfg_set_bool("wifi_on", true);
        esp_wifi_connect();
    }
    if (want[3] >= 0) s_ap_want = want[3];

    if (s_board->ble) {
        /* What it is set to, and /restart when the radio is not that yet:
         * Bluetooth is brought up at start only. */
        bool on = xcfg_get_bool("ble_on", true);
        xz_item(z, "ble");
        xz_part(z, on ? "on" : "off");
        if (on != s_ble_started) xz_part(z, "restart");
        xz_close(z);
    }
    xz_put(z, "espnow", xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON) ? "on" : "off");
    xz_put(z, "wifi", xcfg_get_bool("wifi_on", true) ? "on" : "off");
    xz_put(z, "ap", (s_ap_want >= 0 ? s_ap_want == 1 : xcfg_get_bool("ap_on", true)) ? "on" : "off");
    if (s_board->lora) xz_put(z, "lora", xprslora_mode_name(xprslora_mode()));
    xz_put(z, "rns", xprsrns_is_up() ? "up" : "down");
    return 200;
}

static void zapi_vol(xz_t *z, const char *name, const char *mount)
{
    uint64_t total = 0, freeb = 0;
    if (esp_vfs_fat_info(mount, &total, &freeb) != ESP_OK || !total) return;
    xz_item(z, "vol");
    xz_part(z, name);
    xz_num(z, total);
    xz_num(z, freeb);
    xz_close(z);
}

static void zapi_rows(xz_t *z, const char *name, uint32_t n, uint64_t b)
{
    xz_item(z, name);
    xz_num(z, n);
    xz_num(z, b);
    xz_close(z);
}

/* MB as an owner reads it: whole above ten, one decimal below (a C3's
 * whole volume is 0.8 MB). */
static void zapi_mb(char *out, size_t cap, uint64_t bytes)
{
    uint64_t tenths = bytes * 10u / (1024u * 1024u);
    if (tenths >= 100) snprintf(out, cap, "%llu", (unsigned long long)(tenths / 10));
    else snprintf(out, cap, "%u.%u", (unsigned)(tenths / 10), (unsigned)(tenths % 10));
}

/* MB rounded up to the tenth, for "at least". */
static void zapi_mb_up(char *out, size_t cap, uint64_t bytes)
{
    zapi_mb(out, cap, bytes + (1024u * 1024u) / 10u - 1u);
}

/* cmd:zstore (xdiag_cfg_t.zstore). Runs on idx_task, the store's owner.
 * Answers from the store's running count of its kinds (xprsindex_kinds):
 * one frame, at once -- except in the first minutes after a boot whose
 * count was not saved, when it says 202 and answers when counted. */
static int zapi_store(const char *zd, int step, xz_t *z, char *m, int mcap)
{
    static bool clearing;
    static uint64_t limit_bytes;       /* a limit waiting for the count */
    xprsidx_t *st = s_idx_none ? NULL : s_index;
    if (step == 0) {
        char v[16], c[16];
        bool want_limit = xz_get(zd, "limit", v, sizeof v);
        bool want_clear = xz_get(zd, "clear", c, sizeof c);   /* "others": xprs_diag checked */
        clearing = false;
        limit_bytes = 0;
        if (xz_get(zd, "repair", c, sizeof c)) {             /* "1": xprs_diag checked */
            /* The boot's own repair (idx_rescue_and_format): the mail held
             * here is kept, the rest of the archive and the log go. For an
             * owner whose station says its volume is damaged
             * (docs/station-api.md 4) when the station's checks did not. */
            if (!s_idx_own_flash) {
                snprintf(m, mcap, "only its own flash is repaired");
                return 501;
            }
            s_idx_repair_at_ms = now_ms() + 4000u;
            if (!s_idx_repair_at_ms) s_idx_repair_at_ms = 1;
            snprintf(m, mcap, "restarting to repair its storage");
            ESP_LOGW(TAG, "cmd:zstore: repair asked; restarting to format /idx");
            return 202;
        }
        if ((want_limit || want_clear) && !st) {
            snprintf(m, mcap, "the archive is off here");
            return 501;
        }
        if (want_limit) {
            char *end = NULL;
            double mb = strtod(v, &end);
            uint64_t max = idx_budget_max();
            if (!v[0] || !end || *end || !(mb > 0)) {
                snprintf(m, mcap, "limit is in MB, more than 0");
                return 400;
            }
            limit_bytes = (uint64_t)(mb * 1024.0 * 1024.0);
            if (!max || limit_bytes > max) {
                char mx[16];
                zapi_mb(mx, sizeof mx, max);
                snprintf(m, mcap, "at most %s MB", mx);
                return 400;
            }
        }
        if (want_clear) {
            /* Taken, said at once; the work starts on the next tick. */
            clearing = true;
            return 202;
        }
    }
    if (clearing && step == 1) {
        if (xprsindex_clear_others(st))       /* false: one already running */
            idx_note_format("an owner cleared other people's records (zd:clear)", 0);
        ESP_LOGW(TAG, "cmd:zstore: clearing other people's records");
        return 202;
    }
    if (clearing && xprsindex_clearing(st)) return 202;

    xprsidx_tally_t k;
    if (st && !xprsindex_kinds(st, &k)) return 202;   /* first count since boot */

    if (limit_bytes) {
        /*
         * A lower limit is met by eviction, which may let other people's
         * held mail go when the store is still over (class 2, 36.11). That
         * mail is what a message left with this station is (app
         * store-and-forward.md 5.5, rule 2: any station keeps other
         * people's mail): so a limit is refused below what the mail and
         * the owners' records need, plus the segment being written, which
         * cannot be retired (an eighth of what the volume can give, as
         * xprsindex_seg_records sizes it).
         */
        uint64_t need = k.mail_b + k.mine_b + idx_budget_max() / 8u;
        uint64_t want = limit_bytes;
        limit_bytes = 0;
        if (want < need) {
            char mn[16];
            zapi_mb_up(mn, sizeof mn, need);
            snprintf(m, mcap, "at least %s MB: the mail held here needs it", mn);
            return 400;
        }
        char kb[24];
        snprintf(kb, sizeof kb, "%llu", (unsigned long long)((want + 1023u) / 1024u));
        xcfg_set("index_kb", kb);
        s_idx_budget = idx_budget_now();
        xprsindex_set_max_bytes(st, s_idx_budget);
        ESP_LOGW(TAG, "cmd:zstore: archive limit now %llu bytes",
                 (unsigned long long)s_idx_budget);
    }

    zapi_vol(z, s_idx_own_flash ? "flash" : "sd", "/idx");
    if (s_idx_own_flash) zapi_vol(z, "sd", "/sdcard");
    if (!st) return 200;
    xz_putn(z, "limit", s_idx_budget);
    zapi_rows(z, "mine", k.mine_n, k.mine_b);
    zapi_rows(z, "others", k.others_n, k.others_b);
    zapi_rows(z, "mail", k.mail_n, k.mail_b);
    xprsidx_stats_t xs;
    xprsindex_stats(st, &xs);
    uint64_t room = s_idx_budget > xs.used_bytes ? s_idx_budget - xs.used_bytes : 0;
    if (xs.total_bytes && xs.free_bytes < room) room = xs.free_bytes;
    xz_putn(z, "fit", room / 400u);
    return 200;
}

void xapp_storage_own_flash(void)
{
    s_idx_own_flash = true;
}

static const esp_vfs_fat_mount_config_t k_card_mc = {
    .format_if_mount_failed = false,        /* never a card: see the header */
    .max_files = CONFIG_SDCARD_MAX_FILES,
    .allocation_unit_size = 16 * 1024,
};

static bool s_card_mounted;   /* /idx is a microSD, not the flash FAT */

static void card_said(const sdmmc_card_t *card, const char *bus)
{
    s_card_mounted = true;
    ESP_LOGI(TAG, "storage: microSD on %s at /idx, %llu MB; the archive is there",
             bus, (unsigned long long)card->csd.capacity * card->csd.sector_size /
                  (1024u * 1024u));
}

esp_err_t xapp_mount_card_sdmmc(int clk, int cmd, int d0)
{
#if SOC_SDMMC_HOST_SUPPORTED && SOC_SDMMC_USE_GPIO_MATRIX
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = clk;
    slot.cmd = cmd;
    slot.d0 = d0;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    sdmmc_card_t *card = NULL;
    esp_err_t err = esp_vfs_fat_sdmmc_mount("/idx", &host, &slot, &k_card_mc, &card);
    if (err == ESP_OK) card_said(card, "SDMMC");
    else ESP_LOGW(TAG, "storage: no usable microSD (%s)", esp_err_to_name(err));
    return err;
#else
    (void)clk; (void)cmd; (void)d0;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/*
 * A card on a bus the board shares (the T-Deck's carries the panel and the
 * SX1262). The bus is set up here if nobody has yet, with the ceiling the
 * radio asks for, because whoever initialises first sets it for everybody;
 * the others accept ESP_ERR_INVALID_STATE, and so does this. The card driver
 * takes the bus per command, like the radio, so the two queue rather than
 * collide.
 */
esp_err_t xapp_mount_card_sdspi(int spi_host, int sclk, int mosi, int miso, int cs)
{
    spi_bus_config_t bus = {
        .mosi_io_num = mosi,
        .miso_io_num = miso,
        .sclk_io_num = sclk,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 32768,
    };
    esp_err_t err = spi_bus_initialize(spi_host, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "storage: SPI bus for the card: %s", esp_err_to_name(err));
        return err;
    }
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = spi_host;
    sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev.host_id = spi_host;
    dev.gpio_cs = cs;
    sdmmc_card_t *card = NULL;
    err = esp_vfs_fat_sdspi_mount("/idx", &host, &dev, &k_card_mc, &card);
    if (err == ESP_OK) card_said(card, "SPI");
    else ESP_LOGW(TAG, "storage: no usable microSD (%s)", esp_err_to_name(err));
    return err;
}

/*
 * The station's own flash, at /idx, is LittleFS (2026-12-10).
 *
 * It was FAT over wear levelling, and FAT is not safe against a reset in the
 * middle of a write: the FAT, a directory entry and the data are separate
 * sectors, and the wear-levelling layer erases before it programs. Every
 * reflash over the cable, power cut and crash that landed in a write could
 * leave clusters no file owns or a directory sector of 0xFF. Measured on a
 * C3 (X3SQS6): three resets during a burst, and the third boot found 756 KB
 * of 792 used with 528 KB in files and formatted the archive (1,536 records
 * down to 23); one before it retired a segment for want of room. On a
 * T-Deck, one reflash in a write took a whole room's posts. LittleFS commits
 * a write or loses it whole, and keeps its own wear levelling.
 *
 * A board still on FAT mounts it as before, once: s_idx_migrate is set, and
 * after the store opens idx_migrate_to_littlefs() keeps the mail (what the
 * FAT repair kept), formats the partition as LittleFS and puts the mail
 * back. The spool and the log are not carried over; a partition cannot hold
 * both file systems, and an over-the-air update cannot add one.
 */
static wl_handle_t s_fat_wl = WL_INVALID_HANDLE;
static bool s_idx_migrate;

/*
 * Why the store was last formatted or emptied (2026-12-14). A C3 (X3SQS6,
 * 2026-12-11) came up with only its mail, the shape every format here
 * leaves, and nothing said which path had done it. Each one now writes a
 * line to /idx/formatted on the volume it emptied: what did it, the
 * firmware, the reset reason of that boot, the uptime and the mail kept.
 * Read back at boot and shown in /api/diag as store.formatted. A store that
 * lost its records with no new line was not emptied by any path of ours.
 */
#define IDX_FMT_NOTE "/idx/formatted"
static char s_fmt_note[128];

static void idx_note_format(const char *why, unsigned long kept)
{
    const esp_app_desc_t *d = esp_app_get_description();
    snprintf(s_fmt_note, sizeof s_fmt_note,
             "%s; fw %s; reset %d; up %lus; mail kept %lu",
             why, d ? d->version : "?", (int)esp_reset_reason(),
             (unsigned long)(esp_timer_get_time() / 1000000ULL), kept);
    FILE *f = fopen(IDX_FMT_NOTE, "w");
    if (f) {
        fputs(s_fmt_note, f);
        fclose(f);
    }
    ESP_LOGW(TAG, "storage: noted: %s%s", s_fmt_note, f ? "" : " (not written)");
}

static void idx_note_load(void)
{
    if (s_fmt_note[0]) return;           /* this boot wrote one already */
    FILE *f = fopen(IDX_FMT_NOTE, "r");
    if (!f) return;
    size_t n = fread(s_fmt_note, 1, sizeof s_fmt_note - 1, f);
    fclose(f);
    s_fmt_note[n] = '\0';
    /* Shown in JSON: keep it to what this file writes. */
    for (size_t i = 0; s_fmt_note[i]; i += 1) {
        unsigned char ch = (unsigned char)s_fmt_note[i];
        if (ch == '"' || ch == '\\' || ch < 0x20) s_fmt_note[i] = ' ';
    }
    ESP_LOGI(TAG, "storage: last emptied: %s", s_fmt_note);
}

esp_err_t xapp_mount_flash(void)
{
    if (xprs_vol_mount_littlefs("/idx", "storage", false) == ESP_OK) {
        xapp_storage_own_flash();
        return ESP_OK;
    }
    const esp_vfs_fat_mount_config_t mc = {
        .max_files = CONFIG_SDCARD_MAX_FILES,
        .format_if_mount_failed = false,
        .allocation_unit_size = 4096,
    };
    if (esp_vfs_fat_spiflash_mount_rw_wl("/idx", "storage", &mc, &s_fat_wl) == ESP_OK) {
        ESP_LOGW(TAG, "storage: still FAT; moving it to LittleFS once the store "
                      "has given up its mail");
        s_idx_migrate = true;
        xapp_storage_own_flash();
        return ESP_OK;
    }
    /* Neither: blank, or past reading. Start it as LittleFS. */
    esp_err_t err = xprs_vol_mount_littlefs("/idx", "storage", true);
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "storage: formatted as LittleFS");
        xapp_storage_own_flash();
        idx_note_format("did not mount, formatted", 0);
    } else {
        ESP_LOGE(TAG, "storage did not mount: %s", esp_err_to_name(err));
    }
    return err;
}

/* What the files under @p dir occupy, in 4 KB clusters (every flash volume
 * here is formatted with them), directories included. An entry claiming more
 * than the volume is a damaged directory sector read as a file, and counts
 * nothing. */

static uint64_t idx_bytes_in_files(const char *dir, uint64_t total, int depth)
{
    uint64_t sum = 4096;
    if (depth > 4) return sum;
    DIR *d = opendir(dir);
    if (!d) { if (errno != ENOENT) s_walk_short = true; return sum; }
    struct dirent *e;
    char path[320];
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat sb;
        if (stat(path, &sb) != 0) { s_walk_short = true; continue; }
        if (S_ISDIR(sb.st_mode)) {
            sum += idx_bytes_in_files(path, total, depth + 1);
        } else if ((uint64_t)sb.st_size <= total) {
            sum += ((uint64_t)sb.st_size + 4095u) / 4096u * 4096u;
        }
    }
    closedir(d);
    return sum;
}

/*
 * /idx is nearly full, and its files account for little of it: the FAT
 * marks clusters used that no file owns. Seen on a T-Deck, 2026-10-12: 2,799
 * of 2,880 clusters taken, 57 of them by the one archive segment left, the
 * rest by nothing, and the archive directory's first sector all 0xFF. The
 * store could create no segment (ENOSPC), and deleting its records would
 * have given back 57 clusters. A power cut between erase and program in the
 * wear-levelling layer leaves this. Only a format gets that space back.
 *
 * The Heltec V3's dead FAT (2026-10-07: every cluster "end of chain") is the
 * same shape with nothing readable left, and is caught by the same test.
 */
static bool idx_volume_damaged(void)
{
    uint64_t total = 0, freeb = 0;
    /* A LittleFS volume is never this: it commits a write or loses it whole. */
    if (xprs_vol_is_littlefs("/idx")) return false;
    if (xprs_vol_info("/idx", &total, &freeb) != ESP_OK || !total) {
        ESP_LOGW(TAG, "storage: /idx gives no size; not checked");
        return false;
    }
    if (freeb >= total / 16u) {
        ESP_LOGI(TAG, "storage: %llu KB of %llu free",
                 (unsigned long long)(freeb / 1024u), (unsigned long long)(total / 1024u));
        return false;
    }
    s_walk_short = false;
    uint64_t files = idx_bytes_in_files("/idx", total, 0);
    uint64_t used = total - freeb;
    /* A directory or file that could not be read does not stop the
     * judgement any more. This is the board's own flash, never a card, and
     * an unreadable entry on it IS the damage: the T-Deck's /idx/xprs had
     * its first sector at 0xFF again (2026-12-10), the walk came back short
     * at every boot and every ten minutes, and the volume stayed full of
     * lost clusters until its partition was erased by hand. What could not
     * be read only makes the files' total smaller, so the test below still
     * asks for a quarter of the volume unaccounted for. */
    if (s_walk_short)
        ESP_LOGE(TAG, "storage: a directory or file under /idx could not be read");
    bool damaged = idx_lost_space(total, freeb, files);
    /* Said every boot: one boot of a C3 (2026-11-14) let a volume through
     * that its next boot formatted, and that boot's numbers were nowhere. */
    ESP_LOG_LEVEL(damaged ? ESP_LOG_ERROR : ESP_LOG_INFO, TAG,
                  "storage: %llu KB of %llu used, files hold %llu KB%s",
                  (unsigned long long)(used / 1024u),
                  (unsigned long long)(total / 1024u),
                  (unsigned long long)(files / 1024u),
                  damaged ? " -- the FAT has lost the rest" : "");
    return damaged;
}

/*
 * Room to carry the mail across a format: PSRAM where there is some, else
 * the largest piece of internal heap on offer. A fixed 8 KB carried 36 of a
 * C3's mail records into LittleFS and lost the rest (2026-12-10) while
 * 130 KB were free: this runs before the hotspot and the page take theirs.
 */
static uint8_t *idx_rescue_buf(size_t *cap)
{
    uint8_t *buf = NULL;
#if CONFIG_SPIRAM
    *cap = 1024u * 1024u;
    buf = heap_caps_malloc(*cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf) return buf;
#endif
    /* Leave 24 KB for whatever else runs meanwhile. */
    size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    size_t free_now = heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    size_t want = free_now > 24u * 1024u ? free_now - 24u * 1024u : 0;
    if (want > big) want = big;
    if (want > 96u * 1024u) want = 96u * 1024u;
    for (*cap = want; *cap >= 2048u; *cap /= 2) {
        buf = malloc(*cap);
        if (buf) return buf;
    }
    *cap = 0;
    return NULL;
}

/*
 * Format a damaged /idx, keeping what XPRS.md 12.11 keeps longest: the
 * mailbox declarations and the mail, declared mail first. The spool goes,
 * which is what the section drops first anyway. The mail waits in PSRAM
 * where there is some; a board without it has a few kilobytes of internal
 * heap for it, and what does not fit is lost, out loud. With no buffer at all
 * the format still runs: a volume that cannot create a file archives nothing.
 */
static void idx_rescue_and_format(const char *why)
{
    size_t cap = 0;
    uint8_t *buf = idx_rescue_buf(&cap);
    size_t used = 0;
    uint32_t n = 0;
    if (buf && s_index) used = xprsindex_rescue_mail(s_index, buf, cap, &n);
    ESP_LOGE(TAG, "storage: formatting /idx; %lu mail record(s) kept in %u "
                  "bytes, the spool and the log are lost",
             (unsigned long)n, (unsigned)used);
    if (s_index) {
        xprsindex_close(s_index);
        s_index = NULL;
    }
    /* The file system it is. The FAT formatter on a LittleFS volume writes
     * FAT under the mounted LittleFS, and the next boot's move to LittleFS
     * would keep the mail alone a second time. */
    esp_err_t fe = xprs_vol_format("/idx", "storage");
    ESP_LOGE(TAG, "storage: format %s", esp_err_to_name(fe));
    s_index = idx_open();
    if (s_index && used) xprsindex_restore_mail(s_index, buf, used);
    free(buf);
    idx_note_format(why, (unsigned long)n);
}

/*
 * The one move from FAT to LittleFS (xapp_mount_flash says why). The same
 * keeping as a damaged volume's format above: the mail and the mailbox
 * declarations, in PSRAM where there is some and in a few kilobytes where
 * there is not; the spool and the log are not carried.
 */
/* The store's view of its volume: FAT or LittleFS (xprsindex_set_volinfo). */
static bool idx_volinfo(const char *mount, uint64_t *total, uint64_t *freeb)
{
    return xprs_vol_info(mount, total, freeb) == ESP_OK;
}

static void idx_migrate_to_littlefs(void)
{
    size_t cap = 0;
    uint8_t *buf = idx_rescue_buf(&cap);
    size_t used = 0;
    uint32_t n = 0;
    if (buf && s_index) used = xprsindex_rescue_mail(s_index, buf, cap, &n);
    if (s_index) {
        xprsindex_close(s_index);
        s_index = NULL;
    }
    esp_vfs_fat_spiflash_unmount_rw_wl("/idx", s_fat_wl);
    s_fat_wl = WL_INVALID_HANDLE;
    s_idx_migrate = false;
    /* format_if_mount_failed: a partition holding FAT is not LittleFS. */
    esp_err_t e = xprs_vol_mount_littlefs("/idx", "storage", true);
    if (e == ESP_OK)
        ESP_LOGW(TAG, "storage: moved to LittleFS; %lu mail record(s) carried "
                      "in %u bytes, the spool and the log start again",
                 (unsigned long)n, (unsigned)used);
    else
        ESP_LOGE(TAG, "storage: LittleFS did not mount after the move (%s); "
                      "%lu mail record(s) were held in %u bytes and are lost",
                 esp_err_to_name(e), (unsigned long)n, (unsigned)used);
    if (e == ESP_OK) {
        s_index = idx_open();
        if (s_index && used) xprsindex_restore_mail(s_index, buf, used);
        idx_note_format("moved from FAT to LittleFS", (unsigned long)n);
    }
    free(buf);
}

/* Open the archive at /idx/xprs, its segments sized to the budget this
 * volume gets (xprsindex_seg_records): 256 records on 832 KB of flash, a few
 * thousand on a card. A store already there keeps the size it was made with. */
static xprsidx_t *idx_open(void)
{
    uint64_t budget = idx_budget_now();
    xprsidx_t *st = xprsindex_open2("/idx/xprs", xprsindex_seg_records(budget));
    xprsindex_set_lora_local(st, xcfg_get_bool("lora_local", false));
    return st;
}

static bool idx_is_always_on(void)
{
    /* `index_super` is the old name for this key, read once so a board
     * already configured keeps its budgets across the update. */
    if (!xcfg_get_bool("index_always_on", xcfg_get_bool("index_super", false)))
        return false;
    static int said;                 /* 0 unsaid, 1 said yes, 2 said no */
    if (s_idx_budget < ALWAYS_ON_MIN_BYTES) {
        if (said != 2) {
            said = 2;
            ESP_LOGW(TAG, "index_always_on set, but this station declines the "
                     "budgets: %llu MB of archive is not a deep spool (36.9.4)",
                     (unsigned long long)(s_idx_budget / (1024u * 1024u)));
        }
        return false;
    }
    if (said != 1) {
        said = 1;
        ESP_LOGI(TAG, "always-on budgets — %llu MB of spool, announced as "
                 "serve:archive with count: for anyone judging it",
                 (unsigned long long)(s_idx_budget / (1024u * 1024u)));
        if (!xprsrns_is_up())
            ESP_LOGW(TAG, "always-on without Reticulum: reachable by the "
                          "stations in this room, not by the ones 36.12.2 is "
                          "about");
    }
    return true;
}

/* Budgets, section 31.2: replays per hour, per asker and global. */
#define HIST_PAGE         12
#define HIST_KNOWN_PH      6
#define HIST_STRANGER_PH   2
#define HIST_GLOBAL_PH    12
static struct { char call[16]; uint32_t when[HIST_KNOWN_PH]; } s_hist_asks[6];
static uint32_t s_hist_global[HIST_GLOBAL_PH];
static struct { char id[8]; uint32_t when; } s_hist_answered[8];

/*
 * Always-on budgets (36.9.4: "orders of magnitude above the reference
 * numbers", and 31.2's six-an-hour is explicitly a pocket device's figure).
 * The Dart responder uses a thousandfold, so this does too.
 *
 * A SEPARATE implementation from the rings below, deliberately. The rings
 * hold one timestamp per permitted replay, which is what makes them an exact
 * sliding hour -- and which is also why they cannot be scaled: six thousand
 * timestamps per asker is not a table this board can hold. At that scale the
 * exact position of the hour boundary stops meaning anything (the budget is
 * there to stop a flood, not to ration a neighbour), so this counts within a
 * window instead and costs twelve bytes per asker. The ordinary path is left
 * exactly as it was: a pocket archiver's budget is the one that has to be
 * precise, because it is the one an asker actually runs into.
 */
#define HIST_ALWAYSON_MULT   1000
#define HIST_ALWAYSON_ASKERS   32
struct hist_aon_s { char call[16]; uint32_t win; uint32_t n; };
static struct hist_aon_s *s_hist_alwayson;  /* [HIST_ALWAYSON_ASKERS] */
static struct { uint32_t win; uint32_t n; } s_hist_alwayson_global;

static bool hist_budget_always_on(const char *from, uint32_t now_s)
{
    if (now_s - s_hist_alwayson_global.win < 3600 &&
        s_hist_alwayson_global.n >= (uint32_t)HIST_GLOBAL_PH * HIST_ALWAYSON_MULT)
        return false;
    const uint32_t limit = (uint32_t)(peer_key(from) ? HIST_KNOWN_PH
                                                     : HIST_STRANGER_PH)
                           * HIST_ALWAYSON_MULT;
    for (int i = 0; i < HIST_ALWAYSON_ASKERS; i++) {
        if (strcasecmp(s_hist_alwayson[i].call, from) != 0) continue;
        if (now_s - s_hist_alwayson[i].win >= 3600) return true;
        return s_hist_alwayson[i].n < limit;
    }
    return true;
}

static void hist_record_always_on(const char *from, uint32_t now_s)
{
    if (now_s - s_hist_alwayson_global.win >= 3600) {
        s_hist_alwayson_global.win = now_s;
        s_hist_alwayson_global.n = 0;
    }
    s_hist_alwayson_global.n++;

    int slot = -1, oldest = 0;
    for (int i = 0; i < HIST_ALWAYSON_ASKERS; i++) {
        if (strcasecmp(s_hist_alwayson[i].call, from) == 0) { slot = i; break; }
        if (!s_hist_alwayson[i].call[0]) { slot = i; break; }
        if (s_hist_alwayson[i].win < s_hist_alwayson[oldest].win) oldest = i;
    }
    /* Full: the least recently active asker goes. Losing a row only forgets
     * what somebody already spent, and the global counter still holds. */
    if (slot < 0) slot = oldest;
    if (strcasecmp(s_hist_alwayson[slot].call, from) != 0) {
        snprintf(s_hist_alwayson[slot].call, sizeof s_hist_alwayson[0].call, "%s", from);
        s_hist_alwayson[slot].win = now_s;
        s_hist_alwayson[slot].n = 0;
    } else if (now_s - s_hist_alwayson[slot].win >= 3600) {
        s_hist_alwayson[slot].win = now_s;
        s_hist_alwayson[slot].n = 0;
    }
    s_hist_alwayson[slot].n++;
}

static bool hist_budget(const char *from, uint32_t now_s)
{
    if (idx_is_always_on()) return hist_budget_always_on(from, now_s);
    int g = 0;
    for (int i = 0; i < HIST_GLOBAL_PH; i++)
        if (s_hist_global[i] && now_s - s_hist_global[i] < 3600) g++;
    if (g >= HIST_GLOBAL_PH) return false;
    int limit = peer_key(from) ? HIST_KNOWN_PH : HIST_STRANGER_PH;
    for (int a = 0; a < 6; a++) {
        if (strcasecmp(s_hist_asks[a].call, from) != 0) continue;
        int n = 0;
        for (int i = 0; i < HIST_KNOWN_PH; i++)
            if (s_hist_asks[a].when[i] && now_s - s_hist_asks[a].when[i] < 3600)
                n++;
        return n < limit;
    }
    return true;
}

static void hist_record(const char *from, uint32_t now_s)
{
    if (idx_is_always_on()) { hist_record_always_on(from, now_s); return; }
    for (int i = 0; i < HIST_GLOBAL_PH; i++)
        if (!s_hist_global[i] || now_s - s_hist_global[i] >= 3600) {
            s_hist_global[i] = now_s;
            break;
        }
    int slot = 0;
    for (int a = 0; a < 6; a++) {
        if (strcasecmp(s_hist_asks[a].call, from) == 0) { slot = a; goto have; }
        if (!s_hist_asks[a].call[0]) slot = a;
    }
    snprintf(s_hist_asks[slot].call, sizeof s_hist_asks[0].call, "%s", from);
    memset(s_hist_asks[slot].when, 0, sizeof s_hist_asks[0].when);
have:
    for (int i = 0; i < HIST_KNOWN_PH; i++)
        if (!s_hist_asks[slot].when[i] ||
            now_s - s_hist_asks[slot].when[i] >= 3600) {
            s_hist_asks[slot].when[i] = now_s;
            break;
        }
}

/* The replay page: wires verbatim -- the author's bytes, the author's sig.
 * xprs_big_calloc'd at boot like s_idxq, for the same .bss ceiling. */
static struct hist_page {
    int n;
    bool more;
    xprs_reach_t reach;           /* the class of the bearer it goes out on */
    char wire[HIST_PAGE][XPRSIDX_WIRE_MAX + 1];
    int16_t len[HIST_PAGE];
} *s_page;

/* One record's wire, copied out: the newest identity of a letter's author. */
typedef struct { char wire[XPRS_MAX_WIRE + 1]; int len; } one_wire_t;
static bool one_wire_collect(const xprsidx_rec_t *rec, void *ctx)
{
    one_wire_t *o = ctx;
    if (rec->len <= 0 || rec->len > XPRS_MAX_WIRE) return true;
    memcpy(o->wire, rec->wire, rec->len);
    o->wire[rec->len] = 0;
    o->len = rec->len;
    return false;
}

/* 6.4.2: an identity naming a key that does not hold its callsign (kept
 * before the holder was known) is not handed on to anybody who asks. */
static bool impostor_identity(const char *wire, int len)
{
    if (len < 12 || memcmp(wire, "t:identity ", 11) != 0) return false;
    xprs_t p;
    char call[XPRS_CALL_LEN], npub[80];
    if (!xprs_parse(wire, len, &p)) return false;
    if (!xprs_get_str(&p, "f", call, sizeof call)) return false;
    if (!xprs_get_str(&p, "k", npub, sizeof npub)) return false;
    return not_the_holder(call, npub);
}

static bool hist_collect(const xprsidx_rec_t *rec, void *ctx)
{
    (void)ctx;
    /* 9.11: never served out of range -- a record heard wider than its
     * scope, or one whose scope does not admit the bearer the answer goes
     * out on. A Local-room message asked for over Reticulum stays here. */
    if (rec->flags & XI_F_OUTRANGE) return true;
    if (!xprs_reach_admits(xprs_scope_reach_wire(rec->wire, rec->len), s_page->reach))
        return true;
    if (impostor_identity(rec->wire, rec->len)) return true;
    if (s_page->n >= HIST_PAGE) { s_page->more = true; return false; }
    memcpy(s_page->wire[s_page->n], rec->wire, rec->len);
    s_page->wire[s_page->n][rec->len] = 0;
    s_page->len[s_page->n] = (int16_t)rec->len;
    s_page->n++;
    return true;
}

/* ── 25.3: which alerts stand, read from the archive ─────────────────── */

/* Local warnings and notices only, newest first, into s_page-> */
static bool alrt_collect(const xprsidx_rec_t *rec, void *ctx)
{
    (void)ctx;
    if (rec->flags & XI_F_OUTRANGE) return true;
    if (xprs_scope_reach_wire(rec->wire, rec->len) != XPRS_REACH_LOCAL)
        return true;
    /* Only what was said here, to this station: a copy with via: is a
     * relay, and the one that matters most is our own re-air coming back,
     * which carries our callsign and would be refused as a loop. Measured:
     * that copy was the newest row, stood in for the original, and nobody
     * was given anything. */
    xprs_t p;
    if (!xprs_parse(rec->wire, rec->len, &p) || xprs_via_count(&p) > 0) return true;
    if (s_page->n >= HIST_PAGE) { s_page->more = true; return false; }
    memcpy(s_page->wire[s_page->n], rec->wire, rec->len);
    s_page->wire[s_page->n][rec->len] = 0;
    s_page->len[s_page->n] = (int16_t)rec->len;
    s_page->n++;
    return true;
}

/* Signed by the key we hold for its f:? *by_owner says whose key that was.
 * A visitor's key counts only when the owner opened the station to them. */
static bool alrt_signed(const xprs_t *p, const char *from, bool open,
                        bool *by_owner)
{
    uint8_t pub[32];
    *by_owner = xauth_owner_key_of(from, pub);
    if (*by_owner) return xprsid_verify(p, pub);
    if (!open) return false;
    const uint8_t *k = peer_key(from);
    if (k) return xprsid_verify(p, k);
    /* A callsign the key derives (X1..X5) is checked by arithmetic, so a
     * key we learned under another name will do: a person whose t:identity
     * airs a licensed callsign (6.4.2) still posts under the derived one.
     * Measured: a desktop known here as KO6JZI posted as X16JK8 and its
     * alert could not be checked. idx_task only, a bech32 per key held. */
    for (int i = 0; i < s_peers_n; i++) {
        char npub[80];
        if (bech32_encode("npub", s_peers[i].pub, 32, npub, sizeof npub) != ESP_OK)
            continue;
        if (xauth_call_matches_npub(from, npub))
            return xprsid_verify(p, s_peers[i].pub);
    }
    return false;
}

/*
 * The alerts standing now: rebuilds s_alrt and leaves their rows in s_page,
 * at the indexes written to pick[] (newest first, at most ALRT_MAX). Only
 * the newest HIST_PAGE local warnings and notices are looked at, which is
 * far more than a place ever has standing and bounds the work per sighting.
 * idx_task only: s_page, the index and the curve work are all its own.
 */
static int alrt_scan(int pick[ALRT_MAX], uint32_t pick_id[ALRT_MAX])
{
    if (!s_page) return 0;         /* no archiver, no replay page */
    s_page->n = 0;
    s_page->more = false;
    s_page->reach = XPRS_REACH_LOCAL;
    xprsidx_query_t q = {
        .type = -1,
        .types = xprsidx_type_mask("warning,info"),
        .limit = 64,
        .newest_first = true,
    };
    xprsindex_query(s_index, &q, alrt_collect, NULL);

    const uint32_t now = xst_epoch_now();      /* 0: no clock we trust */
    const bool open = strcmp(xcfg_get("alerts", ""), "open") == 0;
    struct { uint32_t id; char from[XPRS_CALL_LEN]; bool by_owner; } gone[HIST_PAGE];
    int ngone = 0;
    xprs_t p;
    char from[XPRS_CALL_LEN], v[24];

    /* Withdrawals first (25.2): they name what is not to be given, and
     * only the author or an owner may withdraw. */
    for (int i = 0; i < s_page->n; i++) {
        if (!xprs_parse(s_page->wire[i], s_page->len[i], &p)) continue;
        if (!xprs_get_str(&p, "remove", v, sizeof v)) continue;
        if (!xprs_get_str(&p, "r", v, sizeof v)) continue;
        if (!xprs_get_str(&p, "f", from, sizeof from)) continue;
        /* Any author may withdraw their own, open station or not. */
        bool by_owner = false;
        if (!alrt_signed(&p, from, true, &by_owner)) continue;
        gone[ngone].id = alrt_idnum(v);
        snprintf(gone[ngone].from, sizeof gone[ngone].from, "%s", from);
        gone[ngone].by_owner = by_owner;
        ngone++;
    }

    int n = 0;
    for (int i = 0; i < s_page->n && n < ALRT_MAX; i++) {
        if (!xprs_parse(s_page->wire[i], s_page->len[i], &p)) continue;
        if (xprs_get_str(&p, "remove", v, sizeof v)) continue;
        if (!xprs_get_str(&p, "until", v, sizeof v)) continue;   /* 25.3 */
        const uint32_t until = xprsindex_ts_to_epoch(v, (int)strlen(v));
        if (!until) continue;
        if (now && now > until) continue;       /* ended, by a clock we trust */
        if (!xprs_get_str(&p, "f", from, sizeof from)) continue;
        char id[XPRS_ID_LEN];
        if (!xprs_id_of(s_page->wire[i], s_page->len[i], id)) continue;
        const uint32_t idn = alrt_idnum(id);
        /* The same alert twice: a copy that came back with via: is kept by
         * the archive beside the original and has the same id (section 5
         * leaves via: out). Measured: one alert counted as two standing,
         * which would have been given to a newcomer twice. */
        bool dup = false;
        for (int k = 0; k < n; k++) if (pick_id[k] == idn) dup = true;
        if (dup) continue;
        bool withdrawn = false;
        for (int g = 0; g < ngone; g++)
            if (gone[g].id == idn &&
                (gone[g].by_owner || strcasecmp(gone[g].from, from) == 0))
                withdrawn = true;
        if (withdrawn) continue;
        bool by_owner = false;
        if (!alrt_signed(&p, from, open, &by_owner)) continue;
        pick[n] = i;
        pick_id[n] = idn;
        n++;
    }

    /* Ids before the count: a radio task reading mid-way sees the old
     * count over new ids, which costs one extra parked sighting at most. */
    s_alrt.n = 0;
    for (int i = 0; i < ALRT_MAX; i++) s_alrt.id[i] = i < n ? pick_id[i] : 0;
    s_alrt.n = (uint8_t)n;
    return n;
}

/* The parked sighting: give it what it has not had, on the bearer it was
 * heard on, the author's own bytes with this station added to via: (25.3).
 * Paced like held mail, a packet every 1.5 s. */
static void alrt_give(const char *call, const char *bearer)
{
    int pick[ALRT_MAX];
    uint32_t pick_id[ALRT_MAX];
    const int n = alrt_scan(pick, pick_id);
    const uint32_t h = alrt_hash(call);
    int g = alrt_given_find(h);
    int aired = 0;
    for (int k = 0; k < n; k++) {
        bool had = false;
        if (g >= 0)
            for (int j = 0; j < ALRT_MAX; j++)
                if (s_alrt_given[g].id[j] == pick_id[k]) had = true;
        if (had) continue;
        const int i = pick[k];
        xprs_t p;
        char from[XPRS_CALL_LEN] = "";
        if (xprs_parse(s_page->wire[i], s_page->len[i], &p))
            xprs_get_str(&p, "f", from, sizeof from);
        if (strcasecmp(from, call) == 0) continue;   /* the author has it */
        char rel[XPRS_MAX_WIRE + 1];
        int rn = xprs_append_via(s_page->wire[i], s_page->len[i], s_call,
                                 rel, (int)sizeof rel);
        if (rn <= 0) continue;          /* hop budget spent, or a loop */
        vTaskDelay(pdMS_TO_TICKS(1500));
        esp_task_wdt_reset();
        idx_air(bearer, rel, rn);
        aired++;
    }
    /* Whatever stands now is what it has had: aired just now, its own, or
     * had before. Its row is taken over oldest-written first. */
    if (g < 0) {
        g = s_alrt_given_w;
        s_alrt_given_w = (uint16_t)((s_alrt_given_w + 1) % ALRT_GIVEN_N);
    }
    for (int j = 0; j < ALRT_MAX; j++)
        s_alrt_given[g].id[j] = j < n ? pick_id[j] : 0;
    s_alrt_given[g].call = h;
    s_alrt_gave += (uint32_t)aired;
    if (aired)
        ESP_LOGI(TAG, "alerts: gave %d to %s on %s (25.3)", aired, call, bearer);
}

/*
 * A parked ask this station cannot serve -- no index mounted, or the operator
 * switched the archiver off. Say so and free the slot.
 *
 * `pending` used to be set on accept and cleared only inside
 * idx_answer_history(), which is not reached in either of those states. So it
 * latched: seen_note()'s "one at a time" guard then dropped every later ask,
 * and the station went silent for the rest of its uptime with no 404, no 429
 * and nothing in the log to say why. An archiver that cannot serve is over
 * budget as far as the asker is concerned, and 429 is the code that says
 * "not now" without claiming the window was empty.
 */
static void idx_refuse_history(const char *ask_wire, int ask_len,
                               const char *ask_bearer, const char *why)
{
    char wire[XPRSIDX_WIRE_MAX + 1];
    char bearer[7];
    int len = ask_len;
    memcpy(wire, ask_wire, len + 1);
    snprintf(bearer, sizeof bearer, "%s", ask_bearer);

    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return;
    char from[16], cmdid[8];
    if (!xprs_get_str(&p, "f", from, sizeof from)) return;
    xprs_id(&p, cmdid);
    ESP_LOGW(TAG, "history ask from %s refused: %s", from, why);
    idx_result(bearer, from, cmdid, 429);
}

/* One heard `cmd:history`, on idx_task: the check-everything-then-replay
 * shape of the Dart responder (xprs_history_server.dart) and the dongle,
 * paced a packet per 1500 ms so the replay never owns the channel. */
static void idx_answer_history(const char *ask_wire, int ask_len,
                               const char *ask_bearer)
{
    char wire[XPRSIDX_WIRE_MAX + 1];
    char bearer[7];
    int len = ask_len;
    memcpy(wire, ask_wire, len + 1);
    snprintf(bearer, sizeof bearer, "%s", ask_bearer);

    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return;
    char from[16], cmdid[8];
    if (!xprs_get_str(&p, "f", from, sizeof from)) return;
    xprs_id(&p, cmdid);

    uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);

    /* One answer per command id, then quiet -- the ask's advert repeats. */
    for (int i = 0; i < 8; i++)
        if (strcmp(s_hist_answered[i].id, cmdid) == 0 &&
            now_s - s_hist_answered[i].when < 600) return;
    int slot = 0;
    for (int i = 0; i < 8; i++)
        if (!s_hist_answered[i].id[0] ||
            now_s - s_hist_answered[i].when >= 600) { slot = i; break; }
    snprintf(s_hist_answered[slot].id, sizeof s_hist_answered[0].id, "%s",
             cmdid);
    s_hist_answered[slot].when = now_s;

    /* A forged ask gets nothing at all. */
    const uint8_t *key = peer_key(from);
    char sigbuf[8];
    if (xprs_get_str(&p, "sig", sigbuf, sizeof sigbuf) && key &&
        !xprsid_verify(&p, key)) {
        ESP_LOGW(TAG, "history ask from %s is forged - ignored", from);
        return;
    }

    if (!hist_budget(from, now_s)) {
        ESP_LOGW(TAG, "history for %s refused - over budget (429)", from);
        idx_result(bearer, from, cmdid, 429);
        return;
    }

    /* kind: may be a comma-separated LIST of types (XPRS.md 25.2) --
     * `kind:info,warning,event,status,blog,message` is the neighbourhood
     * redundancy ask of 36.9.3 and is 37 characters. The old kind[16]
     * truncated it, xprsidx_type_code mapped the fragment to OTHER, and the
     * replay served packets of type "other": nothing, silently, for exactly
     * the asks the spec now standardises. */
    char since[24] = "", until[24] = "", only[16] = "", kind[64] = "";
    xprs_get_str(&p, "since", since, sizeof since);
    xprs_get_str(&p, "until", until, sizeof until);
    xprs_get_str(&p, "only", only, sizeof only);
    xprs_get_str(&p, "kind", kind, sizeof kind);

    /* `only:` is a CALLSIGN (36.6) and `kind:` is a TYPE (25.2). This used to
     * read only: as a type, which made only:message work by accident and the
     * spec's own only:X5A3F2 match nothing at all. With neither given, serve
     * the talking rather than the beacons -- see xi_is_talk. */
    xprsidx_query_t q = {
        .since_ts = since[0] ? xprsindex_ts_to_epoch(since, strlen(since)) : 0,
        .until_ts = until[0] ? xprsindex_ts_to_epoch(until, strlen(until)) : 0,
        .type = -1,
        .types = xprsidx_type_mask(kind),
        .only = only[0] ? only : NULL,
        .talk_only = !kind[0],
        .asker = from,
        .limit = HIST_PAGE + 1,
        .newest_first = true,
    };
    s_page->n = 0;
    s_page->more = false;
    s_page->reach = bearer_reach(bearer);
    xprsindex_query(s_index, &q, hist_collect, NULL);

    if (s_page->n == 0) {
        ESP_LOGI(TAG, "history for %s - nothing in that window (404)", from);
        /* 12.9: the peers whose directories list it -- first who HOLDS for
         * it (its verified declarations, 9.12), then who heard it (gossip);
         * never this station or the asker, at most three names. */
        char tries[48] = "";
        if (only[0]) {
            char list[64] = "", hold[40] = "";
            int n = 0;
            if (xprsindex_holders_for(s_index, only, 0, hold, sizeof hold) > 0) {
                for (char *t = strtok(hold, ","); t && n < 3; t = strtok(NULL, ",")) {
                    if (same_base(t, s_call) || same_base(t, from)) continue;
                    n += snprintf(list + strlen(list), sizeof list - strlen(list),
                                  "%s%s", list[0] ? "," : "", t) > 0 ? 1 : 0;
                }
            }
            char goss[32] = "";
            if (n < 3 && goss_try(only, s_call, goss, sizeof goss) > 0) {
                for (char *t = strtok(goss, ","); t && n < 3; t = strtok(NULL, ",")) {
                    if (same_base(t, from) || strstr(list, t)) continue;
                    snprintf(list + strlen(list), sizeof list - strlen(list),
                             "%s%s", list[0] ? "," : "", t);
                    n++;
                }
            }
            if (list[0]) snprintf(tries, sizeof tries, "try %.40s", list);
        }
        idx_result_m(bearer, from, cmdid, 404, tries[0] ? tries : NULL);
        return;
    }
    hist_record(from, now_s);
    idx_result(bearer, from, cmdid, 202);
    ESP_LOGI(TAG, "history for %s - %d packet%s%s", from, s_page->n,
             s_page->n == 1 ? "" : "s", s_page->more ? ", more held" : "");
    /* A group's page carries its authors' identities first (2026-12-10), as
     * the Dart responder's does: whether a post stands is decided against
     * the group's roster, and a member's acts and posts verify only against
     * that member's key. A station that never met them read every post of a
     * closed group as a stranger's and showed none. */
    char gbuf[40];   /* an open group: up to 32 bytes of UTF-8 (7.3) */
    if (only[0] && ((only[0] == 'X' && only[1] == '5') ||
                    xwc_group_of(only, gbuf, sizeof gbuf))) {
        char authors[4][XPRS_CALL_LEN];
        int na = 0;
        for (int i = 0; i < s_page->n && na < 4; i++) {
            static xprs_t ap;          /* idx_task's stack is 8 KB */
            char au[XPRS_CALL_LEN], ty[16];
            if (!xprs_parse(s_page->wire[i], s_page->len[i], &ap)) continue;
            xprs_type(&ap, ty, sizeof ty);
            if (strcmp(ty, "identity") == 0) continue;     /* already a key */
            if (!xprs_get_str(&ap, "f", au, sizeof au) || same_base(au, from)) continue;
            bool had = false;
            for (int k = 0; k < na; k++) if (strcasecmp(authors[k], au) == 0) had = true;
            if (!had) snprintf(authors[na++], XPRS_CALL_LEN, "%s", au);
        }
        for (int k = 0; k < na; k++) {
            static one_wire_t idw;
            idw.len = 0;
            xprsidx_query_t iq = {
                .type = -1,
                .types = xprsidx_type_mask("identity"),
                .from = authors[k],
                .limit = 1,
                .newest_first = true,
            };
            xprsindex_query(s_index, &iq, one_wire_collect, &idw);
            if (idw.len <= 0) continue;
            static char rec[XPRS_MAX_WIRE + 1];
            int rl = xprs_carry(idw.wire, idw.len, s_call, rec, (int)sizeof rec);
            if (rl <= 0) continue;
            vTaskDelay(pdMS_TO_TICKS(1500));
            esp_task_wdt_reset();
            reply_air(bearer, from, rec, rl);
        }
    }
    for (int i = 0; i < s_page->n; i++) {
        vTaskDelay(pdMS_TO_TICKS(1500));
        esp_task_wdt_reset();
        /* The record with this station in via: (11.2.1): outside the
         * signature and the identifier, and what tells a listener the
         * author is not here. Ours leave as they are. */
        char rec[XPRS_MAX_WIRE + 1];
        int rl = xprs_carry(s_page->wire[i], s_page->len[i], s_call,
                            rec, (int)sizeof rec);
        if (rl > 0) reply_air(bearer, from, rec, rl);
    }
    vTaskDelay(pdMS_TO_TICKS(1500));
    idx_result(bearer, from, cmdid, s_page->more ? 206 : 200);
}


/*
 * What the board measures, said on the air (section 15): one t:observation
 * with the board's fields, the time, and the signature, on every bearer the
 * station has, and archived as its own. Nothing when the board has no
 * reading to give (a sensor that failed says nothing rather than something
 * stale).
 *
 * The period is the board's (report_s, 60 s when it gives none) unless the
 * operator has set `report_s`; 0 there stops the reports. Ten seconds is the
 * floor: section 30.1 says a beacon is not free, and a mistyped period
 * should not become a packet a second on everybody's radio.
 */
#define REPORT_MIN_S 10

static uint32_t report_every_s(void)
{
    const char *v = xcfg_get("report_s", "");
    uint32_t every = (v && v[0]) ? (uint32_t)strtoul(v, NULL, 10)
                   : (s_board->report_s > 0 ? (uint32_t)s_board->report_s : 60);
    if (every && every < REPORT_MIN_S) every = REPORT_MIN_S;
    return every;
}

static void air_report(void)
{
    char fields[160];
    int fl = s_board->report(fields, sizeof fields);
    if (fl <= 0 || fl >= (int)sizeof fields || !s_call[0]) return;
    char tf[40];
    time_field(tf, sizeof tf);
    char w[XPRS_MAX_WIRE + 1];
    xprs_t p;
    xprs_init(&p);
    xprs_put(&p, "t", "observation");
    xprs_put(&p, "f", s_call);
    xprs_put_fields(&p, fields);      /* the board's readings, "k:v k:v" */
    xprs_put_fields(&p, tf);
    int n = xprs_encode(&p, w, sizeof w);
    if (n <= 0 || n + SIG_ROOM >= (int)sizeof w) {
        ESP_LOGW(TAG, "report: %d bytes leaves no room to sign, not aired", n);
        return;
    }
    n = sign_wire(w, n, sizeof w);
    char took[40];
    if (api_send_wire(w, n, NULL, took, sizeof took))
        ESP_LOGI(TAG, "report on %s: %.*s", took, fl, fields);
    else
        ESP_LOGW(TAG, "report: no bearer took it");
}

/* The walk-up hotspot's name: `ap_ssid` if the owner chose one, else
 * XPRS- and the callsign, which is how a phone finds this station. */
static void hotspot_name(char *out, size_t cap)
{
    const char *want = xcfg_get("ap_ssid", NULL);
    if (want && want[0]) snprintf(out, cap, "%s", want);
    else                 snprintf(out, cap, "XPRS-%s", s_call);
}

/* 11.10 `ap:` -- the hotspot on or off, now, and remembered. */
static void ap_apply(bool on)
{
    xcfg_set_bool("ap_on", on);
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    if (!on) {
        xprslan_set_extra_bcast(0, 0);
        if (mode == WIFI_MODE_APSTA) esp_wifi_set_mode(WIFI_MODE_STA);
        ESP_LOGW(TAG, "hotspot off, as its owner asked");
        return;
    }
    if (mode == WIFI_MODE_APSTA || mode == WIFI_MODE_AP) return;
    if (!xprs_api_httpd()) {
        ESP_LOGE(TAG, "hotspot on refused: no web server to put behind it");
        return;
    }
    char ssid[33];
    hotspot_name(ssid, sizeof ssid);
    esp_err_t err = xprs_hotspot_start(ssid, xprs_api_httpd());
    if (err == ESP_OK) {
        xprslan_set_extra_bcast(xprs_hotspot_bcast(), xprs_hotspot_ip());
        ESP_LOGW(TAG, "hotspot on, as its owner asked");
    } else {
        ESP_LOGE(TAG, "hotspot did not start: %s", esp_err_to_name(err));
    }
}

/*
 * The second half of a new key (11.10). Before the restart the old key
 * answered 202 with the new one in k:; after it, this station is the new
 * key, and it says so twice: t:identity at once, so a phone can check the
 * callsign against the key, then the 200 under the same r:, from the new
 * callsign and signed with the new key, which is the proof it holds it.
 * Twice, ten and forty seconds in, because the phone may be scanning in
 * bursts; then the record is gone.
 */
static bool     s_keyres_due;
static char     s_keyres[48];            /* "<id> <owner> <bearer> <old call>" */


/*
 * 15.5: `uptime:` resets at every restart on purpose; `lifetime:` is the
 * service time accumulated across them. Kept in NVS (a write every ten
 * minutes, so a power pull loses at most that) and aired on every beacon
 * with the uptime, so a phone's station screen has both without asking.
 */
static uint32_t s_life_base_s;          /* what the earlier boots added up to */

static uint32_t lifetime_s(void)
{
    return s_life_base_s + (uint32_t)(esp_timer_get_time() / 1000000);
}

static void life_load(void)
{
    nvs_handle_t h;
    if (nvs_open("xprskey", NVS_READWRITE, &h) != ESP_OK) return;
    uint32_t v = 0;
    if (nvs_get_u32(h, "life_s", &v) == ESP_OK) s_life_base_s = v;
    nvs_close(h);
}

static void life_save(void)
{
    nvs_handle_t h;
    if (nvs_open("xprskey", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, "life_s", lifetime_s());
    nvs_commit(h);
    nvs_close(h);
}

/* 6.4.2: the issued callsign an owner set (11.10 `call:`), in place of the
 * derived one, which stays in s_derived as a second address. Only with a
 * key: an issued callsign is bound to the key that signs for it, and with
 * no key there is nothing to bind it to. */
static void call_load(void)
{
    if (!nostr_keys_get_npub() || !nostr_keys_get_npub()[0]) return;
    char c[XPRS_CALL_LEN] = "";
    nvs_handle_t h;
    if (nvs_open("xprskey", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof c;
    esp_err_t e = nvs_get_str(h, "call", c, &n);
    nvs_close(h);
    if (e != ESP_OK || !c[0]) return;
    if (!strcmp(c, "derived") || xsetup_call_refusal(c)) {
        ESP_LOGW(TAG, "stored callsign %s refused, staying %s", c, s_call);
        return;
    }
    snprintf(s_derived, sizeof s_derived, "%s", s_call);
    snprintf(s_call, sizeof s_call, "%s", c);
    ESP_LOGW(TAG, "transmitting as %s, issued; the key derives %s (6.4.2)",
             s_call, s_derived);
}

static void keyres_load(void)
{
    nvs_handle_t h;
    /* Its own namespace: xprs_config owns "xprscfg", and a key that is in
     * neither of its tables does not belong among the ones it manages. */
    if (nvs_open("xprskey", NVS_READWRITE, &h) != ESP_OK) return;
    size_t n = sizeof s_keyres;
    if (nvs_get_str(h, "keyres", s_keyres, &n) == ESP_OK && s_keyres[0])
        s_keyres_due = true;
    nvs_close(h);
}

/* The answer a new key gives under its own name (11.10): its public key,
 * which the callsign derives from and the signature verifies under, so a
 * phone that missed the 202 and the t:identity can still believe it; and
 * where the WiFi stands. The rest of the state does not fit beside a key.
 * The same answer follows a new callsign, where k: is the key the phone
 * already holds for this station, which is how it knows the new name is
 * the same box. */
static void keyres_answer(const char *to, const char *bearer, const char *id)
{
    char f[240];
    const char *npub = nostr_keys_get_npub();
    int n = snprintf(f, sizeof f, "k:%s", npub ? npub : "");
    char st[48];
    wifi_state(st, sizeof st);          /* "wifi:<word>[ ip:<a.b.c.d>]" */
    if (n > 0 && n < (int)sizeof f) snprintf(f + n, sizeof f - (size_t)n, " %s", st);
    cmdset_result(to, bearer, id, "", 200, f, NULL);
}

static void keyres_step(uint32_t now_s)
{
    static int stage;
    char id[8] = "", to[16] = "", bearer[8] = "", old[12] = "";
    if (sscanf(s_keyres, "%7s %15s %7s %11s", id, to, bearer, old) < 3) stage = 4;
    if (stage == 0) {
        snprintf(s_keyres_old, sizeof s_keyres_old, "%s", old);
        snprintf(s_keyres_id, sizeof s_keyres_id, "%s", id);
    }
    if (s_keyres_repeat) {
        s_keyres_repeat = false;
        keyres_answer(to, bearer, id);
        ESP_LOGW(TAG, "new key in use: told %s again, it asked %s", to, old);
    }
    if (stage == 0 && now_s >= 8) {
        air_identity();
        stage = 1;
    } else if ((stage == 1 && now_s >= 10) || (stage == 2 && now_s >= 40)) {
        /* Again before the second answer. A new key's 200 is believable on
         * its own (its callsign derives from the k: it carries), but an
         * issued callsign derives from nothing: only a t:identity binds it
         * to the key (6.4.2), and a phone that missed the first one reads
         * every answer under the new name as unverified. */
        if (stage == 2 && s_derived[0]) air_identity();
        keyres_answer(to, bearer, id);
        ESP_LOGW(TAG, "new key in use: told %s under r:%s", to, id);
        stage++;
    }
    if (stage == 3) {
        nvs_handle_t h;
        if (nvs_open("xprskey", NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_key(h, "keyres");
            nvs_commit(h);
            nvs_close(h);
        }
        stage = 4;
    }
    /* Kept in RAM for the rest of the command's window (11.4), for repeats. */
    if (stage >= 4 && now_s >= 300) {
        s_keyres_old[0] = 0;
        s_keyres_due = false;
    }
}

/* ── The unattended firmware fetch, wired to what this file already has ── */

static SemaphoreHandle_t s_fw_mtx;
static const char *fw_running(void) { return xota_version(); }
static const char *fw_channel(void) { return xcfg_get("fwchan", "stable"); }
static bool fw_enabled(void) { return xcfg_get_bool("fwauto", true); }
static uint32_t fw_now_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }
static bool fw_busy(void) { return xota_busy(); }
/* Reticulum first; failing that, the local bearers the archiver was heard
 * on -- the ask carries d:, so only it answers. The hub link at home flaps
 * (recv failed, errno 104) and a station two metres away was unreachable
 * through a server on another continent. */
static bool fw_send_to(const char *call, const char *wire, int len)
{
    if (xprsrns_send_to(call, wire, len)) return true;
    idx_air("lan", wire, len);
    idx_air("espnow", wire, len);
    return true;
}

static bool fw_pick(char *out, size_t cap)
{
    if (miss_archiver(out, cap)) return true;
    /* Nobody over Reticulum: an archiver heard on a local bearer will do
     * for the ASK (fw_send_to airs it there); the bytes need a Reticulum
     * route, which the want below pulls. */
    for (int i = 0; i < CU_PEERS; i++)
        if (s_cu_peers[i].used && s_cu_peers[i].bearer[0] &&
            strcmp(s_cu_peers[i].bearer, "rns") != 0) {
            snprintf(out, cap, "%s", s_cu_peers[i].call);
            for (int k = 0; k < CU_PEERS; k++)
                if (s_cu_peers[k].used && !xprsrns_can_address(s_cu_peers[k].call))
                    xprsrns_want(s_cu_peers[k].call);
            return true;
        }
    /* Nobody addressable yet, as after a reboot before the announces come
     * round: pull the routes of the archivers this station knows, so the
     * next minute's try finds one (the uplink answers a path request with
     * the peer's announce). */
    for (int i = 0; i < CU_PEERS; i++)
        if (s_cu_peers[i].used && !xprsrns_can_address(s_cu_peers[i].call))
            xprsrns_want(s_cu_peers[i].call);
    return false;
}
/*
 * Where the fetched image lands. A station with a microSD puts it on the
 * card first (/idx/fw/<board>-<version>.bin), checks the digest THERE, and
 * only then copies it into the OTA slot: the flash is never written from
 * a stream that may still turn out wrong, a transfer that dies costs a
 * file and not a slot, and the copy stays on the card -- the folder's
 * member, by its digest, for the stations around this one to be served
 * (docs/plan-firmware-folders.md, step 7). Without a card the bytes go
 * straight into the slot, as before, and xota verifies them on the way.
 */
#define FW_DIR "/idx/fw"
static FILE   *s_fw_file;
static char    s_fw_path[72];
static char    s_fw_name[48];
static char    s_fw_ver[24];
static size_t  s_fw_size;
static uint8_t s_fw_sha[32];

static void fw_file_drop(void)
{
    if (s_fw_file) { fclose(s_fw_file); s_fw_file = NULL; }
    if (s_fw_path[0]) { unlink(s_fw_path); s_fw_path[0] = 0; }
}

static bool fw_sink_begin(const char *v, size_t size, const uint8_t sha[32])
{
    if (!s_card_mounted) return xota_push_begin_sha(v, size, sha) == ESP_OK;
    uint8_t pub[32];
    if (!xota_publisher_key(pub)) return false;      /* the same gate xota keeps */
    fw_file_drop();
    mkdir(FW_DIR, 0777);
    snprintf(s_fw_name, sizeof s_fw_name, "%s-%s.bin", s_board->board_id, v);
    snprintf(s_fw_path, sizeof s_fw_path, FW_DIR "/%s.part", s_fw_name);
    s_fw_file = fopen(s_fw_path, "wb");
    if (!s_fw_file) {
        ESP_LOGW(TAG, "fwfetch: cannot open %s; the slot takes the stream instead", s_fw_path);
        s_fw_path[0] = 0;
        return xota_push_begin_sha(v, size, sha) == ESP_OK;
    }
    snprintf(s_fw_ver, sizeof s_fw_ver, "%s", v);
    s_fw_size = size;
    memcpy(s_fw_sha, sha, 32);
    ESP_LOGI(TAG, "fwfetch: %s lands on the card first", s_fw_name);
    return true;
}

static bool fw_sink_write(const uint8_t *d, size_t n)
{
    if (!s_fw_file) return xota_push_write(d, n) == ESP_OK;
    return fwrite(d, 1, n, s_fw_file) == n;
}

/* The file's digest, read back from the card in small bites. */
static bool fw_file_digest(const char *path, uint8_t out[32], size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    /* Borrowed for the read, not held: an install is rare and 2 KB of
     * .bss was waiting for it on every board. */
    uint8_t *buf = malloc(2048);
    if (!buf) { fclose(f); return false; }
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    size_t n, total = 0;
    while ((n = fread(buf, 1, 2048, f)) > 0) {
        mbedtls_sha256_update(&c, buf, n);
        total += n;
        if ((total & 0xFFFF) < n) vTaskDelay(1);
    }
    fclose(f);
    free(buf);
    mbedtls_sha256_finish(&c, out);
    mbedtls_sha256_free(&c);
    *len = total;
    return true;
}

/* Every older image of this board on the card goes; the one just proven stays. */
static void fw_prune(const char *keep)
{
    DIR *d = opendir(FW_DIR);
    if (!d) return;
    size_t bl = strlen(s_board->board_id);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, s_board->board_id, bl) != 0 || e->d_name[bl] != '-') continue;
        if (strcmp(e->d_name, keep) == 0) continue;
        char p[sizeof FW_DIR + sizeof e->d_name + 1];
        snprintf(p, sizeof p, FW_DIR "/%.*s", (int)sizeof e->d_name - 1, e->d_name);
        unlink(p);
        ESP_LOGI(TAG, "fwfetch: dropped %s from the card", e->d_name);
    }
    closedir(d);
}

static bool fw_sink_finish(void)
{
    if (!s_fw_file) return xota_push_finish() == ESP_OK;
    fclose(s_fw_file);
    s_fw_file = NULL;
    uint8_t got[32];
    size_t len = 0;
    if (!fw_file_digest(s_fw_path, got, &len) || len != s_fw_size || memcmp(got, s_fw_sha, 32) != 0) {
        ESP_LOGW(TAG, "fwfetch: %s on the card is not the image described (%u bytes); dropped",
                 s_fw_name, (unsigned)len);
        fw_file_drop();
        return false;
    }
    char final[72];
    snprintf(final, sizeof final, FW_DIR "/%s", s_fw_name);
    unlink(final);
    if (rename(s_fw_path, final) != 0) {
        ESP_LOGW(TAG, "fwfetch: cannot keep %s on the card", s_fw_name);
        fw_file_drop();
        return false;
    }
    s_fw_path[0] = 0;
    fw_prune(s_fw_name);
    ESP_LOGI(TAG, "fwfetch: %s verified on the card (%u bytes); installing from it",
             s_fw_name, (unsigned)len);
    /* Into the slot from the card: xota hashes it once more on the way,
     * verifies, commits and restarts. */
    if (xota_push_begin_sha(s_fw_ver, s_fw_size, s_fw_sha) != ESP_OK) return false;
    FILE *f = fopen(final, "rb");
    if (!f) { xota_push_abort(); return false; }
    uint8_t *buf = malloc(2048);          /* borrowed, as in fw_file_digest */
    if (!buf) { fclose(f); xota_push_abort(); return false; }
    size_t n;
    bool ok = true;
    while (ok && (n = fread(buf, 1, 2048, f)) > 0)
        ok = xota_push_write(buf, n) == ESP_OK;
    fclose(f);
    free(buf);
    if (!ok) { xota_push_abort(); return false; }
    return xota_push_finish() == ESP_OK;
}

static void fw_sink_abort(void)
{
    if (s_fw_file || s_fw_path[0]) fw_file_drop();
    else xota_push_abort();
}
static void fw_lock(void)   { if (s_fw_mtx) xSemaphoreTake(s_fw_mtx, portMAX_DELAY); }
static void fw_unlock(void) { if (s_fw_mtx) xSemaphoreGive(s_fw_mtx); }
static void fw_say(const char *line) { ESP_LOGI(TAG, "%s", line); }

static void fw_fetch_start(void)
{
    s_fw_mtx = xSemaphoreCreateMutex();
    static xfw_cfg_t cfg;
    cfg.board = s_board->board_id;
    cfg.self = s_call;
    cfg.running_version = fw_running;
    cfg.publisher_key = xota_publisher_key;
    cfg.channel = fw_channel;
    cfg.enabled = fw_enabled;
    cfg.now_s = fw_now_s;
    cfg.epoch_s = xst_epoch_now;
    cfg.busy = fw_busy;
    cfg.pick_archiver = fw_pick;
    cfg.sign = sign_wire;
    cfg.send_to = fw_send_to;
    cfg.peer_route = xprsrns_peer_route;
    cfg.want = xprsrns_want;
    cfg.send_packet = xprsrns_send_packet;
    cfg.sink_begin = fw_sink_begin;
    cfg.sink_write = fw_sink_write;
    cfg.sink_finish = fw_sink_finish;
    cfg.sink_abort = fw_sink_abort;
    cfg.lock = fw_lock;
    cfg.unlock = fw_unlock;
    cfg.say = fw_say;
    xprsrns_set_link_cb(xfw_on_link_packet);
    xfw_start(&cfg);
}

/* Bluetooth steps back for a visitor at most a second after WiFi starts
 * serving one, checked on every pass of idx_task (it wakes four times a
 * second) and inside its queue drain. It was checked in the drain alone: on a
 * busy bench the queue never empties and the check below it came 45 s late
 * (C3, 2026-11-23); on a quiet station nothing is drained and it came with
 * the half-minute pass, 70 s after the page was asked for, while the shared
 * radio served the page at half speed (C3, 2026-12-19). */
static void ble_back_for_visitor(void)
{
    static uint32_t s_back_look_ms;
    uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (xprs_wifi_is_busy() && ms - s_back_look_ms >= 1000) {
        s_back_look_ms = ms;
        ble_duty_apply();
    }
}

static void idx_task(void *arg)
{
    (void)arg;

    /* Mount the LittleFS volume filling the spare flash (xapp_mount_flash)
     * and open the store there, or whatever the board mounts at /idx
     * instead, with the archive size it says that volume holds
     * (xapp_board_t.storage_mount). Done on THIS task: it is the only one
     * that touches it. */
    esp_err_t err;
    if (!xcfg_get_bool("index_on", true)) {
        /* index_on=no used to mean "hold nothing" while the volume still
         * mounted for the log and the statistics. On the RAM-tight XPRS-WiFi
         * boards the mount itself (sector caches, wear levelling) is heap the
         * radio needs, so off now means OFF: nothing mounts, nothing persists
         * to /idx until the owner turns it back on. */
        s_idx_none = true;
        err = ESP_OK;   /* deliberate, not a mount failure */
        ESP_LOGW(TAG, "archiver off by config: /idx not mounted, log and "
                      "statistics are not persisted");
    } else if (!(s_logring = xprs_big_calloc(1, LOGRING_N)) ||
               !(s_idxq    = xprs_big_calloc(IDXQ_N, sizeof *s_idxq)) ||
               !(s_page    = xprs_big_calloc(1, sizeof *s_page)) ||
               !(s_vdep    = xprs_big_calloc(VDEP_N, sizeof *s_vdep))) {
        /* The archiver's working memory, only wanted when it mounts. A board
         * that cannot afford it runs on without an archive, like index_on=no,
         * rather than aborting a station whose radios are fine. */
        s_idx_none = true;
        err = ESP_OK;
        ESP_LOGE(TAG, "archiver buffers did not fit: running without /idx");
    } else if (s_board->storage_mount) {
        s_idx_opening = true;
        s_idx_base = 0;
        err = s_board->storage_mount(&s_idx_base);
        s_idx_none = err == ESP_OK && s_idx_base == 0;
        if (s_idx_none)
            ESP_LOGW(TAG, "archive: none. This board's storage is too small "
                          "for one; the log and statistics are kept there");
    } else {
        s_idx_opening = true;
        err = xapp_mount_flash();
    }
    if (err == ESP_OK && !s_idx_none) {
        /* A boot that had to rebuild NVS keeps the damaged partition here,
         * so what the mirror does not carry can still be rescued offline. */
        xprs_nvs_rescue_write("/idx/nvs-lost.bin");
        /* Before the store opens: the walk below must not race its writer,
         * and the FAT VFS deadlocks a directory walk against one
         * (docs/esp32.md). */
        bool repair = s_idx_lost_mark == IDX_REPAIR_MAGIC;
        bool forced = repair || s_idx_lost_mark == IDX_LOST_MAGIC;
        s_idx_lost_mark = 0;
        if (forced && s_idx_own_flash)
            ESP_LOGE(TAG, "storage: the last run found space no file owns; "
                          "formatting");
        bool damaged = s_idx_own_flash && (idx_volume_damaged() || forced);
        xprsindex_set_volinfo(idx_volinfo);
        idx_note_load();
        s_index = idx_open();
        if (s_idx_migrate) idx_migrate_to_littlefs();
        else if (damaged)
            idx_rescue_and_format(repair ? "an owner asked for a repair (zd:repair)"
                                  : forced ? "the last run found space no file owns"
                                           : "the boot check found the volume damaged");
        xprsindex_set_own(s_index, s_call);
        xprsindex_set_mine(s_index, idx_is_ours);
        lease_seed();
        /* The FAT partition is ~11 MB here; leave room for the log + stats.
         * An always-on station sizes to the volume instead -- which on a board whose
         * archive is internal flash is barely more, and that IS the finding:
         * this board can serve the role, but not that depth. */
        s_idx_budget = idx_budget_now();
        xprsindex_set_max_bytes(s_index, s_idx_budget);
        if (!s_goss) {
            /* Beside the archive, in a directory that already exists:
             * this volume will not make a new one. The bucket names cannot
             * collide -- the index reads seg_* and its own index files. */
            s_goss = xgossip_open("/idx/xprs");
            xgossip_set_always_on(s_goss, idx_is_always_on());
        }
        if (s_index) {
            s_api_cfg.index = s_index;
            xprsindex_set_verifier(s_index, index_verifier);
            xprsidx_stats_t st;
            xprsindex_stats(s_index, &st);
            heap_mark("after index");
            ESP_LOGI(TAG, "archiver up: %lu packet%s held, epoch %c",
                     (unsigned long)st.count, st.count == 1 ? "" : "s",
                     st.epoch);
        }
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "archiver storage failed to mount: %s",
                 esp_err_to_name(err));
    }

    s_idx_opening = false;
    if (s_idxq_r != s_idxq_w)
        ESP_LOGI(TAG, "%d packet(s) heard while the store opened",
                 (s_idxq_w - s_idxq_r + IDXQ_N) % IDXQ_N);

    /* The first drain, the moment there is a file to drain into: everything
     * the station said while it was mounting is still in the ring. */
    mkdir("/idx/log", 0777);
    log_drain(true);

    xst_stats_load("/idx/stats.bin");
    /* The conversation, from whichever storage this board has: an SD card
     * where there is one, the internal flash where there is not. */
    xst_chat_load("/idx/chat.bin");
    esp_task_wdt_add(NULL);   /* a wedged storage task becomes a logged reboot */
    /* A carrier's working memory (LoRa boards only), and a firmware being
     * carried to another station when we restarted. */
#if CONFIG_XPRS_LORA
    if (s_board->lora && !s_cio) s_cio = xprs_big_calloc(1, sizeof *s_cio);
#endif
    if (!s_idx_none) carry_resume();

    uint32_t last_announce_s = 0;
    uint32_t last_life_save_s = 0;
    uint32_t last_claimask_s = 0;
    uint32_t last_claimask_all_s = 0;
    uint32_t last_logflush_s = 0;
    uint32_t last_stats_save_s = 0;
    uint32_t last_report_s = 0;
    for (;;) {
        /* Drain what the radios heard. Every add is a flash write, and on
         * a bench where four stations digipeat one another the queue can
         * refill faster than it drains -- so the watchdog is fed per
         * packet, not per pass. Without this the T-Deck sat in this loop
         * for the whole 90 s budget and rebooted with "idx did not reset
         * the watchdog" while the UI task was the one caught running
         * (2026-08-30, the first evening the Heltec V3 was on the air). */
        while (s_idxq_r != s_idxq_w) {
            int r = s_idxq_r;
            ble_back_for_visitor();
            /* 10.10.3: a removal in the public rooms, heard on any bearer. */
            if (!s_idxq[r].own) xapi_wc_public_heard(s_idxq[r].wire, s_idxq[r].len);
            if (s_index && xcfg_get_bool("index_on", true)) {
                /* Somebody else's mail is limited per sender and for
                 * everybody together, per hour (xmailcap.h): a flood must not
                 * push out the mail already waiting here. */
                char mfrom[XPRS_CALL_LEN] = "";
                bool other = !s_idxq[r].own &&
                             mail_of_other(s_idxq[r].wire, s_idxq[r].len,
                                           mfrom, sizeof mfrom);
                uint32_t hour = (uint32_t)(esp_timer_get_time() / 3600000000LL);
                if (other && !xmc_may(&s_mailcap, mfrom, hour)) {
                    /* refused: counted in s_mailcap */
                } else if (xprsindex_add3(s_index, s_idxq[r].wire, s_idxq[r].len,
                                          s_idxq[r].rssi, s_idxq[r].own,
                                          s_idxq[r].own ? (uint32_t)time(NULL) : 0,
                                          s_idxq[r].bearer) == XI_ADD_STORED) {
                    if (other) xmc_took(&s_mailcap, mfrom, hour);
                    char mto[XPRS_CALL_LEN] = "";
                    xprs_t mp;
                    if (xprs_parse(s_idxq[r].wire, s_idxq[r].len, &mp) &&
                        xprs_get_str(&mp, "d", mto, sizeof mto) && mto[0] &&
                        !is_self(mto))
                        rel_mail_arrived(mto);
                }
            }
            /* 12.7.1: a sealed letter left here first-hand is kept, and its
             * author is told so, once, on the bearer it came on: a signed
             * observation naming the letter. Somebody leaving word for a
             * person who is not here has nothing else to go by. */
            {
                char lid[XPRS_ID_LEN] = "", lfrom[XPRS_CALL_LEN] = "";
                int lb = 0;
                if (s_index && xprsindex_left_take(s_index, lid, sizeof lid,
                                                   lfrom, sizeof lfrom, &lb)) {
                    char w[XPRSIDX_WIRE_MAX + 1], ts[32];
                    time_field(ts, sizeof ts);
                    xprs_t p;
                    xprs_init(&p);
                    xprs_put(&p, "t", "observation");
                    xprs_put(&p, "f", s_call);
                    xprs_put(&p, "d", lfrom);
                    xprs_put_fields(&p, ts);
                    xprs_put(&p, "s", "held");
                    xprs_put(&p, "r", lid);
                    int n = xprs_encode(&p, w, sizeof w);
                    if (n > 0) {
                        n = sign_wire(w, n, sizeof w);
                        const char *bn = lb == XI_B_BLE ? "ble" : lb == XI_B_ESPNOW ? "espnow"
                                       : lb == XI_B_LORA ? "lora" : "lan";
                        idx_air(bn, w, n);
                        ESP_LOGI(TAG, "kept a letter from %s (%s): told them (12.7.1)", lfrom, lid);
                    }
                }
            }
            /* A warning or notice may be a standing alert or the withdrawal
             * of one (25.3): what stands is re-read once it is on the
             * volume, which the index's writer does a few seconds later. */
            if (xprs_is_type(s_idxq[r].wire, s_idxq[r].len, "warning") ||
                xprs_is_type(s_idxq[r].wire, s_idxq[r].len, "info")) {
                s_alrt_due_s = (uint32_t)(esp_timer_get_time() / 1000000) + 10;
                s_alrt_dirty = true;
            }
            s_idxq_r = (r + 1) % IDXQ_N;
            esp_task_wdt_reset();
        }

        /* Say what this station serves, every ten minutes (section 36). */
        uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
        /*
         * 25.9: a station with no owner says so, and waits to be claimed.
         *
         * `scope:local` because a claim is made by somebody standing next to
         * the box, and on the local bearers only for the same reason -- an
         * unclaimed station announced over LoRa or through a hub is offering
         * itself to whoever answers first, from anywhere. Signed, so the
         * claim that comes back is answering THIS station rather than a
         * forgery of it.
         *
         * Metered like any other unasked traffic (31): every two minutes
         * while nobody owns it, and never again once somebody does. A board
         * flashed on a bench is claimed in the first minutes of its life;
         * one left unclaimed for a year should not still be shouting every
         * ten seconds.
         */
        /* First ask a quarter of a minute in, because whoever flashed it is
         * standing there with a phone; then every two minutes. `k:` is the
         * key a phone checks the callsign against and seals a password to
         * (11.9, 11.10). */
        /*
         * On Bluetooth it is asked every half minute, the beacon's own
         * cadence (section 30), because an advertisement lasts only until the
         * next one replaces it: a station that digipeats replaces its own
         * frame within a second, and a phone scanning half a second in every
         * five caught one ask in several (seen on the C3 on a four-station
         * bench, 2026-09-11). The LAN and ESP-NOW keep two minutes.
         */
        ble_duty_apply();                   /* a no-op unless the link moved */
        if (!pol_owned() && now_s >= 15 &&
            (!last_claimask_s || now_s - last_claimask_s >= 30)) {
            bool all = !last_claimask_all_s || now_s - last_claimask_all_s >= 120;
            last_claimask_s = now_s;
            if (all) last_claimask_all_s = now_s;
            char w[XPRS_MAX_WIRE + 1], ts[32];
            time_field(ts, sizeof ts);
            xprs_t p;
            xprs_init(&p);
            xprs_put(&p, "t", "request");
            xprs_put(&p, "f", s_call);
            xprs_put(&p, "q", "owner");
            xprs_put(&p, "scope", "local");
            xprs_put_fields(&p, ts);
            xprs_put(&p, "k", nostr_keys_get_npub());
            int n = xprs_encode(&p, w, sizeof w);
            if (n > 0) {
                n = sign_wire(w, n, sizeof w);
                if (all) {
                    xprslan_send(w, n);
                    if (xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON)) xprsnow_send(w, n);
                    ESP_LOGW(TAG, "unowned: asking to be claimed (11.9)");
                }
                if (xprsble_is_active()) xprsble_send(w, n);
            }
        }

        /* The board's own readings, if it has sensors (xapp_board_t.report).
         * Here and not on the board's task because a report is signed, and
         * signing is curve work for this task (docs/esp32.md). */
        if (s_board->report) {
            uint32_t every = report_every_s();
            if (every && now_s - last_report_s >= every) {
                last_report_s = now_s;
                air_report();
            }
        }

        /* The first one twenty seconds in: a phone setting a fresh station
         * up wants its firmware and its archive size now, not in ten
         * minutes. Then every ten minutes. */
        if (s_index && xcfg_get_bool("index_on", true) &&
            (last_announce_s ? now_s - last_announce_s >= 600 : now_s >= 20)) {
            last_announce_s = now_s;
            xprsidx_stats_t st;
            xprsindex_stats(s_index, &st);
            char w[XPRSIDX_WIRE_MAX + 1];
            /* `mail:` (10.6.5) says there is something to collect, so a
             * station in earshot learns mail exists without asking. Bounded
             * count: the field is a hint, and 99 is as much as a hint needs
             * to carry. Omitted when there is nothing, as the section says. */
            int held = xprsindex_mail_count(s_index, NULL, 99, acked_has);
            s_mail_held = held;             /* for the beacons, read here only */
            /* 25.9: the owner may say what this station announces it does.
             * Unset is the default, and `none` is a station that announces
             * nothing -- still a good citizen by 31.2. */
            const char *serve = xcfg_get("serve", "");
            char sbuf[48];
            /* `archive`, and nothing above it: section 13's serve:
             * vocabulary has no word for scale, and 12.9.4 settles why --
             * an always-on archiver is recognised by its QUALITIES, "None
             * of this is a separate role." This used to air `archive,super`,
             * a word only this project's own receivers understood, while
             * `count:` and `uptime:` on the very same beacon already carry
             * the depth and the wakefulness a reader needs. */
            mt_mesh_stats_t mts;
            mc_mesh_stats_t mcs;
            /* The network word rides only while that bridge is the running
             * one, so `serve:` says what this station can do for somebody
             * NOW (XPRS.md 14.8). A station taking turns can do both, and
             * says both: a reader deciding where to send a message needs
             * to know this station reaches that network at all, and the
             * fact that it is there half the time is not a claim `serve:`
             * has the grammar to make. */
            char mesh_buf[24] = "";
            int mn = 0;
            xprslora_rotate_t rot;
            if (xprslora_rotate_state(&rot)) {
                for (uint8_t i = 0; i < rot.n; i++) {
                    const char *w1 = NULL;
                    if (rot.modes[i] == XPRSLORA_MODE_MESHTASTIC &&
                        xcfg_get_bool("mt_bridge", true)) w1 = ",meshtastic";
                    else if (rot.modes[i] == XPRSLORA_MODE_MESHCORE &&
                             xcfg_get_bool("mc_bridge", true)) w1 = ",meshcore";
                    if (w1) mn += snprintf(mesh_buf + mn,
                                           sizeof mesh_buf - (size_t)mn,
                                           "%s", w1);
                }
            } else {
                /* Two independent appends, not a chain. A station in `both`
                 * mode reaches both networks at once and must say both,
                 * for the same reason a rotating one does: a reader
                 * deciding where to send a message needs to know this
                 * station reaches that network at all. The stats call is
                 * the question "does the running mode serve this network",
                 * which is the bearer's to answer. */
                if (xprslora_mt_stats(&mts) &&
                    xcfg_get_bool("mt_bridge", true))
                    mn += snprintf(mesh_buf + mn, sizeof mesh_buf - (size_t)mn,
                                   ",meshtastic");
                if (xprslora_mc_stats(&mcs) &&
                    xcfg_get_bool("mc_bridge", true))
                    mn += snprintf(mesh_buf + mn, sizeof mesh_buf - (size_t)mn,
                                   ",meshcore");
            }
            const char *mesh_word = mesh_buf;
            if (!serve[0])
                snprintf(sbuf, sizeof sbuf, "archive%s", mesh_word);
            else
                snprintf(sbuf, sizeof sbuf, "%s", serve);
            if (strcmp(sbuf, "none") == 0) { last_announce_s = now_s; goto no_announce; }
            char cnt[12], mailv[12] = "", diag[96];
            snprintf(cnt, sizeof cnt, "%lu", (unsigned long)st.count);
            if (held > 0) snprintf(mailv, sizeof mailv, "%d", held);
            /* uptime, health word, last crash: a few bytes on a packet that
             * goes out anyway, so a sick node is visible without an ask. */
            xdiag_beacon_fields(diag, (int)sizeof diag);
            xprs_t p;
            xprs_init(&p);
            xprs_put(&p, "t", "service");
            xprs_put(&p, "f", s_call);
            xprs_put(&p, "serve", sbuf);
            xprs_put(&p, "count", cnt);
            xprs_put(&p, "fw", xota_version());
            xprs_put(&p, "mail", mailv);
            int head = p.n;
            xprs_put_fields(&p, diag);
            int n = xprs_encode(&p, w, sizeof w);
            if (n <= 0) { p.n = head; n = xprs_encode(&p, w, sizeof w); }
            if (n <= 0) goto no_announce;
            n = sign_wire(w, n, sizeof w);
            xprsnow_send(w, n);
            xprslan_send(w, n);
            /* And on Bluetooth: a phone setting this station up may hear it
             * nowhere else, and fw: and count: ride this packet alone. Once
             * every ten minutes is a beacon's cost, not a relay's. */
            if (xprsble_is_active()) xprsble_send(w, n);
            /* And where the internet can hear it. Without this the service
             * beacon reaches ESP-NOW and the LAN only -- the two transports
             * whose listeners are, by definition, already in the room. A
             * station whose peers are all remote (36.12.2) could not learn
             * this archive existed, which for an always-on archiver is the whole point. */
            if (xprsrns_is_up()) xprsrns_send(w, n);
        }
no_announce:

        if (s_qid_pending) {
            s_qid_pending = false;
            air_identity();
        }

        /* 25.9: the policy this station's owner set, on request. */
        if (s_qpol.pending) {
            char to[XPRS_CALL_LEN], bearer[8];
            snprintf(to, sizeof to, "%s", (const char *)s_qpol.to);
            snprintf(bearer, sizeof bearer, "%s", (const char *)s_qpol.bearer);
            s_qpol.pending = false;
            char w[XPRS_MAX_WIRE + 1], ts[32];
            time_field(ts, sizeof ts);
            xprs_t p;
            xprs_init(&p);
            xprs_put(&p, "t", "observation");
            xprs_put(&p, "f", s_call);
            xprs_put(&p, "d", to);
            xprs_put_fields(&p, ts);
            xprs_put(&p, "s", "policy");
            xprs_put_fields(&p, pol_keys());
            int n = xprs_encode(&p, w, sizeof w);
            if (n > 0) {
                n = sign_wire(w, n, sizeof w);
                idx_air(bearer, w, n);
            }
        }

        /* Where the station is: ask the owners' phones the page named. */
        if (s_posask.pending) {
            s_posask.pending = false;
            for (int i = 0; i < s_posask.n; i++) {
                char w[XPRS_MAX_WIRE + 1], ts[32];
                time_field(ts, sizeof ts);
                xprs_t p;
                xprs_init(&p);
                xprs_put(&p, "t", "request");
                xprs_put(&p, "f", s_call);
                xprs_put(&p, "d", s_posask.to[i]);
                xprs_put_fields(&p, ts);
                xprs_put(&p, "q", "pos");
                int n = xprs_encode(&p, w, sizeof w);
                if (n <= 0) continue;
                n = sign_wire(w, n, sizeof w);
                idx_air(s_posask.bearer[i], w, n);
                ESP_LOGI(TAG, "pos: asked %s on %s", s_posask.to[i], s_posask.bearer[i]);
            }
        }
        /* And its answer, if it is the one asked for. */
        if (s_posans.pending) {
            xprs_t p;
            char f[XPRS_CALL_LEN] = "", pos[40] = "";
            const char *why = NULL;
            if (!xprs_parse(s_posans.wire, s_posans.len, &p)) why = "does not parse";
            else if (!xprs_get_str(&p, "f", f, sizeof f)) why = "no f:";
            else if (now_s - s_posask.at_s > POSASK_WAIT_S) why = "too late";
            else if (!xprs_get_str(&p, "pos", pos, sizeof pos) || !strchr(pos, ',')) why = "no pos:";
            else if (!any_key(f) || !xprsid_verify(&p, any_key(f))) why = "does not verify";
            else if (!xwc_pos_found(pos)) why = "not a position";
            s_posans.pending = false;
            if (why) ESP_LOGW(TAG, "pos: answer from %s ignored: %s", f, why);
            else {
                s_posask.at_s = 0;
                ESP_LOGI(TAG, "pos: the station's point is now %s's (the page decides what is shared)", f);
            }
        }

#ifdef XPRSBLE_RX_TRACE
        {
            extern void tn_hci_trace_dump(void);
            static uint32_t last_tr;
            if (now_s - last_tr >= 30) { last_tr = now_s; tn_hci_trace_dump(); }
        }
#endif
        /* A key binding heard on the air, checked here (identity_heard). */
        for (int i = 0; i < IDENT_SLOTS; i++) {
            if (!s_ident[i].pending) continue;
            identity_apply(i);
            s_ident[i].pending = false;
        }

        /* 25.9: a cmd:set carrying policy keys. */
        if (s_pol.pending) {
            char wire[XPRS_MAX_WIRE + 1], bearer[8];
            int wlen = s_pol.len;
            memcpy(wire, (const char *)s_pol.wire, (size_t)wlen);
            wire[wlen] = 0;
            snprintf(bearer, sizeof bearer, "%s", (const char *)s_pol.bearer);
            s_pol.pending = false;
            cmdset_apply(wire, wlen, bearer);
            /* The deepest frame this task has: parse, decrypt, verify, sign
             * and answer. Measured, because docs/esp32.md says a stack is
             * sized by overflowing it and an overflow here is a reboot loop
             * that reads as a station that answers, then stops. */
            s_idx_stack_free = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
            static bool said;
            if (!said) {
                said = true;
                ESP_LOGW(TAG, "idx stack after cmd:set: %u bytes never used",
                         (unsigned)s_idx_stack_free);
            }
        }

        wk_tick();
        /* [lora] local can change at run time; the archive and the rooms
         * both read LoRa's class from it (XPRS.md 9.11.1). */
        {
            bool ll = xcfg_get_bool("lora_local", false);
            xst_set_lora_local(ll);
            if (s_index) xprsindex_set_lora_local(s_index, ll);
        }

        /* 11.10: the end of a join somebody is waiting on. */
        if (s_wjoin.active) {
            int code = 0;
            const char *why = NULL;
            bool over = s_wjoin.fails >= 3 ||
                        (int32_t)(now_ms() - s_wjoin.deadline_ms) >= 0;
            if (s_wjoin.got_ip) {
                /* Up: on the new network, or back on the old one after the
                 * new one failed, in which case the answer is still a 500
                 * and the state it carries says where the station is. */
                code = s_wjoin.reverting ? 500 : 200;
                if (s_wjoin.reverting) why = wifi_fail_word(s_wjoin.fail_reason);
            } else if (over && !s_wjoin.reverting && s_wjoin.prev_ssid[0]) {
                s_wjoin.fail_reason = s_wjoin.fails ? s_wjoin.reason : 0;
                ESP_LOGW(TAG, "join failed (%s): back to the network that worked",
                         s_wjoin.fails ? wifi_fail_word(s_wjoin.reason) : "no answer");
                xcfg_set("ssid", s_wjoin.prev_ssid);
                xcfg_set("pass", s_wjoin.prev_pass);
                snprintf(s_ssid, sizeof s_ssid, "%s", s_wjoin.prev_ssid);
                snprintf(s_pass, sizeof s_pass, "%s", s_wjoin.prev_pass);
                s_wjoin.reverting = true;
                s_wjoin.fails = 0;
                s_wjoin.deadline_ms = now_ms() + 30000;
                wifi_rejoin();
            } else if (over) {
                code = 500;
                why = s_wjoin.reverting ? wifi_fail_word(s_wjoin.fail_reason)
                    : s_wjoin.fails ? wifi_fail_word(s_wjoin.reason) : "could not join";
                if (!s_wjoin.reverting) {
                    /* Failed with nothing up to go back to: drop the name
                     * that did not work, back to the last one that did (the
                     * settings hold only those), and the down-branch of
                     * wk_tick walks the remembered ones from there. */
                    snprintf(s_ssid, sizeof s_ssid, "%s", xcfg_get("ssid", ""));
                    snprintf(s_pass, sizeof s_pass, "%s", xcfg_get("pass", ""));
                    s_sta_fails = 3;           /* this one is not worth three more */
                    s_wk_next_ms = 0;
                    if (s_ssid[0]) wifi_rejoin();
                    else {
                        wifi_config_t wc = {0};
                        if (s_sta_retry) esp_timer_stop(s_sta_retry);
                        esp_wifi_disconnect();
                        esp_wifi_set_config(WIFI_IF_STA, &wc);
                    }
                }
            }
            if (code) {
                s_wjoin.active = false;
                memset(s_wjoin.prev_pass, 0, sizeof s_wjoin.prev_pass);
                s_wjoin.prev_ssid[0] = 0;
                char st[160];
                setup_state(st, sizeof st);
                if (s_wjoin.to[0]) {
                    cmdset_result(s_wjoin.to, s_wjoin.bearer, s_wjoin.id, "", code, st, why);
                } else {
                    /* Asked at the station (the hotspot page or the screen):
                     * nobody to air an answer to; both read it from here. */
                    snprintf(s_wweb_why, sizeof s_wweb_why, "%s", why ? why : "");
                    s_wweb_state = code == 200 ? WWEB_JOINED : WWEB_FAILED;
                }
                ESP_LOGW(TAG, "join for %s: %d %s",
                         s_wjoin.to[0] ? s_wjoin.to : "the station's page or screen", code, why ? why : st);
            }
        }

        /* 11.10: the hotspot, switched after its answer went out. */
        if (s_ap_want >= 0) {
            int want = s_ap_want;
            s_ap_want = -1;
            ap_apply(want == 1);
        }

        /* 11.10: a new key or a new LoRa mode is taken at a restart, once
         * the 202 has had the four seconds it needs to leave. */
        if (s_rekey_reboot && (int32_t)(now_ms() - s_rekey_at_ms) >= 0) {
            ESP_LOGW(TAG, "restarting to take %s", s_restart_why);
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
        if (s_keyres_due) keyres_step(now_s);

        /* The q:mail answer (13.12.3): one observation, signed, saying how
         * much is held. Zero is answered rather than met with silence --
         * "nothing for you" and "did not hear you" are different facts. */
        if (s_qmail.pending) {
            char call[XPRS_CALL_LEN], to[XPRS_CALL_LEN], bearer[8];
            snprintf(call, sizeof call, "%s", (const char *)s_qmail.call);
            snprintf(to, sizeof to, "%s", (const char *)s_qmail.to);
            snprintf(bearer, sizeof bearer, "%s", (const char *)s_qmail.bearer);
            s_qmail.pending = false;
            int held = (s_index && xcfg_get_bool("index_on", true))
                     ? xprsindex_mail_count(s_index, call, 99, acked_has) : 0;
            char w[XPRSIDX_WIRE_MAX + 1];
            char ts[32];
            time_field(ts, sizeof ts);   /* ts:, or epoch: with no clock */
            char heldv[12];
            snprintf(heldv, sizeof heldv, "%d", held);
            xprs_t p;
            xprs_init(&p);
            xprs_put(&p, "t", "observation");
            xprs_put(&p, "f", s_call);
            xprs_put(&p, "d", to);
            xprs_put_fields(&p, ts);
            xprs_put(&p, "s", "mail");
            xprs_put(&p, "mail", heldv);
            xprs_put(&p, "only", call);
            int n = xprs_encode(&p, w, sizeof w);
            if (n > 0) {
                n = sign_wire(w, n, sizeof w);
                idx_air(bearer, w, n);
            }
        }

        /* 13.7: a receipt we heard. The signature is what makes it mean
         * anything -- an unverifiable one changes nothing, because otherwise
         * anybody who could forge an s:ack could delete a message from every
         * carrier holding it. */
        if (s_rcpt_in.pending) {
            s_rcpt_in.pending = false;
            esp_task_wdt_reset();
            xprs_t rp;
            char r[XPRS_ID_LEN] = "", from[XPRS_CALL_LEN] = "";
            if (xprs_parse(s_rcpt_in.wire, s_rcpt_in.len, &rp) &&
                xprs_get_str(&rp, "r", r, sizeof r) &&
                xprs_get_str(&rp, "f", from, sizeof from)) {
                if (verified(&rp)) {
                    acked_note(r);
                    ESP_LOGI(TAG, "receipt from %s: %s arrived, released "
                                  "(13.7)", from, r);
                } else {
                    /* Not an error: we may simply not hold their key yet.
                     * Says so rather than passing silently, because a
                     * station whose receipts never land looks exactly like
                     * one that never sends them. */
                    ESP_LOGW(TAG, "receipt for %s from %s unverifiable -- "
                                  "still holding", r, from);
                }
            }
        }

        /* 13.7.1: acknowledge a direct message from a station we correspond
         * with. Signed, because an unsigned ack is worth less than none. */
        if (s_rcpt_out.pending) {
            s_rcpt_out.pending = false;
            esp_task_wdt_reset();
            xprs_t mp;
            char from[XPRS_CALL_LEN] = "", id[XPRS_ID_LEN] = "";
            if (xprs_parse(s_rcpt_out.wire, s_rcpt_out.len, &mp) &&
                xprs_get_str(&mp, "f", from, sizeof from) &&
                xprs_id_of(s_rcpt_out.wire, s_rcpt_out.len, id)) {
                char w[XPRS_MAX_WIRE + 1], ts[24];
                time_field(ts, sizeof ts);
                xprs_t *p = &mp;     /* read; now the answer is built in it */
                xprs_init(p);
                xprs_put(p, "t", "receipt");
                xprs_put(p, "f", s_call);
                xprs_put(p, "d", from);
                xprs_put_fields(p, ts);
                xprs_put(p, "r", id);
                xprs_put(p, "s", "ack");
                int n = xprs_encode(p, w, sizeof w);
                if (n > 0 && n <= XPRS_MAX_WIRE) {
                    n = sign_wire(w, n, (int)sizeof w);
                    idx_air(s_rcpt_out.bearer, w, n);
                    ESP_LOGI(TAG, "acked %s to %s on %s (13.7.1)",
                             id, from, s_rcpt_out.bearer);
                }
            }
        }

        /* 36.8.1: a recipient was heard; re-air what the index holds FOR
         * them, paced, on the bearer they were heard on. The stored wires are
         * the authors' originals, re-signed by nobody -- we only add via:.
         *
         * What ends the retries here is REL_THROTTLE_SEC, a timer, and not
         * the 13.7 receipt it should be: this station composes no
         * t:receipt s:ack for a t:message, only xprs_chan does, and only for
         * a 23.7 channel move. It hears the receipts its Flutter peers send
         * and does nothing with them. Until that is built, held mail stops
         * being re-aired because time passed, not because it arrived. */
        /* A visitor heard through the API (api_heard): our own LAN is its
         * own witness (36.9.4), so the gossip gets a direct sighting on
         * lan -- L2 and L3, this station the gateway -- which is what lets
         * another archiver's `cmd:history only:<visitor>` find us. */
        if (s_apih.pending) {
            char acall[XPRS_CALL_LEN];
            snprintf(acall, sizeof acall, "%s", (const char *)s_apih.call);
            s_apih.pending = false;
            xgossip_note_direct(s_goss, acall, s_call, "lan",
                                (uint32_t)(esp_timer_get_time() / 1000000));
            if (s_index) xprsindex_serve_touch(s_index, acall, xst_epoch_now());
        }
        vdep_tick();

        if (s_rel.pending && s_index && xcfg_get_bool("index_on", true)) {
            char rcall[XPRS_CALL_LEN], rbearer[8];
            snprintf(rcall, sizeof rcall, "%s", (const char *)s_rel.call);
            snprintf(rbearer, sizeof rbearer, "%s", (const char *)s_rel.bearer);
            s_rel.pending = false;
            xprsidx_query_t q = {
                .type = -1,
                /* A receipt is mail too (13.7): the "delivered" a sender
                 * who walked away is owed. Without it a station that held
                 * the receipt said nothing when the sender came back, and
                 * the tick waited for some other station to repeat it. */
                .types = xprsidx_type_mask("message,receipt"),
                /* Addressed TO them. `only:` also matched what they wrote,
                 * and a station's own receipts and messages, newest first,
                 * filled the page of four: the letter held for them was
                 * never on it, nothing went out, and the round ended for
                 * ten minutes (bench, 2026-12-10). */
                .to = rcall,
                .asker = rcall,          /* xi_may_serve: their own mail */
                /* Where the last page stopped: mail older than the oldest
                 * we handed over. Zero on the first sighting of a round. */
                .until_ts = rel_resume_of(rcall),
                .limit = REL_PAGE,
                .newest_first = true,
            };
            if (q.until_ts) q.until_ts--;      /* strictly older */
            s_page->n = 0;
            s_page->more = false;
            s_page->reach = bearer_reach(rbearer);
            xprsindex_query(s_index, &q, hist_collect, NULL);
            int aired = 0;
            uint32_t oldest = 0;               /* of the page, where the next one resumes */
            /* The authors whose identity went out with this page. */
            char keyed[4][XPRS_CALL_LEN];
            int nkeyed = 0;
            for (int i = 0; i < s_page->n; i++) {
                /* only: matched from OR to; mail is what carries d:THEM.
                 * Their own sayings are not deliveries. */
                xprs_t mp;
                char mto[16] = "";
                if (!xprs_parse(s_page->wire[i], s_page->len[i], &mp)) continue;
                /* The resume mark counts every row on the page, aired or
                 * not: a page of four already delivered must still lead to
                 * the older ones behind it. */
                {
                    char pts[24] = "";
                    if (xprs_get_str(&mp, "ts", pts, sizeof pts)) {
                        uint32_t t = xprsindex_ts_to_epoch(pts, (int)strlen(pts));
                        if (t && (!oldest || t < oldest)) oldest = t;
                    }
                }
                if (!xprs_get_str(&mp, "d", mto, sizeof mto)) continue;
                if (strncasecmp(mto, rcall, strlen(rcall)) != 0) continue;
                /* 13.3: "the recipient's s:ack releases carriers still
                 * holding a copy". Without this the release is ended by a
                 * clock, and the same packet goes out every REL_THROTTLE_SEC
                 * for as long as the board holds it. */
                char relid[XPRS_ID_LEN] = "";
                if (xprs_id_of(s_page->wire[i], s_page->len[i], relid) &&
                    acked_has(relid)) continue;
                /* A receipt is handed to its writer once (nothing
                 * acknowledges a receipt), and not past three days: a writer
                 * gone that long has given the message up. The phone's rule
                 * is XprsMailbox.handOverOnce / receiptMaxAge. */
                char rtype[12] = "";
                xprs_type(&mp, rtype, sizeof rtype);
                const bool is_rcpt = strcmp(rtype, "receipt") == 0;
                if (is_rcpt) {
                    char rts[24] = "";
                    time_t nowt = time(NULL);
                    if (xprs_get_str(&mp, "ts", rts, sizeof rts) &&
                        nowt > 1700000000) {
                        uint32_t t = xprsindex_ts_to_epoch(rts, (int)strlen(rts));
                        if (t && (uint32_t)nowt - t > RCPT_MAX_AGE_S) continue;
                    }
                }
                /* A sealed letter opens only against its author's key, and
                 * the reader may never have heard its author: the identity
                 * this station kept with the letter goes out first, once an
                 * author a page, as the relayed packet it is. */
                char mfrom[XPRS_CALL_LEN] = "";
                int xl = 0;
                if (xprs_get(&mp, "x", &xl) &&
                    xprs_get_str(&mp, "f", mfrom, sizeof mfrom) && mfrom[0]) {
                    bool had = false;
                    for (int k = 0; k < nkeyed; k++)
                        if (strcasecmp(keyed[k], mfrom) == 0) had = true;
                    if (!had && nkeyed < 4) {
                        snprintf(keyed[nkeyed], sizeof keyed[0], "%s", mfrom);
                        nkeyed++;
                        static one_wire_t idw;
                        idw.len = 0;
                        xprsidx_query_t iq = {
                            .type = -1,
                            .types = xprsidx_type_mask("identity"),
                            .from = mfrom,
                            .limit = 1,
                            .newest_first = true,
                        };
                        xprsindex_query(s_index, &iq, one_wire_collect, &idw);
                        char idrel[XPRS_MAX_WIRE + 1];
                        int idn = idw.len > 0
                            ? xprs_append_via(idw.wire, idw.len, s_call, idrel, (int)sizeof idrel)
                            : 0;
                        if (idn > 0) {
                            vTaskDelay(pdMS_TO_TICKS(1000));
                            esp_task_wdt_reset();
                            idx_air(rbearer, idrel, idn);
                            ESP_LOGI(TAG, "  with the identity of %s, who wrote it", mfrom);
                        }
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(1500));
                esp_task_wdt_reset();
                /* 36.8.1: "via: gains the holder's callsign, the 13.1 budget
                 * and the 13.2 loop check apply". We are handing on someone
                 * else's mail, so the recipient must be able to tell this
                 * copy came through us rather than from the author directly
                 * -- and a copy that comes back to us is then recognisably
                 * ours and stops. Appended here and not inside idx_air(),
                 * whose other callers air packets we WROTE (a cmd result,
                 * an archive reply): via: on those would claim we relayed
                 * our own saying. 250 bytes is XPRS_MAX_WIRE; when our
                 * callsign no longer fits, the row stays held rather than
                 * going out mislabelled as direct. */
                char rel[XPRS_MAX_WIRE + 1];
                int rn = xprs_append_via(s_page->wire[i], s_page->len[i],
                                         s_call, rel, (int)sizeof rel);
                if (rn <= 0) {
                    /* Refused: either we are already in this copy's via:
                     * (13.2 -- it came back to us after we relayed it) or the
                     * type's hop budget is spent (13.1). Either way it stays
                     * held, and a row that can never leave is worth a line:
                     * silent non-delivery is the failure that costs a day. */
                    ESP_LOGW(TAG, "held for %s: via: refused, staying put",
                             rcall);
                    continue;
                }
                /* The tail, because via: and m: live at the END of a wire
                 * and idx_air's line stops at 70 chars -- which is why a
                 * release that went out mislabelled as direct was invisible
                 * for as long as it was. */
                ESP_LOGI(TAG, "  released via:%s ...%s", s_call,
                         rel + (rn > 80 ? rn - 80 : 0));
                idx_air(rbearer, rel, rn);
                aired++;
                if (is_rcpt && relid[0]) acked_note(relid);   /* handed over */
            }
            /* A full page means there is more behind it: resume there, and
             * come back sooner than the idle period. A short one is the end
             * of the round -- forget the mark so the next sighting starts at
             * the newest again, which is also how mail that arrived while
             * this drained gets its turn. */
            if (s_page->n >= REL_PAGE && oldest)
                rel_resume_set(rcall, oldest, REL_MORE_SEC);
            else
                rel_resume_set(rcall, 0, REL_THROTTLE_SEC);
            if (aired)
                ESP_LOGI(TAG, "released %d held for %s on %s%s (36.8.1)",
                         aired, rcall, rbearer,
                         (s_page->n >= REL_PAGE && oldest) ? ", more to come" : "");
        } else if (s_rel.pending) {
            s_rel.pending = false;   /* index down: the slot must not latch */
        }

        /* 25.3: what stands, and who is owed it. Re-read when a warning or
         * notice was archived or the policy changed, and every ten minutes,
         * which is how an alert past its until: (or an owner set with a
         * cable) is noticed without a timer of its own. */
        {
            static uint32_t alrt_at_s;
            const uint32_t t_s = (uint32_t)(esp_timer_get_time() / 1000000);
            const bool idx_up = s_index && xcfg_get_bool("index_on", true);
            if (idx_up && s_alrt_give.pending) {
                char gcall[XPRS_CALL_LEN], gbearer[8];
                snprintf(gcall, sizeof gcall, "%s", (const char *)s_alrt_give.call);
                snprintf(gbearer, sizeof gbearer, "%s", (const char *)s_alrt_give.bearer);
                /* The give rescans first; an alert archived in the last few
                 * seconds is not on the volume yet and keeps its rescan. */
                if ((int32_t)(t_s - s_alrt_due_s) >= 0) s_alrt_dirty = false;
                alrt_give(gcall, gbearer);
                s_alrt_give.pending = false;
                alrt_at_s = t_s;
            } else if (idx_up && ((s_alrt_dirty && (int32_t)(t_s - s_alrt_due_s) >= 0) ||
                                  t_s - alrt_at_s >= 600)) {
                s_alrt_dirty = false;
                int pick[ALRT_MAX];
                uint32_t pick_id[ALRT_MAX];
                const uint8_t was = s_alrt.n;
                const int n = alrt_scan(pick, pick_id);
                if (n != was)
                    ESP_LOGI(TAG, "alerts: %d standing (25.3)", n);
                alrt_at_s = t_s;
            } else if (!idx_up) {
                s_alrt_give.pending = false;   /* must not latch */
            }
        }

        /*
         * Every ask leaves the queue on EVERY path out, not only the one
         * that answers. This used to be a single slot set on accept and
         * cleared only inside idx_answer_history(), which is not reached
         * with the index unmounted or the archiver switched off -- so it
         * latched, the "one at a time" guard dropped every later ask, and
         * the station went silent for good with no 404, no 429 and nothing
         * in the log. Say so instead: an archiver that cannot serve is over
         * budget as far as the asker is concerned.
         */
        while (s_askq_n) {
            const uint8_t r = s_askq_r;
            if (s_index && xcfg_get_bool("index_on", true)) {
                idx_answer_history(s_askq[r].wire, s_askq[r].len,
                                   s_askq[r].bearer);
            } else {
                idx_refuse_history(s_askq[r].wire, s_askq[r].len,
                                   s_askq[r].bearer, "archive unavailable");
            }
            s_askq_r = (uint8_t)((r + 1) % ASKQ_MAX);
            s_askq_n--;
        }

        /* Gossip's card work, on the task that owns the volume. Queued on
         * whichever radio task heard the packet; written here (esp32.md:
         * never write from the task that heard it). ONE sighting per pass:
         * each is seconds of FAT syncs on internal flash, and twelve in a row
         * held this task for 36-59 s -- the archive ring above overflowed
         * and dropped a hotspot visitor's message, and the watchdog was a
         * second away (xgossip.h). And only while the archive's own ring
         * is nearly empty: what the hotspot chat reads goes first, and a
         * sighting that waits too long is dropped and counted by gossip,
         * which is best-effort by design. */
        if ((s_idxq_w - s_idxq_r + IDXQ_N) % IDXQ_N <= 2)
            xgossip_pump_some(s_goss, 1);

        /* And the one that did not fit while all of that was airing. */
        if (s_ask_over_pending) {
            s_ask_over_pending = false;
            idx_refuse_history(s_ask_over.wire, s_ask_over.len,
                               s_ask_over.bearer, "already replaying");
        }

        /* The verify, the decision and the answer for a parked update --
         * on this task because it can afford the curve work. */
        if (s_upd.pending) {
            s_upd.pending = false;
            xprs_t up;
            ESP_LOGW(TAG, "cmd:update taken up on idx_task");
            if (xprs_parse(s_upd.wire, s_upd.len, &up)) {
                char id[8] = "", from[16] = "";
                int prev = 0;
                xauth_verdict_t v = xauth_check(&up, s_call, id, from, &prev);
                ESP_LOGW(TAG, "cmd:update from %s -> verdict %d", from, (int)v);
                if (v == XAUTH_REPEAT)
                    ota_answer(from, s_upd.bearer, id, prev, NULL);
                else if (v == XAUTH_403)
                    ota_answer(from, s_upd.bearer, id, 403,
                               "not on the allow list");
                else if (v == XAUTH_408)
                    ota_answer(from, s_upd.bearer, id, 408, NULL);
                else if (v == XAUTH_OK) {
                    char ver[24] = "", url[160] = "";
                    xprs_get_str(&up, "ver", ver, sizeof ver);
                    xprs_get_str(&up, "url", url, sizeof url);
                    xota_code_t code = xota_request(ver[0] ? ver : NULL,
                                                    url[0] ? url : NULL,
                                                    from, s_upd.bearer, id);
                    xauth_remember(id, (int)code);
                    ota_answer(from, s_upd.bearer, id, (int)code,
                               code == XOTA_BUSY ? "updating already" : NULL);
                }
                /* XAUTH_SILENT: nothing at all, deliberately. */
            }
        }

        /* The diagnostics asks: verdict and, when a page is open, its next
         * frame. Same task, same reason -- it can afford the curve work. */
        xdiag_pump((uint32_t)(esp_timer_get_time() / 1000));

        /* An install, if one was asked for: minutes of flash work on the
         * task that already owns the card. */
        xota_poll();
        /* A firmware carried for another station: verdicts, the target's
         * answers, and the paced transfer itself. */
        carry_poll();
        /* And the unattended one: the publisher's folder, over Reticulum
         * (docs/plan-firmware-folders.md). Same task, same reasons. */
        xfw_poll();

        /*
         * Whose turn is it? The beacon that first introduces an archiver is
         * what puts it in the table, but it cannot be what paces the asking:
         * a peer beacons every ten minutes, so a cadence driven by beacons
         * alone could never be faster than ten minutes however busy the room
         * got -- and the whole point of 36.10.2 is that a busy room is
         * followed in seconds. The ladder is checked here instead, on the
         * task that airs the ask.
         */
        {
            /*
             * An ask that is never answered must not freeze its peer's chain.
             * A page is paced at a packet every 1500 ms and a responder may
             * be working through somebody else's first, so this is generous
             * -- but it is finite, because `await` left set forever is how a
             * station stops catching up with no error anywhere.
             */
            const uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
            for (int i = 0; i < CU_PEERS; i++) {
                cu_peer_t *r = &s_cu_peers[i];
                if (!r->used || !r->await) continue;
                if (now_s - r->ask_at_s < 120) continue;
                ESP_LOGW(TAG, "catch-up: %s never answered - backing off",
                         r->call);
                r->resume = 0;
                cu_answered(r, XC_QUIET, now_s);
            }
        }

        /*
         * Archivers named in the config, seeded into the table so they are
         * pulled whether or not this station ever hears them beacon. A board
         * on a LAN hears its neighbours; the archiver that matters for the
         * public rooms may be on the far side of a hub (36.12.2), and a peer
         * nobody has heard from is exactly the one worth asking. A named one
         * needs no qualities checked: the operator already decided.
         */
        static uint32_t s_named_at;
        {
            const uint32_t nows = (uint32_t)(esp_timer_get_time() / 1000000);
            if (s_named_at && nows - s_named_at < 60) goto named_done;
            s_named_at = nows ? nows : 1;
            const char *list = xcfg_get("archivers", "");
            if (!list[0]) list = xcfg_get("supers", "");  /* the old key */
            char one[XPRS_CALL_LEN];
            int w = 0;
            for (const char *c = list; ; c++) {
                if (*c && *c != ',' && w < (int)sizeof one - 1) {
                    one[w++] = *c;
                    continue;
                }
                one[w] = 0;
                if (w) {
                    /* Over Reticulum it is addressable once its LXMF
                     * announce names it (12.12.2), or its beacon's lx:. */
                    if (!xprsrns_can_address(one)) xprsrns_want(one);
                    cu_peer_t *r = cu_find(one, true);
                    if (r) {
                        r->deep = true;
                        if (!r->bearer[0])
                            snprintf(r->bearer, sizeof r->bearer, "lan");
                        if (!r->next_ask_s)
                            r->next_ask_s =
                                (uint32_t)(esp_timer_get_time() / 1000000);
                    }
                }
                w = 0;
                if (!*c) break;
            }
        }
named_done:

        if (!s_cu.pending && s_index && xst_epoch_now()) {
            const uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
            for (int i = 0; i < CU_PEERS; i++) {
                cu_peer_t *r = &s_cu_peers[i];
                if (!r->used || r->await || !r->next_ask_s) continue;
                if (now_s < r->next_ask_s) continue;
                if (!r->since) {
                    r->since = cu_since_floor();
                    if (!r->since) continue;
                }
                snprintf(s_cu.call, sizeof s_cu.call, "%s", r->call);
                snprintf(s_cu.bearer, sizeof s_cu.bearer, "%s", r->bearer);
                s_cu.since = r->since;
                s_cu.until = r->resume;
                s_cu.pending = true;
                r->await = true;
                r->ask_at_s = now_s;
                r->rows = 0;
                r->oldest_seen = 0;
                break;                       /* one ask in flight at a time */
            }
        }

        miss_pump();
        gw_pump();

        /* The parked 36.10 catch-up ask, signed on THIS task's stack. */
        if (s_cu.pending) {
            char since[24], nowts[24];
            struct tm tmv;
            time_t t = (time_t)s_cu.since;
            gmtime_r(&t, &tmv);
            strftime(since, sizeof since, "%Y-%m-%d_%H:%M:%S", &tmv);
            time_t t2 = time(NULL);
            gmtime_r(&t2, &tmv);
            strftime(nowts, sizeof nowts, "%Y-%m-%d_%H:%M:%S", &tmv);
            char until[24] = "";
            if (s_cu.until) {
                /* Continuing a 206: serve what is OLDER than this. */
                time_t tu = (time_t)s_cu.until;
                gmtime_r(&tu, &tmv);
                strftime(until, sizeof until, "%Y-%m-%d_%H:%M:%S", &tmv);
            }
            char ask[XPRSIDX_WIRE_MAX + 1];
            xprs_t p;
            xprs_init(&p);
            xprs_put(&p, "t", "command");
            xprs_put(&p, "f", s_call);
            xprs_put(&p, "d", s_cu.call);
            xprs_put(&p, "ts", nowts);
            xprs_put(&p, "cmd", "history");
            xprs_put(&p, "since", since);
            xprs_put(&p, "until", until);
            int an = xprs_encode(&p, ask, sizeof ask);
            if (an > 0) {
                an = sign_wire(ask, an, sizeof ask);
                /*
                 * Addressed Reticulum FIRST when the peer can be reached that
                 * way (36.12.1). The lane used to be chosen from where the
                 * peer was last heard, and the choice was between ESP-NOW and
                 * the LAN -- so an archiver reachable only through a hub could
                 * not be asked at all, which is precisely the peer worth
                 * asking. `d:` is on the wire, so this goes out as one
                 * DATA/SINGLE packet to that station rather than as a
                 * broadcast everybody pays for.
                 */
                const char *lane;
                if (xprsrns_can_address(s_cu.call) &&
                    xprsrns_send_to(s_cu.call, ask, an)) {
                    lane = "rns";
                } else if (strcmp(s_cu.bearer, "espnow") == 0) {
                    xprsnow_send(ask, an);
                    lane = "espnow";
                } else {
                    xprslan_send(ask, an);
                    lane = "lan";
                }
                ESP_LOGI(TAG, "catch-up: asked %s for history since %s on %s",
                         s_cu.call, since, lane);
            }
            s_cu.pending = false;
        }

        /* What somebody typed on the keyboard, signed on THIS task's stack
         * for the same reason the ask above is: ui_task has 6 KB and
         * secp256k1 wants several of them.
         *
         * The field order is section 4's: the message, then sig: (appended
         * by xid_sign), then via: if a relay ever adds one. */
        if (s_outbox.full) {
            char ts[24];
            time_t t2 = time(NULL);
            if (t2 > 1700000000) {
                struct tm tmv;
                gmtime_r(&t2, &tmv);
                strftime(ts, sizeof ts, "ts:%Y-%m-%d_%H:%M:%S", &tmv);
            } else {
                snprintf(ts, sizeof ts, "epoch:0.%u",
                         (unsigned)(esp_timer_get_time() / 1000000));
            }
            xprs_t p;
            xprs_init(&p);
            xprs_put(&p, "t", s_outbox.kind == RM_SOCIAL ? "status" : "message");
            xprs_put(&p, "f", s_call);
            xprs_put_fields(&p, ts);
            if (s_outbox.kind == RM_LOCAL) xprs_put(&p, "scope", "local");
            else if (s_outbox.kind == RM_REGIONAL) xprs_put(&p, "scope", "regional");
            else if (s_outbox.kind == RM_FIXED) xprs_put(&p, "d", s_outbox.to);
            xprs_put(&p, "m", s_outbox.text);

            char wire[XPRS_MAX_WIRE + 1];
            int wn = xprs_encode(&p, wire, sizeof wire);
            if (wn > 0 && wn <= XPRS_MAX_WIRE) {
                wn = sign_wire(wire, wn, sizeof wire);
                if (wn <= XPRS_MAX_WIRE && api_send_wire(wire, wn, NULL, NULL, 0))
                    ESP_LOGI(TAG, "chat: sent %d bytes", wn);
                else
                    ESP_LOGW(TAG, "chat: no bearer took it");
            } else {
                ESP_LOGW(TAG, "chat: too long for one packet (%d)", wn);
            }
            s_outbox.full = false;
        }
        mesh_drain();

        /* A saying is worth a write of its own: they are rare, and losing
         * the last one to a power pull is exactly the complaint this store
         * exists to answer. The flag makes it one write per conversation
         * turn rather than one per tick. */
        if (xst_chat_dirty()) xst_chat_save("/idx/chat.bin");

        /* The stats rings hit the flash every ten minutes -- losing at most
         * ten minutes of bars to a power pull. */
        if (xst_epoch_now() && now_s - last_stats_save_s >= 600) {
            last_stats_save_s = now_s;
            xst_stats_save("/idx/stats.bin");
        }
        if (now_s - last_life_save_s >= 600) {
            last_life_save_s = now_s;
            life_save();
            /* The settings mirror follows NVS: rewritten only when a
             * mirrored value changed, at most hourly (xprs_nvs_guard.h). */
            xprs_nvs_mirror_sync();
        }

        /* The heartbeat esp32.md prescribes: a writer that stops is visible
         * here without a boot log. */
        static uint32_t dbg_last;
        if (s_index && now_s - dbg_last >= 30) {
            dbg_last = now_s;
            uint32_t waiting = 0, dropped = 0;
            xprsindex_queue_stats(s_index, &waiting, &dropped);
            xprsidx_stats_t st2;
            xprsindex_stats(s_index, &st2);
            /* ring= is the door before the store (idx_enqueue): it was
             * counted and never said, and on a T-Deck it was where most of
             * what the station heard was being lost. */
            ESP_LOGI(TAG, "index queue: waiting=%lu dropped=%lu ring=%lu "
                     "held=%lu verified=%lu forged=%lu skipped=%lu again=%lu",
                     (unsigned long)waiting,
                     (unsigned long)dropped, (unsigned long)s_idxq_dropped,
                     (unsigned long)st2.count,
                     (unsigned long)st2.verified, (unsigned long)st2.forged,
                     (unsigned long)st2.skipped, (unsigned long)st2.held_again);
        }

        /* Settings asked for the archive to be deleted: close the store,
         * remove its files, reopen empty -- all here, the one task allowed
         * near the storage. The chats this station hosts are gone; the log
         * and the statistics stay. */
        if (s_idx_repair_at_ms && (int32_t)(now_ms() - s_idx_repair_at_ms) >= 0) {
            s_idx_repair_at_ms = 0;
            s_idx_lost_req = true;
            s_idx_repair_req = true;
        }
        if (s_idx_lost_req) {
            s_idx_lost_req = false;
            if (s_index) {
                s_api_cfg.index = NULL;
                xprsindex_close(s_index);   /* the mail stays for the boot */
                s_index = NULL;
            }
            s_idx_lost_mark = s_idx_repair_req ? IDX_REPAIR_MAGIC : IDX_LOST_MAGIC;
            ESP_LOGE(TAG, "storage: restarting to format /idx");
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }

        if (s_wipe_req) {
            s_wipe_req = false;
            if (s_index) {
                xprsindex_close(s_index);
                s_index = NULL;
                s_api_cfg.index = NULL;
            }
            static const char *const dirs[] = { "/idx/xprs/t", "/idx/xprs" };
            for (int di = 0; di < 2; di++) {
                DIR *d = opendir(dirs[di]);
                if (!d) continue;
                struct dirent *e;
                char path[320];   /* dir + d_name, however long FatFs makes it */
                while ((e = readdir(d)) != NULL) {
                    if (e->d_name[0] == '.') continue;
                    snprintf(path, sizeof path, "%s/%s", dirs[di], e->d_name);
                    remove(path);
                }
                closedir(d);
            }
            if (!s_idx_none) s_index = idx_open();
            idx_note_format(s_wipe_why, 0);
        xprsindex_set_own(s_index, s_call);
        xprsindex_set_mine(s_index, idx_is_ours);
        lease_seed();
        /* The FAT partition is ~11 MB here; leave room for the log + stats.
         * An always-on station sizes to the volume instead -- which on a board whose
         * archive is internal flash is barely more, and that IS the finding:
         * this board can serve the role, but not that depth. */
        s_idx_budget = idx_budget_now();
        xprsindex_set_max_bytes(s_index, s_idx_budget);
        if (!s_goss) {
            /* Beside the archive, in a directory that already exists:
             * this volume will not make a new one. The bucket names cannot
             * collide -- the index reads seg_* and its own index files. */
            s_goss = xgossip_open("/idx/xprs");
            xgossip_set_always_on(s_goss, idx_is_always_on());
        }
            if (s_index) {
                xprsindex_set_verifier(s_index, index_verifier);
                s_api_cfg.index = s_index;
            }
            /* Who asked (the panel or the console), as the note on the
             * volume says it: this line used to name the panel whatever did. */
            ESP_LOGW(TAG, "archive %s", s_wipe_why);
        }

        /* The log ring hits the flash every 10 s -- a freeze leaves the
         * last moments readable at /log.txt on the config share.
         *
         * And whenever it is a quarter full, which is what boot needs: the ring
         * holds six kilobytes, a booting station says far more than that in
         * its first ten seconds, and on the old cadence the middle of every
         * boot -- the part worth reading -- was refused and never written.
         * This task wakes four times a second, so the check is free. */
        bool due = now_s - last_logflush_s >= 10;
        if (due || log_fill() > LOGRING_N / 4) {
            if (due) last_logflush_s = now_s;
            log_drain(due);
        }

        ble_back_for_visitor();
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

/* OK on the Settings panel: toggle or act on the selected row. Radio
 * toggles persist and apply on restart; the config share flips live. */
static void settings_ok(int row)
{
    ESP_LOGI(TAG, "ok: settings row %d", row);
    if (s_wv) { wui_ok(row); return; }
    switch (row) {
    case 0:
        /* A board that can type gets the WiFi screen; the others keep the
         * switch, and the hotspot page for the networks. */
        if (wui_can()) wui_open();
        else xcfg_set_bool("wifi_on", !xcfg_get_bool("wifi_on", true));
        break;
    case 1:
        xcfg_set_bool("espnow_on", !xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON));
        break;
    case 2:
        xcfg_set_bool("digi_on", !xcfg_get_bool("digi_on", true));
        break;
    case 3:
        xcfg_set_bool("bridge_on", !xcfg_get_bool("bridge_on", true));
        break;
    case 4:
        xcfg_set_bool("igate_on", !xcfg_get_bool("igate_on", true));
        break;
    case 5:
        xcfg_set_bool("index_on", !xcfg_get_bool("index_on", true));
        break;
    case 6:
        if (xcfg_share_running()) {
            xcfg_share_stop();
            xcfg_set_bool("share_on", false);
        } else if (xcfg_share_start() == ESP_OK) {
            xcfg_set_bool("share_on", true);
        }
        break;
    case 7:
        xcfg_set_bool("ap_on", !xcfg_get_bool("ap_on", true));
        break;
    case 8:
        /* The next available LoRa mode after the running one (14.8), taken
         * at once, and after the last of them the rotation: which networks
         * this radio serves is one question, so it is one row. A board
         * that cannot rotate (MeshCore needs PSRAM) simply wraps round to
         * the first mode, which is why this is not a row of its own --
         * docs/esp32.md, and 740 bytes a row on a board with 12 KB. */
        if (s_board->lora && !xprslora_survey_active()) {
            if (xprslora_rotate_state(NULL)) {     /* ... and off again */
                xprslora_rotate_stop();
                xcfg_set("lora_rotate", "");
                break;
            }
            xprslora_mode_t m = xprslora_mode();
            bool last = true;
            for (int i = (int)m + 1; i < XPRSLORA_MODE_TABLE; i++)
                if (xprslora_mode_available((xprslora_mode_t)i)) last = false;
            if (last) {
                const char *v = xcfg_get("lora_rotate", NULL);
                const char *list = v && v[0] ? v : "meshtastic,meshcore";
                if (lora_rotate_apply(list) == ESP_OK) {
                    xcfg_set("lora_rotate", list);
                    break;                          /* the fourth stop */
                }
                /* This board cannot: carry on round to the first mode. */
            }
            for (int i = 0; i < XPRSLORA_MODE_TABLE; i++) {
                m = (xprslora_mode_t)((m + 1) % XPRSLORA_MODE_TABLE);
                if (xprslora_mode_available(m)) break;
            }
            esp_err_t e = lora_apply_mode(m);
            if (e != ESP_OK)
                ESP_LOGW(TAG, "LoRa mode %s refused: %s",
                         xprslora_mode_name(m), esp_err_to_name(e));
        }
        break;
    case 9:
        /* The next preset of the running mode, taken at once: the row is
         * how a 433 MHz board is put on a 433 channel without a cable
         * (14.8). An exact frequency is cfg freq or an owner's cmd:set. */
        if (s_board->lora && !xprslora_survey_active()) {
            int nreg = 0;
            const xprslora_region_t *regs =
                xprslora_regions(xprslora_mode(), &nreg);
            const char *now = xprslora_region()->name;
            int at = 0;
            for (int i = 0; i < nreg; i++)
                if (strcmp(regs[i].name, now) == 0) at = i;
            const char *next = regs[(at + 1) % (nreg ? nreg : 1)].name;
            esp_err_t e = lora_apply_region(next);
            if (e != ESP_OK)
                ESP_LOGW(TAG, "LoRa region %s refused: %s", next,
                         esp_err_to_name(e));
        }
        break;
    case 10:
        /* Auto-detect rather than the listening-only survey: a person at
         * the screen wants to know which networks are REACHABLE, and the
         * only quick way to know is to ask (14.8). */
        if (s_board->lora)
            xprslora_detect_start((uint32_t)atoi(xcfg_get("lora_detect_s", "0")));
        break;
    case 13:
        s_wipe_why = "deleted from the Settings panel";
        s_wipe_req = true;   /* idx_task owns the storage; it does the deed */
        break;
    case 14:
        ESP_LOGI(TAG, "restart from the Settings panel");
        esp_restart();
        break;
    default:
        break;
    }
}

/* ── The HTTP API (spec/API-HTTP.md) ─────────────────────────────────────── */

/* Air one already-validated wire on both bearers, and spool it as our own
 * outgoing traffic (section 36.5: the author must be able to replay the
 * author). Cheap: a UDP send and an ESP-NOW enqueue; no flash here. */
/* A packet a browser handed us is a HEARING (12.8.1, 15.6.3): the visitor
 * is on our hotspot or LAN, one hop away, as surely as a station whose
 * frame reached the LAN socket. Until this existed a web user was invisible
 * to the devices table, to hears:, to gossip and to the held-mail trigger,
 * so nobody could route a message to them and this station never said it
 * had met them. RAM-only here (the httpd task's stack is small): the device
 * row on lan, marked api so delivery goes through the page and not by a
 * LAN re-air; a receipt parked for idx_task exactly as a heard one is; and
 * the gossip note parked too. Nothing is enqueued to the index twice --
 * api_send_wire files the wire itself. */
static void api_heard(const xprs_t *p, const char *wire, int len)
{
    char from[XPRS_CALL_LEN];
    if (!xprs_get_str(p, "f", from, sizeof from) || !from[0]) return;
    if (is_self(from)) return;
    if (xst_ingest_parsed_ex(p, "lan", 0, 0, "")) xst_dev_mark_api(from, "lan");
    if (!s_apih.pending) {
        snprintf(s_apih.call, sizeof s_apih.call, "%s", from);
        s_apih.pending = true;                  /* published last */
    }
    /* 13.7: the page acknowledges the mail it displayed; the signature
     * decides whether that releases anything, on idx_task. */
    char type[16], r[XPRS_ID_LEN];
    xprs_type(p, type, sizeof type);
    if (strcmp(type, "receipt") == 0 && xprs_get_str(p, "r", r, sizeof r) && r[0] &&
        !s_rcpt_in.pending && len <= XPRS_MAX_WIRE) {
        memcpy(s_rcpt_in.wire, wire, (size_t)len);
        s_rcpt_in.wire[len] = 0;
        s_rcpt_in.len = len;
        snprintf(s_rcpt_in.bearer, sizeof s_rcpt_in.bearer, "lan");
        s_rcpt_in.pending = true;
    }
}

/* The web chat's Location card asked where the station is: its owners'
 * phones heard directly lately are asked (s_posask, sent on idx_task). On
 * the HTTP task; reads the devices table only. */
static int api_locate(void)
{
    static xst_dev_t rows[24];
    if (s_posask.pending) return s_posask.n;
    int n = xst_devices_links(rows, 24, POSASK_NEAR_S), k = 0;
    for (int i = 0; i < n && k < POSASK_MAX; i++) {
        const xst_dev_t *d = &rows[i];
        if (d->hops || d->api || d->call[0] != 'X' || d->call[1] != '1') continue;
        if (!xauth_is_owner(d->call) && !api_is_owner(d->call)) continue;
        bool dup = false;
        for (int j = 0; j < k; j++) dup |= same_base(s_posask.to[j], d->call);
        if (dup) continue;
        snprintf(s_posask.to[k], sizeof s_posask.to[k], "%.*s",
                 (int)sizeof s_posask.to[k] - 1, d->call);
        snprintf(s_posask.bearer[k], sizeof s_posask.bearer[k], "%.*s",
                 (int)sizeof s_posask.bearer[k] - 1, d->bearer);
        k++;
    }
    s_posask.n = k;
    if (!k) return 0;
    s_posask.at_s = (uint32_t)(esp_timer_get_time() / 1000000);
    if (!s_posask.at_s) s_posask.at_s = 1;
    s_posask.pending = true;
    return k;
}

/* The one session that reads everybody's mail over HTTP: the station's
 * owner (11.9, the `owner` policy key) or the web chat's administrator. */
static bool api_is_owner(const char *call)
{
    if (!call || !call[0]) return false;
    const char *adm = xwc_admin_call();
    const char *own = xcfg_get("owner", "");
    return (adm && adm[0] && same_base(adm, call)) ||
           (own && own[0] && same_base(own, call));
}

/* The rest of the /api/session reply (xprs_api.h session_extra): whose
 * mailbox this visitor has, whether this station offers to be it, and how
 * much it holds for them. 12.8.3 step zero: a station with no archiver of
 * its own has nowhere to leave anything, so a visitor with no holder is
 * offered this one and is served from this moment; the PAGE then signs the
 * t:mailbox that tells every other archiver (9.12), because only the
 * visitor's key may say where the visitor's mail goes. `holders` lists the
 * declarations this station verified (step 7 of the plan) and itself when
 * it serves the visitor; until declarations are read here, itself. */
static int api_session_extra(const char *call, char *buf, size_t cap)
{
    if (!s_index || !xcfg_get_bool("index_on", true) || !s_call[0]) return 0;
    uint32_t now = xst_epoch_now();
    int n = 0;
    if (xprsindex_serves(s_index, call)) {
        xprsindex_serve_touch(s_index, call, now);
        n += snprintf(buf + n, cap - (size_t)n, ",\"holders\":[\"%s\"]", s_call);
    } else if (xprsindex_served_count(s_index) < xprsindex_served_max()) {
        xprsindex_serve_note(s_index, call, now);
        n += snprintf(buf + n, cap - (size_t)n, ",\"holders\":[],\"offer\":\"%s\"", s_call);
        ESP_LOGI(TAG, "mailbox offered to %s (%d served)", call,
                 xprsindex_served_count(s_index));
    } else {
        n += snprintf(buf + n, cap - (size_t)n, ",\"holders\":[]");   /* room:no */
    }
    if (n > 0 && n < (int)cap)
        n += snprintf(buf + n, cap - (size_t)n, ",\"mail\":%d",
                      xprsindex_mail_count(s_index, call, 99, acked_has));
    return (n > 0 && n < (int)cap) ? n : 0;
}

/* Where a newly learned key goes: the next free row, or, when the table is
 * full, the row least recently asked about that is not an archiver this
 * station leans on, a visitor it serves, or its owner/administrator. -1
 * when every row is one of those. */
static int peerkey_slot_for(const char *call)
{
    if (s_peers_n < PEERKEYS_MAX) return s_peers_n++;
    int slot = -1;
    for (int i = 0; i < s_peers_n; i++) {
        if (cu_find(s_peers[i].call, false)) continue;
        if (s_index && xprsindex_serves(s_index, s_peers[i].call)) continue;
        if (api_is_owner(s_peers[i].call)) continue;
        /* hub1, the primary directory (6.4.2), stays pinned. */
        if (strcasecmp(s_peers[i].call, XLEASE_PRIMARY_CALL) == 0) continue;
        if (slot < 0 || s_peers[i].used_s < s_peers[slot].used_s) slot = i;
    }
    if (slot >= 0)
        ESP_LOGI(TAG, "peer keys full: forgetting %s's for %s", s_peers[slot].call, call);
    return slot;
}

/* /api/session proved a key: the same hearing, with no packet to file. */
static void web_visitor_heard(const char *call)
{
    if (!call || !call[0] || is_self(call)) return;
    xst_dev_note(call, "lan", 0);
    xst_dev_mark_api(call, "lan");
    if (!s_apih.pending) {
        snprintf(s_apih.call, sizeof s_apih.call, "%s", call);
        s_apih.pending = true;
    }
}

static bool api_send_wire(const char *wire, int len, const char *bearer,
                          char *took, size_t took_cap)
{
    /* An identity submitted through the API teaches this station its key
     * exactly as a heard one would -- the hotspot chat's users introduce
     * themselves this way, and without it their signatures would sit
     * unverified on the very station they are talking through. */
    xprs_t p;
    if (xprs_parse(wire, len, &p)) {
        char type[16];
        xprs_type(&p, type, sizeof type);
        if (strcmp(type, "identity") == 0) identity_heard(&p, wire, len);
        /* 13.7.1's condition is "in EITHER direction", so a direct message we
         * send establishes the pair just as one we receive does -- otherwise
         * the station we wrote to first would have its reply go unacked. */
        if (strcmp(type, "message") == 0) {
            char dst[16];
            if (xprs_get_str(&p, "d", dst, sizeof dst) && dst[0]) {
                char *dash = strchr(dst, '-');
                if (dash) *dash = 0;
                exchanged_note(dst);
            }
        }
        api_heard(&p, wire, len);   /* heard on lan, through the API; the
                                     * chat ring (the LCD) is part of it */
        /* 12.8.3 step 1 for a visitor this station serves: a message, a
         * receipt or a file description to one station (not a group) is
         * parked for the deposit (vdep_tick); presence and live
         * negotiation are not (step 2). The deposit rides Reticulum, so
         * only a packet whose scope admits the internet: scope:local is
         * never held and scope:regional never goes to an archive reached
         * over the internet (9.11.1, 12.8.3 step 2). */
        char from[XPRS_CALL_LEN] = "", dst[XPRS_CALL_LEN] = "";
        if (xprs_reach_admits(xprs_scope_reach_wire(wire, len), XPRS_REACH_GLOBAL) &&
            (strcmp(type, "message") == 0 || strcmp(type, "receipt") == 0 ||
             strcmp(type, "file") == 0) &&
            xprs_get_str(&p, "d", dst, sizeof dst) && dst[0] && dst[0] != '#' &&
            !(dst[0] == 'X' && dst[1] == '5') &&
            xprs_get_str(&p, "f", from, sizeof from) && !is_self(from) &&
            s_index && xprsindex_serves(s_index, from))
            vdep_park(wire, len);
    }

    /*
     * 25.9 `use:`: this is the door a phone hands a packet through, so this
     * is where the owner's answer to "who may talk through my station" is
     * given. Our own sayings are not somebody else's traffic, and safety
     * traffic is aired for anybody -- both exemptions are in the section.
     */
    char sender[16] = "", stype[16] = "";
    bool ours = false;
    {
        xprs_t up;
        if (xprs_parse(wire, len, &up)) {
            xprs_type(&up, stype, sizeof stype);
            xprs_get_str(&up, "f", sender, sizeof sender);
        }
        ours = sender[0] && is_self(sender);
        bool safety = strcmp(stype, "sos") == 0 || strcmp(stype, "warning") == 0;
        if (sender[0] && !ours && !safety && !pol_may_use(sender)) {
            ESP_LOGW(TAG, "refused to air for %s: use:%s (25.9)",
                     sender, xcfg_get("use", "all"));
            /* Said, not swallowed: the door turns this into a 403 that
             * names the policy (xapi_send.h). */
            if (took && took_cap)
                snprintf(took, took_cap, "use:%s", xcfg_get("use", "all"));
            return false;
        }
    }

    /* What this station holds or acts on from its archive is kept BEFORE
     * it is aired, on this task, and the visitor is told when it could not
     * be: a mailbox declaration or a receipt (acted on, 9.12, 9.7.1) and
     * mail -- a message or a file to one callsign, which this station holds
     * for its recipient (12.7). A full write queue is a 503 with nothing
     * aired, not a 200 for something never recorded. Kept already (heard
     * before) is kept. A message to everybody is only aired; it stays on the
     * ring below, as before. */
    bool kept_first = false;
    char kdst[XPRS_CALL_LEN] = "";
    bool mail = false;
    if (strcmp(stype, "message") == 0 || strcmp(stype, "file") == 0) {
        /* d: peeked without a second parse on this stack (two are on it
         * already). */
        xprs_peek_str(wire, len, "d", kdst, sizeof kdst);
        mail = kdst[0] && kdst[0] != '#';
    }
    if (sender[0] && !ours && s_index && xcfg_get_bool("index_on", true) &&
        (strcmp(stype, "mailbox") == 0 || strcmp(stype, "receipt") == 0 || mail)) {
        int r = xprsindex_add3(s_index, wire, len, 0, true, (uint32_t)time(NULL), XI_B_LAN);
        if (r == XI_ADD_DROPPED) {
            ESP_LOGW(TAG, "%s's %s not kept: the archive is busy", sender, stype);
            if (took && took_cap) snprintf(took, took_cap, "%s", XAPI_SEND_BUSY);
            return false;
        }
        kept_first = r == XI_ADD_STORED || r == XI_ADD_DUPLICATE;
    }

    /* Somebody else's packet, handed to us over HTTP, going out on our
     * radios: that is a relay (XPRS.md 9, 12.8.3 step 4), and a relay's
     * transmission carries its own callsign in via:. Without it every
     * neighbour took the browser visitor for a station in the room -- wrote
     * them into its own gossip as directly heard, listed them in hears:,
     * and later tried to hand their mail to a radio nobody was listening
     * on. The identifier and the signature are computed with via: removed
     * (9.1), so nothing the author signed changes; the index keeps the
     * author's bytes (idx_enqueue_own below). A packet with no room left
     * for the field goes out as it came, counted. */
    static char rel[XPRS_MAX_WIRE + 1];     /* the httpd task's stack is small */
    const char *air = wire;
    int alen = len;
    if (sender[0] && !ours && s_call[0]) {
        int rn = xprs_append_via(wire, len, s_call, rel, sizeof rel);
        if (rn > 0 && rn <= XPRS_MAX_WIRE) { air = rel; alen = rn; }
        else { s_via_nofit++; ESP_LOGW(TAG, "no room for via: on %s's %dB packet (%u so far)",
                                       sender, len, (unsigned)s_via_nofit); }
    }

    /* Every bearer, or exactly the one that was named (xapi_send.h): the
     * bench needs to put a packet on LoRa and NOWHERE ELSE to prove that
     * what reaches the LAN got there through two other stations. */
    #define WANT(name) (!bearer || strcmp(bearer, name) == 0)
    /* 9.11 again, for our own rooms: Local stays on the local bearers,
     * Regional adds LoRa, only Global reaches Reticulum. */
    xprs_reach_t scope = xprs_scope_reach_wire(wire, len);
    bool near = xprs_reach_admits(scope, XPRS_REACH_LOCAL);
    bool local = !xprs_reach_admits(scope, XPRS_REACH_GLOBAL);
    bool lora_ok = xprs_reach_admits(scope, lora_reach());
    bool lan = WANT("lan")    && near && xprslan_send(air, alen);
    bool now = WANT("espnow") && near && xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON) &&
               xprsnow_send(air, alen);
    bool lra = WANT("lora")   && lora_ok && xprslora_is_active() &&
               xprslora_send(air, alen);
    /* A message of ours, or one a phone handed us, reaches the other
     * network's users too; a sealed one addressed to one is refused out
     * loud (mt_mesh, mc_mesh). */
    if (WANT("lora")) {
        xprslora_mt_offer(wire, len, MT_XPRS_OWN);
        xprslora_mc_offer(wire, len, MC_XPRS_OWN);
    }
    bool ble = WANT("ble")    && near && xprsble_is_active() && xprsble_send(air, alen);
    /* Later, on the uplink's task: signing the announce here overflowed the
     * httpd task's stack on a C3 (tweetnacl, 2026-11-14), and its pacing
     * slept on the request. */
    bool rns = WANT("rns")    && !local && xprsrns_is_up() &&
               xprsrns_send_later(air, alen);
    #undef WANT
    if (took && took_cap) {
        int n = 0;
        #define TOOK(flag, name) if (flag) n += snprintf(took + n, took_cap - n, "%s%s", n ? "," : "", name)
        TOOK(lan, "lan"); TOOK(now, "espnow"); TOOK(lra, "lora"); TOOK(ble, "ble"); TOOK(rns, "rns");
        #undef TOOK
        if (!n) took[0] = 0;
    }
    if ((lan || now || lra || ble) && !kept_first)
        idx_enqueue_own(wire, len,
                        lan ? XI_B_LAN : now ? XI_B_ESPNOW : lra ? XI_B_LORA : XI_B_BLE);
    return lan || now || lra || ble || rns;
}

static int api_serve_json(char *buf, size_t cap)
{
    if (!s_index || !xcfg_get_bool("index_on", true)) {
        buf[0] = 0;
        return 0;
    }
    return snprintf(buf, cap, "\"index\",\"history\",\"mailbox\"");
}

/* A node's name as a JSON string, at most [max] bytes of it, cut at a
 * UTF-8 boundary with quotes and backslashes escaped. Bench 2026-10-26: a
 * Meshtastic name ending in flag emoji was cut mid-sequence by %.20s and
 * /api/status stopped parsing as JSON (and as UTF-8). */
static int json_name(char *out, size_t cap, const char *name, int max)
{
    int end = 0;
    for (int i = 0; name[i] && i < max; ) {
        unsigned char c = (unsigned char)name[i];
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3
                : (c >> 3) == 30 ? 4 : 1;
        if (i + len > max) break;
        i += len;
        end = i;
    }
    size_t n = 0;
    if (n < cap) out[n++] = '"';
    for (int i = 0; i < end && n + 2 < cap; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '"' || c == '\\') out[n++] = '\\';
        out[n++] = c < 0x20 ? ' ' : (char)c;
    }
    if (n < cap) out[n++] = '"';
    if (n < cap) out[n] = 0; else if (cap) out[cap - 1] = 0;
    return (int)n;
}

static int api_lora_json(char *buf, size_t cap)
{
    if (!s_board->lora || !xprslora_is_active()) return 0;
    xb_duty_report_t r;
    xprslora_duty(&r);
    const xprslora_region_t *reg = xprslora_region();
    int modem_sf = 0;
    uint32_t modem_bw = 0;
    xprslora_modem(&modem_sf, &modem_bw);
    int n = snprintf(buf, cap,
        "\"lora\":{\"mode\":\"%s\",\"region\":\"%s\",\"freq_hz\":%lu,"
        "\"duty_ms\":%lu,\"spent_ms\":%lu,\"free_ms\":%lu,"
        "\"reserve_ms\":%lu,\"held\":%lu,\"deferred\":%lu,"
        "\"stale\":%lu,\"next_free_ms\":%lu,\"sf\":%d,\"bw_hz\":%lu",
        xprslora_mode_name(xprslora_mode()), reg->name,
        /* What the radio is ON, not what config asked for at boot: the
         * frequency is changed live (14.8) and a status that reported the
         * boot value had the bench chasing a radio that had already
         * moved. */
        (unsigned long)xprslora_freq(),
        (unsigned long)r.budget_ms, (unsigned long)r.spent_ms,
        (unsigned long)r.free_ms, (unsigned long)r.reserve_ms,
        (unsigned long)r.held, (unsigned long)r.deferred,
        (unsigned long)r.stale, (unsigned long)r.next_free_ms, modem_sf,
        (unsigned long)modem_bw);
    /* `both` mode: the channel it was given, and what the classifier made
     * of what arrived on it. The counters are the point (docs/lora.md rule
     * 14): `either` and `neither` are frames this station dropped rather
     * than guess at, so a rising `either` is the one number that says the
     * two networks are too alike on this channel to be told apart. */
    uint32_t b_freq; uint8_t b_sf, b_sync; uint16_t b_bw, b_pre;
    xprslora_class_stats_t cls;
    if (n > 0 && (size_t)n < cap &&
        xprslora_mode() == XPRSLORA_MODE_BOTH &&
        xprslora_both_channel(&b_freq, &b_sf, &b_bw, &b_sync, &b_pre) &&
        xprslora_class_stats(&cls))
        n += snprintf(buf + n, cap - (size_t)n,
                      ",\"both\":{\"freq_hz\":%lu,\"sf\":%u,\"bw_khz\":%u,"
                      "\"sync\":\"0x%02X\",\"preamble\":%u,"
                      "\"mt\":%lu,\"mc\":%lu,\"xprs_mt\":%lu,"
                      "\"xprs_mc\":%lu,\"either\":%lu,\"neither\":%lu}",
                      (unsigned long)b_freq, (unsigned)b_sf, (unsigned)b_bw,
                      b_sync, (unsigned)b_pre,
                      (unsigned long)cls.mt, (unsigned long)cls.mc,
                      (unsigned long)cls.xprs_mt, (unsigned long)cls.xprs_mc,
                      (unsigned long)cls.either, (unsigned long)cls.neither);
    /* QoS.md section 5: what the gate carried and why it refused the rest,
     * per class -- "why did my packet not go out" answered off the board. */
    if (n > 0 && (size_t)n < cap) {
        /* Whole or not at all: a cut-off object would spoil the reply. */
        static char qj[768];
        int q = xprslora_qos_json(qj, (int)sizeof qj);
        if (q > 0 && q < (int)sizeof qj - 1 && (size_t)(n + 7 + q) < cap)
            n += snprintf(buf + n, cap - (size_t)n, ",\"qos\":%s", qj);
    }
    /* Taking turns on two networks: which ones, how long a turn is, where
     * the radio is this moment and how many turns it has served. A reader
     * that sees `mode` alone would think this station lives there. */
    xprslora_rotate_t rot;
    if (n > 0 && (size_t)n < cap && xprslora_rotate_state(&rot)) {
        n += snprintf(buf + n, cap - (size_t)n,
                      ",\"rotate\":{\"slice_s\":%lu,\"turns\":%lu,"
                      "\"in_slice_ms\":%lu,\"modes\":[",
                      (unsigned long)rot.slice_s, (unsigned long)rot.turns,
                      (unsigned long)rot.in_slice_ms);
        for (uint8_t i = 0; i < rot.n && (size_t)n < cap; i++)
            n += snprintf(buf + n, cap - (size_t)n, "%s\"%s\"",
                          i ? "," : "", xprslora_mode_name(rot.modes[i]));
        if ((size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, "]}");
    }
    /* The Meshtastic repeater and bridge (docs/lora.md), counted, so
     * what it did is read off the board rather than out of a serial log. */
    mt_mesh_stats_t mt;
    if (n > 0 && (size_t)n < cap && xprslora_mt_stats(&mt))
        n += snprintf(buf + n, cap - (size_t)n,
            ",\"mt\":{\"rx\":%lu,\"decoded\":%lu,\"relayed\":%lu,"
            "\"text_in\":%lu,\"text_out\":%lu,\"dm_acked\":%lu,"
            "\"dm_rekeyed\":%lu,\"dm_not_here\":%lu,\"receipts\":%lu,"
            "\"key_asks\":%lu,\"pki_fail\":%lu,\"dropped\":%lu,"
            "\"no_clock\":%lu,\"settling\":%lu,\"stale\":%lu,\"dated\":%lu,"
            "\"not_regional\":%lu,\"sender_capped\":%lu,\"nodeinfo_out\":%lu,"
            /* Positions and telemetry into observations, one array to
             * spare the 2 KB status buffer: out, capped, mqtt, stale,
             * no_clock, settling, bad (docs/lora.md section 8). */
            "\"obs\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu],"
            /* Our positions onto Meshtastic: out, capped, cleared. */
            "\"pos\":[%lu,%lu,%lu]}",
            (unsigned long)mt.rx_frames, (unsigned long)mt.rx_decoded,
            (unsigned long)mt.relayed, (unsigned long)mt.text_in,
            (unsigned long)mt.text_out, (unsigned long)mt.dm_acked,
            (unsigned long)mt.dm_rekeyed, (unsigned long)mt.dm_not_here,
            (unsigned long)mt.receipts, (unsigned long)mt.key_asks,
            (unsigned long)mt.pki_fail, (unsigned long)mt.dropped,
            (unsigned long)mt.no_clock, (unsigned long)mt.settling,
            (unsigned long)mt.stale, (unsigned long)mt.dated,
            (unsigned long)mt.not_regional, (unsigned long)mt.sender_capped,
            (unsigned long)mt.nodeinfo_out,
            (unsigned long)mt.obs, (unsigned long)mt.obs_capped,
            (unsigned long)mt.obs_mqtt, (unsigned long)mt.obs_stale,
            (unsigned long)mt.obs_no_clock, (unsigned long)mt.obs_settling,
            (unsigned long)mt.obs_bad,
            (unsigned long)mt.pos_out, (unsigned long)mt.pos_capped,
            (unsigned long)mt.pos_cleared);
    /* Who is out there, by the name that network gave them: the counters
     * say how much crossed, this says with whom. Six is a status page, not
     * a node list. */
    if (n > 0 && (size_t)n < cap && xprslora_mt_stats(&mt)) {
        n += snprintf(buf + n, cap - (size_t)n, ",\"mt_nodes\":[");
        mt_node_t nd;
        int have = xprslora_mt_node(0, &nd), shown = 0;
        for (int i = 0; i < have && shown < 6 && (size_t)n < cap; i++) {
            if (!xprslora_mt_node(i, &nd) || !nd.long_name[0]) continue;
            if (shown) buf[n++] = ',';
            n += json_name(buf + n, cap - (size_t)n, nd.long_name, 20);
            shown++;
        }
        if ((size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, "]");
    }
    /* The MeshCore side, the same way and only while the running mode
     * serves that network. In `both` mode it serves both, so a reader DOES
     * see two bridges at once, and that is the mode being honest rather
     * than a leak: the counters beside them say which frames went where. */
    mc_mesh_stats_t mc;
    if (n > 0 && (size_t)n < cap && xprslora_mc_stats(&mc))
        n += snprintf(buf + n, cap - (size_t)n,
            ",\"mc\":{\"rx\":%lu,\"opened\":%lu,\"relayed\":%lu,"
            "\"text_in\":%lu,\"text_out\":%lu,\"dm_acked\":%lu,"
            "\"dm_not_here\":%lu,\"receipts\":%lu,\"adverts_in\":%lu,"
            "\"adverts_out\":%lu,\"unnamed\":%lu,\"dropped\":%lu,"
            "\"inbox_full\":%lu,\"bcast_capped\":%lu,\"rx_dupes\":%lu,"
            "\"relay_skipped\":%lu,\"paths_in\":%lu,"
            "\"no_clock\":%lu,\"settling\":%lu,\"stale\":%lu,"
            "\"not_regional\":%lu,\"sender_capped\":%lu}",
            (unsigned long)mc.rx_frames, (unsigned long)mc.rx_opened,
            (unsigned long)mc.relayed, (unsigned long)mc.text_in,
            (unsigned long)mc.text_out, (unsigned long)mc.dm_acked,
            (unsigned long)mc.dm_not_here, (unsigned long)mc.receipts,
            (unsigned long)mc.adverts_in, (unsigned long)mc.adverts_out,
            (unsigned long)mc.grp_unnamed, (unsigned long)mc.dropped,
            (unsigned long)mc.inbox_full, (unsigned long)mc.bcast_capped,
            (unsigned long)mc.rx_dupes, (unsigned long)mc.relay_skipped,
            (unsigned long)mc.paths_in, (unsigned long)mc.no_clock,
            (unsigned long)mc.settling, (unsigned long)mc.stale,
            (unsigned long)mc.not_regional, (unsigned long)mc.sender_capped);
    if (n > 0 && (size_t)n < cap && xprslora_mc_stats(&mc)) {
        n += snprintf(buf + n, cap - (size_t)n, ",\"mc_nodes\":[");
        mc_node_t nd;
        int have = xprslora_mc_node(0, &nd), shown = 0;
        for (int i = 0; i < have && shown < 6 && (size_t)n < cap; i++) {
            if (!xprslora_mc_node(i, &nd) || !nd.name[0]) continue;
            if (shown) buf[n++] = ',';
            n += json_name(buf + n, cap - (size_t)n, nd.name, 20);
            shown++;
        }
        if ((size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, "]");
    }
    char sv[320];
    if (n > 0 && (size_t)n < cap && xprslora_survey_json(sv, sizeof sv) > 0)
        n += snprintf(buf + n, cap - (size_t)n, ",\"survey\":%s", sv);
    if (n > 0 && (size_t)n + 1 < cap) {
        buf[n++] = '}';
        buf[n] = 0;
    }
    return n;
}

static int api_features_json(char *buf, size_t cap)
{
    return snprintf(buf, cap,
        "\"digipeater\":%s,\"bridge\":%s,\"igate\":%s,\"archiver\":%s,"
        "\"share\":%s,\"hotspot\":%s",
        xcfg_get_bool("digi_on", true) ? "true" : "false",
        xcfg_get_bool("bridge_on", true) ? "true" : "false",
        xcfg_get_bool("igate_on", true) ? "true" : "false",
        xcfg_get_bool("index_on", true) ? "true" : "false",
        xcfg_share_running() ? "true" : "false",
        xcfg_get_bool("ap_on", true) ? "true" : "false");
}

/*
 * /api/xprs/peers -- the archiver's own working state, over the network.
 *
 * The phone has published this for a while (XprsCatchup.statusJson: the
 * interval each archiver has earned, how long since it was asked, which ones
 * are mid-continuation) and the boards published nothing, so every question
 * about a board was answered by opening a serial cable -- which reboots it.
 * A cadence that settles over hours and a paging chain that walks a resume
 * mark backwards over minutes are both unwatchable that way.
 *
 * Runs on the HTTP task and must not block: everything here is a RAM read.
 */
static int api_status_json(char *buf, size_t cap)
{
    /* Cached values only -- this runs on the HTTP task; the lora report is
     * a 60-entry walk with no locks and no radio, which qualifies. */
    char bat[192];
    xpwr_status_json(bat, sizeof bat);
    int n = snprintf(buf, cap,
        "\"battery\":{%s},\"screen\":\"%s\","
        "\"heard\":%lu,\"in_reach\":%d,"
        "\"net\":{\"ip\":\"%s\",\"internet\":%s}",
        bat, s_screen_off ? "off" : "on",
        (unsigned long)s_heard_count,
        xst_devices_in_range(UI_INRANGE_SEC),
        s_ip_str[0] ? s_ip_str : "",
        !s_inet_known ? "null" : (s_inet_up ? "true" : "false"));
    if (n > 0 && (size_t)n + 2 < cap) {
        int m = api_lora_json(buf + n + 1, cap - (size_t)n - 1);
        if (m > 0) { buf[n] = ','; n += 1 + m; }
        else buf[n] = 0;
    }
    /* The unattended firmware fetch, one line, quotes made safe for JSON. */
    if (n > 0 && n < (int)cap) {
        char st[320];
        xfw_state(st, sizeof st);
        for (char *c = st; *c; c++) if (*c == '"' || *c == '\\') *c = '\'';
        n += snprintf(buf + n, cap - (size_t)n, ",\"fwfetch\":\"%s\",\"storage\":\"%s\"",
                      st, s_card_mounted ? "card" : "flash");
    }
    if (n > 0 && (size_t)n + 2 < cap) {
        buf[n++] = ',';
        int m = carry_status_json(buf + n, cap - (size_t)n);
        if (m > 0 && (size_t)m < cap - (size_t)n) n += m; else buf[--n] = 0;
    }
    if (n > 0 && (size_t)n + 1 < cap) {
        buf[n++] = ',';
        n += xprs_nvs_status_json(buf + n, cap - (size_t)n);
    }
    return n;
}

/*
 * /api/xprs/devices -- everyone in reach.
 *
 * The Reachable panel and the radar are drawn from xst_devices(); so is this,
 * with the same 300-second window, so the phone on the hotspot and the screen
 * on the board never disagree about who is out there. Distance is the same
 * estimate the panel prints, and is an estimate: RSSI through a log-distance
 * model, no better than the room it is measured in.
 */
static int api_devices_json(char *buf, size_t cap)
{
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    xst_dev_t devs[XST_SEEN_MAX];
    int nr = xst_devices(devs, XST_SEEN_MAX, UI_INRANGE_SEC);
    int n = snprintf(buf, cap, ",\"heard\":%lu,\"devices\":[",
                     (unsigned long)s_heard_count);
    int put = 0;
    for (int i = 0; i < nr && n > 0 && n < (int)cap; i++) {
        const xst_dev_t *d = &devs[i];
        /* dist_m is the whole way (xst_dev_path): for a relayed station,
         * this station to the relay plus what the relay said, and -1 while
         * a leg is unknown; such a row also says the relay (when it could
         * be named), the legs, and floor_m, the legs that ARE known -- for
         * a node behind a Meshtastic repeater, the measured distance to
         * that repeater. */
        xst_path_t pt;
        xst_dev_path(d, UI_INRANGE_SEC, &pt);
        char row[220];
        int m = snprintf(row, sizeof row,
            "%s{\"call\":\"%s\",\"bearer\":\"%s\",\"rssi\":%d,"
            "\"dist_m\":%d,\"hops\":%u,\"age_s\":%lu",
            i ? "," : "", d->call, d->bearer, d->rssi, pt.total_m,
            (unsigned)d->hops,
            (unsigned long)((now - d->last_ms) / 1000));
        if (d->hops && m > 0 && m < (int)sizeof row)
            m += snprintf(row + m, sizeof row - (size_t)m,
                          ",\"via\":\"%s\",\"near_m\":%d,\"far_m\":%d,"
                          "\"floor_m\":%d",
                          pt.relay, pt.near_m, pt.far_m, pt.floor_m);
        /* Heard through the web page, not off the LAN socket: the same
         * neighbour to hears: and gossip, reached through the page. */
        if (d->api && m > 0 && m < (int)sizeof row)
            m += snprintf(row + m, sizeof row - (size_t)m, ",\"api\":true");
        if (m > 0 && m < (int)sizeof row)
            m += snprintf(row + m, sizeof row - (size_t)m, "}");
        /* The reply buffer is one 2 KB page: a list that outgrows it ends
         * early and whole, never cut mid-row. */
        if (m <= 0 || m >= (int)sizeof row || n + m + 24 >= (int)cap) break;
        memcpy(buf + n, row, (size_t)m + 1);
        n += m;
        put++;
    }
    if (n > 0 && n < (int)cap)
        n += snprintf(buf + n, cap - n, "],\"count\":%d", put);
    return (n > 0 && n < (int)cap) ? n : (int)cap - 1;
}

/*
 * /api/stats -- the three series the Stats panel charts.
 *
 * Plain integer arrays: a browser can draw them however it likes, and the
 * points are small enough that all three fit one response. Empty before NTP
 * has spoken, which is what the panel says too.
 */
static int api_stats_json(char *buf, size_t cap, int view)
{
    uint16_t dev[XST_SBDAY_N], rxv[XST_SBDAY_N], txv[XST_SBDAY_N];
    int np = xst_stats_series(view, dev, rxv, txv, XST_SBDAY_N);
    const int bucket_s = view == 0 ? 600 : view == 1 ? 3600 : 86400;
    int n = snprintf(buf, cap, ",\"bucket_s\":%d,\"points\":%d",
                     bucket_s, np);
    static const char *const names[3] = { "devices", "rx", "tx" };
    const uint16_t *series[3] = { dev, rxv, txv };
    for (int k = 0; k < 3 && n > 0 && n < (int)cap; k++) {
        n += snprintf(buf + n, cap - n, ",\"%s\":[", names[k]);
        for (int i = 0; i < np && n > 0 && n < (int)cap; i++)
            n += snprintf(buf + n, cap - n, "%s%u",
                          i ? "," : "", (unsigned)series[k][i]);
        if (n > 0 && n < (int)cap)
            n += snprintf(buf + n, cap - n, "]");
    }
    return (n > 0 && n < (int)cap) ? n : (int)cap - 1;
}

static int api_peers_json(char *buf, size_t cap)
{
    const uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000);
    int n = snprintf(buf, cap, ",\"catchup\":[");
    bool first = true;
    for (int i = 0; i < CU_PEERS && n < (int)cap; i++) {
        const cu_peer_t *r = &s_cu_peers[i];
        if (!r->used) continue;
        n += snprintf(buf + n, cap - n,
            "%s{\"call\":\"%s\",\"alwaysOn\":%s,\"bearer\":\"%s\","
            "\"interval_s\":%u,\"due_in_s\":%d,\"asked_ago_s\":%d,"
            "\"await\":%s,\"rows\":%u,\"resume\":%u}",
            first ? "" : ",", r->call, r->deep ? "true" : "false", r->bearer,
            (unsigned)r->interval_s,
            r->next_ask_s ? (int)((int32_t)r->next_ask_s - (int32_t)now_s) : -1,
            r->ask_at_s ? (int)(now_s - r->ask_at_s) : -1,
            r->await ? "true" : "false", (unsigned)r->rows,
            (unsigned)r->resume);
        first = false;
    }
    if (n < (int)cap) n += snprintf(buf + n, cap - n, "]");
    if (n < (int)cap)
        n += snprintf(buf + n, cap - n,
            ",\"groupFetch\":{\"asks\":%u,\"busy\":%u,\"unasked\":%u,"
            "\"done\":%u,\"lost\":%u,\"group\":\"%s\",\"to\":\"%s\",\"pages\":%u,"
            "\"code\":%d,\"asked_ago_s\":%d}",
            (unsigned)s_gw_stat.asks, (unsigned)s_gw_stat.busy,
            (unsigned)s_gw_stat.unasked, (unsigned)s_gw_stat.done,
            (unsigned)s_gw_stat.lost,
            s_gw_stat.group, s_gw_stat.to, (unsigned)s_gw_ask.pages,
            s_gw_stat.last_code,
            s_gw_stat.at_s ? (int)(now_s - s_gw_stat.at_s) : -1);

    xgossip_stats_t g = { 0 };
    xgossip_stats(s_goss, &g);
    if (n < (int)cap)
        n += snprintf(buf + n, cap - n,
            ",\"gossip\":{\"rows\":%u,\"accepted\":%u,"
            "\"refused_unsigned\":%u,\"refused_quota\":%u,"
            "\"refused_need\":%u,\"dropped\":%u}",
            (unsigned)g.rows, (unsigned)g.accepted,
            (unsigned)g.refused_unsigned, (unsigned)g.refused_quota,
            (unsigned)g.refused_need, (unsigned)g.dropped);

    /* The counters that say an exchange was ADDRESSED (a DATA/SINGLE packet
     * to one station) rather than an announce everybody paid for. */
    uint32_t atx = 0, arx = 0, anp = 0;
    int apeers = 0;
    xprsrns_addressed_stats(&atx, &arx, &anp, &apeers);
    uint32_t avia = 0, apreq = 0, aundec = 0, anoclk = 0, alx = 0;
    xprsrns_route_stats(&avia, &apreq, &aundec, &anoclk, &alx);
    uint32_t adep = 0, anodest = 0, anamed = 0;
    xprsrns_archive_stats(&adep, &anodest, &anamed);
    uint32_t hrx = 0, htx = 0, hconn = 0, hdrop = 0;
    rns_tcp_stats(&hrx, &htx, &hconn, &hdrop);
    /* What the BEARER made of those frames, which is a different question
     * from how many arrived: `other` counts frames that reached the handler
     * and were rejected -- somebody else's app, not our tag, a signature
     * that did not verify -- and `rx` counts XPRS wires actually taken. A
     * socket delivering hundreds of frames while both of these stay zero is
     * a callback that is not being called, which is a different fault from
     * a callback that is refusing everything. */
    uint32_t brx = 0, btx = 0, bpaced = 0, bother = 0;
    xprsrns_stats(&brx, &btx, &bpaced, &bother);
    char peerlist[96];
    int pl = 0;
    peerlist[0] = 0;
    for (int i = 0, shown = 0; i < 16 && pl < (int)sizeof peerlist - 12; i++) {
        char pc[16];
        if (!xprsrns_peer_at(i, pc, sizeof pc)) continue;
        pl += snprintf(peerlist + pl, sizeof peerlist - pl, "%s\"%s\"",
                       shown ? "," : "", pc);
        shown++;
    }
    if (n < (int)cap)
        n += snprintf(buf + n, cap - n,
            /* `up` is the BEARER; `hub` is the socket underneath it. They
             * are not the same answer, and confusing them cost a bench hour:
             * a station reporting up:true with peers:0 looks like a network
             * with nothing on it, when what it has is a bearer initialised
             * over a connection that never came up. */
            ",\"rns\":{\"up\":%s,\"hub\":%s,\"peers\":%d,\"addressed\":"
            "{\"tx\":%u,\"rx\":%u,\"no_peer\":%u,\"via_hub\":%u,\"path_req\":%u,\"undecryptable\":%u,\"no_clock\":%u,\"lx_learned\":%u,\"named\":%u,"
            "\"miss_asked\":%u},\"deposit\":{\"sent\":%u,\"no_dest\":%u},"
            /* The socket's own traffic. `hub:true` with hub_rx:0 is a
             * connection that was accepted and then said nothing, which is a
             * different fault from a connection that never opened. */
            "\"hub_rx\":%u,\"hub_tx\":%u,\"hub_conns\":%u,"
            "\"wires_rx\":%u,\"wires_tx\":%u,\"paced\":%u,\"other\":%u,"
            "\"peer_list\":[%s]}",
            xprsrns_is_up() ? "true" : "false",
            rns_tcp_is_up() ? "true" : "false", apeers,
            (unsigned)atx, (unsigned)arx, (unsigned)anp,
            (unsigned)avia, (unsigned)apreq, (unsigned)aundec, (unsigned)anoclk,
            (unsigned)alx, (unsigned)anamed, (unsigned)s_miss.asked,
            (unsigned)adep, (unsigned)anodest,
            (unsigned)hrx, (unsigned)htx, (unsigned)hconn,
            (unsigned)brx, (unsigned)btx, (unsigned)bpaced, (unsigned)bother,
            peerlist);

    if (s_index && n < (int)cap) {
        xprsidx_stats_t xs;
        xprsindex_stats(s_index, &xs);
        n += snprintf(buf + n, cap - n,
            ",\"index\":{\"count\":%u,\"segments\":%u}",
            (unsigned)xs.count, (unsigned)xs.segments);
    }
    return n;
}

static bool api_on_card(void) { return s_card_mounted; }

static xprs_api_cfg_t s_api_cfg = {
    .app = "xprs-esp32",
    .board = "?",           /* the board names itself in xapp_run() */
    .send_wire = api_send_wire,
    .peer_key = any_key,
    .visitor_heard = web_visitor_heard,
    .is_owner = api_is_owner,
    .group_read = api_group_read,
    .locate = api_locate,
    .session_extra = api_session_extra,
    .on_card = api_on_card,
    .serve_json = api_serve_json,
    .features_json = api_features_json,
    .status_json = api_status_json,
    .wifi_json = api_wifi_json,
    .wifi_join = api_wifi_join,
    .internet_up = api_internet_up,
    .wifi_scan_start = api_wifi_scan_start,
    .wifi_scan_json = api_wifi_scan_json,
    .devices_json = api_devices_json,
    .stats_json = api_stats_json,
    .peers_json = api_peers_json,
    .log_cur = "/idx/log/cur.txt",
    .log_prev = "/idx/log/prev.txt",
    .tz = s_tz_str,          /* kept current by tz_apply() */
};

/* Bridge the generic UI's flush callback onto whatever panel the board
 * brought up. */
static void lcd_flush_adapter(int x1, int y1, int x2, int y2,
                              const uint16_t *px, void *ctx)
{
    s_board->flush(x1, y1, x2, y2, px, ctx);
}

/*
 * The screenshot door's board half (xprs_api_cfg_t.capture_screen).
 *
 * Two tasks and one row between them. LVGL belongs to the UI task, so it is
 * the one that repaints; but an httpd response may only be written by the
 * task that owns the request, so the HTTP task is the one that sends. The
 * UI task therefore copies each row into a single 640-byte slot, hands it
 * over, and waits for it back -- a ping-pong that costs one row of memory
 * on a board whose whole screen would be 24 KB as pixels, and that keeps
 * each half doing what only it is allowed to do.
 */
#define CAP_ROW_MAX 320

static struct {
    volatile bool     want;       /* a capture has been asked for   */
    volatile bool     done;       /* the UI task has finished it    */
    esp_err_t         err;
    SemaphoreHandle_t ready;      /* UI  -> HTTP: a row is waiting  */
    SemaphoreHandle_t taken;      /* HTTP -> UI: send it and go on  */
    uint16_t          row[CAP_ROW_MAX];
    int               row_y, row_x1, row_x2;
    /* One deadline for the WHOLE capture, not one per row. The per-row wait
     * below is 2 s and it was the only bound there was, so an HTTP peer that
     * went away mid-screenshot cost 2 s a row -- up to 240 of them on a full
     * frame, which is eight minutes of the UI task not feeding a watchdog
     * that fires at ninety seconds. Found while chasing exactly that reboot
     * on 2026-10-04. */
    int64_t           deadline_us;
} s_cap;

/* The ceiling on a whole screenshot. It is NOT what catches a peer that went
 * away -- the first row nobody takes within 2 s does that, and stops every
 * slice still to come (below). This only bounds a peer that keeps taking
 * rows impossibly slowly.
 *
 * It was 5 s, on the belief that "a working peer answers each row in
 * microseconds". It does not: each row is a hand-off between two tasks and
 * a TCP chunk on a station whose WiFi is shared with BLE and ESP-NOW, and a
 * full 320x240 frame on the T-Deck measured 8.2 s on 2026-10-24. Every
 * capture longer than five seconds came back cut off -- a clean HTTP close
 * at a different row each time -- which looked like a network fault and
 * was this constant. 30 s is a third of the 90 s watchdog, and the flush
 * feeds that watchdog on every slice anyway. */
#define CAP_TOTAL_US (30 * 1000 * 1000LL)

/* Runs on the UI task, inside the repaint. */
static void cap_slice(int x1, int y1, int x2, int y2,
                      const uint16_t *px, void *ctx)
{
    (void)ctx;
    /* Stopped: the rest of this repaint's slices go to the panel only. One
     * line, and it is what turns "a peer that left" from 2 s a slice into
     * 2 s once. */
    if (!s_cap.want) return;
    int w = x2 - x1 + 1;
    if (w > CAP_ROW_MAX) return;
    for (int y = y1; y <= y2; y++, px += w) {
        memcpy(s_cap.row, px, (size_t)w * sizeof *px);
        s_cap.row_y = y;
        s_cap.row_x1 = x1;
        s_cap.row_x2 = x2;
        xSemaphoreGive(s_cap.ready);
        /* A row not taken in 2 s: the HTTP side is gone. Stop the whole
         * capture, not just this slice, or every later slice waits its own
         * 2 s and a dead peer holds the UI task for minutes. */
        if (xSemaphoreTake(s_cap.taken, pdMS_TO_TICKS(2000)) != pdTRUE ||
            esp_timer_get_time() > s_cap.deadline_us) {
            s_cap.want = false;
            return;
        }
    }
}

static esp_err_t app_capture_screen(xapi_slice_fn cb, void *ctx,
                                    int *w, int *h)
{
    if (!s_display_up) return ESP_ERR_INVALID_STATE;
    if (!cb) return xui_capture(NULL, NULL, w, h);   /* size only */
    if (s_cap.want) return ESP_ERR_INVALID_STATE;    /* one at a time */

    if (!s_cap.ready) {
        s_cap.ready = xSemaphoreCreateBinary();
        s_cap.taken = xSemaphoreCreateBinary();
        if (!s_cap.ready || !s_cap.taken) return ESP_ERR_NO_MEM;
    }
    while (xSemaphoreTake(s_cap.ready, 0) == pdTRUE) { }   /* drain stale */
    while (xSemaphoreTake(s_cap.taken, 0) == pdTRUE) { }

    s_cap.err = ESP_FAIL;
    s_cap.done = false;
    s_cap.deadline_us = esp_timer_get_time() + CAP_TOTAL_US;
    s_cap.want = true;

    /* Pump the rows on THIS task, which is the one httpd will accept. */
    for (;;) {
        if (xSemaphoreTake(s_cap.ready, pdMS_TO_TICKS(3000)) == pdTRUE) {
            cb(s_cap.row_x1, s_cap.row_y, s_cap.row_x2, s_cap.row_y,
               s_cap.row, ctx);
            xSemaphoreGive(s_cap.taken);
            continue;
        }
        break;                          /* nothing came: done, or wedged */
    }
    esp_err_t err = s_cap.done ? s_cap.err : ESP_ERR_TIMEOUT;
    s_cap.want = false;
    if (w || h) xui_capture(NULL, NULL, w, h);
    return err;
}

static void ui_task(void *arg)
{
    (void)arg;

    if (s_board->input_init) s_board->input_init();

    esp_task_wdt_add(NULL);   /* a frozen UI becomes a logged reboot */

    /* A board with no reachable control asks for the tour to be running
     * already (xprs_app.h). The first press stops it, exactly as if it had
     * been started from the home panel. */
    if (s_board->rotate) {
        s_rotate = true;
        s_rotate_next_us = esp_timer_get_time() + 30000000ULL;
        ESP_LOGI(TAG, "rotate: on (this board asked for it at boot)");
    }

    uint64_t next_render_us = 0;
    for (;;) {
        bool force = false;
        xapp_key_t key = s_board->input_poll ? s_board->input_poll()
                                             : XAPP_KEY_NONE;
        s_touch_pressed = false;
        key = touch_events(key, &force);
        if (s_screen_off && (key != XAPP_KEY_NONE || s_touch_pressed)) {
            screen_wake(key != XAPP_KEY_NONE ? "key" : "touch");
            key = XAPP_KEY_NONE;        /* it woke the screen; that is all it does */
            force = true;
        }
        if (key != XAPP_KEY_NONE) xui_activity();

        /* NEXT steps to the next panel, or answers OK on a focused
         * Settings row; HOME is ESC, back to the dashboard. Which gesture
         * produced either is the board's business (xprs_app.h). */
        if (key == XAPP_KEY_HOME) {
            s_panel = 0;
            s_set_focus = false;
            force = true;
            ESP_LOGI(TAG, "key: home");
        } else if (key == XAPP_KEY_NEXT || key == XAPP_KEY_PREV) {
            if (s_rotate) { s_rotate = false; ESP_LOGI(TAG, "rotate: off"); }
            if (key == XAPP_KEY_NEXT && s_panel == 6 && s_set_focus &&
                !s_board->raw_key) {
                /* Inside the Settings list, NEXT is OK -- but only on a board
                 * whose only controls are buttons. Where there is a keyboard,
                 * a trackball click is far too easy to make by accident while
                 * rolling to a row, and it was silently flipping radios; there
                 * ENTER is the deliberate act that changes a value. */
                settings_ok(s_sel[6]);
            } else {
                s_panel = key == XAPP_KEY_NEXT
                        ? (s_panel + 1) % UI_PANEL_COUNT
                        : (s_panel + UI_PANEL_COUNT - 1) % UI_PANEL_COUNT;
                s_set_focus = false;
                ESP_LOGI(TAG, "key: panel %d", s_panel);
            }
            force = true;
        }

        /* UP and DOWN walk the rows on every list panel, and the strip
         * below shows the selected row's detail. */
        /* In a chat room the ball walks the rail instead of a table, and
         * the headings are stepped over -- they are labels, not rooms. */
        if (chat_active() && (key == XAPP_KEY_UP || key == XAPP_KEY_DOWN)) {
            int last = RM_FIXED + s_peer_n - 1;
            s_room += key == XAPP_KEY_UP ? -1 : 1;
            if (s_room < 0) s_room = last;
            if (s_room > last) s_room = 0;
            chat_sync_open();
            force = true;
            ESP_LOGI(TAG, "chat: room %d", s_room);
            key = XAPP_KEY_NONE;
        }

        if (key == XAPP_KEY_UP) {
            if (s_rotate) { s_rotate = false; ESP_LOGI(TAG, "rotate: off"); }
            if (s_panel == 6) {
                if (s_set_focus && s_sel[6] > 0) s_sel[6]--;
                else s_set_focus = false;   /* above the top row: back out */
            } else if (s_panel == 2) {
                s_stats_view = (s_stats_view + 2) % 3;
            } else if (s_panel != 0 && s_sel[s_panel] > 0) {
                s_sel[s_panel]--;
            }
            force = true;
            ESP_LOGI(TAG, "key: up (sel %d)", s_sel[s_panel]);
        }
        if (key == XAPP_KEY_DOWN && s_panel == 0 && !s_rotate) {
            /* Down on the home screen starts the tour. */
            s_rotate = true;
            s_rotate_next_us = esp_timer_get_time() + 30000000ULL;
            s_panel = 2;                 /* Stats first, Chat, back home */
            force = true;
            ESP_LOGI(TAG, "rotate: on");
        } else if (key == XAPP_KEY_DOWN) {
            if (s_rotate) { s_rotate = false; ESP_LOGI(TAG, "rotate: off"); }
            else if (s_panel == 6) {
                if (!s_set_focus) { s_set_focus = true; s_sel[6] = 0; }
                else if (s_sel[6] < s_list_n - 1) s_sel[6]++;
            } else if (s_panel == 2) {
                s_stats_view = (s_stats_view + 1) % 3;
            } else if (s_panel != 0) {
                if (s_sel[s_panel] < s_list_n - 1) s_sel[s_panel]++;
            }
            force = true;
            ESP_LOGI(TAG, "key: down (sel %d)", s_sel[s_panel]);
        }

        /* A new packet flashes the RX dot the moment it lands; the panels
         * themselves keep their cadence -- an instantly-updating list is
         * distracting to read. */
        static uint32_t last_heard;
        if (s_heard_count != last_heard) {
            last_heard = s_heard_count;
            xui_pulse();
        }

        /* Console debug: 'S' = screenshot over the UART, '1'..'8' = jump
         * to a panel (the buttons, but reachable from a script). A board
         * with a real keyboard feeds the same handler, so every one of
         * these works from the device as well as from a script. */
        int ch = console_getc();

        /* The cable, on this console too. The single-key commands below
         * are the console's whole vocabulary, so a LINE is gathered only
         * when it starts with "cfg" -- "cfg set fwkey <hex>" is how a pinned
         * key is rotated with a USB lead and nothing else, on every board,
         * by the one implementation in xprs_config (see xcfg_console). */
        {
            static char cfgline[160];
            static int  cfgn = -1;           /* -1: not inside a cfg line */
            /* "tap X Y" rides the same gatherer: one touch at screen
             * coordinates, through the same path a finger takes (LVGL's
             * hit test, the event ring, touch_events()), so a script can
             * press the screen and see what a person would. Serial only:
             * on the HTTP API anybody on the LAN could drive the station.
             * Not while a password is being typed, which takes every key. */
            if (cfgn < 0 && !wui_typing() &&
                (ch == 'c' || (ch == 't' && !chat_active()))) { cfgn = 0; }
            /* Inside a cfg line, drain everything that has arrived. One
             * character per 10 ms tick is slower than a pasted 76-char
             * "cfg set own1 npub..." and the USB-JTAG ring then drops the
             * tail, which once saved a mangled owner key. */
            while (cfgn >= 0 && ch > 0) {
                if (ch == '\n' || ch == '\r') {
                    cfgline[cfgn] = 0;
                    int tx, ty;
                    if (cfgn >= 3 && strncmp(cfgline, "tap", 3) == 0) {
                        if (sscanf(cfgline + 3, "%d %d", &tx, &ty) == 2) {
                            xui_touch_inject(tx, ty);
                            printf("tap %d %d\n", tx, ty);
                        } else {
                            printf("usage: tap X Y\n");
                        }
                    } else if (strcmp(cfgline, "cfg zwipe") == 0) {
                        /* The archive wipe, as a whole line. It was the key
                         * W, and keys are taken in either case: any w in a
                         * cable's text that lost its "cfg" (own1, wifi_on,
                         * X1WATT) emptied the station's archive. */
                        s_wipe_why = "deleted over the console (cfg zwipe)";
                        s_wipe_req = true;
                        printf("zwipe: the archive goes\n");
                    } else if (cfgn >= 3 && strncmp(cfgline, "cfg", 3) == 0 &&
                        !lora_console(cfgline) && !xdiag_console(cfgline) &&
                        !alrt_console(cfgline))
                        xcfg_console(cfgline);
                    cfgn = -1;
                    ch = 0;
                } else if (cfgn < (int)sizeof cfgline - 1) {
                    cfgline[cfgn++] = (char)ch;
                    /* Not a cfg line after all: hand the key back. */
                    if (cfgn <= 3 && strncmp(cfgline, "cfg", cfgn) != 0 &&
                        strncmp(cfgline, "tap", cfgn) != 0) { cfgn = -1; break; }
                    ch = console_getc();       /* consumed; take the next now */
                } else { cfgn = -1; ch = 0; }
            }
            if (cfgn >= 0 && ch < 0) ch = 0;   /* mid-line, ring empty: wait */
        }

        /* The serial console can type too, and it has to: without it there
         * is no way to exercise the composer from a script, and "it works,
         * I pressed the keys myself" is not a test. While a room is open,
         * lower case and space and enter go into the message; the commands
         * are all upper case (S, U, D, K) and stay reachable. */
        /* The WiFi password, the same way: while it is being typed every
         * printable key is the password's (capitals included), and only
         * Ctrl-S (0x13) is still a screenshot. Esc steps back. */
        if (ch > 0 && s_wv &&
            (ch == 0x0d || ch == '\n' || ch == 0x08 || ch == 0x7f ||
             ch == 0x1b || (ch >= 0x20 && ch < 0x7f && wui_typing()))) {
            if (wui_key(ch)) { force = true; ch = 0; }
        }
        if (ch > 0 && chat_active() &&
            (ch == 0x0d || ch == '\n' || ch == 0x08 || ch == 0x7f ||
             ch == 0x1b ||
             (ch >= 0x20 && ch < 0x7f && !(ch >= 'A' && ch <= 'Z')))) {
            if (chat_key(ch)) { force = true; ch = 0; }
        }
        if (ch >= 'a' && ch <= 'z') ch -= 32;  /* one key, either case */

        /* The two key sources part company here, and they have to.
         *
         * While a chat room is open the KEYBOARD belongs to the person
         * writing -- '1' is a character in a message long before it is a
         * panel number, and there is no shift that means "not this time".
         * The SERIAL console keeps its commands throughout, so a script can
         * still take a screenshot of the very panel being typed into, which
         * is the only way to see what it looks like mid-sentence. */
        int kb = s_board->raw_key ? s_board->raw_key() : 0;
        if (kb > 0 && s_screen_off) { screen_wake("keyboard"); kb = 0; force = true; }
        kb_light_tick(kb);
        /* Enter is what changes a setting on a keyboard board -- see the note
         * at the NEXT handler above. Taken before the console mapping, or the
         * 0x0d would be folded into something else. */
        /* The WiFi screen first: the password takes every key, and Esc
         * steps back a view rather than leaving Settings. */
        if (kb > 0 && s_wv && wui_key(kb)) {
            xui_activity();
            force = true;
            kb = 0;
        }
        if (kb == 0x0d && s_panel == 6 && s_set_focus && !chat_active()) {
            settings_ok(s_sel[6]);
            force = true;
            kb = 0;
        }
        if (kb > 0) {
            xui_activity();
            s_compose_focus = true;
            if (chat_active()) {
                if (chat_key(kb)) force = true;
            } else {
                if (kb >= 'a' && kb <= 'z') kb -= 32;
                if (ch <= 0) ch = kb;
            }
        }

        if (ch == 0x13) ch = 'S';             /* Ctrl-S: works while typing */
        if (ch == 'S') xui_framedump();
        if (ch >= '1' && ch <= '0' + UI_PANEL_COUNT) {
            s_panel = ch - '1';
            force = true;
        }
        /* 'U'/'D' move the selection, 'K' is OK -- the buttons, scripted. */
        if (ch == 'U' && s_panel != 0) {
            if (s_panel == 6 && (!s_set_focus || s_sel[6] == 0))
                s_set_focus = false;
            else if (s_panel == 2) s_stats_view = (s_stats_view + 2) % 3;
            else if (s_sel[s_panel] > 0) s_sel[s_panel]--;
            force = true;
        }
        if (ch == 'D' && s_panel != 0) {
            if (s_panel == 6 && !s_set_focus) { s_set_focus = true; s_sel[6] = 0; }
            else if (s_panel == 2) s_stats_view = (s_stats_view + 1) % 3;
            else if (s_sel[s_panel] < s_list_n - 1) s_sel[s_panel]++;
            force = true;
        }
        if (ch == 'K' && s_panel == 6 && s_set_focus) {
            ESP_LOGI(TAG, "serial OK on settings row %d", s_sel[6]);
            settings_ok(s_sel[6]);
            force = true;
        }
        uint64_t now_us = esp_timer_get_time();
        if (s_rotate && now_us >= s_rotate_next_us) {
            s_rotate_next_us = now_us + 30000000ULL;
            s_panel = s_panel == 0 ? 2 : s_panel == 2 ? 1 : 0;
            force = true;
        }
        battery_tick();
        xpwr_policy_tick(now_ms());
        screen_tick();
        /* The WiFi screen closes, and the typed password goes, the moment
         * its panel is left or the screen sleeps. */
        if (s_wv && (s_panel != 6 || s_screen_off)) { wui_close(); force = true; }

        /* The strip's top bar. On a LoRa board it carries the last packet's
         * signal, and says so plainly when nothing has been heard for five
         * minutes; on a board without a radio it stays empty and the UI
         * keeps showing the uptime. The big UI ignores it. */
        if (s_board->lora) {
            static uint32_t note_ms;
            uint32_t t = now_ms();
            if (t - note_ms > 2000) {
                note_ms = t;
                char note[16];
                xb_duty_report_t dr;
                xprslora_duty(&dr);
                if (dr.held)
                    /* Gagged is not quiet: the budget is spent and packets
                     * are waiting for the window to roll. */
                    snprintf(note, sizeof note, "held %lus",
                             (unsigned long)(dr.next_free_ms / 1000u));
                else if (s_lora_rssi_ms && t - s_lora_rssi_ms < 300000)
                    snprintf(note, sizeof note, "%ddBm", s_lora_rssi);
                else
                    snprintf(note, sizeof note, "LoRa quiet");
                xui_set_note(note);
            }
        }
        static bool s_rendered_once, s_splash_gone;
        if (s_display_up && !s_screen_off &&
            (force || now_us >= next_render_us)) {
            ui_render();
            s_rendered_once = true;
            /* Scope and flow settle every 10 s; the counter panels at 2 s. */
            next_render_us = now_us +
                ((s_panel == 0 || s_panel == 4 || s_panel == 2)
                     ? 10000000ULL : 2000000ULL);
        }

        /* The splash goes once the dashboard behind it has been filled in
         * at least once, so nothing flashes an empty screen -- and BEFORE
         * xui_update(), so the deletion's invalidation is served by the same
         * lv_timer_handler pass: one repaint, not two. Latched, or this
         * would ask a hundred times a second forever. */
        if (s_rendered_once && !s_splash_gone)
            s_splash_gone = xui_splash_dismiss();

        /* A screenshot asked for over HTTP: repaint here, where LVGL
         * lives, and let the waiting HTTP task have the slices. */
        if (s_cap.want && !s_cap.done) {
            s_cap.err = s_display_up ? xui_capture(cap_slice, NULL, NULL, NULL)
                                     : ESP_ERR_INVALID_STATE;
            s_cap.done = true;
        }

        /* Only with a display: on a board whose screen is off (screen_on=no,
         * or its init failed) xui_init never ran, and the mini UI's update
         * writes into LVGL objects that were never created. The console half
         * of this loop is what a dark board keeps. */
        if (s_display_up) xui_update();
        esp_task_wdt_reset();

        /*
         * 100 Hz with something on the screen, 20 Hz with the screen dark.
         *
         * This loop reads the trackball's five GPIOs and runs a full I2C
         * transaction against the keyboard MCU on EVERY pass, and it did that
         * a hundred times a second against a panel that was switched off --
         * polling, at the station's highest sustained cost, for input to a
         * display nobody can see. At 20 Hz a keypress is still caught within
         * 50 ms and still wakes the screen, which is faster than the panel
         * comes back anyway, and it lets the CPU sit at its scaled-down
         * frequency for most of the interval instead of none of it.
         *
         * At a 100 Hz FreeRTOS tick a small delay can round to zero and
         * starve IDLE0 -- same guard the T-Dongle carries.
         */
        TickType_t d = pdMS_TO_TICKS(s_screen_off || !s_display_up ? 50 : 10);
        vTaskDelay(d ? d : 1);
    }
}

/* Every failed allocation, with its size: "Malloc failed" from a driver says
 * neither how much nor what it would have taken (the BLE controller's own
 * report, docs/esp32.md). esp_rom_printf: this runs inside the allocator. */
static void alloc_failed(size_t size, uint32_t caps, const char *fn)
{
#if !(defined(CONFIG_SPIRAM) && CONFIG_SPIRAM)
    /* A PSRAM-first claim (xprs_big_calloc and friends) on a board without
     * PSRAM: the caller takes internal memory next, so it is no failure,
     * and twenty of these at every boot hid the ones that are. */
    if (caps & MALLOC_CAP_SPIRAM) return;
#endif
    esp_rom_printf("alloc failed: %u B caps 0x%x in %s, largest free %u\n", (unsigned)size,
                   (unsigned)caps, fn ? fn : "?",
                   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

void xapp_run(const xapp_board_t *board)
{
    heap_caps_register_failed_alloc_callback(alloc_failed);
    /*
     * STDIN MUST NOT BLOCK, and on a board whose console is a plain UART it
     * does. The UI task reads one character a tick -- that is how 'S' takes
     * a screenshot and how `cfg set ...` reaches a board with nothing but a
     * cable -- and with the primitive UART VFS (no driver installed) that
     * read waits for a byte that never comes. The task then never loops:
     * the screen freezes on whatever frame it had, the buttons stop, and
     * GET /api/screen times out with nobody to repaint for it. Found on the
     * Heltec V3, whose console is a CP2102; the boards with native USB
     * install a driver and were non-blocking by luck.
     */
    setvbuf(stdin, NULL, _IONBF, 0);
    int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (fl >= 0) fcntl(STDIN_FILENO, F_SETFL, fl | O_NONBLOCK);

    s_board = board;
    s_api_cfg.capture_screen = app_capture_screen;
    s_api_cfg.store_note = s_fmt_note;
    s_api_cfg.board = board->board_id;

    /* NVS through the guard (xprs_nvs_guard.h): an NVS that will not open is
     * rebuilt from the settings mirror instead of aborting this boot and the
     * next -- the T-Deck X3SEP2 boot-looped two days on NOT_ENOUGH_SPACE
     * (2026-12-01) -- or being erased with the station's identity in it. */
    esp_err_t err = xprs_nvs_init();
    if (err != ESP_OK)
        ESP_LOGE(TAG, "running without NVS: %s", esp_err_to_name(err));

    /* The system event loop runs on a task, and a task stack is contiguous
     * INTERNAL RAM -- which is exactly what the xwifi boards run out of: the
     * RF sample banks carve 128-192 KB out of the one SRAM, and by the time
     * wifi_up() ran (after BLE and the LVGL DMA draw buffer had taken theirs)
     * esp_event_loop_create_default() failed to create its task and aborted
     * (T-Deck + xwifi, 2026-10-23). These two are process-global one-time
     * inits, so claiming them here, while the heap is whole, is the same
     * "boot order is the allocator" rule docs/esp32.md already states for
     * httpd and the big stacks. wifi_up() tolerates the done state. */
    ESP_ERROR_CHECK(esp_netif_init());
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(err);

    xcfg_init();
    /* Before anything reads a percentage, and before the policy can act on
     * one: the learned runtime lives in NVS and this is where NVS is up. */
    xpwr_init();
    /* Before anything airs: a packet sent with the ordinal still zero is a
     * packet no receiver can order against the last boot (10.7). */
    boot_epoch_init();

    /* App state off the .bss and onto the heap above the RF bank. These were
     * file-scope arrays; on the xwifi boards every byte of .bss grows toward
     * the sample bank's fixed address, so the biggest ones are claimed here,
     * while the heap is whole, exactly as s_echo below and the bearers' own
     * state are. Array indexing is unchanged at the use sites (a pointer
     * indexes like the array did); a failure here is fatal at boot, like the
     * echo buffer, so no use site needs a NULL guard. */
    s_flow           = xprs_big_calloc(FLOW_MAX, sizeof *s_flow);
    s_peers          = xprs_big_calloc(PEERKEYS_MAX, sizeof *s_peers);
    s_askq           = xprs_big_calloc(ASKQ_MAX, sizeof *s_askq);
    s_acked          = xprs_big_calloc(ACKED_MAX, sizeof *s_acked);
    s_meshq          = xprs_big_calloc(MESHQ_N, sizeof *s_meshq);
    s_hist_alwayson  = xprs_big_calloc(HIST_ALWAYSON_ASKERS, sizeof *s_hist_alwayson);
    if (!s_flow || !s_peers || !s_askq || !s_acked || !s_meshq ||
        !s_hist_alwayson) {
        ESP_LOGE(TAG, "app state allocation failed at boot");
        abort();
    }

    acked_load();   /* what was acknowledged before the reboot */
    /* 25.9: the owner's `first:` outranks the queue's own reading of a
     * packet, and the bearer cannot read configuration. */
    xb_set_priority_hook(pol_priority_hook);
    snprintf(s_ssid, sizeof s_ssid, "%s", xcfg_get("ssid", board->wifi_ssid));
    snprintf(s_pass, sizeof s_pass, "%s", xcfg_get("pass", board->wifi_pass));

    /* The echo buffer, the one big ex-static every build needs (the idle
     * channel echo is a bearer behaviour): allocated instead of .bss so the
     * static data stays clear of the RF sample banks on the xwifi boards.
     * The log ring, the index queue and the replay page are the archiver's,
     * and idx_task allocates them only when the archiver actually mounts. */
    s_echo = xprs_big_calloc(ECHO_N, sizeof *s_echo);
    if (!s_echo) {
        ESP_LOGE(TAG, "echo buffer allocation failed at boot");
        abort();
    }
    /* The headless console's stack, claimed while the heap is whole: task
     * stacks must be contiguous internal RAM, and by the time the UI task
     * may safely start (after xst_init and the board's buses), the radios
     * have left no 4 KB block on the xwifi boards. */
    if (!s_board->display_init ||
        !xcfg_get_bool("screen_on", XPRS_SCREEN_DEFAULT_ON))
        s_console_stack = heap_caps_malloc(XPRS_STACK_UI_HEADLESS,
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    else
        /* The screen's task too, and for the same reason. On the T-Dongle
         * (no PSRAM) the 8 KB ask at the end of app_main found a largest
         * block of 3.2 KB, the task started on the 6 KB fallback, LVGL
         * overflowed it ("A stack overflow in task ui has been detected",
         * 2026-11-07), and the overrun corrupted the heap under the status
         * task's next heap walk. Claimed here, the 8 KB is certain. */
        s_ui_stack = heap_caps_malloc(XPRS_STACK_UI,
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    /* The rotating log first, so everything after this lands in it, and
     * the reset reason first of all -- it is the one fact a freeze leaves
     * behind. */
    s_log_orig = esp_log_set_vprintf(log_hook);
    {
        static const char *const why[] = {
            [ESP_RST_UNKNOWN] = "unknown", [ESP_RST_POWERON] = "power-on",
            [ESP_RST_EXT] = "external pin", [ESP_RST_SW] = "software",
            [ESP_RST_PANIC] = "PANIC", [ESP_RST_INT_WDT] = "INTERRUPT WDT",
            [ESP_RST_TASK_WDT] = "TASK WDT", [ESP_RST_WDT] = "other WDT",
            [ESP_RST_DEEPSLEEP] = "deep-sleep wake",
            [ESP_RST_BROWNOUT] = "BROWNOUT", [ESP_RST_SDIO] = "SDIO",
        };
        esp_reset_reason_t r = esp_reset_reason();
        ESP_LOGW(TAG, "reset reason: %s (%d)",
                 r < sizeof why / sizeof why[0] && why[r] ? why[r] : "?", r);
        if (r == ESP_RST_PANIC || r == ESP_RST_TASK_WDT ||
            r == ESP_RST_INT_WDT) {
            /* The panic's UART print dies with the reboot; the core dump
             * does not. One line here names the task that hung. */
            esp_core_dump_summary_t *cd =
                malloc(sizeof(esp_core_dump_summary_t));
            if (cd) {
                /* Whole, or not read at all (xprs_diag.c says why). */
                if (esp_core_dump_image_check() == ESP_OK &&
                    esp_core_dump_get_summary(cd) == ESP_OK)
                    ESP_LOGW(TAG, "crash was in task \"%s\" at PC 0x%08lx",
                             cd->exc_task, (unsigned long)cd->exc_pc);
                free(cd);
            }
        }
    }

    /* A task that stops feeding this reboots the board with TASK WDT in the
     * log -- a stuck station becomes a diagnosable one. 90 s: longer than
     * any honest pause (a full history replay feeds it mid-way). */
    {
        esp_task_wdt_config_t wdt = {
#ifdef XPRS_QEMU
            /* The emulator: its timer-group watchdog never delivers the
             * stage-0 interrupt, so a miss is a silent reset with nothing
             * in the log (no run ever printed "Task watchdog got
             * triggered"), and under host load the emulated clock lags
             * enough to miss. Ten minutes: a wedge still reboots, a
             * stall does not. The board keeps its 90 s. */
            .timeout_ms = 600000,
#else
            .timeout_ms = 90000,
#endif
            .idle_core_mask = 0,
            .trigger_panic = true,
        };
        /* IDF starts the TWDT itself, so reshape it -- calling init first
         * works too but prints an error into the very log this exists to
         * keep clean. */
        if (esp_task_wdt_reconfigure(&wdt) != ESP_OK)
            esp_task_wdt_init(&wdt);
    }

    if (nostr_keys_init() != ESP_OK || !nostr_keys_available()) {
        ESP_LOGE(TAG, "no signing key — this station cannot take part in §23.7, "
                      "which follows only invitations it can check");
    }
    /* An nsec written into config.ini is consumed exactly once: import it,
     * wipe it from the store, and carry the new identity from here on. */
    const char *pending_nsec = xcfg_get("nsec", NULL);
    if (pending_nsec) {
        if (nostr_keys_import_nsec(pending_nsec) == ESP_OK)
            ESP_LOGI(TAG, "identity imported from config");
        else
            ESP_LOGE(TAG, "config nsec was invalid; keeping the old identity");
        xcfg_set("nsec", "");
    }
    /* A key changed by its owner over the air has an answer owed (11.10). */
    keyres_load();
    life_load();

    /* The archiver's writer/replayer, pinned to core 1 (flash work off the
     * radio cores) and created HERE, before WiFi and the bearers carve up
     * the heap -- esp32.md: claim big stacks first, check the result, or a
     * silent pdFAIL becomes a station that answers 404 to everything. The
     * task mounts its own storage; its radio sends no-op until the bearers
     * are up. */
    /* At the boot's own priority until the boot ends (heap_mark "after
     * boot" raises it to 3): on one core, an index loading a full store at
     * 3 held app_main (1) off the CPU, and an ESP32-C3 archiver took 143 s
     * to reach its console task and its WiFi (X3SQS6, 0.7.11). */
    if (xTaskCreatePinnedToCore(idx_task, "idx", 8192, NULL, 1, &s_idx_task,
                                XPRS_WORK_CORE) != pdPASS)
        ESP_LOGE(TAG, "archiver task failed to start -- nothing will be kept");

    /* The updater claims no stack of its own: it runs on idx_task, which
     * already has one, already sits on core 1, and already owns the flash
     * an install pauses. Its own 8 KB task cost this board the last of its
     * heap the first time -- ENOMEM in the LAN bearer and in the index. */
    /* A board with nothing pinned can install nothing and obey nobody.
     * Seed the compiled-in defaults ONCE; after that they are the
     * operator's, changeable with a cable or through the config share. */
    if (!xcfg_get("fwkey", "")[0]) {
        /* The board's own publisher when it names one, else the project's
         * (fw_publisher.h): a station nobody configured still takes the
         * releases, which is what unattended means. */
        if (s_board->fw_key && s_board->fw_key[0]) xcfg_set("fwkey", s_board->fw_key);
        else xcfg_set("fwkey", XPRS_FW_PUBLISHER_KEY);
    }
    if (!xcfg_get("own1", "")[0] && s_board->fw_owner && s_board->fw_owner[0])
        xcfg_set("own1", s_board->fw_owner);
    if (!xcfg_get("scriptkey", "")[0] && s_board->script_key && s_board->script_key[0])
        xcfg_set("scriptkey", s_board->script_key);
    /* Same idiom, for the one setting whose right answer is a property of
     * the board rather than of the operator (xprs_app.h). Seeded once so
     * that this file and the status page read the same stored value, and
     * changeable with a cable ever after. */
    if (!xcfg_get("ap_on", "")[0])
        xcfg_set("ap_on", s_board->hotspot ? "1" : "0");

    /* Only NOW may the script host load anything: it needs xcfg_init() to
     * have run and the publisher key above to be seeded, and both happen
     * here, well after app_main claimed the script task's stack.
     *
     * Same shape as relay_task on the T-Dongle (docs/esp32.md): claim the
     * big stack at the top of app_main where the heap is still one block,
     * then block on a flag until the rest of the station is ready. Weak, so
     * a board that does not link the script host gets the no-op. */
    xs_app_ready();
    {
        static xota_cfg_t oc;
        oc.board = s_board->board_id;
        oc.callsign = s_call;
        oc.air = idx_air;
        oc.quiesce = ota_quiesce;
        xota_start(&oc);
        fw_fetch_start();
    }
    {
        /* Diagnostics over the air, behind the same gate as the updater. */
        static xdiag_cfg_t dc;
        dc.callsign = s_call;
        dc.board = s_board->board_id;
        dc.sign = sign_wire;
        dc.air = idx_air;
        dc.stats = app_stats;
        dc.log_cur = "/idx/log/cur.txt";
        dc.log_prev = "/idx/log/prev.txt";
        dc.epoch_now = xst_epoch_now;
        dc.budget = hist_budget;
        dc.budget_record = hist_record;
        dc.znet_more = zapi_net_more;
        dc.zstore = zapi_store;
        dc.zstore_limit = true;
        dc.zstore_clear = true;
        dc.zstore_repair = s_idx_own_flash;
        dc.zbearers = zapi_bearers;
        dc.restart = zapi_restart;
        dc.zchan = zapi_chan;
        dc.owner_clock = clock_from_owner;
        xdiag_init(&dc);
    }
    /* Did the bootloader put us back? Then the update that asked for this
     * failed, and the station says so itself. */
    xota_report_rollback();

    derive_callsign();
    /* §3: an X3 callsign derives from the signing key, so a receiver can
     * re-derive it. This board keeps its MAC-derived X5 name only when there is
     * no key to derive from. */
    if (nostr_keys_get_callsign() && nostr_keys_get_callsign()[0]) {
        snprintf(s_call, sizeof s_call, "%s", nostr_keys_get_callsign());
    }
    call_load();
    ESP_LOGI(TAG, "%s XPRS station %s — %s",
             board->board_id, s_call, board->banner);
    xui_set_call(s_call);   /* the top bar names its owner, not the format */

    if (!xcfg_get_bool("wifi_on", true)) {
        /* ESP-NOW still needs the WiFi driver started, just not a network:
         * wifi_up() with no SSID does exactly that, so blank the name. */
        s_ssid[0] = 0;
        ESP_LOGI(TAG, "WiFi/LAN disabled by config (radio up for ESP-NOW only)");
    }
    /* Declare the roster before starting anything: a part registered only
     * on success can never be reported missing, and "never started" is
     * the failure this catches (xprs_health.h). */
    /* A part the config switched OFF is not a part that failed. This used to
     * expect every bearer unconditionally, and the OTA self-test consumes the
     * same verdict -- so a station with ESP-NOW (or WiFi) disabled by its
     * owner condemned every new image at 120 s and rolled back, for a
     * setting. The expectation follows the config; the heartbeat below
     * re-reads it the same way. */
    xh_expect(XH_HTTP,  xcfg_get_bool("wifi_on", true));
    xh_expect(XH_LAN,   xcfg_get_bool("wifi_on", true));
    xh_expect(XH_NOW,   xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON));
    xh_expect(XH_ADDR,  true);
    xh_expect(XH_INDEX, true);

    /*
     * BLE5 goes up BEFORE WiFi, and the order is the whole difference between
     * a working radio and a boot loop.
     *
     * The BT controller wants a contiguous block of INTERNAL DRAM -- PSRAM does
     * not satisfy it however the host is configured. Started after WiFi and the
     * hotspot have taken theirs, it gets "BLE_INIT: Malloc failed", trips
     * `assert emi.c 164` inside the controller, and the interrupt watchdog
     * reboots the board about three and a half seconds in, forever. Started
     * here there is ~140 KB internal free and it fits with room to spare.
     *
     * docs/esp32.md says it in one line: "the boot order is the allocator --
     * whoever starts last gets the fragments." The radio cannot live on
     * fragments; the HTTP server can.
     */
    /* `ble_on` (config.ini [ble] enabled) was declared and documented as
     * "the one thing a router-side station turns off" and read by nothing,
     * so `cfg set ble_on 0` changed nothing on any board. Read here. */
    if (board->ble && !xcfg_get_bool("ble_on", true))
        ESP_LOGW(TAG, "BLE5 off by configuration (ble_on = no)");
#ifdef XPRS_QEMU
    if (board->ble) ESP_LOGW(TAG, "QEMU build: no BLE controller");
    if (0) {
#else
    if (board->ble && xcfg_get_bool("ble_on", true)) {
#endif
        heap_mark("before ble");
        if (xprsble_start(s_call) == ESP_OK) {
            s_ble_started = true;
            xprsble_set_rx_cb(on_ble);
            /* The long window until there is a WiFi link to share the radio
             * with: ble_duty_apply(), from idx_task. */
        } else {
            ESP_LOGE(TAG, "BLE5 failed to start -- carrying on without");
        }
        heap_mark("after ble");
    }

    /*
     * The screen, before WiFi rather than after everything.
     *
     * It used to be last, on the reasoning that everything it reads already
     * exists by then. True, but it meant the glass stayed dark through the
     * whole of the slow part -- association, SNTP, the bearers, a secp256k1
     * signature -- and st7789_init raises the backlight over GRAM it never
     * clears, so what the user saw was several seconds of nothing and then a
     * dashboard. A splash that arrives after the boot it is meant to cover
     * is decoration; here it is the thing that makes those seconds legible.
     *
     * It is also cheaper here. The draw buffer wants one contiguous DMA
     * block and takes an eighth of the screen when it can get it: measured
     * on X3R8XX, 15 rows at the old site against the full 30 here, so the
     * panel flushes a frame in half as many slices for the rest of the run.
     *
     * NOT before BLE, though: the controller wants contiguous internal DRAM
     * and this firmware has already learned what happens when it does not
     * get it -- see the note on BLE_INIT above.
     */
    int lcd_w = 0, lcd_h = 0;
    void *lcd = NULL;
    /* A board with no screen at all says so with display_init = NULL,
     * which is a board shape, not a fault (the ESP32-C3). screen_on is the
     * owner's switch for a board that HAS one: the panel, LVGL's pool and
     * the draw buffers are ~20 KB of internal heap, which a RAM-tight radio
     * (the Heltec running XPRS-WiFi) may need more than it needs a face.
     * On that class -- XPRS-WiFi compiled in, no PSRAM to spill to -- the
     * screen is off unless the owner turns it on and pays the 20 KB
     * (XPRS_SCREEN_DEFAULT_ON, defined beside the ESP-NOW default). */
    if (board->display_init && xcfg_get_bool("screen_on", XPRS_SCREEN_DEFAULT_ON)) {
        s_display_up = board->display_init(&lcd_w, &lcd_h, &lcd) == ESP_OK &&
                       xui_init(lcd_w, lcd_h, lcd_flush_adapter, lcd) == ESP_OK;
        if (!s_display_up)
            ESP_LOGE(TAG, "display init failed, running headless");
    } else {
        ESP_LOGI(TAG, "no display on this board: headless");
    }

    splash_step("network");
    heap_mark("before wifi");
    /* The 802.11 driver costs ~45 KB of internal heap and is only wanted when
     * something rides it: the LAN (wifi_on) or ESP-NOW (espnow_on). On an
     * XPRS-WiFi board with both off, the bearer brings the radio up itself
     * (promiscuous, no interface) and that heap pays for the sample windows.
     * lwip and the event loop still come up: the LAN bearer's task is the
     * pump every ticked bearer shares, and it needs a socket to exist even
     * while there is no interface to carry it (sendto then fails, which the
     * log already knows as errno 118 on a station off the LAN). */
    const bool net_up = xcfg_get_bool("wifi_on", true) ||
                        xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON);
    if (net_up) {
        wifi_up();
    } else {
        /* No lwip either: the stack's pools are ~19 KB of internal heap and
         * nothing can use a socket without an interface anyway. The XPRS-WiFi
         * bearer makes its own event loop, and its task takes over the shared
         * bearer pump the LAN task would have been (see station_task). */
        ESP_LOGI(TAG, "802.11 driver not started: WiFi and ESP-NOW both off");
    }
    heap_mark("after wifi");

    /* The HTTP server starts HERE, and the position is a memory decision,
     * not a matter of taste. docs/esp32.md: "the boot order is the
     * allocator -- whoever starts last gets the fragments."
     *
     * httpd creates its own task with a 6,144-byte stack (xprs_api.c), and
     * a task stack must be INTERNAL memory. Measured on the T-Deck with
     * PSRAM on, this is what the internal heap looks like across boot:
     *
     *     before wifi   173,975 free, largest 63,488
     *     after wifi     50,171 free, largest 47,104   <- we are here
     *     at the old call site, after the bearers, the radio and the index:
     *                     6,459 free, largest  6,144
     *
     * httpd asked for 6,144 against a largest block of 6,144 and lost, every
     * boot, and the station served nothing on the LAN while gossiping
     * happily over ESP-NOW -- the exact presentation docs/esp32.md records
     * for this bug. Asked here it sees a 47 KB block.
     *
     * Starting before the network has an address is safe and deliberate:
     * httpd binds a socket, it does not need a route, and nothing can
     * arrive in the gap. xprs_api_start() keeps a POINTER to the config, so
     * the index handle that idx_task fills in later is picked up live; a
     * request that beats it gets an honest 404 rather than a stale answer. */
    s_api_cfg.callsign = s_call;
    /* No 802.11, no web surface: with WiFi off the server has no network to
     * answer on, and its task and buffers are heap the XPRS-WiFi radio needs. */
    if (xcfg_get_bool("wifi_on", true)) {
        if (xprs_api_start(&s_api_cfg) == ESP_OK)
            xcfg_share_attach(xprs_api_httpd());
    } else {
        ESP_LOGI(TAG, "HTTP API not started: WiFi off");
    }
    heap_mark("after api");
    splash_step("services");

    /* A wall clock makes since:/until: windows mean something; without one
     * the index still works, ordered by its own monotonic index. AFTER
     * wifi_up(): SNTP posts to the lwip thread, which exists only once the
     * network stack does. */
    if (net_up) {
        esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, xcfg_get("ntp", "pool.ntp.org"));
        esp_sntp_set_time_sync_notification_cb(on_sntp_sync);
        esp_sntp_init();
    }

    /* The time zone: pinned in the config, or the last one found, or not
     * known yet (UTC). tz_tick() keeps it right from here on. */
    xst_init(s_call, 0);
    tz_boot();
    ESP_LOGI(TAG, "NTP %s", xcfg_get("ntp", "pool.ntp.org"));

    /* The LAN bearer first, deliberately: its task is what pumps every bearer's
     * re-air queue and beacon, ESP-NOW included. Starting ESP-NOW without it
     * would leave nothing driving either — which xprsnow_start() says out loud
     * rather than letting it be discovered in the field. */
    splash_step("mesh");
    if (!net_up) {
        /* No lwip, so no LAN bearer and no socket to bind. The XPRS-WiFi
         * task is the pump instead (xb_tick_all in its station_task). */
        ESP_LOGI(TAG, "LAN bearer not started: no network stack");
    } else if (xprslan_start(s_call) == ESP_OK) {
        xprslan_set_rx_cb(on_lan);
        xprslan_set_beacon(lan_beacon, 60, 10);
    } else {
        ESP_LOGE(TAG, "LAN bearer failed — nothing will pump ESP-NOW either");
    }

#ifdef XPRS_QEMU
    if (1) {
        ESP_LOGW(TAG, "QEMU build: no ESP-NOW (it rides the WiFi driver)");
    } else
#endif
    if (!xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON)) {
        ESP_LOGI(TAG, "ESP-NOW disabled by config");
    } else if (xprsnow_start(s_call) == ESP_OK) {
        xprsnow_set_rx_cb(on_espnow);
        xprsnow_set_heard_cb(heard_espnow);
        /* Faster than the dongle's 300 s: this board exists to be measured, and
         * a minute between beacons is a long time to watch a serial console. */
        xprsnow_set_beacon(espnow_beacon, 60, 5);
        xprschan_init(s_call, &k_chan_ops);
    heap_mark("after mesh bearers");
    splash_step("identity");
        air_identity();
    }


    /* The LoRa radio, on the boards that have one. After the LAN bearer,
     * whose task is what pumps this one's queue too. */
    if (board->lora) {
        splash_step("radio");
        /* The operator's mode, region, frequency and profile, read BEFORE
         * the radio starts because they are what it starts AS. The defaults
         * live in the bearer's tables (xprslora_regions); config only
         * chooses, tightens or knowingly loosens. This is the mode the
         * station COMES UP in; it changes live afterwards (`cfg lora`,
         * docs/lora.md, "One radio, four modes"). */
        xprslora_cfg_t lc = *board->lora;
        {
            /* The shared channel FIRST, before the mode is parsed: `both`
             * mode is not available until the bearer has been told which
             * channel the two networks were put on, so a station
             * configured for it would otherwise refuse itself on every
             * boot and come up in the default mode instead. */
            lora_both_from_cfg();
            xprslora_mode_t mode = XPRSLORA_MODE_DEFAULT;
            const char *mw = xcfg_get("lora_mode", NULL);
            if (mw && mw[0]) {
                xprslora_mode_t want;
                if (!xprslora_mode_parse(mw, &want))
                    ESP_LOGW(TAG, "lora_mode %s is not a LoRa mode (xprs, "
                                  "meshtastic, meshcore, both) -- using %s",
                             mw, xprslora_mode_name(mode));
                else if (!xprslora_mode_available(want)) {
                    /* Two different refusals wear one line otherwise, and
                     * they should not: `both` without its channel is a
                     * configuration a person can fix in a minute, and no
                     * PSRAM is a board they cannot. */
                    const char *why = want == XPRSLORA_MODE_BOTH
                                          ? xprslora_both_why_not() : NULL;
                    ESP_LOGW(TAG, "lora_mode %s cannot run here -- %s. "
                                  "Using %s", mw,
                             why ? why : "this board has no room for it",
                             xprslora_mode_name(mode));
                }
                else
                    mode = want;
            }
            lc.mode = mode;
            /* The modulation, when the operator has to follow neighbours
             * onto a channel this firmware has no preset for: MeshCore's
             * are regional and they move (docs/lora.md). Empty keeps
             * the mode's own. */
            const char *mod;
            if ((mod = xcfg_get("lora_sf", NULL)) && mod[0])
                lc.sf = (uint8_t)strtoul(mod, NULL, 10);
            if ((mod = xcfg_get("lora_bw_khz", NULL)) && mod[0])
                lc.bw_khz = (uint16_t)strtoul(mod, NULL, 10);
            if ((mod = xcfg_get("lora_sync", NULL)) && mod[0]) {
                lc.sync = (uint8_t)strtoul(mod, NULL, 16);
                ESP_LOGW(TAG, "lora_sync 0x%02X replaces %s mode's own sync "
                              "word: nothing on the default one will be "
                              "heard, which is the point of asking",
                         lc.sync, xprslora_mode_name(mode));
            }
            int nreg = 0;
            const xprslora_region_t *regs = xprslora_regions(mode, &nreg);
            const xprslora_region_t *reg = &regs[0];
            const char *rn = xcfg_get("lora_region", NULL);
            if (rn && rn[0]) {
                for (int i = 0; i < nreg; i++)
                    if (strcasecmp(regs[i].name, rn) == 0) { reg = &regs[i]; break; }
            }
            if (rn && rn[0] && reg == &regs[0] && strcasecmp(rn, reg->name) != 0)
                ESP_LOGW(TAG, "lora_region %s is not a region of %s mode -- "
                              "using %s", rn, xprslora_mode_name(mode), reg->name);
            lc.region = reg->name;
            /* A frequency is left at 0 unless somebody ASKED for one.
             * Filling it in from the region here looked harmless and was
             * not: the bearer keeps what it is given as an override for
             * every mode, so the boot mode's channel followed the radio
             * into the other two and a sweep listened to one frequency
             * with three modulations (measured 2026-09-20). */
            const char *fq = xcfg_get("lora_freq_hz", NULL);
            if (fq && fq[0]) {
                lc.freq_hz = (uint32_t)strtoul(fq, NULL, 10);
                /* reg->freq_hz is 0 in `both` mode, where the region row
                 * is an allowance and not a channel, so there is nothing
                 * to be off. */
                if (reg->freq_hz && lc.freq_hz != reg->freq_hz)
                    ESP_LOGW(TAG, "lora_freq_hz %lu is off the %s channel "
                                  "(%lu): no station in %s mode will hear this "
                                  "one", (unsigned long)lc.freq_hz,
                             reg->name, (unsigned long)reg->freq_hz,
                             xprslora_mode_name(mode));
                if (mode == XPRSLORA_MODE_BOTH)
                    ESP_LOGW(TAG, "lora_freq_hz is ignored in both mode -- "
                                  "its channel is [both] frequency");
            }
            /* `far` (SF9): +5 dB a hop for 4x the airtime, a deployment
             * decision because every station on a link must share it. XPRS's
             * own channel only: a shared channel has one modulation. */
            const char *pf = xcfg_get("lora_profile", NULL);
            lc.far = pf && strcasecmp(pf, "far") == 0 &&
                     mode == XPRSLORA_MODE_XPRS;
            if (pf && strcasecmp(pf, "far") == 0 && mode != XPRSLORA_MODE_XPRS)
                ESP_LOGW(TAG, "lora_profile far is for xprs mode only -- ignored");
            if (xprslora_start(s_call, &lc) == ESP_OK) {
                xprslora_set_rx_cb(on_lora);
                static const xq_hooks_t qh = { .heard_here = qos_here,
                                               .reached_cheaper = qos_cheaper,
                                               .epoch_s = qos_epoch };
                xprslora_set_qos(&qh, lora_reach());
                uint32_t duty = reg->duty_ms, resv = reg->reserve_ms,
                         dwell = reg->dwell_ms;
                const char *v;
                if ((v = xcfg_get("lora_duty_ms", NULL)) && v[0])
                    duty = (uint32_t)strtoul(v, NULL, 10);
                if ((v = xcfg_get("lora_resv_ms", NULL)) && v[0])
                    resv = (uint32_t)strtoul(v, NULL, 10);
                xprslora_set_duty(duty, resv, dwell);
                /* This override was dead for a year -- the key was read
                 * here and absent from xprs_config's table, so xcfg_get
                 * always answered NULL. Registered now. */
                if ((v = xcfg_get("lora_pace_ms", NULL)) && v[0])
                    xprslora_set_pace((uint32_t)strtoul(v, NULL, 10));
                /* The repeater and the bridge of whichever network this
                 * radio came up on (docs/lora.md). */
                if (mode == XPRSLORA_MODE_MESHTASTIC ||
                    mode == XPRSLORA_MODE_MESHCORE ||
                    mode == XPRSLORA_MODE_BOTH)
                    lora_start_bridge();
                /* And, if this station serves two networks by taking
                 * turns, the rotation -- after the bridge above, because
                 * it visits each network to bring its bridge up. */
                const char *rot = xcfg_get("lora_rotate", NULL);
                if (rot && rot[0] && lora_rotate_apply(rot) != ESP_OK)
                    ESP_LOGW(TAG, "rotation \"%s\" would not start -- this "
                                  "station stays on %s", rot,
                             xprslora_mode_name(xprslora_mode()));
            }
        }
        if (!xprslora_is_active())
            ESP_LOGE(TAG, "LoRa radio failed to start -- carrying on without");
    }

    /* The Reticulum uplink (compiled out on boards without the memory;
     * idle unless config.ini names an rns_hub). Wires it carries land in
     * seen_note like every radio's, and idx_air answers on it. */
    /* Set up only: the uplink and the visitor API on links to it start at
     * this station's first address (rns_net_up), when they can reach
     * somebody. */
    xprsrns_init(on_rns);


    /* 6 KB, not 3: once a minute this task calls air_identity(), and signing
     * is several KB of secp256k1 stack -- the same trap that once PANIC'd
     * xprslan (see sign_wire's neighbours above). On the original ESP32 it
     * fitted by luck; on the S3 the frames are bigger and the task died at
     * the first identity, exactly 60 s after every boot. Stack overflow, and
     * it named itself: "A stack overflow in task status has been detected." */
    /* The beacons, the signed observations and their signature run here.
     * 6 KB overflowed on the T-Deck while answering a flood of history asks
     * (2026-11-07), and the station table's copies on it are gone since.
     * A board with PSRAM gives it 8 KB of headroom; one without (the C3,
     * the T-Dongle) keeps 6 KB, which it needs for its screen task. */
#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    xTaskCreate(status_task, "status", 8192, NULL, 1, NULL);
#else
    xTaskCreate(status_task, "status", 6144, NULL, 1, NULL);
#endif
    /* 4 KB, not 3: the time-zone lookup (tz_tick) resolves a name and
     * reads an HTTP answer on this task, and at 3 KB it left 320 bytes
     * (measured on the e-paper board, 2026-09-11). */
    if (xTaskCreate(inet_probe_task, "inet", XPRS_STACK_INET, NULL, 1, NULL) != pdPASS)
        ESP_LOGE(TAG, "inet task did not start: no internet probe, no time zone");


    /*
     * The panel itself came up far earlier (see the splash, above); what is
     * left here is the two things that genuinely need a finished station.
     *
     * ui_task renders from the bearers, the station store and the channel
     * table, none of which existed before xst_init; and xui_touch_enable
     * registers an LVGL input device whose read callback drives the I2C bus
     * the keyboard shares, which must not start polling while the board is
     * still bringing that bus up.
     */
    if (s_display_up) {
        if (s_board->touch_read) xui_touch_enable(s_board->touch_read);
        splash_step("ready");
        /*
         * 8 KB where there is room, 6 KB where there is not.
         *
         * The T-Deck's UI task overflowed 6,144 on 2026-08-30 ("A stack
         * overflow in task ui has been detected", in the core dump) under
         * the traffic of a fourth station: what lives on this stack is
         * LVGL's draw path and it is deeper than it looks. But a stack is
         * one contiguous block, and the Heltec V3 reaches this line with a
         * largest block of about 7.5 KB -- there 8,192 simply fails, the
         * task never starts, and a station with a screen and no UI task is
         * a board that answers nothing and repaints nothing. It cost an
         * evening to find, so it logs which one it got.
         */
        /* PINNED TO CORE 1, and docs/esp32.md is why: "anything that blocks
         * for milliseconds at a time must be pinned to core 1". A panel
         * flush is exactly that -- the Heltec V3's is 8,192 pixel writes
         * and a 1 KB I2C transfer per frame -- and a bare xTaskCreate
         * leaves the task with NO affinity, which is not the same as core
         * 1: it lands beside the BLE controller and the WiFi task on core
         * 0. On the Heltec that showed up as a station that answered HTTP
         * at 94 bytes a second and then failed to answer ping at all,
         * which the same page warns reads as a wedged server and is not
         * one. The T-Dongle and the M5Stack were lucky, not right. */
        /* Priority 1: below idx (3) and the index writer (2), which share
         * this core. Flash erase yields every 20 ms, and at 4 the UI took
         * the core back each time -- with the radar sweep repainting at
         * 100 Hz, one FAT sync on a T-Deck took 1.6-3.4 s and the archive
         * dropped most of what the station heard (X3HW9U, same traffic, UI
         * at 4 then 1: 621 then 141 records turned away by the writer, 68
         * then 195 stored). The screen waits for the card; nothing the card
         * serves waits for the screen. */
        static StaticTask_t ui_tcb;
        if (s_ui_stack) {
            /* On the stack claimed at boot (s_ui_stack): the fallbacks
             * below are for a boot where even that claim failed. */
            if (!xTaskCreateStaticPinnedToCore(ui_task, "ui", XPRS_STACK_UI,
                                               NULL, 1, s_ui_stack, &ui_tcb,
                                               XPRS_WORK_CORE))
                ESP_LOGE(TAG, "UI task failed to start");
        } else if (xTaskCreatePinnedToCore(ui_task, "ui", XPRS_STACK_UI, NULL,
                                           1, NULL, XPRS_WORK_CORE) != pdPASS) {
            if (xTaskCreatePinnedToCore(ui_task, "ui", 6144, NULL, 1, NULL,
                                        XPRS_WORK_CORE) != pdPASS)
                ESP_LOGE(TAG, "UI task failed to start");
            else
                ESP_LOGW(TAG, "UI task on a 6 KB stack: no room for 8 "
                              "(largest block %u)",
                         (unsigned)heap_caps_get_largest_free_block(
                             MALLOC_CAP_INTERNAL));
        }
    } else {
        /* Headless, the UI task still has work that is not drawing: the
         * serial console (the `cfg` lines, the only way in with a cable),
         * the board's buttons and the battery. So it runs, without the
         * render, and on a smaller stack: what needed 8 KB was LVGL. The
         * stack was claimed at boot (s_console_stack) while the heap was
         * whole -- on the xwifi boards the radios leave no contiguous 4 KB
         * by this line, and a cable console that cannot start is a board
         * that cannot be configured at all. */
        static StaticTask_t ui_tcb;
        if (!s_console_stack ||
            !xTaskCreateStaticPinnedToCore(ui_task, "ui", XPRS_STACK_UI_HEADLESS,
                                           NULL, 4, s_console_stack, &ui_tcb,
                                           XPRS_WORK_CORE))
            ESP_LOGE(TAG, "console task failed to start: no serial console");
    }

    /* The station's LAN face: AFTER the screen, but no longer INSIDE it.
     *
     * The order is not a preference, it is the heap. The draw buffer is
     * 19 KB in ONE piece and the HTTP server's needs are smaller and
     * divisible, so the screen asks first -- docs/esp32.md's rule that the
     * big claim goes early, while the heap is still whole. Starting the
     * API first was tried and the panel went dark with 13 KB left.
     *
     * What DID have to change is the nesting: this used to sit inside the
     * display's `if`, so a board whose panel failed answered nothing on the
     * network either -- no API, no chat page, and no way to ask it what was
     * wrong except the serial port. A station with no screen is still a
     * station. */
    {
        /* The API (spec/API-HTTP.md): always on when the network is. The
         * config share joins the same server so its toggle opens and closes
         * doors, not servers. */
        /* The server itself was started right after wifi_up() -- see the
         * note there. What is left here is everything that only needs its
         * handle, and which is cheap. */
        /* The walk-up hotspot rides the same server. With a STA up the AP
         * shares its channel (one radio), so ESP-NOW is untouched; alone it
         * sits on the ESP-NOW fallback channel. */
        /* The chat page answers on the LAN side whether or not the AP is
         * up -- easier to test, and a station without the hotspot is still
         * a chat server for its network. */
        if (xprs_api_httpd()) xprs_hotspot_serve_page(xprs_api_httpd());
        if (xcfg_get_bool("ap_on", true) && xprs_api_httpd()) {
            char ssid[33];
            hotspot_name(ssid, sizeof ssid);
            if (xprs_hotspot_start(ssid, xprs_api_httpd()) == ESP_OK)
                xprslan_set_extra_bcast(xprs_hotspot_bcast(), xprs_hotspot_ip());
            heap_mark("after hotspot");
        }
        xcfg_share_set_log("/idx/log/cur.txt", "/idx/log/prev.txt");
        if (xcfg_get_bool("share_on", false) &&
            xcfg_get_bool("wifi_on", true))
            xcfg_share_start();
    }

    /* Everything has had its chance now. Name whatever did not take it,
     * and complain if this board came up with less room than the tables
     * in docs/esp32.md record for it. WiFi may still be associating, so
     * the address is not judged here -- the heartbeat picks it up. */
    /* Last, because it needs the radios it is allowed to switch off, and it
     * sets the CPU's frequency-scaling policy for everything that follows.
     * A board with no battery_mv never feeds the gauge, so the state stays
     * UNKNOWN, nothing is ever "discharging", and the policy is inert. */
    if (s_board->battery_mv) xpwr_policy_init(&k_pwr_hooks);

    xh_set(XH_HTTP, xprs_api_httpd() != NULL);
    xh_set(XH_LAN, xprslan_is_active());
    xh_set(XH_NOW, xprsnow_is_active() || !xcfg_get_bool("espnow_on", XPRS_ESPNOW_DEFAULT_ON));
    xh_set(XH_INDEX, s_index != NULL || s_idx_none ||
               !xcfg_get_bool("index_on", true));
    xh_heap_floor(heap_floor());
    if (s_idx_task) vTaskPrioritySet(s_idx_task, 3);
    heap_mark("after boot");
}
