/*
 * Installing firmware on a pole -- see update.h for the shape, and the
 * three facts about this chip that shaped it:
 *
 *   FLASH, WHILE THE SOFTDEVICE RUNS, IS WRITTEN THROUGH IT. sd_flash_write
 *   and sd_flash_page_erase are asynchronous and report through a SoC
 *   event, which tn_gatt_pump() drains and hands to tn_soc_event() (owned
 *   by nrf_flash.cpp, which the mail store on the T1000-E shares).
 *   So a write here is: ask, then pump until the event says done. The
 *   core's LittleFS layer waits on that same event with a semaphore that
 *   nothing on this task can give (firmware/README.md), which is why the
 *   staging area is raw pages and not a file.
 *
 *   THE BOOTLOADER WILL NOT SWAP AN APPLICATION FOR US. Adafruit's
 *   bootloader copies bank 1 to bank 0 only inside its own DFU session;
 *   at boot it checks bank 0 against its settings page (a CRC, when one
 *   is recorded) or, with the settings page erased, accepts any image
 *   whose vector table is plausible. So the copy is done here, from a
 *   routine that runs out of RAM (it erases the flash it would otherwise
 *   be executing from), and it ends by erasing the settings page.
 *
 *   THERE IS NO SECOND SLOT, SO WE MAKE ONE. The region above the
 *   application is big enough for three images: what runs, what is
 *   arriving, and a copy of what ran before the last install. A new image
 *   is on probation until it has been up two minutes with its radio
 *   working; the proof is a bit in GPREGRET2, which survives a soft reset
 *   and not a power cycle, and the verdict is read at the next boot before
 *   anything else. Three boots without proof and the copy goes back.
 */

#include <Arduino.h>
#include <Adafruit_LittleFS.h>
#include <InternalFileSystem.h>
#include "update.h"
#include "nrf_flash.h"

extern "C" {
#include "xprs_auth.h"
#include "xprs_blob.h"
#include "detools.h"
#include "xprssig.h"
#include "tinynimble.h"
#include "nrf_sdm.h"
#include "nrf_soc.h"
}
using namespace Adafruit_LittleFS_Namespace;

/* The board's (main.cpp), as xprs_auth.c declares them. */
extern "C" const char *xcfg_get(const char *key, const char *def);
extern "C" uint32_t xauth_platform_now(void);

#ifndef XPRS_FW_VERSION
#define XPRS_FW_VERSION "0.0.0"
#endif

/* ── The flash map ───────────────────────────────────────────────────────
 *
 * The application region is 0x27000..0xED000 (the linker script); the
 * internal LittleFS sits above it at 0xED000, the bootloader at 0xF4000,
 * its settings page at 0xFF000. Three 256 KB slots fit under 0xED000:
 *
 *   0x27000  APP      what runs (the linker's FLASH origin)
 *   0x67000  STAGE    what is arriving
 *   0xA7000  BACKUP   what ran before the last install
 *   0xE7000  (free)   24 KB, then the filesystem
 *
 * An image is therefore at most 256 KB; this one is 150 KB. */
#define XFW_APP      0x27000u
#define XFW_STAGE    0x67000u
#define XFW_BACKUP   0xA7000u
#define XFW_SLOT     0x40000u
#define XFW_PAGE     4096u
#define XFW_SETTINGS 0xFF000u

#define XFW_CHUNK    128          /* bytes a packet carries: 160 base85 chars, so the
                                  * wire fits one 244-byte GATT frame (ble5-gatt.md) */
#define XFW_MAX_CHUNKS (XFW_SLOT / XFW_CHUNK + 1)
#define XFW_IDLE_MS  (30u * 60u * 1000u)
#ifdef XFW_TEST_ROLLBACK
#define XFW_PROVE_MS (4000u * 1000u)     /* test: never proves in the window */
#define XFW_BOOTS_TO_GIVE_UP 2
#else
#define XFW_PROVE_MS (120u * 1000u)
#define XFW_BOOTS_TO_GIVE_UP 3
#endif
#define PROBATION_PATH "/xprs/probation"
#define GPREGRET2_PROVED 0x50      /* "this image ran two minutes with a radio" */

static xfw_cfg_t s_cfg;
static xfw_reply_fn s_reply;   /* set for the length of one GATT-delivered command */
static uint32_t  s_boot;
static bool      s_probation;
static bool      s_proved;
static char      s_rolled_back[24];   /* the version the last boot put back, for zdiag */

/* The image being received. */
static struct {
    bool     open;
    char     ver[24];
    uint32_t size;
    uint8_t  sha[32];
    char     sig85[XPRSSIG_B85_LEN + 1];
    uint32_t nchunks, got;
    uint8_t  have[(XFW_MAX_CHUNKS + 7) / 8];
    uint8_t  erased[(XFW_SLOT / XFW_PAGE + 7) / 8];   /* staging pages wiped so far */
    uint32_t last_ms;
    char     from[16], id[8];
    xb_t    *bearer;
} s_ses;

/* ── docs/update-carriers.md: XBLOB-L, delta, the channel lease ─────────── */
#define XFW_LORA_IDLE_MS (6u * 3600u * 1000u)   /* a LoRa session waits out a carrier's ledger */
#define LEASE_MAX_S      (2u * 3600u)
#define LEASE_IDLE_MS    (10u * 60u * 1000u)
static uint8_t  s_backup_erased[(XFW_SLOT / XFW_PAGE + 7) / 8];
static xblob_t *s_lb;                    /* the image on XPRS LoRa: claimed at the first
                                          * LoRa session (6 KB), never on a board that
                                          * wired no LoRa lane (the T1000-E's RAM is full) */
#define s_lblob (*s_lb)
static bool     s_lblob_on, s_lblob_due, s_base_checked;
static uint32_t s_lblob_last_ms;
static uint8_t  s_run_sha8[8];
static bool     s_run_sha_known;
static bool     s_lease, s_lease_switch_due;
static uint32_t s_lease_end_epoch, s_lease_switch_at_ms, s_lease_frame_ms;

/* ── Flash through the SoftDevice: nrf_flash.cpp ─────────────────────── */

static bool page_erase(uint32_t addr) { return nrf_flash_erase(addr); }
static bool words_write(uint32_t addr, const uint32_t *src, uint32_t n)
{
    return nrf_flash_write(addr, src, n);
}

/* ── The copier, out of RAM ──────────────────────────────────────────────
 *
 * Runs with the SoftDevice off and interrupts disabled, touches nothing but
 * registers and the addresses it is given, and never returns: it ends in a
 * system reset. Placed in .data so the startup code carries it into RAM
 * with the rest of the initialised data; the optimisation attributes stop
 * the compiler turning its loops into calls to memcpy in flash.
 *
 * [dst_a] <- [src_a] for [len_a] bytes, then [dst_b] <- [src_b] for [len_b]
 * (either may be 0), then the bootloader settings page is erased so the
 * bootloader judges bank 0 by its vector table and not by a CRC recorded
 * for the image that is no longer there. */
__attribute__((section(".data.xfw_copier"), noinline, optimize("O1"),
               optimize("no-tree-loop-distribute-patterns")))
static void xfw_copier(uint32_t dst_a, uint32_t src_a, uint32_t len_a,
                       uint32_t dst_b, uint32_t src_b, uint32_t len_b)
{
    volatile uint32_t *nvmc_cfg   = (volatile uint32_t *)0x4001E504;
    volatile uint32_t *nvmc_ready = (volatile uint32_t *)0x4001E400;
    volatile uint32_t *nvmc_erase = (volatile uint32_t *)0x4001E508;
    volatile uint32_t *wdt_rr0    = (volatile uint32_t *)0x40010600;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t dst = pass == 0 ? dst_a : dst_b;
        uint32_t src = pass == 0 ? src_a : src_b;
        uint32_t len = pass == 0 ? len_a : len_b;
        if (len == 0) continue;
        uint32_t pages = (len + XFW_PAGE - 1) / XFW_PAGE;
        for (uint32_t pg = 0; pg < pages; pg++) {
            *wdt_rr0 = 0x6E524635;                  /* keep the watchdog fed */
            *nvmc_cfg = 2;  while (!*nvmc_ready) { }
            *nvmc_erase = dst + pg * XFW_PAGE;
            while (!*nvmc_ready) { }
            *nvmc_cfg = 0;  while (!*nvmc_ready) { }
            *nvmc_cfg = 1;  while (!*nvmc_ready) { }
            volatile uint32_t *d = (volatile uint32_t *)(dst + pg * XFW_PAGE);
            const uint32_t    *s = (const uint32_t *)(src + pg * XFW_PAGE);
            uint32_t words = (len - pg * XFW_PAGE + 3) / 4;
            if (words > XFW_PAGE / 4) words = XFW_PAGE / 4;
            for (uint32_t i = 0; i < words; i++) { d[i] = s[i]; while (!*nvmc_ready) { } }
            *nvmc_cfg = 0;  while (!*nvmc_ready) { }
        }
    }
    /* SCB->AIRCR: VECTKEY | SYSRESETREQ */
    *(volatile uint32_t *)0xE000ED0C = 0x05FA0004;
    for (;;) { }
}

/* The size of the image that is running: text up to __etext, plus the
 * initialised data that follows it in flash. */
extern "C" uint32_t __etext, __data_start__, __data_end__;
static uint32_t running_image_size(void)
{
    uint32_t text = (uint32_t)&__etext - XFW_APP;
    uint32_t data = (uint32_t)&__data_end__ - (uint32_t)&__data_start__;
    return text + data;
}

/* ── Probation, read and written before the SoftDevice ───────────────── */

static bool probation_read(uint32_t *boot, char *ver, uint32_t *backup_len)
{
    File f(InternalFS);
    if (!f.open(PROBATION_PATH, FILE_O_READ)) return false;
    char buf[64] = {0};
    f.read((uint8_t *)buf, sizeof buf - 1);
    f.close();
    unsigned b = 0, l = 0;
    if (sscanf(buf, "%u %23s %u", &b, ver, &l) != 3) return false;
    *boot = b; *backup_len = l;
    return true;
}

static void probation_write(uint32_t boot, const char *ver, uint32_t backup_len)
{
    InternalFS.remove(PROBATION_PATH);
    File f(InternalFS);
    if (!f.open(PROBATION_PATH, FILE_O_WRITE)) return;
    char buf[64];
    int n = snprintf(buf, sizeof buf, "%lu %s %lu\n", (unsigned long)boot, ver, (unsigned long)backup_len);
    f.write((const uint8_t *)buf, (size_t)n);
    f.close();
}

void xfw_init(const xfw_cfg_t *cfg, uint32_t boot_epoch)
{
    s_cfg = *cfg;
    s_boot = boot_epoch;
    uint32_t since = 0, backup_len = 0;
    char ver[24] = "";
    if (!probation_read(&since, ver, &backup_len)) return;

    bool proved = (NRF_POWER->GPREGRET2 & GPREGRET2_PROVED) != 0;
    NRF_POWER->GPREGRET2 = 0;
    if (proved) {
        InternalFS.remove(PROBATION_PATH);
        Serial.printf("update: %s proved itself last boot -- keeping it\n", XPRS_FW_VERSION);
        return;
    }
    if (boot_epoch - since >= XFW_BOOTS_TO_GIVE_UP && backup_len && backup_len <= XFW_SLOT) {
        /* Three boots and not one of them got to two minutes with a radio.
         * Put back what worked. The note survives for zdiag to report. */
        Serial.printf("update: %s failed to prove itself in %lu boots -- restoring the previous image\n",
                      XPRS_FW_VERSION, (unsigned long)(boot_epoch - since));
        Serial.flush();
        InternalFS.remove(PROBATION_PATH);
        File f(InternalFS);
        if (f.open("/xprs/rolledback", FILE_O_WRITE)) { f.write(XPRS_FW_VERSION); f.close(); }
        delay(50);
        __disable_irq();
        xfw_copier(XFW_APP, XFW_BACKUP, backup_len, 0, 0, 0);
    }
    s_probation = true;
    Serial.printf("update: %s on probation (boot %lu of %d)\n", XPRS_FW_VERSION,
                  (unsigned long)(boot_epoch - since + 1), XFW_BOOTS_TO_GIVE_UP);
    File f(InternalFS);
    if (f.open("/xprs/rolledback", FILE_O_READ)) {
        int n = f.read((uint8_t *)s_rolled_back, sizeof s_rolled_back - 1);
        s_rolled_back[n > 0 ? n : 0] = 0;
        f.close();
    }
}

/* ── Answers ─────────────────────────────────────────────────────────── */

/* A result with fields of its own ([fields], "k:v k:v", before m:), as the
 * ESP32's xprs_diag answers cmd:zdiag. */
static void answer_f(xb_t *b, const char *to, const char *id, int code, const char *fields, const char *m)
{
    char w[XPRS_MAX_WIRE + 1];
    int n = snprintf(w, sizeof w, "t:result f:%s d:%s r:%s code:%d", s_cfg.call, to, id, code);
    if (fields && fields[0]) n += snprintf(w + n, sizeof w - n - 70, " %s", fields);
    if (m && m[0]) n += snprintf(w + n, sizeof w - n - 70, " m:%s", m);
    if (n > XPRS_MAX_WIRE - 66) n = XPRS_MAX_WIRE - 66;
    w[n] = 0;
    n = s_cfg.sign(w, n, (int)sizeof w);
    Serial.printf("update: -> %s\n", w);
    if (s_reply) s_reply(w, n);   /* over the 1:1 link */
    else         xb_send(b, w, n);
}

static void answer(xb_t *b, const char *to, const char *id, int code, const char *m)
{
    answer_f(b, to, id, code, NULL, m);
}

/* ── The session ─────────────────────────────────────────────────────── */

static bool unhex(const char *h, uint8_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(h + 2 * i, "%2x", &v) != 1) return false;
        out[i] = (uint8_t)v;
    }
    return true;
}

static bool publisher_key(uint8_t out[32])
{
    const char *k = xcfg_get("fwkey", "");
    return strlen(k) == 64 && unhex(k, out, 32);
}

static bool have_chunk(uint32_t i) { return (s_ses.have[i >> 3] >> (i & 7)) & 1; }
static void mark_chunk(uint32_t i)  { s_ses.have[i >> 3] |= (uint8_t)(1u << (i & 7)); }

static void session_close(void) { memset(&s_ses, 0, sizeof s_ses); }

/* One staging page, erased the first time a chunk needs it. Erasing the whole
 * slot up front (~40 pages, ~3.5 s of back-to-back flash ops) starved the
 * SoftDevice's radio and dropped the BLE link mid-install; spread one 85 ms
 * erase between chunk receptions and the link keeps its connection events. */
static bool region_page_ready(uint32_t base, uint8_t *erased, uint32_t off)
{
    uint32_t pg = off / XFW_PAGE;
    if (erased[pg >> 3] & (1u << (pg & 7))) return true;
    if (!page_erase(base + pg * XFW_PAGE)) return false;
    erased[pg >> 3] |= (uint8_t)(1u << (pg & 7));
    return true;
}
static bool stage_page_ready(uint32_t off) { return region_page_ready(XFW_STAGE, s_ses.erased, off); }

static int cmd_update(xb_t *b, const xprs_t *p, const char *from, const char *id, char *m, int mcap)
{
    char ver[24] = "", sizes[16] = "", sha[80] = "";
    xprs_get_str(p, "ver", ver, sizeof ver);
    xprs_get_str(p, "size", sizes, sizeof sizes);
    xprs_get_str(p, "sha", sha, sizeof sha);
    uint32_t size = (uint32_t)strtoul(sizes, NULL, 10);
    uint8_t pub[32];
    if (!publisher_key(pub))   { snprintf(m, mcap, "no firmware key pinned"); return 403; }
    if (!ver[0] || !size || strlen(sha) != 64) { snprintf(m, mcap, "need ver: size: sha:"); return 400; }
    if (strcmp(ver, XPRS_FW_VERSION) == 0) { snprintf(m, mcap, "already running %s", ver); return 200; }
    if (size > XFW_SLOT)       { snprintf(m, mcap, "%lu bytes does not fit a %lu slot", (unsigned long)size, (unsigned long)XFW_SLOT); return 413; }
    if (s_ses.open && strcmp(s_ses.ver, ver) != 0) session_close();
    if (s_ses.open) s_ses.sig85[0] = 0;   /* a re-issued update is a fresh attempt:
                                           * without this, a failed install's stored
                                           * approval blocks xfw_pending forever */
    if (!s_ses.open) {
        memset(&s_ses, 0, sizeof s_ses);   /* clears have[] and erased[] */
        s_ses.open = true;
        snprintf(s_ses.ver, sizeof s_ses.ver, "%s", ver);
        s_ses.size = size;
        unhex(sha, s_ses.sha, 32);
        s_ses.nchunks = (size + XFW_CHUNK - 1) / XFW_CHUNK;
    }
    s_ses.last_ms = millis();
    s_ses.bearer = b;
    /* Heard on XPRS LoRa from a carrier: the image may come as XBLOB-L. Our
     * START(tag), right after this 202, is how the carrier learns it. */
    if (b && b == s_cfg.lora && s_cfg.lora_frame && s_cfg.lora_is_xprs && s_cfg.lora_is_xprs())
        s_lblob_due = true;
    snprintf(s_ses.from, sizeof s_ses.from, "%s", from);
    snprintf(s_ses.id, sizeof s_ses.id, "%s", id);
    snprintf(m, mcap, "send %lu zfw chunks of %d, then zfwsig", (unsigned long)s_ses.nchunks, XFW_CHUNK);
    return 202;
}

/* Everything received: hash it, check the approval, copy it in. */
static void try_install(xb_t *b)
{
    if (!s_ses.open || s_ses.got < s_ses.nchunks || !s_ses.sig85[0]) return;

    uint8_t sha[32];
    xprs_sha256((const uint8_t *)XFW_STAGE, s_ses.size, sha);
    if (memcmp(sha, s_ses.sha, 32) != 0) {
        answer(b, s_ses.from, s_ses.id, 500, "image does not hash to sha: -- resend with zfwq");
        /* Everything about the attempt resets: the blocks, the approval, and
         * the erase map -- a page that holds the failed attempt's bytes must
         * be erased again before new ones land on it, or the rewrite ANDs
         * into the old data and every block is corrupt a second time. */
        memset(s_ses.have, 0, sizeof s_ses.have);
        memset(s_ses.erased, 0, sizeof s_ses.erased);
        s_ses.got = 0;
        s_ses.sig85[0] = 0;
        return;
    }
    /* The approval: the same line xprs_ota checks, the same pinned key. */
    char shahex[65];
    for (int i = 0; i < 32; i++) snprintf(shahex + 2 * i, 3, "%02x", sha[i]);
    char line[160];
    int n = snprintf(line, sizeof line, "xprsfw1 %s %s %lu %s", s_cfg.board, s_ses.ver,
                     (unsigned long)s_ses.size, shahex);
    uint8_t digest[32], sig[XPRSSIG_LEN], pub[32];
    xprs_sha256((const uint8_t *)line, (size_t)n, digest);
    if (!publisher_key(pub) ||
        xprssig_b85_decode(s_ses.sig85, XPRSSIG_B85_LEN, sig, sizeof sig) != XPRSSIG_LEN ||
        !xprssig_verify(digest, sig, pub)) {
        Serial.printf("update: approval does not verify for: %s\n", line);
        answer(b, s_ses.from, s_ses.id, 403, "approval does not verify for this image");
        s_ses.sig85[0] = 0;
        return;
    }

    answer(b, s_ses.from, s_ses.id, 202, "installing -- back in a minute, on probation");
    s_cfg.flush(4000);
    Serial.printf("update: installing %s (%lu bytes), keeping %s aside\n",
                  s_ses.ver, (unsigned long)s_ses.size, XPRS_FW_VERSION);
    Serial.flush(); delay(50);

    uint32_t old_len = running_image_size();
    sd_softdevice_disable();
    probation_write(s_boot, s_ses.ver, old_len);
    __disable_irq();
    xfw_copier(XFW_BACKUP, XFW_APP, old_len, XFW_APP, XFW_STAGE, s_ses.size);
}

static bool cmd_zfw(xb_t *b, const xprs_t *p)
{
    (void)b;
    if (!s_ses.open) return true;
    char ns[12] = "", m[XPRS_MAX_WIRE + 1] = "";
    xprs_get_str(p, "n", ns, sizeof ns);
    xprs_get_str(p, "m", m, sizeof m);
    uint32_t i = (uint32_t)strtoul(ns, NULL, 10);
    size_t len = strlen(m);
    if (!ns[0] || i >= s_ses.nchunks || len == 0 || len % 5 || len > XFW_CHUNK / 4 * 5) return true;
    if (have_chunk(i)) return true;
    uint32_t buf[XFW_CHUNK / 4];
    memset(buf, 0xFF, sizeof buf);
    int got = xprssig_b85_decode(m, len, (uint8_t *)buf, sizeof buf);
    if (got <= 0) return true;
    if (!stage_page_ready(i * XFW_CHUNK)) { Serial.println("update: staging erase failed"); return true; }
    if (!words_write(XFW_STAGE + i * XFW_CHUNK, buf, (uint32_t)(got + 3) / 4)) {
        Serial.printf("update: flash write failed at chunk %lu\n", (unsigned long)i);
        return true;
    }
    mark_chunk(i);
    s_ses.got++;
    s_ses.last_ms = millis();
    s_lease_frame_ms = s_ses.last_ms;
    if ((s_ses.got % 50) == 0 || s_ses.got == s_ses.nchunks)
        Serial.printf("update: %lu/%lu chunks\n", (unsigned long)s_ses.got, (unsigned long)s_ses.nchunks);
    try_install(b);
    return true;
}

static bool cmd_zfwsig(xb_t *b, const xprs_t *p)
{
    if (!s_ses.open) return true;
    char m[80] = "";
    xprs_get_str(p, "m", m, sizeof m);
    if (strlen(m) != XPRSSIG_B85_LEN) return true;
    snprintf(s_ses.sig85, sizeof s_ses.sig85, "%s", m);
    s_ses.last_ms = millis();
    try_install(b);
    return true;
}

/* Which chunks are still missing, as "3,7,20-41", as many as fit; 200
 * when none. Answered at most once every 3 s: it is unsigned, and a
 * stranger asking in a loop should cost the channel little. */
static bool cmd_zfwq(xb_t *b, const xprs_t *p)
{
    static uint32_t last_ms;
    if (!s_ses.open || millis() - last_ms < 3000) return true;
    last_ms = millis();
    char from[16] = "", id[8];
    xprs_get_str(p, "f", from, sizeof from);
    xprs_id(p, id);
    if (s_ses.got >= s_ses.nchunks) {
        answer(b, from, id, s_ses.sig85[0] ? 202 : 200,
               s_ses.sig85[0] ? "complete, installing" : "complete, send zfwsig");
        return true;
    }
    char m[160]; int n = 0;
    for (uint32_t i = 0; i < s_ses.nchunks && n < 120; ) {
        if (have_chunk(i)) { i++; continue; }
        uint32_t j = i;
        while (j + 1 < s_ses.nchunks && !have_chunk(j + 1)) j++;
        n += (j > i) ? snprintf(m + n, sizeof m - n, "%s%lu-%lu", n ? "," : "", (unsigned long)i, (unsigned long)j)
                     : snprintf(m + n, sizeof m - n, "%s%lu", n ? "," : "", (unsigned long)i);
        i = j + 1;
    }
    answer(b, from, id, 206, m);
    return true;
}

static int cmd_zdiag(char *m, int mcap)
{
    uint32_t rx = 0, tx = 0, can = 0;
    (void)rx; (void)tx; (void)can;
    /* Fields, as the ESP32 says them (xprs_diag answer_zdiag): fw: and
     * uptime: for the owner's page, zb: the board id the firmware folder
     * and the approvals use, so the phone picks the image itself. */
    snprintf(m, mcap, "fw:%s uptime:%lus zb:%s boots:%lu probation:%d%s%s stage:%lu/%lu",
             XPRS_FW_VERSION, (unsigned long)(millis() / 1000), s_cfg.board, (unsigned long)s_boot,
             (int)s_probation, s_rolled_back[0] ? " rolledback:" : "", s_rolled_back,
             (unsigned long)s_ses.got, (unsigned long)s_ses.nchunks);
    return 200;
}

/* ── XBLOB fast path (docs/ble5-gatt.md) ────────────────────────────────
 *
 * The image arrives over a 1:1 GATT connection as raw parcels instead of
 * base85 cmd:zfw text wires. The trust chain is unchanged: the signed
 * cmd:update (cmd_update/xauth_check) has already opened s_ses with the
 * authenticated sha/size, and the whole-file sha + xprsfw1 approval in
 * try_install are still what decide. XBLOB only fills STAGE faster; every
 * byte lands through the same stage_page_ready/words_write it always did. */

/* The blob transfer owns the whole staging area for its attempt: forget any
 * partial zfw progress AND the erase map, so every page is erased freshly
 * before the new bytes land (flash cannot be rewritten without erase). */
void xfw_blob_reset(void)
{
    if (!s_ses.open) return;
    memset(s_ses.have, 0, sizeof s_ses.have);
    memset(s_ses.erased, 0, sizeof s_ses.erased);
    s_ses.got = 0;
}

/* True while an authenticated update is open and not yet installed; hands the
 * XBLOB receiver the sha and size to demand from the server's manifest. */
bool xfw_pending(uint8_t sha_out[32], uint32_t *size_out)
{
    if (!s_ses.open || s_ses.sig85[0]) return false;
    memcpy(sha_out, s_ses.sha, 32);
    *size_out = s_ses.size;
    return true;
}

/* Persist one VERIFIED block (the XBLOB session only calls this for a block
 * whose hash matched the manifest). A 240-byte block can straddle two 4 KB
 * pages, so erase every page it touches first -- each byte is written exactly
 * once (the session's have[] dedups), so nothing is ever overwritten. */
int xfw_blob_write(uint32_t off, const uint8_t *src, int len)
{
    if (!s_ses.open || off + (uint32_t)len > XFW_SLOT || len <= 0) return -1;
    if (!stage_page_ready(off)) return -1;
    if (!stage_page_ready(off + (uint32_t)len - 1)) return -1;   /* the page it may straddle */
    uint32_t buf[(240 + 3) / 4];
    if (len > (int)sizeof buf) return -1;
    memset(buf, 0xFF, sizeof buf);
    memcpy(buf, src, (size_t)len);
    if (!words_write(XFW_STAGE + off, buf, ((uint32_t)len + 3) / 4)) return -1;
    return 0;
}

/* The whole blob is present and per-block verified: carry the manifest's
 * approval into s_ses and run the exact same install as the slow lane. */
void xfw_blob_finish(const char *sig85)
{
    if (!s_ses.open) return;
    snprintf(s_ses.sig85, sizeof s_ses.sig85, "%s", sig85 ? sig85 : "");
    s_ses.got = s_ses.nchunks;               /* satisfy try_install's gate; the
                                              * real check is the whole-file sha */
    try_install(s_ses.bearer);
}

void xfw_gatt_rx(const char *wire, int len, xfw_reply_fn reply)
{
    xprs_t p;
    if (!xprs_parse(wire, len, &p)) return;
    s_reply = reply;
    xfw_handle(NULL, &p);   /* answers route through s_reply, not the bearer */
    s_reply = NULL;
}

/* ── XBLOB-L and delta (docs/update-carriers.md 2.4, 2.5) ───────────────── */

/* The first 8 bytes of the running image's sha256: what a delta's base_sha
 * must be. Hashed once, when the first delta manifest asks. */
static bool base_matches(const uint8_t base8[8])
{
    if (!s_run_sha_known) {
        uint8_t full[32];
        xprs_sha256((const uint8_t *)XFW_APP, running_image_size(), full);
        memcpy(s_run_sha8, full, 8);
        s_run_sha_known = true;
    }
    return memcmp(base8, s_run_sha8, 8) == 0;
}

/* A delta's patch lands in BACKUP: its old contents are overwritten at
 * install anyway, when APP is copied there. */
static int backup_write(uint32_t off, const uint8_t *src, int len)
{
    if (off + (uint32_t)len > XFW_SLOT || len <= 0 || len > 240) return -1;
    if (!region_page_ready(XFW_BACKUP, s_backup_erased, off)) return -1;
    if (!region_page_ready(XFW_BACKUP, s_backup_erased, off + (uint32_t)len - 1)) return -1;
    uint32_t buf[(240 + 3) / 4];
    memset(buf, 0xFF, sizeof buf);
    memcpy(buf, src, (size_t)len);
    return words_write(XFW_BACKUP + off, buf, ((uint32_t)len + 3) / 4) ? 0 : -1;
}

/* detools from APP (memory-mapped) to STAGE, a page at a time. */
static uint32_t s_from_pos, s_out_off, s_page_fill;
static uint32_t *s_pagebuf;               /* one page, only while a patch applies */
static int dt_from_read(void *a, uint8_t *buf, size_t size)
{
    (void)a;
    if (s_from_pos + size > XFW_SLOT) return -1;
    memcpy(buf, (const void *)(XFW_APP + s_from_pos), size);
    s_from_pos += (uint32_t)size;
    return 0;
}
static int dt_from_seek(void *a, int offset)
{
    (void)a;
    long p = (long)s_from_pos + offset;
    if (p < 0 || p > (long)XFW_SLOT) return -1;
    s_from_pos = (uint32_t)p;
    return 0;
}
static bool out_flush(void)
{
    if (!s_page_fill) return true;
    uint8_t *pg = (uint8_t *)s_pagebuf;
    uint32_t pad = (4 - (s_page_fill & 3)) & 3;
    memset(pg + s_page_fill, 0xFF, pad);
    if (!stage_page_ready(s_out_off)) return false;
    if (!words_write(XFW_STAGE + s_out_off, s_pagebuf, (s_page_fill + 3) / 4)) return false;
    s_out_off += s_page_fill;
    s_page_fill = 0;
    return true;
}
static int dt_to_write(void *a, const uint8_t *buf, size_t size)
{
    (void)a;
    uint8_t *pg = (uint8_t *)s_pagebuf;
    while (size) {
        if (s_out_off + s_page_fill >= XFW_SLOT) return -1;
        size_t n = XFW_PAGE - s_page_fill;
        if (n > size) n = size;
        memcpy(pg + s_page_fill, buf, n);
        s_page_fill += (uint32_t)n;
        buf += n; size -= n;
        if (s_page_fill == XFW_PAGE && !out_flush()) return -1;
    }
    return 0;
}

static void apply_delta(void)
{
    struct detools_apply_patch_t ap;
    s_pagebuf = (uint32_t *)malloc(XFW_PAGE);
    if (!s_pagebuf) {
        answer(s_ses.bearer, s_ses.from, s_ses.id, 500, "image does not hash to sha: -- no memory to apply the patch");
        return;
    }
    xfw_blob_reset();                    /* STAGE pages erased afresh */
    s_from_pos = s_out_off = s_page_fill = 0;
    uint32_t psize = s_lblob.psize;
    int r = detools_apply_patch_init(&ap, dt_from_read, dt_from_seek, psize, dt_to_write, NULL);
    for (uint32_t off = 0; r >= 0 && off < psize; off += 512) {
        uint32_t n = psize - off < 512 ? psize - off : 512;
        r = detools_apply_patch_process(&ap, (const uint8_t *)(XFW_BACKUP + off), n);
        NRF_WDT->RR[0] = WDT_RR_RR_Reload;
    }
    if (r >= 0) r = detools_apply_patch_finalize(&ap);
    if (r >= 0 && !out_flush()) r = -1;
    free(s_pagebuf);
    s_pagebuf = NULL;
    if (r < 0 || s_out_off != s_ses.size) {
        Serial.printf("update: the patch did not apply (%d, %lu of %lu bytes)\n", r,
                      (unsigned long)s_out_off, (unsigned long)s_ses.size);
        answer(s_ses.bearer, s_ses.from, s_ses.id, 500, "image does not hash to sha: -- the patch did not apply");
        return;
    }
    Serial.printf("update: patch applied, %lu bytes in STAGE\n", (unsigned long)s_out_off);
    xfw_blob_finish(s_lblob.sig85);      /* the same hash and approval as always */
}

static int lb_send(void *c, const uint8_t *f, int n)
{
    (void)c;
    int rc = s_cfg.lora_frame ? s_cfg.lora_frame(f, n) : -1;
    return rc == 0 ? XBLOB_SEND_OK : rc == -2 ? XBLOB_SEND_BUSY : -1;
}
static int lb_write(void *c, uint32_t off, const uint8_t *src, int len)
{
    (void)c;
    s_lblob_last_ms = s_lease_frame_ms = millis();
    return s_lblob.kind == XBLOB_KIND_DELTA ? backup_write(off, src, len) : xfw_blob_write(off, src, len);
}
static void lb_done(void *c, bool ok)
{
    (void)c;
    s_lblob_on = false;
    if (!ok) { Serial.println("xblob-l: the transfer ended without the image"); return; }
    if (s_lblob.kind == XBLOB_KIND_DELTA) apply_delta();
    else xfw_blob_finish(s_lblob.sig85);
}
static const xblob_ops_t k_lb_ops = { NULL, lb_send, NULL, lb_write, lb_done };

static void lblob_begin(void)
{
    if (!s_lb && !(s_lb = (xblob_t *)calloc(1, sizeof *s_lb))) {
        Serial.println("xblob-l: no memory -- the cmd:zfw text lane remains");
        return;
    }
    xfw_blob_reset();
    memset(s_backup_erased, 0, sizeof s_backup_erased);
    s_base_checked = false;
    s_lblob_on = true;
    s_lblob_last_ms = millis();
    xblob_recv_start_lane(&s_lblob, &k_lb_ops, s_ses.sha, s_ses.size, XBLOB_LANE_LORA, millis());
}

void xfw_lora_frame(const uint8_t *f, int len)
{
    if (!s_lblob_on || !s_ses.open) return;
    s_lblob_last_ms = s_lease_frame_ms = millis();
    xblob_rx(&s_lblob, f, len, millis());
    if (!s_base_checked && s_lblob_on && s_lblob.manifest_ok) {
        s_base_checked = true;
        if (s_lblob.kind == XBLOB_KIND_DELTA) {
            /* A delta overwrites BACKUP: never while an image is still on
             * probation (BACKUP is what would bring the station back), and
             * never against an image that is not the one it was made for. */
            bool ok = s_lblob.psize <= XFW_SLOT && !(s_probation && !s_proved) &&
                      base_matches(s_lblob.base8);
            if (!ok) {
                Serial.println("xblob-l: delta refused (base) -- asking for the full image");
                xblob_fail(&s_lblob, XBLOB_FAIL_BASE);
                lblob_begin();          /* and listen for the full one */
            }
        } else if (s_lblob.kind != XBLOB_KIND_FULL) {
            xblob_fail(&s_lblob, XBLOB_FAIL_BASE);
            lblob_begin();
        }
    }
}

bool xfw_lease_active(void) { return s_lease; }

/* cmd:zchan lora:xprs until:<ts> -- the lease (2.3). Answered on the channel
 * we are on; the move happens a few seconds later, so the answer leaves. */
static int cmd_zchan(const xprs_t *p, char *m, int mcap)
{
    if (!s_cfg.chan) { snprintf(m, mcap, "no channel lease on this board"); return 501; }
    char lora[12] = "", until[24] = "";
    xprs_get_str(p, "lora", lora, sizeof lora);
    xprs_get_str(p, "until", until, sizeof until);
    if (strcmp(lora, "xprs") != 0) { snprintf(m, mcap, "lora:xprs is the only transfer channel"); return 400; }
    uint32_t now = xauth_platform_now();
    if (!now) { snprintf(m, mcap, "this station has no clock yet"); return 503; }
    uint32_t end = until[0] ? xauth_ts_epoch(until) : now + LEASE_MAX_S;
    if (!end || end <= now) { snprintf(m, mcap, "until: is not ahead"); return 400; }
    if (end > now + LEASE_MAX_S) end = now + LEASE_MAX_S;
    s_lease_end_epoch = end;
    if (!s_lease) { s_lease_switch_due = true; s_lease_switch_at_ms = millis() + 3000; }
    s_lease_frame_ms = millis();
    snprintf(m, mcap, "on xprs for %lu min", (unsigned long)((end - now) / 60));
    return 200;
}

bool xfw_handle(xb_t *b, const xprs_t *p)
{
    char cmd[16] = "";
    if (!xprs_get_str(p, "cmd", cmd, sizeof cmd)) return false;

    /* The unsigned lanes: only meaningful inside a session an owner opened. */
    if (strcmp(cmd, "zfw") == 0)    return cmd_zfw(b, p);
    if (strcmp(cmd, "zfwsig") == 0) return cmd_zfwsig(b, p);
    if (strcmp(cmd, "zfwq") == 0)   return cmd_zfwq(b, p);
    if (strcmp(cmd, "update") != 0 && strcmp(cmd, "zdiag") != 0 && strcmp(cmd, "zchan") != 0) return false;

    /* The signed ones: one gate, the ESP32's (xprs_auth). */
    char id[8], from[16];
    int prev = 0;
    xauth_verdict_t v = xauth_check(p, s_cfg.call, id, from, &prev);
    if (!id[0]) xprs_id(p, id);    /* a refusal still names what it refused */
    switch (v) {
    case XAUTH_SILENT: return true;
    case XAUTH_403:    answer(b, from, id, 403, "not on this station's allow-list"); return true;
    case XAUTH_408: {
        /* Say what the two clocks read: from the ground that is the
         * difference between "set your clock" and "set mine". */
        char ts[24] = "", m[80];
        xprs_get_str(p, "ts", ts, sizeof ts);
        uint32_t now = xauth_platform_now();
        snprintf(m, sizeof m, now ? "stale: mine %lu, yours %s" : "this station has no clock yet",
                 (unsigned long)now, ts);
        answer(b, from, id, 408, m);
        return true; }
    case XAUTH_429:    answer(b, from, id, 429, "busy"); return true;
    case XAUTH_REPEAT: answer(b, from, id, prev, "repeat"); return true;
    case XAUTH_OK:     break;
    }
    char m[200] = "";
    int code = strcmp(cmd, "update") == 0 ? cmd_update(b, p, from, id, m, sizeof m)
             : strcmp(cmd, "zchan") == 0  ? cmd_zchan(p, m, sizeof m)
                                           : cmd_zdiag(m, sizeof m);
    xauth_remember(id, code);
    /* zdiag's words are fields; the others' a message. */
    if (strcmp(cmd, "zdiag") == 0) answer_f(b, from, id, code, m, NULL);
    else                           answer(b, from, id, code, m);
    return true;
}

void xfw_tick(uint32_t now_ms, bool radio_up)
{
    if (s_probation && !s_proved && radio_up && now_ms >= XFW_PROVE_MS) {
        /* Two minutes up with a radio: this image is worth keeping. The
         * proof is read at the next boot; nothing is written now, because
         * flash files are not writable with the SoftDevice up. */
        uint32_t v = 0;
        sd_power_gpregret_get(1, &v);
        sd_power_gpregret_set(1, GPREGRET2_PROVED);
        s_proved = true;
        Serial.printf("update: %s has proved itself -- kept at the next boot\n", XPRS_FW_VERSION);
    }
    if (s_lblob_due) { s_lblob_due = false; if (s_ses.open) lblob_begin(); }
    if (s_lblob_on) xblob_tick(&s_lblob, now_ms);
    {
        /* A LoRa session waits out a carrier's airtime ledger: six hours of
         * silence, not thirty minutes, before it is dropped. */
        uint32_t last = s_lblob_on && s_lblob_last_ms > s_ses.last_ms ? s_lblob_last_ms : s_ses.last_ms;
        uint32_t idle = s_lblob_on ? XFW_LORA_IDLE_MS : XFW_IDLE_MS;
        if (s_ses.open && now_ms - last > idle) {
            Serial.println("update: session idle -- dropped");
            s_lblob_on = false;
            session_close();
        }
    }
    /* The lease: move after the answer has left; come back at until:, after
     * ten minutes without a transfer frame, or (by not being written down)
     * at any reboot. */
    if (s_lease_switch_due && (int32_t)(now_ms - s_lease_switch_at_ms) >= 0) {
        s_lease_switch_due = false;
        if (s_cfg.chan && s_cfg.chan(true)) { s_lease = true; s_lease_frame_ms = now_ms; }
    }
    if (s_lease) {
        uint32_t ep = xauth_platform_now();
        if ((ep && ep >= s_lease_end_epoch) || now_ms - s_lease_frame_ms > LEASE_IDLE_MS) {
            Serial.println("update: channel lease over -- back to the configured channel");
            s_lease = false;
            if (s_cfg.chan) s_cfg.chan(false);
        }
    }
}

/* ── A self-test of the dangerous path, non-destructively ────────────────
 *
 * The console 'U'. Everything an install does to flash, with the SAME image
 * as its payload, so the board that reboots is byte-identical to the one
 * that started -- and proves the write path, the copier, the backup and the
 * probation/prove cycle without a chance of a brick.
 *
 *   1. copy the running image APP -> STAGE through words_write (the
 *      SoftDevice-up flash path an over-the-air chunk uses), and read it
 *      back: if STAGE != APP the write path is wrong and we stop here,
 *      having touched nothing that boots.
 *   2. write the probation note and run the copier BACKUP<-APP, APP<-STAGE,
 *      exactly as a real install does. The image is identical, so the board
 *      comes up, proves itself in two minutes, and xfw_init keeps it.
 *
 * What it does NOT exercise is the restore-the-backup branch, which would
 * need a deliberately broken image and a real risk; that branch is the same
 * copier this proves, pointed the other way. */
void xfw_selftest(void)
{
    uint32_t len = running_image_size();
    Serial.printf("selftest: running image is %lu bytes; copying to staging\n", (unsigned long)len);
    uint32_t pages = (len + XFW_PAGE - 1) / XFW_PAGE;
    for (uint32_t pg = 0; pg < pages; pg++) {
        if (!page_erase(XFW_STAGE + pg * XFW_PAGE)) { Serial.println("selftest: erase failed"); return; }
    }
    for (uint32_t off = 0; off < len; off += 256) {
        uint32_t n = len - off < 256 ? len - off : 256;
        if (!words_write(XFW_STAGE + off, (const uint32_t *)(XFW_APP + off), (n + 3) / 4)) {
            Serial.printf("selftest: write failed at +%lu\n", (unsigned long)off); return;
        }
        if ((off % 32768) == 0) { Serial.printf("selftest: %lu/%lu\n", (unsigned long)off, (unsigned long)len); Serial.flush(); }
    }
    if (memcmp((const void *)XFW_APP, (const void *)XFW_STAGE, len) != 0) {
        Serial.println("selftest: STAGE != APP after write -- the flash write path is WRONG");
        return;
    }
    Serial.println("selftest: staging verified byte-for-byte. Reinstalling the same image through the copier -- back in a moment on probation.");
    Serial.flush(); delay(50);
    sd_softdevice_disable();
    probation_write(s_boot, "selftest", len);
    __disable_irq();
    xfw_copier(XFW_BACKUP, XFW_APP, len, XFW_APP, XFW_STAGE, len);
}

const char *xfw_version(void) { return XPRS_FW_VERSION; }
bool xfw_probation(void) { return s_probation && !s_proved; }
void xfw_progress(uint32_t *got, uint32_t *of)
{
    *got = s_ses.open ? s_ses.got : 0;
    *of  = s_ses.open ? s_ses.nchunks : 0;
}
