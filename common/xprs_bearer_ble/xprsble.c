/* XPRS over BLE5 extended advertising — see xprsble.h and docs/ble5.md.
 *
 * The radio and nothing else: no queue, no dedup, no relay policy. Those are
 * the caller's, the same division xprs_bearer_now keeps with
 * xprs_bearer. What lives here is the controller, the host, one
 * extended-advertising instance and one extended scan.
 *
 * Lifted from the T-Dongle's main.c, which is where this ran first and where it
 * was proved; the dongle keeps its own copy until it is migrated separately.
 */

#include "xprsble.h"

#if !CONFIG_BT_ENABLED
/*
 * NO BLUETOOTH ON THIS BOARD -- the whole bearer compiles to nothing.
 *
 * xprs_app already treats BLE as optional at RUNTIME: xprs_app.h's board
 * descriptor carries `bool ble`, and "leaving the flag false is how that is
 * said, and the M5Stack says it". But the include and the REQUIRES are
 * unconditional, and with CONFIG_BT_ENABLED=n ESP-IDF's `bt` component
 * registers with an EMPTY include_dirs -- so neither nimble/nimble_port.h nor
 * esp_bt.h resolves and the build dies before reaching any runtime flag.
 *
 * The guard belongs here rather than in every caller because xprsble.h pulls in
 * only <stdint.h>, <stdbool.h> and "esp_err.h", so it is safe to include
 * anywhere. Callers need no #ifdef: xprsble_is_active() answering false is
 * already the "this board cannot carry this bearer" path they all take.
 *
 * The M5Stack is not merely unconfigured, it is incapable: the original ESP32
 * defines SOC_BLE_SUPPORTED but not SOC_BLE_50_SUPPORTED, so it has only legacy
 * 31-byte advertising, and an XPRS frame does not fit in 31 bytes.
 */
esp_err_t xprsble_start(const char *callsign)
{
    (void)callsign;
    return ESP_ERR_NOT_SUPPORTED;
}

bool xprsble_is_active(void) { return false; }
void xprsble_set_rx_cb(xprsble_rx_cb_t cb) { (void)cb; }
void xprsble_scan_duty(bool low) { (void)low; }
bool xprsble_step_back(bool back) { (void)back; return true; }

bool xprsble_send(const char *wire, int len)
{
    (void)wire; (void)len;
    return false;
}

bool xprsble_send_sub(const uint8_t *payload, int len, uint8_t subtype)
{
    (void)payload; (void)len; (void)subtype;
    return false;
}

void xprsble_digipeat(const char *wire, int len) { (void)wire; (void)len; }
void xprsble_echo(const char *wire, int len) { (void)wire; (void)len; }
uint32_t xprsble_idle_ms(uint32_t now_ms) { (void)now_ms; return 0xFFFFFFFFu; }

void xprsble_offer(const char *wire, int len) { (void)wire; (void)len; }

uint32_t xprsble_scan_results(void) { return 0; }
uint32_t xprsble_ad_dropped(void) { return 0; }
uint32_t xprsble_chained(void) { return 0; }
uint32_t xprsble_chain_lost(void) { return 0; }

/* -1 is what the live implementation returns before the first frame is heard:
 * "nothing to report", not "silent for zero seconds". */
int xprsble_silent_for(void) { return -1; }

#else  /* CONFIG_BT_ENABLED */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_random.h"

#include "freertos/semphr.h"

#include "xprsbearer.h"
#include "xprs_psram.h"   /* xprs_big_calloc: the bearer state off the .bss */

#if CONFIG_XPRSBLE_BACKEND_TINYNIMBLE
/* Same radio, ~21 KB less flash and ~22 KB less heap, because the NimBLE host
 * is not linked at all -- see common/tinynimble/README.md for the measured A/B
 * and the two-way interop against NimBLE on the air. */
#include "tinynimble.h"
#else
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "nimble/ble.h"
#include "nimble/hci_common.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/util/util.h"
#endif

/* The receive task's stack. 8 KB by default; a board may size it from the
 * task report (-DXPRS_STACK_BLERX in its build_flags): the T-Dongle measured
 * 3,924 bytes unused of 8,192 at -Os with a neighbour in range, and runs
 * it at 6 KB. */
#ifndef XPRS_STACK_BLERX
#define XPRS_STACK_BLERX 8192
#endif


static const char *TAG = "xprsble";

/* docs/ble5.md §2: company 0xFFFF, marker 0x3E, then the subtype. */
#define COMPANY_LO 0xFF
#define COMPANY_HI 0xFF
#define MARKER     0x3E

static char            s_call[16];
static uint8_t         s_own_addr_type;
static volatile bool   s_ble_up;          /* host synced: instance 0 is drivable */
static bool            s_adv_configured;  /* instance 0 params set once, then kept */
static xprsble_rx_cb_t s_rx_cb;

static uint32_t s_scan_results;
static int64_t  s_last_disc_us = -1;

/* ── Receive ─────────────────────────────────────────────────────────────── */

/*
 * THE RECEIVE PATH RUNS ON A BORROWED TASK, SO IT HANDS OFF IMMEDIATELY.
 *
 * Under tinynimble the scan callback is the VHCI callback, which the BT
 * controller calls on ITS OWN task. Under NimBLE it is the host task. Neither
 * stack is ours and neither is sized for what a caller may do.
 *
 * This was not a theoretical worry, it was a reboot loop. `xprs_app`'s
 * callback verifies signatures, and one secp256k1 `mbedtls_ecp_muladd` deep in
 * `xprssig_verify` is several kilobytes of frames:
 *
 *   vhci_recv -> tn_hci_feed_evt -> handle_ad -> on_ble -> identity_heard
 *             -> xprsid_verify -> xprssig_verify -> mbedtls_ecp_muladd
 *   ***ERROR*** A stack overflow in task btController has been detected.
 *
 * Nine boots in twenty-six seconds, and only once a SECOND station started
 * airing signed identity beacons over BLE -- with one deck on the bench there
 * was nothing to verify and the bug was invisible. NimBLE hid it too: its host
 * task has 5,120 bytes to lose, the controller task does not.
 *
 * So the radio callback now does the one thing it is allowed to do -- copy the
 * bytes and post them -- and xb_rx_task, whose stack we own and size, runs the
 * walk and the caller's callback.
 */

/* 254 is the most an extended AD can carry, and the depth is deliberately
 * short: BLE beacons repeat (scan dedup is off on purpose, see tn_scan_cfg),
 * so a burst that does not fit is better dropped than queued into staleness. */
typedef struct {
    uint8_t  data[254];
    uint8_t  len;
    int8_t   rssi;
} ad_item_t;

#define AD_Q_DEPTH 6

static QueueHandle_t s_ad_q;
static uint32_t      s_ad_dropped;

/* ── §13.1: this bearer relays ──────────────────────────────────────────
 *
 * BLE was the one bearer this station heard and never repeated. It could be
 * gatewayed onto LAN, LoRa and ESP-NOW, so a Bluetooth-only phone was
 * reachable from the wired world -- but two such phones out of each other's
 * range could not reach one another, however many stations sat between them.
 * That is a digipeater's job and §13.1 gives it to every relay: "repeats a
 * packet on the medium it heard it, within the hop budget, appending itself
 * to via:".
 *
 * The engine is the shared one, so the jitter, the cancel-on-hear, the dedup
 * rings and the via:/hop-budget decision are the same code the other three
 * bearers run. What is NOT routed through it is delivery to the application:
 * handle_ad still calls s_rx_cb for every advert, with its RSSI, so the
 * station's neighbour freshness and hears: gossip see what they always saw.
 * xb_on_wire is called alongside it purely to keep the rings and the cancel
 * honest -- with neither callback registered it does nothing else.
 */
/* Was a 3.4 KB static; xprs_big_calloc'd in ble_relay_start so the .bss
 * stays under the RF-bank ceiling on the xwifi boards (xb_* NULL-safe). */
static xb_t *s_xb;
static SemaphoreHandle_t s_tx_mutex;

static bool bl_air(void *ctx, const char *wire, int len)
{
    (void)ctx;
    if (len > XPRSBLE_WIRE_MAX) {
        /* An XPRS packet runs to 250 bytes and an advert holds 248, so a wire
         * that was already near the limit no longer fits once via: names us.
         * Said out loud: a relay that silently drops the longest packets is a
         * bearer that works for every test message and fails for real mail. */
        ESP_LOGW(TAG, "relay of %dB does not fit an advert (%d) -- not aired",
                 len, XPRSBLE_WIRE_MAX);
        return false;
    }
    /* The tail, because via: sits at the end of a wire. A digipeater whose
     * repeats cannot be seen is indistinguishable from one that never
     * repeats -- which is exactly how the offer/heard-ring bug survived. */
    ESP_LOGI(TAG, "digipeat %dB ...%s", len,
             wire + (len > 60 ? len - 60 : 0));
    return xprsble_send(wire, len);
}

static uint32_t bl_now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static uint32_t bl_random(void) { return esp_random(); }

static const xb_ops_t k_ble_ops = {
    .air     = bl_air,
    .now_ms  = bl_now_ms,
    .random  = bl_random,
    .name    = "ble",
};

/* Called by both backends' xprsble_start(), once s_call is set. The mutex is
 * created here rather than lazily because the first two callers race
 * otherwise: the status task's beacon and the tick task's first re-air. */
static void ble_relay_start(void)
{
    if (!s_tx_mutex) s_tx_mutex = xSemaphoreCreateMutex();
    if (!s_xb) s_xb = xprs_big_calloc(1, sizeof *s_xb);
    if (!s_xb) { ESP_LOGE(TAG, "bearer state: no memory"); return; }
    xb_init(s_xb, &k_ble_ops, s_call);
    xb_register_ticked(s_xb);
}

static void handle_ad(const uint8_t *p, int n, int rssi);

/* Called on the controller's / host's task: copy, post, return. */
static void queue_ad(const uint8_t *p, int n, int rssi)
{
    if (n <= 0) return;
    if (n > (int)sizeof ((ad_item_t *)0)->data) n = (int)sizeof ((ad_item_t *)0)->data;
    if (!s_ad_q) { handle_ad(p, n, rssi); return; }   /* task not up yet */

    ad_item_t it;
    memcpy(it.data, p, (size_t)n);
    it.len  = (uint8_t)n;
    it.rssi = (int8_t)(rssi < -128 ? -128 : (rssi > 127 ? 127 : rssi));
    /* Never block: blocking here stalls the radio. */
    if (xQueueSend(s_ad_q, &it, 0) != pdTRUE) {
        /* Rate-limited, because the whole point is not to spend time here. */
        if ((++s_ad_dropped % 200) == 1)
            ESP_LOGW(TAG, "receive queue full, %u ADs dropped so far",
                     (unsigned)s_ad_dropped);
    }
}

static void xb_rx_task(void *arg)
{
    (void)arg;
    ad_item_t it;
    for (;;)
        if (xQueueReceive(s_ad_q, &it, portMAX_DELAY) == pdTRUE)
            handle_ad(it.data, it.len, it.rssi);
}

/* 8192, and every byte of the rise is earned.
 *
 * 6144 covered a callback that verifies secp256k1 signatures -- that is what
 * overflowed the controller's stack and why this task exists at all. It no
 * longer covers what the callback grew into: seen_note() now parses a
 * neighbour's `hears:` into a 208-byte buffer and a 25-pointer list (10.6.3
 * says about twenty-five callsigns fit a packet), and those are live ON THE
 * SAME FRAME while the verify runs underneath them.
 *
 * The failure is silent and total, which is what makes it worth this comment:
 * the task dies, nothing else does, and the station goes on beaconing,
 * gatewaying LAN and looking healthy while it has gone completely deaf to
 * Bluetooth. Caught on the bench as "zero BLE receptions" with the radio
 * demonstrably still transmitting -- see docs/esp32.md on stack sizing. */
static esp_err_t rx_task_start(void)
{
    if (s_ad_q) return ESP_OK;
    s_ad_q = xQueueCreate(AD_Q_DEPTH, sizeof(ad_item_t));
    if (!s_ad_q) return ESP_ERR_NO_MEM;
    if (xTaskCreate(xb_rx_task, "xprsble_rx", XPRS_STACK_BLERX, NULL, 5, NULL) != pdPASS) {
        vQueueDelete(s_ad_q);
        s_ad_q = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/*
 * The AD walk, shared by both backends because the wire is the same wire --
 * proven on air, a NimBLE deck and a tinynimble deck hearing each other in
 * both directions (common/tinynimble/README.md).
 *
 * Runs on xb_rx_task, never on the radio's task -- see queue_ad above.
 */
static void handle_ad(const uint8_t *p, int n, int rssi)
{
    /* Counted BEFORE any filtering: "the radio hears nothing" and "the radio
     * hears and none of it is ours" are different faults with different causes,
     * and they are indistinguishable without this. */
    s_scan_results++;
    s_last_disc_us = esp_timer_get_time();

    for (int i = 0; i + 2 <= n;) {
        int adlen = p[i];
        if (adlen == 0 || i + 1 + adlen > n) break;
        if (p[i + 1] == 0xFF && adlen >= 1 + 2) {
            const uint8_t *m = &p[i + 2];
            int mlen = adlen - 1;
            if (mlen >= 4 && m[0] == COMPANY_LO && m[1] == COMPANY_HI &&
                m[2] == MARKER) {
                /* The rings, the peer table and §13.2.1's cancel. No callback
                 * is registered on s_xb, so this hands nothing on -- delivery
                 * is the line below, unchanged, because it carries the RSSI
                 * the engine's rx_cb would drop and the station's hears:
                 * freshness is built from every hearing, not every new one. */
                if (m[3] == XPRSBLE_SUB_XPRS)
                    xb_on_wire(s_xb, (const char *)&m[4], mlen - 4, 0, rssi);
                if (s_rx_cb) s_rx_cb(m[3], &m[4], mlen - 4, rssi);
            }
        }
        i += 1 + adlen;
    }
}

#if CONFIG_XPRSBLE_BACKEND_TINYNIMBLE

static void tn_report(const tn_adv_report_t *r, void *ctx)
{
    (void)ctx;
    queue_ad(r->data, r->data_len, r->rssi);
}

#else

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type != BLE_GAP_EVENT_EXT_DISC) return 0;
    struct ble_gap_ext_disc_desc *d = &event->ext_disc;
    queue_ad(d->data, d->length_data, d->rssi);
    return 0;
}

#endif

/* ── Transmit ────────────────────────────────────────────────────────────── */

static int build_ad(uint8_t subtype, const uint8_t *payload, int len,
                    uint8_t *out)
{
    int n = 0;
    out[n++] = 0;            /* AD length placeholder */
    out[n++] = 0xFF;         /* manufacturer specific data */
    out[n++] = COMPANY_LO;
    out[n++] = COMPANY_HI;
    out[n++] = MARKER;
    out[n++] = subtype;
    if (n + len > 254) return 0;             /* one AD max 254 bytes */
    memcpy(out + n, payload, len); n += len;
    out[0] = (uint8_t)(n - 1);
    return n;
}

/*
 * How hard we listen, and why it is a switch.
 *
 * The scan ran at a 50 ms window inside a 60 ms interval -- the radio
 * receiving 83% of every second, forever, on a board that also holds WiFi
 * awake and an SX1262 in continuous RX. On mains that is the right trade:
 * discovery latency is the product, and a station that finds a phone slowly
 * is a worse station. On a battery it is most of an hour.
 *
 * XPRS beacons REPEAT -- a neighbour that is missed at 12.5 ms is caught on
 * one of its next adverts -- so the low window costs latency and not
 * neighbours. That is the trade this switch makes, and it is only ever made
 * while the cell is actually discharging.
 */
#define BLE_SCAN_ITVL       0x0060   /* 60 ms, both duties */
#define BLE_SCAN_WIN_MAINS  0x0050   /* 50 ms in 60: 83% */
#define BLE_SCAN_WIN_BATT   0x0014   /* 12.5 ms in 60: 21% */

static bool s_scan_low;              /* the battery duty is engaged */
static bool s_scanning;
static bool s_scan_paused;           /* WiFi is serving somebody: no scan */

static uint16_t scan_window(void)
{
    return s_scan_low ? BLE_SCAN_WIN_BATT : BLE_SCAN_WIN_MAINS;
}

#if CONFIG_XPRSBLE_BACKEND_TINYNIMBLE

static void stop_scan(void)
{
    if (s_scanning) { tn_scan_stop(); s_scanning = false; }
}

static void start_scan(void)
{
    tn_scan_cfg_t scan = {
        .own_addr_type = 0x01, .passive = 1,
        .itvl = BLE_SCAN_ITVL, .window = scan_window(), .phy = TN_PHY_1M,
    };
    esp_err_t err = tn_scan_start(&scan, tn_report, NULL);
    if (err != ESP_OK) ESP_LOGE(TAG, "scan: %s", esp_err_to_name(err));
    else { s_scanning = true;
           ESP_LOGI(TAG, "extended scanning… window %u/%u",
                    (unsigned)scan_window(), (unsigned)BLE_SCAN_ITVL); }
}

/* tn_adv_set_data does stop -> set -> start itself, and does NOT recreate the
 * set. Recreating it is what makes the controller hand out a fresh random
 * address, and that churn fills peers' address books with several entries for
 * one station (docs/ble5.md §1). */
/* The advert on the air, kept so a radio started again (xprsble_step_back)
 * says the same thing at once instead of nothing until the next beacon. */
static uint8_t s_last_ad[TN_ADV_DATA_MAX];
static int     s_last_ad_n;

static bool air_raw_ad(const uint8_t *ad, int n)
{
    if (n > 0 && n <= (int)sizeof s_last_ad) { memcpy(s_last_ad, ad, (size_t)n); s_last_ad_n = n; }
    if (!s_ble_up) return false;
    esp_err_t err = tn_adv_set_data(ad, (size_t)n);
    if (err != ESP_OK) ESP_LOGE(TAG, "adv: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

#else   /* NimBLE */

static void stop_scan(void)
{
    if (s_scanning) { ble_gap_disc_cancel(); s_scanning = false; }
}

static void start_scan(void)
{
    struct ble_gap_ext_disc_params uncoded = {
        .itvl = BLE_SCAN_ITVL, .window = scan_window(), .passive = 1,
    };
    int rc = ble_gap_ext_disc(s_own_addr_type, 0, 0, 0, 0, 0, &uncoded, NULL,
                              gap_event, NULL);
    if (rc != 0) ESP_LOGE(TAG, "ext_disc rc=%d", rc);
    else { s_scanning = true;
           ESP_LOGI(TAG, "extended scanning… window %u/%u",
                    (unsigned)scan_window(), (unsigned)BLE_SCAN_ITVL); }
}

/*
 * Instance 0, configured on first use then kept. Stopping and recreating an
 * advertising set is what makes the controller hand out a fresh random address,
 * and that address churn is what fills peers' address books with several
 * entries for one station (docs/ble5.md §1).
 */
static bool air_raw_ad(const uint8_t *ad, int n)
{
    if (!s_ble_up) return false;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(ad, n);
    if (!om) { ESP_LOGW(TAG, "mbuf alloc failed"); return false; }
    if (!s_adv_configured) {
        struct ble_gap_ext_adv_params p = {0};
        p.connectable   = 0;
        p.scannable     = 0;
        p.legacy_pdu    = 0;
        p.own_addr_type = s_own_addr_type;
        p.primary_phy   = BLE_HCI_LE_PHY_1M;
        p.secondary_phy = BLE_HCI_LE_PHY_1M;
        p.sid           = 0;
        p.tx_power      = 127;
        p.itvl_min      = 0x100;   /* 160 ms */
        p.itvl_max      = 0x100;
        int rc = ble_gap_ext_adv_configure(0, &p, NULL, gap_event, NULL);
        if (rc != 0) {
            ESP_LOGE(TAG, "ext_adv_configure rc=%d", rc);
            os_mbuf_free_chain(om);
            return false;
        }
        s_adv_configured = true;
    } else {
        ble_gap_ext_adv_stop(0);
    }
    int rc = ble_gap_ext_adv_set_data(0, om);
    if (rc != 0) { ESP_LOGE(TAG, "ext_adv_set_data rc=%d", rc); return false; }
    rc = ble_gap_ext_adv_start(0, 0, 0);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ext_adv_start rc=%d", rc);
        return false;
    }
    return true;
}

#endif  /* backend */

bool xprsble_send_sub(const uint8_t *payload, int len, uint8_t subtype)
{
    if (len <= 0 || len > XPRSBLE_WIRE_MAX) return false;
    uint8_t ad[256];
    int n = build_ad(subtype, payload, len, ad);
    if (n <= 0) return false;
    /* One advertising set, and since §13.1 relaying arrived there are two
     * tasks writing it: the station's own beacons and the re-air queue on the
     * tick task. The lock is here rather than in the bearer's ops so that
     * direct callers -- every beacon in xprs_app -- are covered too. */
    if (s_tx_mutex) xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    bool ok = air_raw_ad(ad, n);
    if (s_tx_mutex) xSemaphoreGive(s_tx_mutex);
    return ok;
}

bool xprsble_send(const char *wire, int len)
{
    if (!wire) return false;
    return xprsble_send_sub((const uint8_t *)wire, len, XPRSBLE_SUB_XPRS);
}

/* ── Bring-up ────────────────────────────────────────────────────────────── */

#if CONFIG_XPRSBLE_BACKEND_TINYNIMBLE

static esp_err_t radio_up(void);

esp_err_t xprsble_start(const char *callsign)
{
    if (callsign) snprintf(s_call, sizeof s_call, "%s", callsign);
    ble_relay_start();

    /* Before the radio, so no report can arrive with nowhere to go. */
    esp_err_t qerr = rx_task_start();
    if (qerr != ESP_OK) {
        ESP_LOGE(TAG, "receive task: %s", esp_err_to_name(qerr));
        return qerr;
    }

    return radio_up();
}

/* The controller, our address, the advertising set and the scan: at start,
 * and again after a step back for WiFi (xprsble_step_back). */
static esp_err_t radio_up(void)
{
    esp_err_t err = tn_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tn_start: %s -- was WiFi started first?",
                 esp_err_to_name(err));
        return err;
    }

    /* One address, kept for the life of the station: see air_raw_ad(). The
     * same after a restart, so a step back does not look like a new station. */
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BT);
    mac[0] |= 0xC0;                       /* static random */
    tn_set_random_addr(mac);
    s_own_addr_type = 0x01;

    tn_adv_cfg_t adv = {
        .handle = 0, .props = 0,          /* not connectable, not scannable */
        .itvl_min = 0x100, .itvl_max = 0x100,      /* 160 ms */
        .chan_map = 0x07, .own_addr_type = 0x01,
        .tx_power = 127,
        .primary_phy = TN_PHY_1M, .secondary_phy = TN_PHY_1M,
        .sid = 0,
    };
    err = tn_adv_configure(&adv);
    if (err != ESP_OK) { tn_stop(); return err; }
    s_adv_configured = true;

    /* No host task and no sync callback to wait for: the controller is up when
     * tn_start() returns, so there is no window in which the radio looks ready
     * and is not. */
    s_ble_up = true;
    if (!s_scan_paused) start_scan();
    ESP_LOGI(TAG, "BLE5 up as %s (tinynimble)", s_call[0] ? s_call : "(no callsign)");
    return ESP_OK;
}

#else   /* NimBLE */

static void on_sync(void)
{
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (!s_scan_paused) start_scan();
    s_ble_up = true;
    ESP_LOGI(TAG, "BLE5 up as %s", s_call[0] ? s_call : "(no callsign)");
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "nimble reset, reason=%d", reason);
    s_ble_up = false;
    s_adv_configured = false;
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t xprsble_start(const char *callsign)
{
    if (callsign) snprintf(s_call, sizeof s_call, "%s", callsign);
    ble_relay_start();

    /* The host task has more room than the controller's, but it is still not
     * ours to spend on secp256k1 -- both backends hand off. */
    esp_err_t qerr = rx_task_start();
    if (qerr != ESP_OK) {
        ESP_LOGE(TAG, "receive task: %s", esp_err_to_name(qerr));
        return qerr;
    }

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(err));
        return err;
    }
    /* Registered BEFORE the host task starts. Doing it after is a race that
     * always loses: sync can fire before the callback is in place, and then
     * nothing ever brings the radio up while every counter looks healthy. */
    ble_hs_cfg.sync_cb  = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}

#endif  /* backend */

void xprsble_digipeat(const char *wire, int len)
{
    xb_digipeat(s_xb, wire, len);
}

void xprsble_offer(const char *wire, int len)
{
    xb_offer(s_xb, wire, len);
}

void xprsble_echo(const char *wire, int len)
{
    xb_echo(s_xb, wire, len);
}

uint32_t xprsble_idle_ms(uint32_t now_ms)
{
    return xb_idle_ms(s_xb, now_ms);
}

bool xprsble_is_active(void) { return s_ble_up; }

/*
 * Retune the scan without recreating the advertising set.
 *
 * Only the SCAN is stopped and restarted. The advertising instance is left
 * strictly alone, because stopping and recreating one is what makes the
 * controller hand out a fresh random address, and that churn fills every
 * peer's address book with several entries for one station (docs/ble5.md
 * section 1). A power saving that makes this board look like four boards
 * would not be a saving.
 */
void xprsble_scan_duty(bool low)
{
    if (low == s_scan_low) return;
    s_scan_low = low;
    if (!s_ble_up || s_scan_paused) return;   /* it will start at the new window */
    stop_scan();
    start_scan();
}

/*
 * Bluetooth steps back while WiFi serves somebody, and comes back after.
 *
 * On a C3 the controller holds about 34 KB of a heap that idles near 20 KB
 * free with it, and a visitor's WiFi traffic needs more than that: frames
 * waiting for air sit in the WiFi driver and lwIP, the driver can no longer
 * allocate a receive buffer, and the station goes deaf for minutes. Pausing
 * the scan alone did not help (docs/esp32.md, 2026-11-11). So, with the
 * tinynimble backend, the controller is taken down and its memory goes back
 * to WiFi; it comes up again with the same address and the same advert.
 * Bluetooth is how nearby stations sync, so this lasts only while WiFi is
 * in use. Returns false when the radio could not be brought back (the
 * caller tries again later). With NimBLE only the scan pauses.
 */
static bool s_stepped_back;
#ifndef XPRSBLE_RESTART_BLOCK
/* Measured on a C3 (2026-11-11): the controller came back with a largest
 * free block of 9.2 and 11.8 KB; an unguarded restart once asserted. */
#define XPRSBLE_RESTART_BLOCK (9u * 1024u)
#endif
/* And free memory in all. The block alone was not enough (X3VGAZ,
 * 2026-11-14): the controller took its 9 KB, then failed a 272 B allocation
 * with 1.5 KB left in pieces and asserted. Restarts that lived left 4-26 KB
 * free; the controller takes about 28 KB (measured: 41,888 B free before,
 * 13,912 after). This keeps 8 KB beyond it. */
#ifndef XPRSBLE_RESTART_FREE
#define XPRSBLE_RESTART_FREE (36u * 1024u)
#endif

/* The block the controller's init needs, held while Bluetooth is stepped
 * back. WiFi's traffic cuts what the controller gave back into pieces: a C3
 * had 49 KB free and its largest block 8 bytes short of the 9216 the init
 * wants, every half minute for four minutes, and Bluetooth never came back
 * (2026-12-19). Taken from what the controller just freed, so WiFi still
 * gains 19 of its 28 KB. */
static void *s_restart_hold;

bool xprsble_step_back(bool back)
{
    if (back == s_stepped_back) return true;
    /* Bluetooth that is not running (ble_on no, or not started yet) is not
     * stepped back, so coming back never starts it. */
    if (back && !s_ble_up) return true;
#if CONFIG_XPRSBLE_BACKEND_TINYNIMBLE
    if (back) {
        s_scan_paused = true;
        stop_scan();
        s_ble_up = false;
        s_adv_configured = false;
        tn_stop();
        if (!s_restart_hold)
            s_restart_hold = heap_caps_malloc(XPRSBLE_RESTART_BLOCK, MALLOC_CAP_INTERNAL);
        s_stepped_back = true;
        ESP_LOGI(TAG, "stepped back for WiFi: controller down, %u B free",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return true;
    }
    /* The controller's init asserts in ROM when its allocation fails (seen:
     * "BLE_INIT: Malloc failed", then a watchdog reset) instead of returning
     * an error, so it is only tried with a block to spare. Free memory that
     * WiFi has cut into pieces does not count. */
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (s_restart_hold) {               /* the block is in hand */
        largest = XPRSBLE_RESTART_BLOCK;
        before += XPRSBLE_RESTART_BLOCK;
    }
    if (largest < XPRSBLE_RESTART_BLOCK || before < XPRSBLE_RESTART_FREE) {
        ESP_LOGW(TAG, "not back yet: %u B free, largest block %u; the controller wants %u and %u",
                 (unsigned)before, (unsigned)largest,
                 (unsigned)XPRSBLE_RESTART_FREE, (unsigned)XPRSBLE_RESTART_BLOCK);
        return false;
    }
    s_scan_paused = false;
    free(s_restart_hold);               /* handed to the controller's init */
    s_restart_hold = NULL;
    if (radio_up() != ESP_OK) {
        s_scan_paused = true;
        s_restart_hold = heap_caps_malloc(XPRSBLE_RESTART_BLOCK, MALLOC_CAP_INTERNAL);
        return false;
    }
    if (s_last_ad_n) air_raw_ad(s_last_ad, s_last_ad_n);
    s_stepped_back = false;
    ESP_LOGI(TAG, "back after WiFi: controller up, %u B free (was %u, largest block %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)before,
             (unsigned)largest);
    return true;
#else
    s_scan_paused = back;
    s_stepped_back = back;
    if (s_ble_up) { if (back) stop_scan(); else start_scan(); }
    return true;
#endif
}

void xprsble_set_rx_cb(xprsble_rx_cb_t cb) { s_rx_cb = cb; }

uint32_t xprsble_scan_results(void) { return s_scan_results; }

uint32_t xprsble_ad_dropped(void) { return s_ad_dropped; }

#if CONFIG_XPRSBLE_BACKEND_TINYNIMBLE
uint32_t xprsble_chained(void)
{
    tn_reasm_stats_t rs;
    tn_hci_reasm_stats(&rs);
    return rs.chained;
}
uint32_t xprsble_chain_lost(void)
{
    tn_reasm_stats_t rs;
    tn_hci_reasm_stats(&rs);
    return rs.truncated + rs.overflow;
}
#else
uint32_t xprsble_chained(void) { return 0; }
uint32_t xprsble_chain_lost(void) { return 0; }
#endif

int xprsble_silent_for(void)
{
    if (s_last_disc_us < 0) return -1;
    return (int)((esp_timer_get_time() - s_last_disc_us) / 1000000);
}

#endif  /* CONFIG_BT_ENABLED */
