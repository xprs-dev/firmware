/*
 * Installing firmware on a pole (XPRS.md 25.8), on a chip with no HTTP.
 *
 * The ESP32 boards take an image over HTTP (common/xprs_ota); this board has
 * no WiFi, so the image arrives the way everything else does here -- as XPRS
 * packets on LoRa or BLE, through whatever station is in range -- and the
 * rules are the same ones:
 *
 *   - an owner opens the door with a signed `cmd:update` (xprs_auth: on the
 *     allow-list, fresh, direct, not a repeat) naming the version, size and
 *     sha256 of what is coming;
 *   - the image itself comes unsigned, 160 bytes a packet (`cmd:zfw n:<i>
 *     m:<base85>`), into a staging area of flash; a stranger can waste
 *     airtime here and nothing else, because
 *   - the image arrives compressed (a zlib stream, fwz.h), and nothing is
 *     installed until the whole stream hashes to what the owner named AND
 *     the publisher's approval (`cmd:zfwsig`, a signature over
 *     "xprsfwz1 <board> <version> <size> <sha256>" of the stream by the
 *     pinned fwkey) verifies -- xprs_ota's check, with the word that says
 *     the bytes are compressed -- AND it inflates whole to a bootable image;
 *   - the running image is compressed aside before the new one is inflated
 *     in, and a new image that has not proved itself within three boots is
 *     inflated back.
 *
 * `cmd:zfwq` asks which packets are still missing, so a pusher resends
 * exactly those; `cmd:zdiag` answers with what a person would climb up to
 * read.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

extern "C" {
#include "xprs.h"
#include "xprsbearer.h"
}

typedef struct {
    const char *board;                       /* "sensecap-p1-pro", as in the approval line */
    const char *call;                        /* this station's callsign */
    int (*sign)(char *wire, int len, int cap);  /* sig: on our answers */
    void (*flush)(uint32_t ms);              /* tick the bearers for this long before a reset */

    /* ── docs/update-carriers.md: optional, NULL on a board without them ──
     * XBLOB-L on XPRS LoRa (2.4): [lora] is the LoRa bearer (a cmd:update
     * heard on it is answered with START(tag) when [lora_is_xprs] says the
     * radio is on XPRS LoRa), [lora_frame] puts one binary frame on the air
     * through the ledger: 0 sent, -2 not now, -1 not possible. */
    xb_t *lora;
    bool (*lora_is_xprs)(void);
    int  (*lora_frame)(const uint8_t *f, int len);
    /* cmd:zchan's lease (2.3): move the radio live to XPRS LoRa (true) or
     * back to the configured mode (false). Nothing is written to config. */
    bool (*chan)(bool xprs);
} xfw_cfg_t;

/* An XBLOB-L frame heard on LoRa (byte 0 = 0x42). */
void xfw_lora_frame(const uint8_t *f, int len);
/* True while a cmd:zchan lease holds the radio on XPRS LoRa. */
bool xfw_lease_active(void);

/* Before the SoftDevice: reads the probation file, and either clears it
 * (last boot proved itself), restores the previous image (three boots and
 * nothing proved) or leaves it for this boot to prove. */
void xfw_init(const xfw_cfg_t *cfg, uint32_t boot_epoch);

/* A t:command addressed to us, heard directly on [b]. True when consumed. */
bool xfw_handle(xb_t *b, const xprs_t *p);

/* The same handler, reached over a 1:1 GATT link instead of the broadcast
 * plane (docs/ble5-gatt.md): the private, connection-speed path a bulk image
 * belongs on. [reply] sends one answer wire back over the link. The command
 * is the same t:command, verified the same way -- a connection is private,
 * not authentic (ble5-gatt.md), so the signature still decides. */
typedef void (*xfw_reply_fn)(const char *wire, int len);
void xfw_gatt_rx(const char *wire, int len, xfw_reply_fn reply);

/* ── XBLOB fast path (docs/ble5-gatt.md) ────────────────────────────────
 * The 1:1 GATT bulk transfer fills STAGE faster than cmd:zfw; the signed
 * cmd:update trust chain and try_install are unchanged. */
bool xfw_pending(uint8_t sha_out[32], uint32_t *size_out);
void xfw_blob_reset(void);
int  xfw_blob_write(uint32_t off, const uint8_t *src, int len);
void xfw_blob_finish(const char *sig85);

/* From the station loop: probation proving, session expiry. */
void xfw_tick(uint32_t now_ms, bool radio_up);

/* The console self-test: exercise the whole flash path with the same
 * image as payload, then reboot into it on probation. Non-destructive. */
void xfw_selftest(void);
/* The console 'Y': the RAM inflater into BACKUP, compared with APP; resets. */
void xfw_inflate_probe(void);
/* The console 'Q': erase the bootloader settings page, reset. */
void xfw_settings_probe(void);
/* The console 'S': the bootloader settings page's first words. */
void xfw_settings_dump(void);

const char *xfw_version(void);
bool        xfw_probation(void);
/* For the status line: chunks received / expected, 0/0 when idle. */
void        xfw_progress(uint32_t *got, uint32_t *of);
