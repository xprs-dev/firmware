/*
 * A Reticulum TCP interface: one socket to one hub, HDLC in both directions.
 *
 * This is what makes the dongle reachable beyond the room it is in. Reticulum
 * hubs speak HDLC-framed packets over TCP on port 4242, and a leaf that opens
 * one socket to one hub gets the whole network's routing for free — it does not
 * have to be a transport node itself, which is the entire reason a device with
 * fifteen kilobytes of heap can take part at all.
 *
 * Deliberately one socket. Several would want a table, a policy for which to
 * send on, and reconnection state per entry; a station that wants redundancy is
 * better served by a hub that has it.
 */

#include "rns.h"
#include "rns_tcp.h"

#include <string.h>
#include <fcntl.h>
#include <sys/select.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include "xprs_core.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

static const char *TAG = "rns_tcp";

/* Reconnect backoff: quick at first because the usual cause is that WiFi came
 * up a moment after we did, then slow, because the usual cause after that is a
 * hub that is down and hammering it helps nobody. */
#define RECONNECT_FAST_MS   2000
#define RECONNECT_SLOW_MS   30000
#define FAST_ATTEMPTS       5
#define CONNECT_TIMEOUT_S   6

/* Several hubs, tried in turn. The list matters: the address that used to be
 * the default here and in the Flutter app — rns.beleth.net — does not answer at
 * all, so a station that only knew that one was never on the network. Measured
 * from a domestic line: wisco 113 ms, birdsnet 225 ms, inertia 285 ms, sydney
 * 287 ms, beleth timed out. */
static char     s_hosts[RNS_TCP_MAX_HUBS][64];
static uint16_t s_ports[RNS_TCP_MAX_HUBS];
static int      s_nhosts;
static int      s_cur;                  /* which one we are on */
static char     s_host[64];             /* the one currently dialled */
static uint16_t s_port;
static volatile int s_sock = -1;
static volatile bool s_running;
static SemaphoreHandle_t s_tx_mtx;
static rns_tcp_rx_cb_t s_rx_cb;
static void *s_rx_ctx;
static void (*s_idle_cb)(void *ctx);
static void *s_idle_ctx;
void rns_tcp_set_idle_cb(void (*cb)(void *ctx), void *ctx)
{
    s_idle_cb = cb;
    s_idle_ctx = ctx;
}


/* Bench diagnostic (c3-heap-diag): the heap at the hub's events. */
static void heap_line(const char *what)
{
    ESP_LOGW(TAG, "heap %s: free=%u min=%u largest=%u", what,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

static rns_hdlc_rx_t s_rx;          /* static: 600-odd bytes, not stack */
static uint32_t s_rx_packets, s_tx_packets, s_connects;

bool rns_tcp_is_up(void) { return s_sock >= 0; }

void rns_tcp_stats(uint32_t *rx, uint32_t *tx, uint32_t *connects, uint32_t *dropped)
{
    if (rx) *rx = s_rx_packets;
    if (tx) *tx = s_tx_packets;
    if (connects) *connects = s_connects;
    if (dropped) *dropped = s_rx.dropped;
}

void rns_tcp_set_rx_cb(rns_tcp_rx_cb_t cb, void *ctx)
{
    s_rx_cb = cb;
    s_rx_ctx = ctx;
}

bool rns_tcp_send(const uint8_t *packet, size_t len)
{
    if (s_sock < 0 || !packet || len == 0) return false;

    /* Framed on the stack: an RNS packet is bounded and this keeps the buffer
     * out of the heap, which is the scarce thing on this board. */
    uint8_t framed[2 * (RNS_MTU + 64) + 2];
    int n = rns_hdlc_frame(packet, len, framed, sizeof framed);
    if (n <= 0) return false;

    xSemaphoreTake(s_tx_mtx, portMAX_DELAY);
    int sock = s_sock;
    bool ok = false;
    if (sock >= 0) {
        int sent = 0;
        while (sent < n) {
            int w = send(sock, framed + sent, (size_t)(n - sent), 0);
            if (w <= 0) break;
            sent += w;
        }
        ok = (sent == n);
        if (ok) s_tx_packets++;
        /* A send that failed is a hub that stopped taking bytes for the
         * whole send timeout, and a frame cut short leaves the stream
         * unreadable for it anyway: the connection is over. Shut down here,
         * the receive loop sees it and dials again. This line used to say
         * "the socket will reconnect" and nothing made it: measured, a
         * station sat on a dead connection for 150 s, a send failing every
         * 11 s, until WiFi itself dropped. */
        else shutdown(sock, SHUT_RDWR);
    }
    xSemaphoreGive(s_tx_mtx);
    if (!ok) ESP_LOGW(TAG, "send failed (errno %d) — the socket will reconnect", errno);
    return ok;
}

static void on_frame(const uint8_t *frame, size_t len, void *ctx)
{
    (void)ctx;
    s_rx_packets++;
    if (s_rx_cb) s_rx_cb(frame, len, s_rx_ctx);
}

/* Move to the next hub. Rotating rather than restarting from the top means a
 * station whose first hub is down does not retry it before every attempt. */
static void next_hub(void)
{
    if (s_nhosts <= 0) return;
    s_cur = (s_cur + 1) % s_nhosts;
    snprintf(s_host, sizeof s_host, "%s", s_hosts[s_cur]);
    s_port = s_ports[s_cur];
}

static int dial(void)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char port[8];
    snprintf(port, sizeof port, "%u", (unsigned)s_port);
    if (getaddrinfo(s_host, port, &hints, &res) != 0 || !res) {
        ESP_LOGW(TAG, "cannot resolve %s", s_host);
        return -1;
    }
    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) { freeaddrinfo(res); return -1; }

    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    /* A connect with an end. lwIP's has none of its own (SO_SNDTIMEO does
     * not bound it), and one begun while the station was still getting its
     * address sat for a minute before it failed: measured on a C3, the first
     * try at 2 s (no network yet), the second begun at 4 s and given up at
     * 65 s, with the address there since 5 s. The station was off its hub
     * for the first minute of every boot. */
    int fl = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, fl | O_NONBLOCK);
    int cr = connect(sock, res->ai_addr, res->ai_addrlen);
    if (cr != 0 && errno == EINPROGRESS) {
        fd_set ws;
        FD_ZERO(&ws);
        FD_SET(sock, &ws);
        struct timeval ct = { .tv_sec = CONNECT_TIMEOUT_S, .tv_usec = 0 };
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        if (select(sock + 1, NULL, &ws, NULL, &ct) == 1 &&
            getsockopt(sock, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) {
            cr = 0;
        } else {
            errno = soerr ? soerr : ETIMEDOUT;
        }
    }
    if (cr != 0) {
        ESP_LOGW(TAG, "connect to %s:%u failed (errno %d)", s_host,
                 (unsigned)s_port, errno);
        close(sock);
        freeaddrinfo(res);
        return -1;
    }
    fcntl(sock, F_SETFL, fl);
    freeaddrinfo(res);

    /* A Reticulum packet is small and latency matters more than packing, so
     * Nagle would only delay announces behind nothing. */
    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* Read with a timeout so the task can notice s_running going false and
     * can be told to re-announce on a fresh connection. */
    tv.tv_sec = 1;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    ESP_LOGI(TAG, "connected to %s:%u", s_host, (unsigned)s_port);
    return sock;
}

static volatile bool s_paused;

void rns_tcp_pause(bool paused)
{
    s_paused = paused;
    ESP_LOGW(TAG, "hub link %s", paused ? "paused" : "resuming");
}

/* The Reticulum hub task's stack, signature checks included. A board
 * overrides it with -DXPRS_STACK_RNS=<bytes> in its build_flags, sized from
 * `cfg tasks` (stack_unused under load) with a quarter left over; every
 * other board keeps this default. */
#ifndef XPRS_STACK_RNS
#define XPRS_STACK_RNS 8192
#endif

static void rns_tcp_task(void *arg)
{
    (void)arg;
    int attempts = 0;
    static uint8_t buf[512];

    while (s_running) {
        /* Stood down. The socket and its two lwip windows are the largest
         * single thing this station can hand back, and a firmware push
         * needs every byte of it -- see xprs_ota.h. */
        if (s_paused) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
        int sock = dial();
        if (sock < 0) {
            attempts++;
            next_hub();          /* try the next one rather than this one again */
            vTaskDelay(pdMS_TO_TICKS(attempts <= FAST_ATTEMPTS ? RECONNECT_FAST_MS
                                                               : RECONNECT_SLOW_MS));
            continue;
        }
        attempts = 0;
        rns_hdlc_rx_init(&s_rx);
        s_sock = sock;
        s_connects++;
        heap_line("hub up");
        if (s_rx_cb) s_rx_cb(NULL, 0, s_rx_ctx);   /* "we are up" — announce now */
        heap_line("hub up, announced");

        while (s_running && !s_paused) {
            int n = recv(sock, buf, sizeof buf, 0);
            if (s_idle_cb && (n > 0 || errno == EAGAIN || errno == EWOULDBLOCK))
                s_idle_cb(s_idle_ctx);
            if (n > 0) {
                rns_hdlc_rx_feed(&s_rx, buf, (size_t)n, on_frame, NULL);
                /* One tick back to the scheduler per read. The frames are
                 * handled inline on this task and a hub with a backlog will
                 * hand over as fast as it can be drained, so without this a
                 * busy uplink is an unbroken run on core 1. Half a kilobyte
                 * per tick is still far more than Reticulum ever sends. */
                vTaskDelay(1);
                continue;
            }
            if (n == 0) { ESP_LOGW(TAG, "hub closed the connection"); break; }
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;  /* just idle */
            ESP_LOGW(TAG, "recv failed (errno %d)", errno);
            break;
        }

        heap_line("hub down");
        xSemaphoreTake(s_tx_mtx, portMAX_DELAY);
        s_sock = -1;
        xSemaphoreGive(s_tx_mtx);
        /* Aborted, not closed: this connection is dead, and a graceful close
         * leaves what it had not sent with lwIP, retransmitted for minutes.
         * On a C3 seven redials held 15 KB that way, the WiFi had no heap to
         * receive the ACKs that would have freed it, and the station was
         * deaf until lwIP gave up. Needs CONFIG_LWIP_SO_LINGER. */
        struct linger lg = { .l_onoff = 1, .l_linger = 0 };
        setsockopt(sock, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
        close(sock);
        if (s_running) vTaskDelay(pdMS_TO_TICKS(RECONNECT_FAST_MS));
    }
    vTaskDelete(NULL);
}

esp_err_t rns_tcp_add_hub(const char *host, uint16_t port)
{
    if (!host || !*host || s_nhosts >= RNS_TCP_MAX_HUBS) return ESP_ERR_INVALID_ARG;
    snprintf(s_hosts[s_nhosts], sizeof s_hosts[0], "%s", host);
    s_ports[s_nhosts] = port ? port : RNS_TCP_DEFAULT_PORT;
    s_nhosts++;
    return ESP_OK;
}

const char *rns_tcp_current_hub(void) { return s_host; }

esp_err_t rns_tcp_start(const char *host, uint16_t port)
{
    if (s_running) return ESP_OK;
    if (host && *host) rns_tcp_add_hub(host, port);
    if (s_nhosts == 0) return ESP_ERR_INVALID_ARG;
    s_cur = 0;
    snprintf(s_host, sizeof s_host, "%s", s_hosts[0]);
    s_port = s_ports[0];
    if (!s_tx_mtx) s_tx_mtx = xSemaphoreCreateMutex();
    if (!s_tx_mtx) return ESP_ERR_NO_MEM;
    s_running = true;
    /* Core 1: core 0 carries the BLE controller, the NimBLE host, WiFi and
     * app_main, and this task blocks in recv() with a socket buffer behind it. */
    /* 8 KB, measured: with 4 KB the first Ed25519 on the rx callback --
     * xprsrns verifying an inbound announce, or signing its hello -- blew
     * the stack the moment a connection came up, and the station
     * crash-looped on every connect. */
    /* Priority 2, BELOW the archiver's 3.
     *
     * docs/esp32.md pins the blocking work to core 1; what it does not say,
     * and what cost two T-Decks a reboot every few minutes, is that the task
     * the watchdog watches must not be the lowest-priority thing on that
     * core. idx runs at 3 and feeds the watchdog; this task ran at 4, so a
     * burst of announces starved idx for ninety seconds and the watchdog
     * did exactly what it is for. Below it, an uplink flood can never be
     * mistaken for a wedged station. */
    if (xTaskCreatePinnedToCore(rns_tcp_task, "rns_tcp", XPRS_STACK_RNS, NULL, 2, NULL,
                                XPRS_WORK_CORE)
        != pdPASS) {
        s_running = false;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "interface starting — %d hub(s), first %s:%u",
             s_nhosts, s_host, (unsigned)s_port);
    return ESP_OK;
}

void rns_tcp_stop(void)
{
    s_running = false;
    int sock = s_sock;
    if (sock >= 0) shutdown(sock, SHUT_RDWR);
}
