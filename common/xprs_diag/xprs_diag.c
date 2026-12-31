/* xprs_diag.c -- see the header. Everything here runs on the task that
 * calls xdiag_pump(), except xdiag_park() (receive task: parse and memcpy)
 * and xdiag_log_line() (whoever logs: a bounded copy under a spinlock). */
#include "xprs_diag.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sdkconfig.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Not under the core-dump guard below: the watchdog capture is independent of
 * it, and hiding the include there would break the build on the first board
 * that ships without coredump-to-flash. */
#include "esp_task_wdt.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
#include "esp_core_dump.h"
#define XD_HAVE_COREDUMP 1
#else
#define XD_HAVE_COREDUMP 0
#endif

#include "xprs.h"
#include "xprs_auth.h"
#include "xprs_health.h"

static const char *TAG = "xdiag";

/* A result frame must fit BLE's 248 bytes on every bearer: one limit, the
 * strictest, so a page built for ESP-NOW is not refused by the advert. */
#define XD_WIRE_CAP   248
#define XD_SIG_BYTES  66          /* " sig:" + 61, measured */

static xdiag_cfg_t s_cfg;
static bool s_ready;        /* lines logged before init belong to the previous boot's evidence */

/* ── Crash facts, read once per boot ───────────────────────────────────── */

static esp_reset_reason_t s_reset;
static bool     s_crash_boot;      /* this boot followed a panic/watchdog */
static bool     s_core_valid;      /* a coredump summary was readable */
static char     s_core_task[16];
static uint32_t s_core_pc;
static uint32_t s_core_bt[16];
static int      s_core_depth;

static const char *reset_word(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "poweron";
    case ESP_RST_EXT:       return "ext";
    case ESP_RST_SW:        return "sw";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "intwdt";
    case ESP_RST_TASK_WDT:  return "taskwdt";
    case ESP_RST_WDT:       return "wdt";
    case ESP_RST_DEEPSLEEP: return "sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unknown";
    }
}

static void read_core_summary(void)
{
#if XD_HAVE_COREDUMP
    /* ~220 bytes: on this stack once, never static. */
    esp_core_dump_summary_t s;
    /* A dump that was cut off (a crash while writing it, a reset in the
     * middle) reads as nonsense lengths, and reading it crashed the board at
     * every start (T-Dongle, 2026-12-31). Checked first, always. */
    if (esp_core_dump_image_check() != ESP_OK) return;
    if (esp_core_dump_get_summary(&s) != ESP_OK) return;
    snprintf(s_core_task, sizeof s_core_task, "%s", s.exc_task);
    s_core_pc = s.exc_pc;
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    s_core_depth = (int)s.exc_bt_info.depth;
    if (s_core_depth > 16) s_core_depth = 16;
    memcpy(s_core_bt, s.exc_bt_info.bt, (size_t)s_core_depth * sizeof s_core_bt[0]);
#else
    /* RISC-V (the C3): the summary carries registers and a raw stack dump,
     * not a walked backtrace. The return address is the one frame that can
     * be named without unwinding, so that is the "backtrace" reported. */
    s_core_bt[0] = s.ex_info.ra;
    s_core_depth = 1;
#endif
    s_core_valid = true;
#endif
}

/* ── Last words: the log's tail, kept where a reboot cannot reach ───────── */

/* RTC slow memory is not cleared by a panic, a watchdog or esp_restart --
 * only by power. Ten lines of a hundred bytes is one kilobyte of an eight
 * kilobyte segment nothing else on these boards uses. The check word is
 * what tells a cold boot's garbage from a warm boot's evidence. */
#define XD_RTC_SLOTS 10
#define XD_RTC_LINE  100
#define XD_RTC_MAGIC 0x58444c57u   /* "XDLW" */

typedef struct {
    uint32_t magic;
    uint32_t w;                     /* lines ever written */
    char     line[XD_RTC_SLOTS][XD_RTC_LINE];
    uint32_t check;
} rtc_words_t;

/* Two generations, both in RTC: this boot writes into one while the words
 * of the boot that crashed stay readable in the other. The obvious version
 * -- freeze the ring into a static copy at startup -- spent a kilobyte of
 * internal DRAM on a duplicate of memory the chip was already holding for
 * free, on the boards docs/esp32.md says have the least of it. RTC slow
 * memory is 8 KB here and nothing else in this firmware uses any of it. */
static RTC_NOINIT_ATTR rtc_words_t s_rtc[2];
static portMUX_TYPE s_rtc_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_gen;                  /* the half this boot writes */
static int s_last_gen = -1;        /* the half the last words are in, if any */
static int s_last_n;
static bool s_last_valid;

static uint32_t rtc_check(const rtc_words_t *r)
{
    return r->magic ^ (r->w * 2654435761u) ^ 0xa5a5a5a5u;
}

/* ── Which task starved the watchdog ────────────────────────────────────
 *
 * The task watchdog's ISR already knows the answer and prints it with
 * ESP_EARLY_LOGE -- which goes straight to the console and does NOT pass
 * through esp_log_set_vprintf, so it misses the log hook, the ring below,
 * /api/log and the flash file alike. A board that dies unattended therefore
 * takes the one fact worth having with it, and the crash record that DOES
 * survive (`exc_task`) names the task that happened to be ON THE CPU, which
 * for a core-1 trigger is almost always the highest-priority task there
 * whether or not it was the one that starved. Two wrong diagnoses were
 * chased on that difference before this was written (docs/esp32.md, "A
 * directive asked for is not a directive taken" is the same shape of trap:
 * the thing that tells you is not the thing you read).
 *
 * So the ISR writes the names into RTC memory of its own, which outlives the
 * reboot, and the next boot reports them beside the core-dump task.
 */
#define XD_TWDT_MAGIC 0x58445457u   /* "XDTW" */
#define XD_TWDT_LEN   48

typedef struct {
    uint32_t magic;
    uint32_t cores;                 /* the cpus_fail bitmask */
    char     who[XD_TWDT_LEN];      /* "ui (CPU 1)", or several */
    uint32_t check;
} rtc_twdt_t;

static RTC_NOINIT_ATTR rtc_twdt_t s_twdt;
static portMUX_TYPE s_twdt_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_twdt_who[XD_TWDT_LEN];   /* what the LAST boot recorded */
static uint32_t s_twdt_cores;
static bool s_twdt_valid;

static uint32_t twdt_check(const rtc_twdt_t *t)
{
    uint32_t h = t->magic ^ (t->cores * 2246822519u) ^ 0x5a5a5a5au;
    /* Over the names too. Without this a half-written `who` surviving a
     * brownout reads as a valid answer, and a wrong name here is worse than
     * none: it is what two wrong diagnoses were built on. */
    for (size_t i = 0; i < XD_TWDT_LEN; i++)
        h = (h * 16777619u) ^ (uint8_t)t->who[i];
    return h;
}

/* Called from the watchdog ISR, once per fragment. The caption comes first
 * and is skipped; everything after it is the names and their cores. No
 * ESP_LOG, no allocation, no stack buffer, and the _ISR spinlock variant --
 * this runs in interrupt context and the header says so in as many words.
 * It is the diagnostic that must not be the thing that crashes the board. */
static int s_twdt_frag;

static void twdt_msg_isr(void *opaque, const char *msg)
{
    (void)opaque;
    if (!msg) return;
    if (s_twdt_frag++ == 0) return;          /* the caption */
    portENTER_CRITICAL_ISR(&s_twdt_mux);
    size_t o = strnlen(s_twdt.who, XD_TWDT_LEN - 1);
    for (const char *c = msg; *c && o < XD_TWDT_LEN - 1; c++) {
        /* IDF hands this over as "\n - <name> (CPU n)" per entry. Turn the
         * newline into the separator and drop the bullet and the padding, so
         * TWO starving tasks read as "ui (CPU 1),idx (CPU 1)" and not as one
         * run-together name. Writing nothing here, as the first version did,
         * made a second name indistinguishable from part of the first. */
        char ch = *c;
        if (ch == '\n' || ch == '\r') {
            if (o > 0 && s_twdt.who[o - 1] != ',') s_twdt.who[o++] = ',';
            continue;
        }
        if (ch == '-' && (o == 0 || s_twdt.who[o - 1] == ',')) continue;
        if (ch == ' ' && (o == 0 || s_twdt.who[o - 1] == ' ' ||
                          s_twdt.who[o - 1] == ',')) continue;
        s_twdt.who[o++] = ch;
    }
    s_twdt.who[o] = 0;
    portEXIT_CRITICAL_ISR(&s_twdt_mux);
}

void esp_task_wdt_isr_user_handler(void)
{
    int cores = 0;
    portENTER_CRITICAL_ISR(&s_twdt_mux);
    s_twdt.magic = XD_TWDT_MAGIC;
    s_twdt.who[0] = 0;
    portEXIT_CRITICAL_ISR(&s_twdt_mux);
    s_twdt_frag = 0;
    esp_task_wdt_print_triggered_tasks(twdt_msg_isr, NULL, &cores);
    portENTER_CRITICAL_ISR(&s_twdt_mux);
    s_twdt.cores = (uint32_t)cores;
    s_twdt.check = twdt_check(&s_twdt);
    portEXIT_CRITICAL_ISR(&s_twdt_mux);
}

/* At boot: lift what the ISR left, then clear it, so a later ordinary reboot
 * does not report a watchdog that fired hours ago. */
static void twdt_read_last(void)
{
    if (s_twdt.magic == XD_TWDT_MAGIC && s_twdt.check == twdt_check(&s_twdt) &&
        s_twdt.who[0]) {
        snprintf(s_twdt_who, sizeof s_twdt_who, "%.*s",
                 (int)(XD_TWDT_LEN - 1), s_twdt.who);
        s_twdt_cores = s_twdt.cores;
        s_twdt_valid = true;
    }
    memset(&s_twdt, 0, sizeof s_twdt);
}

const char *xdiag_twdt_starved(uint32_t *cores)
{
    if (!s_twdt_valid) return NULL;
    if (cores) *cores = s_twdt_cores;
    return s_twdt_who;
}

/* Boards without a log on flash keep a short tail in RAM for cmd:zlog. */
#define XD_TAIL_SLOTS 16
#define XD_TAIL_LINE  112
static char     (*s_tail)[XD_TAIL_LINE];
static uint32_t s_tail_w;

static void rtc_begin(int gen)
{
    portENTER_CRITICAL(&s_rtc_mux);
    memset(&s_rtc[gen], 0, sizeof s_rtc[gen]);
    s_rtc[gen].magic = XD_RTC_MAGIC;
    s_rtc[gen].check = rtc_check(&s_rtc[gen]);
    s_gen = gen;
    portEXIT_CRITICAL(&s_rtc_mux);
}

static bool rtc_valid(const rtc_words_t *r)
{
    return r->magic == XD_RTC_MAGIC && r->check == rtc_check(r) && r->w > 0;
}

/* The i-th line of [gen], newest first. NULL past the end. */
static const char *rtc_line(int gen, int i)
{
    const rtc_words_t *r = &s_rtc[gen];
    int have = r->w < XD_RTC_SLOTS ? (int)r->w : XD_RTC_SLOTS;
    if (gen < 0 || i < 0 || i >= have) return NULL;
    return r->line[(r->w - 1 - (uint32_t)i) % XD_RTC_SLOTS];
}

static void last_words_recover(void)
{
    /* Whichever half the last boot was writing: keep it, write the other. */
    int prev = -1;
    for (int g = 0; g < 2; g++)
        if (rtc_valid(&s_rtc[g]) &&
            (prev < 0 || s_rtc[g].w > s_rtc[prev].w)) prev = g;

    if (prev >= 0 && s_crash_boot) {
        s_last_gen = prev;
        s_last_n = s_rtc[prev].w < XD_RTC_SLOTS ? (int)s_rtc[prev].w : XD_RTC_SLOTS;
        s_last_valid = true;
        /* Into this boot's log too, so the flash copy has them as well. */
        ESP_LOGW(TAG, "last words before the %s, newest first:", reset_word(s_reset));
        for (int i = 0; i < s_last_n; i++)
            ESP_LOGW(TAG, "  %s", rtc_line(prev, i));
    }
    rtc_begin(prev == 0 ? 1 : 0);
}

void xdiag_log_line(const char *line, int n)
{
    if (!s_ready || !line || n <= 0) return;
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
    if (n <= 0) return;

    /* Strip the colour here rather than trusting the caller to. The app
     * strips on the way into ITS ring and hands us the raw line, so the
     * escapes were reaching the air -- and hiding the level letter from
     * the filter below, which is why the first captured crash came back
     * as ten BLE sightings. */
    char buf[XD_TAIL_LINE];
    int o = 0;
    bool esc = false;
    for (int i = 0; i < n && o < (int)sizeof buf - 1; i++) {
        char c = line[i];
        if (esc) { if (isalpha((unsigned char)c)) esc = false; continue; }
        if (c == 0x1b) { esc = true; continue; }
        if (c == '\r') continue;
        buf[o++] = c;
    }
    buf[o] = 0;
    if (o <= 0) return;
    line = buf;
    n = o;

    /* Ten slots fill in a second with INFO on a busy board. The RTC ring
     * keeps warnings and errors -- what a post-mortem is made of -- and
     * the RAM tail keeps everything. */
    bool keep = true;
    {
        const char *sp = memchr(line, ' ', (size_t)n);
        if (sp && sp + 2 < line + n && sp[2] == ' ' &&
            (sp[1] == 'I' || sp[1] == 'D' || sp[1] == 'V')) keep = false;
    }
    int k = n < XD_RTC_LINE - 1 ? n : XD_RTC_LINE - 1;
    portENTER_CRITICAL(&s_rtc_mux);
    if (keep && s_rtc[s_gen].magic == XD_RTC_MAGIC) {
        rtc_words_t *r = &s_rtc[s_gen];
        char *dst = r->line[r->w % XD_RTC_SLOTS];
        memcpy(dst, line, (size_t)k);
        dst[k] = 0;
        r->w++;
        r->check = rtc_check(r);
    }
    if (s_tail) {
        int t = n < XD_TAIL_LINE - 1 ? n : XD_TAIL_LINE - 1;
        char *dst = s_tail[s_tail_w % XD_TAIL_SLOTS];
        memcpy(dst, line, (size_t)t);
        dst[t] = 0;
        s_tail_w++;
    }
    portEXIT_CRITICAL(&s_rtc_mux);
}

bool xdiag_last_words_valid(void) { return s_last_valid; }

/* The hook for boards that have none of their own (the dongle). Same
 * shape as xprs_app's: format small, stamp, strip colour, hand on. */
static vprintf_like_t s_log_orig;

static int log_hook(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int out = s_log_orig ? s_log_orig(fmt, ap) : vprintf(fmt, ap);
    char line[160];
    uint32_t ep = s_cfg.epoch_now ? s_cfg.epoch_now() : 0;
    int n = ep ? snprintf(line, sizeof line, "%lu ", (unsigned long)ep)
               : snprintf(line, sizeof line, "+%lu ",
                          (unsigned long)(esp_timer_get_time() / 1000));
    int m = vsnprintf(line + n, sizeof line - n, fmt, ap2);
    va_end(ap2);
    if (m <= 0) return out;
    n += m;
    if (n >= (int)sizeof line) n = sizeof line - 1;
    /* strip ANSI colour and \r in place */
    int o = 0;
    bool esc = false;
    for (int i = 0; i < n; i++) {
        char c = line[i];
        if (esc) { if (isalpha((unsigned char)c)) esc = false; continue; }
        if (c == 0x1b) { esc = true; continue; }
        if (c == '\r') continue;
        line[o++] = c;
    }
    xdiag_log_line(line, o);
    return out;
}

/* ── Init ───────────────────────────────────────────────────────────────── */

void xdiag_init(const xdiag_cfg_t *cfg)
{
    if (!cfg) return;
    s_cfg = *cfg;
    s_reset = esp_reset_reason();
    s_crash_boot = s_reset == ESP_RST_PANIC || s_reset == ESP_RST_INT_WDT ||
                   s_reset == ESP_RST_TASK_WDT || s_reset == ESP_RST_WDT;
    read_core_summary();
    twdt_read_last();
    last_words_recover();
    if (!s_cfg.log_cur) {
        /* 1.8 KB, internal: the only log this board will ever serve. */
        s_tail = calloc(XD_TAIL_SLOTS, XD_TAIL_LINE);
        if (!s_tail) ESP_LOGW(TAG, "no RAM for the log tail; zlog serves last words only");
    }
    if (s_cfg.hook_log) s_log_orig = esp_log_set_vprintf(log_hook);
    s_ready = true;
    ESP_LOGI(TAG, "over-the-air diagnostics: reset %s%s%s",
             reset_word(s_reset), s_core_valid ? ", crash in " : "",
             s_core_valid ? s_core_task : "");
    /* The distinction that cost two wrong diagnoses: the task that STARVED
     * the watchdog is not the task that was on the CPU when it fired. */
    if (s_twdt_valid)
        ESP_LOGE(TAG, "the task watchdog was starved by: %s (cores %lu)%s%s",
                 s_twdt_who, (unsigned long)s_twdt_cores,
                 s_core_valid ? "; the CPU was in " : "",
                 s_core_valid ? s_core_task : "");
}

/* ── Helpers shared by the frames ───────────────────────────────────────── */

void xdiag_qty_word(uint32_t s, char *out, int cap)
{
    if (s < 3600)              snprintf(out, cap, "%lum", (unsigned long)(s / 60));
    else if (s < 48 * 3600)    snprintf(out, cap, "%luh", (unsigned long)(s / 3600));
    else                       snprintf(out, cap, "%lud", (unsigned long)(s / 86400));
}

static void uptime_word(char *out, int cap)
{
    xdiag_qty_word((uint32_t)(esp_timer_get_time() / 1000000), out, cap);
}

static int ts_now(char *out, int cap)
{
    time_t t = time(NULL);
    if (t < 1700000000) { out[0] = 0; return 0; }
    struct tm tmv;
    gmtime_r(&t, &tmv);
    return (int)strftime(out, cap, "%Y-%m-%d_%H:%M:%S", &tmv);
}

/* "YYYY-MM-DD_hh:mm:ss" -> epoch, 0 when it is not one. UTC, no libc
 * timegm on this target. */
static uint32_t ts_epoch(const char *s)
{
    int Y, M, D, h, m, sec;
    if (!s || sscanf(s, "%4d-%2d-%2d_%2d:%2d:%2d", &Y, &M, &D, &h, &m, &sec) != 6)
        return 0;
    if (M < 1 || M > 12 || D < 1 || D > 31) return 0;
    /* days from civil, Howard Hinnant's arithmetic */
    int y = Y - (M <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097 + doe - 719468;
    return (uint32_t)(days * 86400L + h * 3600 + m * 60 + sec);
}

/* The head every result here starts with, into [p]: [ts] and [cs] are the
 * caller's (the fields point into them). */
static void result_head(xprs_t *p, const char *to, const char *id, int code,
                        char ts[24], char cs[12])
{
    ts_now(ts, 24);
    snprintf(cs, 12, "%d", code);
    xprs_init(p);
    xprs_put(p, "t", "result");
    xprs_put(p, "f", s_cfg.callsign);
    xprs_put(p, "d", to);
    xprs_put(p, "ts", ts);
    xprs_put(p, "r", id);
    xprs_put(p, "code", cs);
    xprs_put(p, "relay", xauth_back(id));   /* back the way it came (11.4) */
}

/* One signed result on the asker's bearer. [fields] are extra key:value
 * pairs; [m] goes last. Whatever does not fit 248 bytes with the signature
 * is cut: whole fields from the tail of [fields], then the tail of m:. */
static void air_result(const char *to, const char *bearer, const char *id,
                       int code, const char *fields, const char *m)
{
    if (!s_cfg.sign || !s_cfg.air || !to || !to[0] || !id || !id[0]) return;
    char w[XPRS_MAX_WIRE + 1], ts[24], cs[12];
    xprs_t p;
    result_head(&p, to, id, code, ts, cs);
    int head = p.n;
    xprs_put_fields(&p, fields);
    int all = p.n;
    int n = xprs_encode(&p, w, sizeof w);
    /* Room for the signature is reserved first. What does not fit is cut
     * at a field boundary and said out loud -- a diagnostic that silently
     * drops its own contents is worse than none. */
    while (p.n > head && (n < 0 || n > XD_WIRE_CAP - XD_SIG_BYTES)) {
        p.n--;
        n = xprs_encode(&p, w, sizeof w);
    }
    if (p.n < all)
        ESP_LOGW(TAG, "result %s trimmed to %d of %d fields", id, p.n - head, all - head);
    if (n <= 0) return;
    if (m && m[0]) {
        int room = XD_WIRE_CAP - XD_SIG_BYTES - n - 3;
        if (room > 0) {
            int ml = (int)strlen(m);
            if (ml > room) ml = room;
            xprs_put_n(&p, "m", m, ml);
            n = xprs_encode(&p, w, sizeof w);
            if (n <= 0) return;
        }
    }
    n = s_cfg.sign(w, n, sizeof w);
    if (n <= 0 || n > XPRS_MAX_WIRE) return;
    s_cfg.air(bearer, w, n);
}

/* ── Metering (31.2) ────────────────────────────────────────────────────
 *
 * Every asker here is an allow-listed owner: xauth_check said so before
 * this is reached. The history meter would file them as strangers -- it
 * classifies by whether a signing key was learned from the air, which an
 * owner known only by npub never is -- and hand them two pages an hour.
 * So the pages are counted here at the KNOWN rate, and also recorded in
 * the history meter, so diagnostics and replays together cannot cost a
 * station more than replays alone were already allowed to.
 */
#define XD_PAGES_PH   6
#define XD_GLOBAL_PH 12
static struct { char call[16]; uint32_t when[XD_PAGES_PH]; } s_asks[4];
static uint32_t s_global[XD_GLOBAL_PH];

static bool page_budget(const char *from, uint32_t now_s)
{
    int g = 0;
    for (int i = 0; i < XD_GLOBAL_PH; i++)
        if (s_global[i] && now_s - s_global[i] < 3600) g++;
    if (g >= XD_GLOBAL_PH) return false;
    for (int a = 0; a < 4; a++) {
        if (strcasecmp(s_asks[a].call, from) != 0) continue;
        int n = 0;
        for (int i = 0; i < XD_PAGES_PH; i++)
            if (s_asks[a].when[i] && now_s - s_asks[a].when[i] < 3600) n++;
        return n < XD_PAGES_PH;
    }
    return true;
}

static void page_record(const char *from, uint32_t now_s)
{
    for (int i = 0; i < XD_GLOBAL_PH; i++)
        if (!s_global[i] || now_s - s_global[i] >= 3600) { s_global[i] = now_s; break; }
    int slot = 0;
    for (int a = 0; a < 4; a++) {
        if (strcasecmp(s_asks[a].call, from) == 0) { slot = a; goto have; }
        if (!s_asks[a].call[0]) slot = a;
    }
    snprintf(s_asks[slot].call, sizeof s_asks[0].call, "%s", from);
    memset(s_asks[slot].when, 0, sizeof s_asks[0].when);
have:
    for (int i = 0; i < XD_PAGES_PH; i++)
        if (!s_asks[slot].when[i] || now_s - s_asks[slot].when[i] >= 3600) {
            s_asks[slot].when[i] = now_s;
            break;
        }
    if (s_cfg.budget_record) s_cfg.budget_record(from, now_s);
}

/* ── The parked ask ─────────────────────────────────────────────────────── */

enum { XD_NONE = 0, XD_DIAG, XD_CORE, XD_LOG,
       /* The owner's station API (docs/station-api.md); XD_ZPAGE is not a
        * command but the paging of their answers. */
       XD_CAPS, XD_NET, XD_STORE, XD_BEARERS, XD_CHAN, XD_RESTART, XD_ZPAGE };

static struct {
    volatile bool pending;
    char wire[XPRS_MAX_WIRE + 1];
    int  len;
    char bearer[8];
    uint32_t heard_ms;      /* when the first copy landed */
} s_ask;

/* How long to let the other copies of one ask arrive before answering.
 * A gateway airs on every bearer it has and they do not land together:
 * LoRa is seconds behind the LAN. Answering the first copy heard means
 * answering on whichever bearer happened to win, and a page that would
 * take eighteen seconds on ESP-NOW takes two minutes on LoRa. Waiting a
 * second and a half costs nothing next to that, and it also collapses the
 * duplicates into one answer instead of one answer each. */
#define XD_SETTLE_MS 1500

static int cmd_code(const char *cmd)
{
    if (strcmp(cmd, "zdiag") == 0) return XD_DIAG;
    if (strcmp(cmd, "zcore") == 0) return XD_CORE;
    if (strcmp(cmd, "zlog") == 0)  return XD_LOG;
    if (strcmp(cmd, "zcaps") == 0) return XD_CAPS;
    if (strcmp(cmd, "znet") == 0)  return XD_NET;
    if (strcmp(cmd, "zstore") == 0) return XD_STORE;
    if (strcmp(cmd, "zbearers") == 0) return XD_BEARERS;
    if (strcmp(cmd, "zchan") == 0) return XD_CHAN;
    if (strcmp(cmd, "zrestart") == 0) return XD_RESTART;
    return XD_NONE;
}

/* Cheapest first: the LAN costs nothing, LoRa costs seconds of a shared band. */
static int bearer_rank(const char *b)
{
    if (!b) return 9;
    if (strcmp(b, "lan") == 0)    return 0;
    if (strcmp(b, "espnow") == 0) return 1;
    if (strcmp(b, "ble") == 0)    return 2;
    return 3;                                             /* lora */
}

static bool addressed_to_us(const xprs_t *p)
{
    char dst[16] = "";
    if (!xprs_get_str(p, "d", dst, sizeof dst) || !dst[0]) return false;
    char *dash = strchr(dst, '-');
    if (dash) *dash = 0;
    char base[16];
    snprintf(base, sizeof base, "%s", s_cfg.callsign ? s_cfg.callsign : "");
    dash = strchr(base, '-');
    if (dash) *dash = 0;
    return strcasecmp(dst, base) == 0;
}

bool xdiag_park(const char *wire, int len, const char *bearer)
{
    if (!wire || len <= 0 || len > XPRS_MAX_WIRE) return false;
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return false;
    return xdiag_park_parsed(&p, wire, len, bearer);
}

bool xdiag_park_parsed(const xprs_t *p, const char *wire, int len,
                       const char *bearer)
{
    if (!p || !wire || len <= 0 || len > XPRS_MAX_WIRE || !s_cfg.callsign) return false;
    char type[16], cmd[16];
    xprs_type(p, type, sizeof type);
    if (strcmp(type, "command") != 0) return false;
    if (!xprs_get_str(p, "cmd", cmd, sizeof cmd) || cmd[0] != 'z') return false;
    if (cmd_code(cmd) == XD_NONE) return false;
    if (!addressed_to_us(p)) return false;
    /* A relayed copy (via:) is acted on like a direct one (XPRS.md 11.4,
     * xauth_check), and answered back the way it came. */
    if (s_ask.pending) {
        /* The same ask again: a gateway airs on everything it has, and a
         * relay's copy differs only in via:, so one command arrives two or
         * three times. Answer on the quickest of them -- a page that could
         * have taken eighteen seconds on ESP-NOW should not take two
         * minutes on LoRa because the LoRa copy happened to land first --
         * and a direct copy over a relayed one, which needs no way back. */
        xprs_t q;
        char a[XPRS_ID_LEN], b[XPRS_ID_LEN];
        if (xprs_parse(s_ask.wire, s_ask.len, &q)) {
            xprs_id(&q, a);
            xprs_id(p, b);
            if (strcmp(a, b) == 0) {
                bool relayed = xprs_get(&q, "via", NULL) != NULL;
                bool direct  = xprs_get(p, "via", NULL) == NULL;
                if (relayed && direct) {
                    memcpy(s_ask.wire, wire, (size_t)len);
                    s_ask.wire[len] = 0;
                    s_ask.len = len;
                    snprintf(s_ask.bearer, sizeof s_ask.bearer, "%s", bearer ? bearer : "lan");
                } else if (relayed != direct &&      /* both direct, or both relayed */
                           bearer_rank(bearer) < bearer_rank(s_ask.bearer)) {
                    snprintf(s_ask.bearer, sizeof s_ask.bearer, "%s", bearer);
                }
            }
        }
        return false;                         /* one in flight, like history */
    }
    memcpy(s_ask.wire, wire, (size_t)len);
    s_ask.wire[len] = 0;
    s_ask.len = len;
    snprintf(s_ask.bearer, sizeof s_ask.bearer, "%s", bearer ? bearer : "lan");
    s_ask.heard_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_ask.pending = true;                     /* published last */
    return true;
}

/* ── Paging ─────────────────────────────────────────────────────────────── */

enum { SRC_FILE = 0, SRC_LAST, SRC_TAIL };

static struct {
    bool     active;
    int      cmd;
    char     from[16];
    char     id[8];
    char     bearer[8];
    int      sent;            /* frames of payload aired so far */
    int      page_max;
    uint32_t spacing_ms;
    uint32_t next_due;
    /* zlog */
    int      src;
    uint32_t since, until;
    char     zq[24];
    /* the station API: where the next page starts in s_zitems */
    int      zpos;
} s_pg;

/* Pacing per bearer (31.4): the history replay's 1.5 s on the fast ones;
 * on LoRa one 250-byte frame is ~400 ms of a 1 % band, so 30 s apart and
 * four to a page keeps a full page near the duty cycle, not through it. */
static void pace_for(const char *bearer, int *page, uint32_t *spacing)
{
    if (strcmp(bearer, "lora") == 0)     { *page = 4;  *spacing = 30000; }
    else if (strcmp(bearer, "ble") == 0) { *page = 6;  *spacing = 1500; }
    else                                 { *page = 12; *spacing = 1500; }
}

/* A log line passes when its stamp is inside the window and it carries
 * the filter. Lines stamped +ms (no clock yet) pass only an unbounded ask. */
static bool line_passes(const char *line, int n)
{
    if (s_pg.zq[0]) {
        char tmp[XD_TAIL_LINE + 1];
        int k = n < (int)sizeof tmp - 1 ? n : (int)sizeof tmp - 1;
        memcpy(tmp, line, (size_t)k);
        tmp[k] = 0;
        if (!strstr(tmp, s_pg.zq)) return false;
    }
    if (!s_pg.since && !s_pg.until) return true;
    if (n <= 0 || !isdigit((unsigned char)line[0])) return false;
    uint32_t ts = (uint32_t)strtoul(line, NULL, 10);
    if (s_pg.since && ts < s_pg.since) return false;
    if (s_pg.until && ts > s_pg.until) return false;
    return true;
}

/* The [skip]-th passing line from the end of one file, newest first. The
 * same backwards block walk /api/log does, minus the HTTP. Returns the
 * line length, 0 when the file ran out; [skip] is decremented per passing
 * line so a second file continues the count. */
static int file_nth_line(const char *path, int *skip, char *out, int cap)
{
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long pos = ftell(f);
    /* 256 + 128 rather than 512 + 200: this walks backwards looking for
     * newlines, and the block only has to be comfortably longer than one
     * log line. docs/esp32.md counts every static on these boards. */
    static char carry[128];
    static char blk[256 + sizeof carry];
    int carry_n = 0, found = 0;
    while (pos > 0 && !found) {
        int n = pos > 256 ? 256 : (int)pos;
        pos -= n;
        if (fseek(f, pos, SEEK_SET) != 0) break;
        if (fread(blk, 1, (size_t)n, f) != (size_t)n) break;
        memcpy(blk + n, carry, (size_t)carry_n);
        int total = n + carry_n;
        int end = total, i = total;
        while (i > 0 && !found) {
            i--;
            if (blk[i] != '\n') continue;
            if (end > i + 1) {
                const char *l = blk + i + 1;
                int ln = end - i - 1;
                if (line_passes(l, ln)) {
                    if (*skip == 0) {
                        found = ln < cap - 1 ? ln : cap - 1;
                        memcpy(out, l, (size_t)found);
                        out[found] = 0;
                    } else (*skip)--;
                }
            }
            end = i;
        }
        if (!found) {
            if (pos == 0 && end > 0 && line_passes(blk, end)) {
                if (*skip == 0) {
                    found = end < cap - 1 ? end : cap - 1;
                    memcpy(out, blk, (size_t)found);
                    out[found] = 0;
                } else (*skip)--;
            } else {
                carry_n = end > (int)sizeof carry ? (int)sizeof carry : end;
                memcpy(carry, blk + end - carry_n, (size_t)carry_n);
            }
        }
    }
    fclose(f);
    return found;
}

/* The next line of the current page, by source. 0 when exhausted. */
static int next_line(char *out, int cap)
{
    int skip = s_pg.sent;
    if (s_pg.src == SRC_LAST) {
        for (int i = 0; i < s_last_n; i++) {
            const char *l = rtc_line(s_last_gen, i);
            if (!l) break;
            int ln = (int)strlen(l);
            if (!line_passes(l, ln)) continue;
            if (skip-- == 0) { snprintf(out, cap, "%s", l); return ln; }
        }
        return 0;
    }
    if (s_pg.src == SRC_TAIL) {
        if (!s_tail) return 0;
        uint32_t have = s_tail_w < XD_TAIL_SLOTS ? s_tail_w : XD_TAIL_SLOTS;
        for (uint32_t i = 0; i < have; i++) {
            const char *l = s_tail[(s_tail_w - 1 - i) % XD_TAIL_SLOTS];
            int ln = (int)strlen(l);
            if (!line_passes(l, ln)) continue;
            if (skip-- == 0) { snprintf(out, cap, "%s", l); return ln; }
        }
        return 0;
    }
    int n = file_nth_line(s_cfg.log_cur, &skip, out, cap);
    if (!n) n = file_nth_line(s_cfg.log_prev, &skip, out, cap);
    return n;
}

static void page_done(int code)
{
    air_result(s_pg.from, s_pg.bearer, s_pg.id, code, NULL, NULL);
    s_pg.active = false;
}

static bool zpage_send(void);

static void page_step(uint32_t now_ms)
{
    if (!s_pg.active || (int32_t)(now_ms - s_pg.next_due) < 0) return;
    s_pg.next_due = now_ms + s_pg.spacing_ms;

    if (s_pg.cmd == XD_ZPAGE) {
        if (!zpage_send()) s_pg.active = false;
        return;
    }

    if (s_pg.cmd == XD_CORE) {
        /* Frame 2: the rest of the backtrace, or just the close. */
        char m[160] = "";
        int o = 0;
        for (int i = 8; i < s_core_depth && o < (int)sizeof m - 10; i++)
            o += snprintf(m + o, sizeof m - o, "%s%08lx", o ? " " : "",
                          (unsigned long)s_core_bt[i]);
        air_result(s_pg.from, s_pg.bearer, s_pg.id, 200, NULL, m);
        s_pg.active = false;
        return;
    }

    /* zlog: one line per tick, then the close. A page that fills says
     * 206 -- more on request, with until: moved to the oldest stamp
     * heard (25.2.1); one that runs dry says 200. */
    if (s_pg.sent >= s_pg.page_max) { page_done(206); return; }
    char line[XD_TAIL_LINE + 40];
    int n = next_line(line, sizeof line);
    if (!n) { page_done(200); return; }
    air_result(s_pg.from, s_pg.bearer, s_pg.id, 206, NULL, line);
    s_pg.sent++;
}

/* ── The three answers ──────────────────────────────────────────────────── */

static void answer_zdiag(const char *from, const char *bearer, const char *id)
{
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (run) esp_ota_get_state_partition(run, &st);
    uint32_t s[8] = {0};
    if (s_cfg.stats) s_cfg.stats(s);
    uint16_t up = 0, req = 0;
    xh_masks(&up, &req);
    char ut[12];
    uptime_word(ut, sizeof ut);
    char f[232];
    int n = snprintf(f, sizeof f,
        "fw:%s uptime:%s peers:%lu zr:%s zm:%u/%u/%u zh:%x/%x "
        "zn:%lu/%lu/%lu/%lu zs:%lu/%lu/%lu zp:%s/%d",
        d ? d->version : "?", ut, (unsigned long)s[7], reset_word(s_reset),
        (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
        (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
        (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
        up, req,
        (unsigned long)s[0], (unsigned long)s[1], (unsigned long)s[2], (unsigned long)s[3],
        (unsigned long)s[5], (unsigned long)s[4], (unsigned long)s[6],
        run ? run->label : "?", (int)st);
    if (s_cfg.board && s_cfg.board[0] && n > 0 && n < (int)sizeof f)
        n += snprintf(f + n, sizeof f - n, " zb:%s", s_cfg.board);
    if (s_core_valid && n > 0 && n < (int)sizeof f)
        snprintf(f + n, sizeof f - n, " zc:%s", s_core_task);
    air_result(from, bearer, id, 200, f, NULL);
    xauth_remember(id, 200);
}

static void answer_zcore(const char *from, const char *bearer, const char *id,
                         uint32_t now_ms)
{
    if (!s_core_valid) {
        air_result(from, bearer, id, 404, NULL, "no crash recorded");
        xauth_remember(id, 404);
        return;
    }
    char f[64], m[100];
    snprintf(f, sizeof f, "zc:%s,%s,%08lx", reset_word(s_reset), s_core_task,
             (unsigned long)s_core_pc);
    int o = 0;
    for (int i = 0; i < s_core_depth && i < 8; i++)
        o += snprintf(m + o, sizeof m - o, "%s%08lx", o ? " " : "",
                      (unsigned long)s_core_bt[i]);
    bool more = s_core_depth > 8;
    air_result(from, bearer, id, more ? 206 : 200, f, m);
    xauth_remember(id, more ? 206 : 200);
    if (!more) return;
    s_pg.active = true;
    s_pg.cmd = XD_CORE;
    snprintf(s_pg.from, sizeof s_pg.from, "%s", from);
    snprintf(s_pg.id, sizeof s_pg.id, "%s", id);
    snprintf(s_pg.bearer, sizeof s_pg.bearer, "%s", bearer);
    pace_for(bearer, &s_pg.page_max, &s_pg.spacing_ms);
    s_pg.next_due = now_ms + s_pg.spacing_ms;
}

static void answer_zlog(const xprs_t *p, const char *from, const char *bearer,
                        const char *id, uint32_t now_ms)
{
    char zl[12] = "", ts[24];
    xprs_get_str(p, "zl", zl, sizeof zl);
    s_pg.src = strcmp(zl, "last") == 0 ? SRC_LAST : s_cfg.log_cur ? SRC_FILE : SRC_TAIL;
    s_pg.since = xprs_get_str(p, "since", ts, sizeof ts) ? ts_epoch(ts) : 0;
    s_pg.until = xprs_get_str(p, "until", ts, sizeof ts) ? ts_epoch(ts) : 0;
    if (!xprs_get_str(p, "zq", s_pg.zq, sizeof s_pg.zq)) s_pg.zq[0] = 0;
    if (s_pg.src == SRC_LAST && !s_last_valid) {
        air_result(from, bearer, id, 404, NULL, "no last words: the previous boot ended cleanly");
        xauth_remember(id, 404);
        return;
    }
    s_pg.active = true;
    s_pg.cmd = XD_LOG;
    s_pg.sent = 0;
    snprintf(s_pg.from, sizeof s_pg.from, "%s", from);
    snprintf(s_pg.id, sizeof s_pg.id, "%s", id);
    snprintf(s_pg.bearer, sizeof s_pg.bearer, "%s", bearer);
    pace_for(bearer, &s_pg.page_max, &s_pg.spacing_ms);
    s_pg.next_due = now_ms + s_pg.spacing_ms;
    char f[24];
    snprintf(f, sizeof f, "zl:%s", s_pg.src == SRC_LAST ? "last" :
                                  s_pg.src == SRC_TAIL ? "tail" : "file");
    air_result(from, bearer, id, 202, f, NULL);
    xauth_remember(id, 202);
}


/* ── The owner's station API (docs/station-api.md) ──────────────────────
 *
 * cmd:zcaps, cmd:znet, cmd:zstore and cmd:zrestart, behind the same gate,
 * the same one-at-a-time rule and the same pacing as the asks above. Their
 * answers are items in the private `zd:` key (xz.h); what does not fit one
 * packet goes as several, whole items each, `206` on all but the last
 * `200`. A one-packet answer costs what zdiag does and is not metered; an
 * answer of several pages is metered like a zlog.
 */

/* The items of the answer being paged. Allocated for the answer, freed
 * when its last page has gone: ~700 bytes this station needs a few times
 * an hour. */
#define XD_ZITEMS 768
static char *s_zitems;

/* A zstore that takes time (a count of the store, a clear) is worked on
 * tick by tick; nothing else is asked meanwhile. */
static struct {
    bool     working;
    bool     act;           /* false: a repeat, answered without acting */
    bool     said;          /* a 202 has been aired for it */
    int      step;
    uint32_t since_ms;
    char     from[16], id[8], bearer[8];
    char     zd[96];
} s_zw;

/* A restart survives itself: the id of the zrestart that was acted on is
 * kept where a reboot cannot reach (RTC, like the last words), so the same
 * command heard again after the reboot -- another bearer's copy, the
 * client's retry -- is answered and not acted on twice. */
#define XD_RST_MAGIC 0x58445253u   /* "XDRS" */
static RTC_NOINIT_ATTR struct { uint32_t magic; char id[8]; } s_rst;

static uint32_t s_restart_due;     /* 0, or when to call cfg.restart */

/* The bytes a `zd:` page may have in a result to [to] answering [id]: the
 * frame cap less the signature, the head air_result writes, " zd:". */
static int zroom(const char *to, const char *id)
{
    char w[XPRS_MAX_WIRE + 1], ts[24], cs[12];
    xprs_t p;
    result_head(&p, to, id, 206, ts, cs);
    int head = xprs_encode(&p, w, sizeof w);
    if (head < 0) return 0;
    return XD_WIRE_CAP - XD_SIG_BYTES - head - 4;
}

static void zfree(void)
{
    free(s_zitems);
    s_zitems = NULL;
}

/* The next page of s_zitems to s_pg's asker. False when it was the last. */
static bool zpage_send(void)
{
    if (!s_zitems) return false;
    char page[XD_WIRE_CAP], f[XD_WIRE_CAP + 4];
    int dropped = 0;
    int n = xz_page(s_zitems, &s_pg.zpos, zroom(s_pg.from, s_pg.id), page,
                    sizeof page, &dropped);
    if (dropped) ESP_LOGW(TAG, "zd: %d item(s) too long for a page, left out", dropped);
    bool more = s_zitems[s_pg.zpos] != 0;
    if (n > 0) snprintf(f, sizeof f, "zd:%s", page);
    else f[0] = 0;
    air_result(s_pg.from, s_pg.bearer, s_pg.id, more ? 206 : 200, f, NULL);
    if (!more) zfree();
    return more;
}

/* How many pages s_zitems makes for this asker. */
static int zpages(const char *to, const char *id)
{
    char page[XD_WIRE_CAP];
    int pos = 0, pages = 0, room = zroom(to, id);
    while (xz_page(s_zitems, &pos, room, page, sizeof page, NULL) > 0) pages++;
    return pages;
}

/* Send what is in s_zitems: the first page now, the rest paced. Several
 * pages are metered (429 when over budget). Remembers the first code. */
static void zanswer(const char *from, const char *bearer, const char *id,
                    uint32_t now_ms, bool remember)
{
    int pages = zpages(from, id);
    if (pages > 1) {
        uint32_t now_s = s_cfg.epoch_now ? s_cfg.epoch_now() : 0;
        if (!now_s) now_s = (uint32_t)(esp_timer_get_time() / 1000000);
        if (!page_budget(from, now_s)) {
            zfree();
            air_result(from, bearer, id, 429, NULL, "over budget, ask later");
            if (remember) xauth_remember(id, 429);
            return;
        }
        page_record(from, now_s);
    }
    s_pg.cmd = XD_ZPAGE;
    s_pg.zpos = 0;
    s_pg.sent = 0;
    snprintf(s_pg.from, sizeof s_pg.from, "%s", from);
    snprintf(s_pg.id, sizeof s_pg.id, "%s", id);
    snprintf(s_pg.bearer, sizeof s_pg.bearer, "%s", bearer);
    pace_for(bearer, &s_pg.page_max, &s_pg.spacing_ms);
    s_pg.next_due = now_ms + s_pg.spacing_ms;
    if (remember) xauth_remember(id, pages > 1 ? 206 : 200);
    s_pg.active = zpage_send();
}

/* A fresh items buffer, or NULL (then 500 is the answer). */
static bool zbegin(xz_t *z)
{
    zfree();
    s_zitems = malloc(XD_ZITEMS);
    if (!s_zitems) return false;
    xz_init(z, s_zitems, XD_ZITEMS);
    return true;
}

static void zcaps_items(xz_t *z)
{
    static const char *const always[] = { "zdiag", "zcore", "zlog", "zcaps", "znet" };
    for (size_t i = 0; i < sizeof always / sizeof always[0]; i++)
        xz_put(z, "cmd", always[i]);
    if (s_cfg.zstore) xz_put(z, "cmd", "zstore");
    if (s_cfg.zbearers) xz_put(z, "cmd", "zbearers");
    if (s_cfg.zchan) xz_put(z, "cmd", "zchan");
    if (s_cfg.restart) xz_put(z, "cmd", "zrestart");
    if (s_cfg.zstore && s_cfg.zstore_limit) xz_put(z, "store", "limit");
    if (s_cfg.zstore && s_cfg.zstore_clear) xz_put(z, "store", "clear");
    if (s_cfg.zstore && s_cfg.zstore_repair) xz_put(z, "store", "repair");
    xz_putn(z, "api", 1);
}

/* An interface's kind (station-api.md 3), from the key esp_netif gave it. */
static const char *netif_kind(esp_netif_t *n)
{
    const char *key = esp_netif_get_ifkey(n);
    if (!key) return "other";
    if (strstr(key, "STA")) return "wifi";
    if (strstr(key, "AP"))  return "hotspot";
    if (strstr(key, "ETH")) return "cable";
    if (strstr(key, "PPP")) return "cell";
    return "other";
}

static int mask_bits(uint32_t m)
{
    int b = 0;
    for (; m; m &= m - 1) b++;
    return b;
}

/* Every address of every interface that is up. On the TCP/IP task, where
 * walking the list is safe (esp_netif.h). */
static esp_err_t znet_walk(void *ctx)
{
    xz_t *z = ctx;
    int any = 0;
    for (esp_netif_t *n = esp_netif_next_unsafe(NULL); n; n = esp_netif_next_unsafe(n)) {
        if (!esp_netif_is_netif_up(n)) continue;
        char ifname[8] = "";
        esp_netif_get_netif_impl_name(n, ifname);
        const char *kind = netif_kind(n);
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr) {
            char a[16];
            esp_ip4addr_ntoa(&ip.ip, a, sizeof a);
            xz_item(z, "ip");
            xz_part(z, kind);
            xz_part(z, ifname);
            xz_part(z, a);
            xz_num(z, (uint64_t)mask_bits(ip.netmask.addr));
            xz_close(z);
            any++;
        }
#if CONFIG_LWIP_IPV6
        esp_ip6_addr_t v6[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
        int k = esp_netif_get_all_ip6(n, v6);
        for (int i = 0; i < k; i++) {
            char a[48];
            snprintf(a, sizeof a, IPV6STR, IPV62STR(v6[i]));
            xz_item(z, "ip");
            xz_part(z, kind);
            xz_part(z, ifname);
            xz_part(z, a);
            xz_num(z, 64);          /* SLAAC and link-local: always a /64 here */
            xz_close(z);
            any++;
        }
#endif
    }
    if (!any) xz_putn(z, "none", 1);
    return ESP_OK;
}

static void znet_items(xz_t *z)
{
    esp_netif_tcpip_exec(znet_walk, z);
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK) mode = WIFI_MODE_NULL;
    if (mode == WIFI_MODE_STA || mode == WIFI_MODE_APSTA) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.ssid[0]) {
            char ssid[33];
            snprintf(ssid, sizeof ssid, "%.32s", (const char *)ap.ssid);
            xz_put(z, "wifi", ssid);
        }
    }
    if (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA) {
        wifi_config_t c;
        if (esp_wifi_get_config(WIFI_IF_AP, &c) == ESP_OK && c.ap.ssid[0]) {
            char ssid[33];
            int len = c.ap.ssid_len && c.ap.ssid_len <= 32 ? c.ap.ssid_len : 32;
            snprintf(ssid, sizeof ssid, "%.*s", len, (const char *)c.ap.ssid);
            xz_put(z, "ap", ssid);
        }
    }
    if (s_cfg.znet_more) s_cfg.znet_more(z);
}

/* One tick of a zstore: ask the board, air what it says. */
static void zstore_tick(uint32_t now_ms)
{
    xz_t z;
    char m[64] = "";
    if (!zbegin(&z)) {
        s_zw.working = false;
        air_result(s_zw.from, s_zw.bearer, s_zw.id, 500, NULL, "no memory");
        if (s_zw.act && !s_zw.said) xauth_remember(s_zw.id, 500);
        return;
    }
    int code = s_cfg.zstore(s_zw.act ? s_zw.zd : "", s_zw.step++, &z, m, sizeof m);
    if (code == XDIAG_WORKING || code == 202) {
        zfree();
        if (code == 202 && !s_zw.said) {
            s_zw.said = true;
            air_result(s_zw.from, s_zw.bearer, s_zw.id, 202, NULL, NULL);
            if (s_zw.act) xauth_remember(s_zw.id, 202);
        }
        /* A clear retires the store a slice at a time, so that nothing
         * heard meanwhile is dropped: on a full card that is long. */
        if (now_ms - s_zw.since_ms > 60u * 60u * 1000u) {
            s_zw.working = false;
            air_result(s_zw.from, s_zw.bearer, s_zw.id, 500, NULL, "it is taking too long");
        }
        return;
    }
    s_zw.working = false;
    if (code != 200) {
        zfree();
        air_result(s_zw.from, s_zw.bearer, s_zw.id, code, NULL, m[0] ? m : NULL);
        if (s_zw.act && !s_zw.said) xauth_remember(s_zw.id, code);
        return;
    }
    xz_done(&z);
    zanswer(s_zw.from, s_zw.bearer, s_zw.id, now_ms, s_zw.act && !s_zw.said);
}

static bool zbusy(void)
{
    return s_pg.active || s_zw.working;
}

/* cmd:zcaps / znet / zstore / zrestart, gate passed and nothing else in
 * flight. [act] is false for a repeat: answer, do nothing twice. */
static void answer_zapi(const xprs_t *p, int c, const char *from,
                        const char *bearer, const char *id, uint32_t now_ms,
                        bool act)
{
    if (c == XD_RESTART) {
        if (!s_cfg.restart) {
            air_result(from, bearer, id, 501, NULL, "this station cannot restart itself");
            if (act) xauth_remember(id, 501);
            return;
        }
        bool again = s_rst.magic == XD_RST_MAGIC &&
                     strncmp(s_rst.id, id, sizeof s_rst.id) == 0;
        air_result(from, bearer, id, 202, NULL, NULL);
        if (act) xauth_remember(id, 202);
        if (!act || again) return;
        s_rst.magic = XD_RST_MAGIC;
        snprintf(s_rst.id, sizeof s_rst.id, "%s", id);
        s_restart_due = now_ms ? now_ms : 1;
        return;
    }
    if (c == XD_CHAN) {
        /* The LoRa channel lease (update-carriers.md 2.3): switch live,
         * nothing written, back by itself. A repeat is answered with what
         * the lease is now and changes nothing. */
        char lora[16] = "", until[24] = "", m[64] = "";
        int code = 501;
        if (!s_cfg.zchan) {
            snprintf(m, sizeof m, "no LoRa lease here");
        } else {
            xprs_get_str(p, "lora", lora, sizeof lora);
            xprs_get_str(p, "until", until, sizeof until);
            code = s_cfg.zchan(lora, until[0] ? xauth_ts_epoch(until) : 0, act, m, sizeof m);
        }
        air_result(from, bearer, id, code, NULL, m[0] ? m : NULL);
        if (act) xauth_remember(id, code);
        return;
    }
    if (c == XD_BEARERS) {
        xz_t z;
        char zd[96] = "", m[64] = "";
        if (!s_cfg.zbearers) {
            air_result(from, bearer, id, 501, NULL, "no bearer switches here");
            if (act) xauth_remember(id, 501);
            return;
        }
        if (act) xprs_get_str(p, "zd", zd, sizeof zd);
        if (!zbegin(&z)) {
            air_result(from, bearer, id, 500, NULL, "no memory");
            if (act) xauth_remember(id, 500);
            return;
        }
        int code = s_cfg.zbearers(zd, bearer, &z, m, sizeof m);
        if (code != 200) {
            zfree();
            air_result(from, bearer, id, code, NULL, m[0] ? m : NULL);
            if (act) xauth_remember(id, code);
            return;
        }
        xz_done(&z);
        zanswer(from, bearer, id, now_ms, act);
        return;
    }
    if (c == XD_STORE) {
        if (!s_cfg.zstore) {
            air_result(from, bearer, id, 501, NULL, "no store here");
            if (act) xauth_remember(id, 501);
            return;
        }
        char zd[96] = "";
        xprs_get_str(p, "zd", zd, sizeof zd);
        static const char *const known[] = { "limit", "clear", "repair", NULL };
        char bad[24], v[16];
        const char *why = NULL;
        char m[48];
        if (xz_unknown(zd, known, bad, sizeof bad)) {
            snprintf(m, sizeof m, "unknown %s", bad);
            why = m;
        } else if (xz_get(zd, "clear", v, sizeof v) && strcmp(v, "others") != 0) {
            why = "clear=others is the only clear";
        } else if (xz_get(zd, "repair", v, sizeof v) &&
                   (strcmp(v, "1") != 0 || !s_cfg.zstore_repair)) {
            why = s_cfg.zstore_repair ? "repair=1" : "no repair here";
        }
        if (why) {
            air_result(from, bearer, id, 400, NULL, why);
            if (act) xauth_remember(id, 400);
            return;
        }
        memset(&s_zw, 0, sizeof s_zw);
        s_zw.working = true;
        s_zw.act = act;
        s_zw.since_ms = now_ms;
        snprintf(s_zw.from, sizeof s_zw.from, "%s", from);
        snprintf(s_zw.id, sizeof s_zw.id, "%s", id);
        snprintf(s_zw.bearer, sizeof s_zw.bearer, "%s", bearer);
        snprintf(s_zw.zd, sizeof s_zw.zd, "%s", zd);
        zstore_tick(now_ms);
        return;
    }
    xz_t z;
    if (!zbegin(&z)) {
        air_result(from, bearer, id, 500, NULL, "no memory");
        if (act) xauth_remember(id, 500);
        return;
    }
    if (c == XD_CAPS) zcaps_items(&z);
    else              znet_items(&z);
    xz_done(&z);
    zanswer(from, bearer, id, now_ms, act);
}

/* A repeat is not a mistake: a gateway airs one ask on every bearer it
 * has, so the same command arrives two or three times and 25.4 says to
 * answer again without doing the work twice. Answering it with a bare
 * code, though, hands the asker a worse copy of what it already has --
 * so a repeated zdiag is simply answered again (the data is live and it
 * is one frame), while a repeated zlog or zcore, whose page is already
 * on its way, gets the code and no second page. */
static void answer_repeat(const xprs_t *p, const char *cmd, const char *from,
                          const char *bearer, const char *id, int prev,
                          uint32_t now_ms)
{
    int c = cmd_code(cmd);
    if (c == XD_DIAG) answer_zdiag(from, bearer, id);
    /* The station API's asks are answered again, live, when nothing is in
     * flight -- a zstore without acting on its zd: a second time; a
     * zrestart only with its 202. */
    else if (c >= XD_CAPS && c <= XD_RESTART && !zbusy())
        answer_zapi(p, c, from, bearer, id, now_ms, false);
    else air_result(from, bearer, id, prev, NULL, NULL);
}

/* ── The pump ───────────────────────────────────────────────────────────── */

void xdiag_pump(uint32_t now_ms)
{
    if (s_ask.pending && (int32_t)(now_ms - s_ask.heard_ms) >= XD_SETTLE_MS) {
        s_ask.pending = false;
        xprs_t p;
        if (xprs_parse(s_ask.wire, s_ask.len, &p)) {
            char id[8] = "", from[16] = "", cmd[16] = "";
            int prev = 0;
            xprs_get_str(&p, "cmd", cmd, sizeof cmd);
            xauth_verdict_t v = xauth_check(&p, s_cfg.callsign, id, from, &prev);
            /* 408 after the signature verified, and no clock to have judged
             * it with: the owner's ts: is the best time this box can have
             * (11.10). Learned, then judged again. */
            if (v == XAUTH_408 && s_cfg.owner_clock &&
                !(s_cfg.epoch_now ? s_cfg.epoch_now() : 0)) {
                char ts[24] = "";
                if (xprs_get_str(&p, "ts", ts, sizeof ts)) {
                    s_cfg.owner_clock(ts);
                    if (s_cfg.epoch_now && s_cfg.epoch_now())
                        v = xauth_check(&p, s_cfg.callsign, id, from, &prev);
                }
            }
            ESP_LOGW(TAG, "cmd:%s from %s on %s -> verdict %d", cmd, from,
                     s_ask.bearer, (int)v);
            if (v == XAUTH_REPEAT) {
                answer_repeat(&p, cmd, from, s_ask.bearer, id, prev, now_ms);
            } else if (v == XAUTH_403) {
                air_result(from, s_ask.bearer, id, 403, NULL, "not on the allow list");
            } else if (v == XAUTH_408) {
                air_result(from, s_ask.bearer, id, 408, NULL, NULL);
            } else if (v == XAUTH_OK) {
                int c = cmd_code(cmd);
                if (zbusy()) {
                    /* One page at a time on the channel, the history rule. */
                    air_result(from, s_ask.bearer, id, 429, NULL, "busy, ask again later");
                    xauth_remember(id, 429);
                } else if (c == XD_DIAG) {
                    answer_zdiag(from, s_ask.bearer, id);
                } else if (c >= XD_CAPS && c <= XD_RESTART) {
                    answer_zapi(&p, c, from, s_ask.bearer, id, now_ms, true);
                } else {
                    uint32_t now_s = s_cfg.epoch_now ? s_cfg.epoch_now() : 0;
                    if (!now_s) now_s = (uint32_t)(esp_timer_get_time() / 1000000);
                    if (!page_budget(from, now_s)) {
                        /* Refuse out loud (31.2): silence means "did not
                         * arrive", and this did. */
                        air_result(from, s_ask.bearer, id, 429, NULL, "over budget, ask later");
                        xauth_remember(id, 429);
                    } else {
                        page_record(from, now_s);
                        if (c == XD_CORE) answer_zcore(from, s_ask.bearer, id, now_ms);
                        else              answer_zlog(&p, from, s_ask.bearer, id, now_ms);
                    }
                }
            }
            /* XAUTH_SILENT: nothing at all, deliberately (25.4). */
        }
    }
    if (s_zw.working) zstore_tick(now_ms);
    if (s_restart_due && (int32_t)(now_ms - s_restart_due) >= 0) {
        s_restart_due = 0;
        ESP_LOGW(TAG, "cmd:zrestart: restarting");
        s_cfg.restart();       /* the board lets the 202 leave first */
    }
    page_step(now_ms);
}

/* ── Beacon fields ──────────────────────────────────────────────────────── */

int xdiag_beacon_fields(char *buf, int cap)
{
    if (!buf || cap <= 0) return 0;
    uint16_t up = 0, req = 0;
    xh_masks(&up, &req);
    char ut[12];
    uptime_word(ut, sizeof ut);
    int n = snprintf(buf, cap, " uptime:%s zh:%x/%x", ut, up, req);
    if (n <= 0 || n >= cap) { buf[0] = 0; return 0; }
    if (s_crash_boot && s_core_valid) {
        int k = snprintf(buf + n, cap - n, " zc:%s,%s,%08lx", reset_word(s_reset),
                         s_core_task, (unsigned long)s_core_pc);
        if (k > 0 && n + k < cap) n += k;
        else buf[n] = 0;
    }
    /* Separate from zc: on purpose. zc: says where the CPU was; this says
     * who stopped feeding the watchdog, and they are routinely different. */
    if (s_twdt_valid) {
        int k = snprintf(buf + n, cap - n, " zw:%s", s_twdt_who);
        if (k > 0 && n + k < cap) n += k;
        else buf[n] = 0;
    }
    return n;
}

/* ── Test hooks ─────────────────────────────────────────────────────────── */

bool xdiag_console(const char *line)
{
#ifdef XDIAG_TEST_HOOKS
    if (!line) return false;
    if (strcmp(line, "cfg zpanic") == 0) {
        ESP_LOGE(TAG, "XDIAG_TEST_HOOKS: aborting on request");
        vTaskDelay(pdMS_TO_TICKS(50));
        abort();
    }
    if (strcmp(line, "cfg zhang") == 0) {
        ESP_LOGE(TAG, "XDIAG_TEST_HOOKS: hanging with interrupts off on request");
        vTaskDelay(pdMS_TO_TICKS(50));
        portDISABLE_INTERRUPTS();
        for (;;) { }
    }
    /* The TASK watchdog's shape, which `zhang` is not: interrupts stay ON,
     * the scheduler keeps running, and this task simply stops feeding. That
     * is the failure the T-Decks die of in `both` mode, and this is how the
     * capture that NAMES the starving task is rehearsed rather than waited
     * for (docs/esp32.md, "The crash record names the task that was
     * running"). A console line is read on the UI task, so the starving task
     * should come back as `ui`. */
    if (strcmp(line, "cfg zstarve") == 0) {
        ESP_LOGE(TAG, "XDIAG_TEST_HOOKS: starving the task watchdog on "
                      "request -- interrupts stay on, this task stops "
                      "feeding, the board should reboot naming it");
        vTaskDelay(pdMS_TO_TICKS(50));
        for (;;) { }
    }
#else
    (void)line;
#endif
    return false;
}
