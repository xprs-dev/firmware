/**
 * @file xprs_config.c
 * @brief Station configuration store + config.ini + browser editor.
 */

#include "xprs_config.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_http_server.h"
#include "xprs_core.h"

static const char *TAG = "xprs_config";

#define NVS_NS "xprscfg"

/* The known keys, cached in RAM. Values are small; the nsec is the largest
 * at 63 characters.
 *
 * Each value is held in a block its own size, not in 80 bytes per key: on
 * the C3, whose static data, stacks and heap share one SRAM, eighty-odd keys
 * at 80 bytes were 6 KB, nearly all of it empty. xcfg_get() hands out the
 * pointer and callers keep it, so a block is never freed: a new value that
 * fits is copied into the old block, and one that does not gets a new block
 * while the old one stays where it is. That is bounded by how often a
 * setting grows, which is rarely, and it is what keeps a held pointer valid.
 * Internal RAM, not PSRAM: values are read while flash is being written. */
#define CFG_VAL_MAX 80
typedef struct { const char *key; char *val; uint8_t cap; bool loaded; } cfg_entry_t;

static cfg_entry_t s_cfg[] = {
    { "name",      NULL, 0, false },
    { "nsec",      NULL, 0, false },
    { "wifi_on",   NULL, 0, false },
    { "ssid",      NULL, 0, false },
    { "pass",      NULL, 0, false },
    { "espnow_on", NULL, 0, false },
    /* The station's profile (docs/profiles.md): "default" (ESP-NOW on the
     * WiFi channel at 1 Mbps, every function on) or "longrange" (ESP-NOW's
     * own channel and the long-range PHY, a repeater and archiver). Then
     * ESP-NOW's channel (the home channel in long range, the channel of a
     * station with no router otherwise), the window a long-range station on
     * a router spends on its home channel each second (docs/espnow.md), and
     * the WiFi country, which decides whether channel 13 is allowed. */
    { "profile",    NULL, 0, false },
    { "espnow_ch",  NULL, 0, false },
    { "espnow_win", NULL, 0, false },
    { "wifi_country", NULL, 0, false },
    { "share_on",  NULL, 0, false },
    { "digi_on",   NULL, 0, false },
    { "bridge_on", NULL, 0, false },
    { "igate_on",  NULL, 0, false },
    { "index_on",  NULL, 0, false },
    /* Always-on scale (XPRS.md 12.9.4, 36.9.4): keeps everything it is
     * handed, is asked by many stations, and sizes its spool to the volume
     * rather than to a pocket device's budget. Off by default -- these are
     * budgets a station spends on other people. It is NOT announced: a peer
     * reads the `count:` and `uptime:` already on every beacon.
     * `index_super` is the old name, still read so a configured board keeps
     * its budgets across the update. */
    { "index_always_on", NULL, 0, false },
    { "index_super", NULL, 0, false },
    /* Archivers this station pulls from by name, comma separated. Discovery
     * from a `serve:archive` beacon covers whoever is in earshot; this covers
     * the one on the far side of a hub, which a board will never hear a
     * beacon from (36.12.2). `supers` is the old name. */
    { "archivers", NULL, 0, false },
    { "supers",    NULL, 0, false },
    { "ntp",       NULL, 0, false },
    { "ap_on",     NULL, 0, false },
    /* The screen: a board that has one may still run dark when its RAM is
     * wanted for a radio (the Heltec carrying XPRS-WiFi). */
    { "screen_on", NULL, 0, false },
    { "ap_ssid",   NULL, 0, false },
    { "tz",        NULL, 0, false },
    /* Empty `tz` means found out automatically (common/xprs_tz); `tz_auto`
     * = no declines the lookup, and `tz_seen` is the last answer, kept so a
     * reboot starts with it rather than with UTC. Internal: not in the ini. */
    { "tz_auto",   NULL, 0, false },
    { "tz_seen",   NULL, 0, false },
    /* Seconds between a sensor board's readings on the air (xapp_board_t
     * .report); empty is the board's default, 0 stops them. */
    { "report_s",  NULL, 0, false },
    /* Over-the-air updates (XPRS.md 25.8) and who may ask for one (25.4).
     * `fwkey` is the x-only key whose signature makes an image installable
     * here; `own1..own4` are the callsign-deriving npubs allowed to command
     * this station. Both are re-writable with a cable on purpose: a lost
     * key must be a ladder, never a brick. */
    { "fwkey",     NULL, 0, false },
    { "fwurl",     NULL, 0, false },
    { "fwchan",    NULL, 0, false },
    { "fwauto",    NULL, 0, false },
    /* Scripts (common/xprs_script). A DIFFERENT publisher key from `fwkey`,
     * so "may publish panels for this station" can be delegated without also
     * delegating "may reflash it". Unset falls back to fwkey; with neither
     * set nothing verifies and no script runs. */
    { "scripts_on", NULL, 0, false },
    { "scriptkey",  NULL, 0, false },
    /* The Reticulum uplink (xprs_bearer_rns): where this archiver dials to
     * be reachable over RNS, and how hard it may lean on that link. */
    { "rns_hub",     NULL, 0, false },
    { "ble_on",      NULL, 0, false },
    { "rns_pace_ms", NULL, 0, false },
    /* Seconds between announces of this station's destination, which a
     * public hub rations per destination (xprs_bearer_rns). Empty: an hour
     * on a public hub, every wire on a hub at a private address. */
    { "rns_ann_s",   NULL, 0, false },
    /* The LoRa radio's manners (docs/API.md, "the hour and the reserve").
     * lora_pace_ms was read by xprs_app for a year without being in this
     * table, so xcfg_get() answered NULL and the operator override never
     * once fired -- a key must exist HERE, in s_ini_map and in the ini
     * template, or it is dead. Same lesson for the echo and BLE-digipeat
     * keys below. NVS caps a key at 15 characters. */
    /* Which LoRa network the radio shares a channel with: xprs,
     * meshtastic (the default) or meshcore. Read at start, and changed
     * live afterwards (`cfg lora <mode>`). */
    { "lora_mode",    NULL, 0, false },
    { "lora_region",  NULL, 0, false },
    { "lora_freq_hz", NULL, 0, false },
    { "lora_pace_ms", NULL, 0, false },
    { "lora_duty_ms", NULL, 0, false },
    { "lora_resv_ms", NULL, 0, false },
    { "lora_profile", NULL, 0, false },
    /* The modulation, for a channel whose preset this firmware does not
     * carry: MeshCore's are regional and they change. Empty = the mode's
     * own, which is what almost every station wants. */
    { "lora_sf",      NULL, 0, false },
    { "lora_bw_khz",  NULL, 0, false },
    /* The sync word, 0 = the mode's own. Neither Meshtastic nor MeshCore
     * exposes its own (0x2B and 0x12 are constants in their firmware), so
     * this is the only way to ask the one question that decides what a
     * shared channel is worth: does the chip reject a frame whose sync word
     * is not the one it was set to (docs/lora.md). */
    { "lora_sync",    NULL, 0, false },
    /* The channel `both` mode puts the two foreign networks on. Separate
     * from the four keys above because those move EVERY mode, which is what
     * they are for: a boot mode's channel once followed the radio into the
     * other two, and that is the bug these keys exist not to repeat.
     *
     * ONE key, not five, and the saving is the reason. Every cached key
     * costs 88 bytes of internal RAM whether it is set or not, so five of
     * them cost 440 to hold values like "8" and "62" -- enough to cost the
     * Heltec V3 its UI task and the T-Deck its MeshCore worker, both
     * measured on the bench on 2026-10-03. It also reads better: a channel
     * is ONE thing and its parts are meaningless apart, which is how
     * MeshCore's own nodes state theirs (`get radio` answers
     * `869.6179809,62.5,8,5`).
     *
     * Not compiled at all on a board without PSRAM, because `both` mode
     * cannot run there (docs/lora.md section 11): a board that cannot have
     * the feature does not pay for its settings either. */
#if !defined(ESP_PLATFORM) || defined(CONFIG_SPIRAM)
    { "both_ch",      NULL, 0, false },
#endif
    /* 9.11.1: whether this station's LoRa counts as a local bearer (a
     * building's own mesh) and may carry scope:local; default no. */
    { "lora_local",   NULL, 0, false },
    /* Seconds the survey listens on each mode (14.8): `cfg survey`. */
    { "lora_survey_s",NULL, 0, false },
    /* Empty: each network waits by its own contention rule. */
    { "lora_detect_s",NULL, 0, false },
    /* Serve two networks by taking turns on the one radio: a list of
     * modes, and how long each turn lasts at least. Empty = one network,
     * which is what most stations want (docs/lora.md). */
    { "lora_rotate",  NULL, 0, false },
    { "lora_rotate_s",NULL, 0, false },
    /* Meshtastic on the same radio (docs/lora.md): the repeater, the
     * bridge, how many XPRS broadcasts an hour it mirrors onto LongFast,
     * and how often this station's node re-announces itself. */
    { "mt_repeat",    NULL, 0, false },
    { "mt_bridge",    NULL, 0, false },
    { "mt_bcast_hr",  NULL, 0, false },
    { "mt_ni_min",    NULL, 0, false },
    /* The same four for MeshCore, read when `lora_mode` is `meshcore`.
     * Separate keys because the two bridges are separate: a station may
     * repeat on one network and only bridge on the other. */
    { "mc_repeat",    NULL, 0, false },
    { "mc_bridge",    NULL, 0, false },
    { "mc_bcast_hr",  NULL, 0, false },
    { "mc_advert_min",NULL, 0, false },
    { "echo_on",       NULL, 0, false },
    { "echo_quiet_ms", NULL, 0, false },
    { "echo_gap_ms",   NULL, 0, false },
    { "digi_ble_on",   NULL, 0, false },
    /* XPRS.md 25.9, the policy an owner sets over the air: who may
     * originate through this station (`use`), whose traffic leaves first
     * (`first`), what it announces it does (`serve`, empty = the default),
     * and the ts: of the last policy command accepted -- a later command
     * must be strictly newer or it is a replay (25.9). */
    { "use",       NULL, 0, false },
    { "first",     NULL, 0, false },
    { "serve",     NULL, 0, false },
    /* XPRS.md 11.9 and 25.3: whose standing alerts this station gives to
     * newcomers. `owner` (empty is the same) or `open`. */
    { "alerts",    NULL, 0, false },
    /* XPRS.md 11.9 and 13.0.2: `no` when the owner closed this archiver to
     * newcomers; empty or `yes` hands the decision back to the station. */
    { "room",      NULL, 0, false },
    /* XPRS.md 11.9.1, the check-in point the owner set (xprs_checkin/xci.c
     * reads and writes these): its tag: labels (empty = closed), its badge,
     * its welcome, and the event running at it -- title, badge, and the
     * epoch it ends. */
    { "ci_tag",    NULL, 0, false },
    { "ci_file",   NULL, 0, false },
    { "ci_m",      NULL, 0, false },
    { "ci_title",  NULL, 0, false },
    { "ci_efile",  NULL, 0, false },
    { "ci_until",  NULL, 0, false },
    { "polts",     NULL, 0, false },
    /* The callsign each owner claimed with. The npub beside it is what a
     * signature is checked against; this is what 25.9's `owner:` reports,
     * because a key does not say whether its holder is a person (X1) or a
     * station (X3) -- section 3 makes that the holder's own choice, so
     * deriving it back invents one. Empty for an entry set with a cable. */
    { "own1c",     NULL, 0, false },
    { "own2c",     NULL, 0, false },
    { "own3c",     NULL, 0, false },
    { "own4c",     NULL, 0, false },
    { "own1",      NULL, 0, false },
    { "own2",      NULL, 0, false },
    { "own3",      NULL, 0, false },
    { "own4",      NULL, 0, false },
};
#define CFG_N (sizeof(s_cfg) / sizeof(s_cfg[0]))

/* Put [v] into [e]'s block, or a new one if it does not fit (see above:
 * the old block is kept, never freed). False when there is no memory. */
static bool cfg_store(cfg_entry_t *e, const char *v)
{
    size_t n = strnlen(v, CFG_VAL_MAX - 1);
    if (!e->val || n + 1 > e->cap) {
        /* Rounded up, so a value that grows by a character or two reuses
         * its block instead of taking another. */
        size_t cap = (n + 1 + 15) & ~(size_t)15;
        if (cap > CFG_VAL_MAX) cap = CFG_VAL_MAX;
        char *b = heap_caps_malloc(cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!b) return false;
        e->val = b;
        e->cap = (uint8_t)cap;
    }
    memcpy(e->val, v, n);
    e->val[n] = 0;
    return true;
}

static cfg_entry_t *find(const char *key)
{
    for (size_t i = 0; i < CFG_N; i++)
        if (strcmp(s_cfg[i].key, key) == 0) return &s_cfg[i];
    return NULL;
}

esp_err_t xcfg_init(void)
{
    nvs_handle_t nvs;
    esp_err_t ret = nvs_open(NVS_NS, NVS_READONLY, &nvs);
    if (ret == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;   /* nothing saved yet */
    if (ret != ESP_OK) return ret;
    for (size_t i = 0; i < CFG_N; i++) {
        char v[CFG_VAL_MAX];
        size_t len = sizeof v;
        if (nvs_get_str(nvs, s_cfg[i].key, v, &len) == ESP_OK &&
            cfg_store(&s_cfg[i], v))
            s_cfg[i].loaded = true;
    }
    nvs_close(nvs);
    return ESP_OK;
}

const char *xcfg_get(const char *key, const char *def)
{
    cfg_entry_t *e = find(key);
    if (e && e->loaded && e->val && e->val[0]) return e->val;
    return def;
}

bool xcfg_long_range(void)
{
    const char *v = xcfg_get("profile", "default");
    return v && strcmp(v, "longrange") == 0;
}

bool xcfg_get_bool(const char *key, bool def)
{
    const char *v = xcfg_get(key, NULL);
    if (!v) return def;
    return v[0] == 'y' || v[0] == 'Y' || v[0] == 't' || v[0] == 'T' ||
           v[0] == '1';
}

esp_err_t xcfg_set(const char *key, const char *value)
{
    cfg_entry_t *e = find(key);
    if (!e) return ESP_ERR_INVALID_ARG;
    if (!value) value = "";
    if (!cfg_store(e, value)) return ESP_ERR_NO_MEM;
    e->loaded = true;

    nvs_handle_t nvs;
    esp_err_t ret = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (ret != ESP_OK) return ret;
    if (value[0])
        ret = nvs_set_str(nvs, key, value);
    else
        ret = nvs_erase_key(nvs, key);   /* empty = gone */
    if (ret == ESP_OK || ret == ESP_ERR_NVS_NOT_FOUND) ret = nvs_commit(nvs);
    nvs_close(nvs);
    return ret;
}

esp_err_t xcfg_set_bool(const char *key, bool value)
{
    return xcfg_set(key, value ? "yes" : "no");
}

/* ---- config.ini --------------------------------------------------------- */

int xcfg_ini_render(char *buf, size_t cap)
{
    return snprintf(buf, cap,
        "; XPRS station configuration\n"
        "; Save this file and the station restarts with the new settings.\n"
        "\n"
        "[station]\n"
        "; A friendly name for this device.\n"
        "name = %s\n"
        "; Paste an nsec here to give the station that identity. The value\n"
        "; is consumed on restart and never shown back in this file.\n"
        "nsec = \n"
        "\n"
        "[wifi]\n"
        "enabled = %s\n"
        "ssid = %s\n"
        "password = %s\n"
        "\n"
        "[espnow]\n"
        "enabled = %s\n"
        "\n"
        "[digipeater]\n"
        "; Re-air packets heard on ESP-NOW back onto ESP-NOW.\n"
        "enabled = %s\n"
        "\n"
        "[bridge]\n"
        "; Carry LAN traffic onto the ESP-NOW radio.\n"
        "enabled = %s\n"
        "\n"
        "[lora]\n"
        "; mode: which LoRa network this radio shares a channel with, read\n"
        ";   at start. xprs = XPRS's own channel (SF7, 125 kHz: eu 869.5,\n"
        ";   eu-g1 868.2, us 903.9, au 917.0 MHz). meshtastic = Meshtastic's\n"
        ";   LongFast, repeating and bridging Meshtastic (eu 869.525, us\n"
        ";   906.875, au 919.875 MHz). meshcore = MeshCore's own channel\n"
        ";   (SF8, 62.5 kHz, sync 0x12, eu 869.618 MHz), carrying XPRS as\n"
        ";   a RAW_CUSTOM payload their repeaters hear but do not relay.\n"
        ";   both = Meshtastic AND MeshCore at once, on ONE channel you\n"
        ";   configure in [both] below. Stations in different modes do not\n"
        ";   hear each other on LoRa, and neither do the two networks\n"
        ";   unless somebody has put them on one channel -- which is what\n"
        ";   `both` needs and cannot do for you.\n"
        "; profile = far: SF9, xprs mode only. Empty keys take the region's\n"
        "; own figures. local = yes lets scope:local on LoRa.\n"
        "; sf / bw_khz: the modulation, for following neighbours onto a\n"
        ";   channel this firmware carries no preset for -- MeshCore's are\n"
        ";   regional and they change. Empty = the mode's own, which is\n"
        ";   what almost every station wants; a radio set to another\n"
        ";   modulation is deaf to everyone on the default.\n"
        "mode = %s\n"
        "profile = %s\n"
        "sf = %s\n"
        "bw_khz = %s\n"
        "region = %s\n"
        "frequency = %s\n"
        "duty_ms = %s\n"
        "reserve_ms = %s\n"
        "pace_ms = %s\n"
        "local = %s\n"
        "; survey_s: seconds `cfg survey` listens on each mode before it\n"
        ";   says who is out there. Nothing is transmitted while it runs.\n"
        "; detect_s: the same for `cfg detect`, which ASKS -- one small\n"
        ";   packet on each mesh mode, so a repeater answers by carrying\n"
        ";   it (listening alone is not enough: those networks are quiet\n"
        ";   for hours at a time). Empty means each network waits by its\n"
        ";   own rule -- meshcore 8s, xprs 10s, meshtastic 20s because\n"
        ";   its backoff makes the CLOSEST node wait longest -- and every\n"
        ";   mode ends the moment it has an answer.\n"
        "survey_s = %s\n"
        "detect_s = %s\n"
        "; rotate: serve two networks by taking turns, e.g.\n"
        ";   `rotate = meshtastic,meshcore`. There is ONE receiver, so a\n"
        ";   station on one network is deaf to the other while it is\n"
        ";   there, and neither network holds anything for a node that\n"
        ";   was not listening. Outbound traffic and discovery survive a\n"
        ";   rotation; an inbound direct message often does not, and a\n"
        ";   channel message aired while we are away is gone. Two boards,\n"
        ";   one per network, is still the reliable answer. Empty = off.\n"
        "; rotate_s: the shortest turn, seconds (default 25, chosen from\n"
        ";   the other networks' retry budgets -- see docs/lora.md).\n"
        "; sync: the sync word, hex, 0 or empty = the mode's own (xprs and\n"
        ";   meshcore 0x12, meshtastic 0x2B). Set it only to find out what\n"
        ";   this chip does with a mismatched one: neither foreign firmware\n"
        ";   lets its own be changed.\n"
        "rotate = %s\n"
        "rotate_s = %s\n"
        "sync = %s\n"
        "\n"
        "[both]\n"
        "; The one channel `[lora] mode = both` puts the two foreign\n"
        "; networks on, so that one receiver can hear them both. All four\n"
        "; channel = <freq>,<bw_khz>,<sf>,<sync>[,<preamble>] -- one\n"
        ";   setting, because a channel is one thing and its parts mean\n"
        ";   nothing apart. Frequency in MHz or hertz, sync in hex,\n"
        ";   preamble optional (16). The order is the one a MeshCore node\n"
        ";   answers `get radio` with, plus the sync word.\n"
        ";     channel = 869.618,62,8,12\n"
        "; There is no default and there cannot be one: it is whichever\n"
        "; channel YOU put Meshtastic and MeshCore on. The sync word is\n"
        "; the part that decides which side needs rebuilding, because\n"
        "; neither of their firmwares lets its own be changed.\n"
        "; Needs PSRAM -- two bridges and a 6 KB task.\n"
        ";\n"
        "; What this costs, said once and plainly: a stock Meshtastic node\n"
        "; is on 869.525 at SF11/250 kHz with sync 0x2B and a stock\n"
        "; MeshCore node on 869.618 at SF8/62.5 kHz with sync 0x12, and\n"
        "; NEITHER firmware exposes its sync word. So whichever sync you\n"
        "; pick here, the other network's nodes need a rebuilt firmware to\n"
        "; turn up, and one network pays for the other's modulation. One\n"
        "; hour of airtime now serves two networks at once instead of in\n"
        "; turn, so the budget drains faster than either alone.\n"
        "; A station that would rather reach the two networks AS THEY ARE\n"
        "; takes turns on them instead ([lora] rotate above), and a site\n"
        "; that wants both reliably runs two boards.\n"
        "channel = %s\n"
        "\n"
        "[meshtastic]\n"
        "; Relay Meshtastic traffic, and translate messages both ways.\n"
        "repeat = %s\n"
        "bridge = %s\n"
        "broadcasts_per_hour = %s\n"
        "nodeinfo_min = %s\n"
        "\n"
        "[meshcore]\n"
        "; The same, on MeshCore's channel, when [lora] mode = meshcore.\n"
        "; advert_min: how often an XPRS callsign this station speaks for\n"
        ";   re-advertises itself, which is how a MeshCore user finds it.\n"
        "repeat = %s\n"
        "bridge = %s\n"
        "broadcasts_per_hour = %s\n"
        "advert_min = %s\n"
        "\n"
        "[igate]\n"
        "; Carry ESP-NOW traffic onto the LAN (toward the internet side).\n"
        "enabled = %s\n"
        "\n"
        "[archiver]\n"
        "; Keep every packet heard, answer cmd:history, hold mail.\n"
        "enabled = %s\n"
        "\n"
        "[share]\n"
        "; This browser editor itself.\n"
        "enabled = %s\n"
        "\n"
        "[hotspot]\n"
        "; The walk-up WiFi: an open network whose sign-in page is the chat.\n"
        "enabled = %s\n"
        "ssid = %s\n"
        "\n"
        "[time]\n"
        "; NTP server (community pool by default) and the time zone. Leave\n"
        "; tz empty and the station finds its zone itself once it reaches the\n"
        "; internet: it asks worldtimeapi.org, then ip-api.com, which see its\n"
        "; public address, and follows daylight saving. Set an offset such as\n"
        "; +01:00 or -05:30 to pin it instead, or auto = no to never ask.\n"
        "server = %s\n"
        "tz = %s\n"
        "auto = %s\n"
        "\n"
        "[report]\n"
        "; A board with sensors reports them as t:observation (XPRS.md 15).\n"
        "; Seconds between reports; empty keeps the board's default, 0 stops\n"
        "; them, and anything under 10 is taken as 10.\n"
        "every = %s\n"
        "\n"
        "[update]\n"
        "; Firmware updates over the air (XPRS.md 25.8). `key` is the public\n"
        "; half whose signature makes an image installable on this station;\n"
        "; an image signed by anybody else is refused before a byte is\n"
        "; written. `source` is where to look, `channel` which line to\n"
        "; follow, and `auto` whether to check on a timer or only when asked.\n"
        "key = %s\n"
        "source = %s\n"
        "channel = %s\n"
        "auto = %s\n"
        "\n"
        "[policy]\n"
        "; XPRS.md 25.9, also settable over the air by an owner.\n"
        "; use:   who may originate traffic through this station --\n"
        ";        all | listed | owners | none. `listed` is the owners\n"
        ";        together with everyone in `first`. sos and warning are\n"
        ";        aired for anybody whatever this says.\n"
        "; first: callsigns whose traffic leaves ahead of everyone else's.\n"
        "; serve: what this station announces it does; empty is the\n"
        ";        default (archive). There is no word above it: a peer\n"
        ";        judges scale from count: and uptime: (12.9.4).\n"
        "; alerts: whose standing alerts (XPRS.md 25.3) are given to\n"
        ";        newcomers: owner (the default) or open.\n"
        "; room:  no closes this archiver to newcomers (XPRS.md 13.0.2);\n"
        ";        empty or yes lets the station decide by its own count.\n"
        "use = %s\n"
        "first = %s\n"
        "serve = %s\n"
        "alerts = %s\n"
        "room = %s\n"
        "\n"
        "[owners]\n"
        "; npubs allowed to command this station: update, reboot, and any\n"
        "; other actuation. A command from anybody else is discarded, and one\n"
        "; from a station we can identify but do not permit gets a refusal.\n"
        "; Empty means nobody may -- the station still answers questions.\n"
        "one = %s\n"
        "two = %s\n"
        "three = %s\n"
        "four = %s\n",
        xcfg_get("name", ""),
        xcfg_get_bool("wifi_on", true) ? "yes" : "no",
        xcfg_get("ssid", ""),
        xcfg_get("pass", ""),
        xcfg_get_bool("espnow_on", true) ? "yes" : "no",
        xcfg_get_bool("digi_on", true) ? "yes" : "no",
        xcfg_get_bool("bridge_on", true) ? "yes" : "no",
        xcfg_get("lora_mode", "meshtastic"),
        xcfg_get("lora_profile", ""),
        xcfg_get("lora_sf", ""),
        xcfg_get("lora_bw_khz", ""),
        xcfg_get("lora_region", "eu"),
        xcfg_get("lora_freq_hz", ""),
        xcfg_get("lora_duty_ms", ""),
        xcfg_get("lora_resv_ms", ""),
        xcfg_get("lora_pace_ms", ""),
        xcfg_get_bool("lora_local", false) ? "yes" : "no",
        xcfg_get("lora_survey_s", "60"),
        xcfg_get("lora_detect_s", ""),
        xcfg_get("lora_rotate", ""),
        xcfg_get("lora_rotate_s", ""),
        xcfg_get("lora_sync", ""),
        xcfg_get("both_ch", ""),
        xcfg_get_bool("mt_repeat", true) ? "yes" : "no",
        xcfg_get_bool("mt_bridge", true) ? "yes" : "no",
        xcfg_get("mt_bcast_hr", ""),
        xcfg_get("mt_ni_min", ""),
        xcfg_get_bool("mc_repeat", true) ? "yes" : "no",
        xcfg_get_bool("mc_bridge", true) ? "yes" : "no",
        xcfg_get("mc_bcast_hr", ""),
        xcfg_get("mc_advert_min", ""),
        xcfg_get_bool("igate_on", true) ? "yes" : "no",
        xcfg_get_bool("index_on", true) ? "yes" : "no",
        xcfg_get_bool("share_on", false) ? "yes" : "no",
        xcfg_get_bool("ap_on", true) ? "yes" : "no",
        xcfg_get("ap_ssid", ""),
        xcfg_get("ntp", "pool.ntp.org"),
        xcfg_get("tz", ""),
        xcfg_get_bool("tz_auto", true) ? "yes" : "no",
        xcfg_get("report_s", ""),
        xcfg_get("fwkey", ""),
        xcfg_get("fwurl", ""),
        xcfg_get("fwchan", "stable"),
        xcfg_get_bool("fwauto", false) ? "yes" : "no",
        xcfg_get("use", "all"),
        xcfg_get("first", ""),
        xcfg_get("serve", ""),
        xcfg_get("alerts", "owner"),
        xcfg_get("room", ""),
        xcfg_get("own1", ""),
        xcfg_get("own2", ""),
        xcfg_get("own3", ""),
        xcfg_get("own4", ""));
}

/* section + key -> NVS key. */
static const struct { const char *sec, *ini, *key; } s_ini_map[] = {
    { "station", "name",     "name" },
    { "station", "nsec",     "nsec" },
    { "wifi",    "enabled",  "wifi_on" },
    { "wifi",    "ssid",     "ssid" },
    { "wifi",    "password", "pass" },
    { "espnow",  "enabled",  "espnow_on" },
    { "espnow",  "channel",  "espnow_ch" },
    { "station", "profile",  "profile" },
    { "espnow",  "window_ms", "espnow_win" },
    { "wifi",    "country",  "wifi_country" },
    { "share",   "enabled",  "share_on" },
    { "digipeater", "enabled", "digi_on" },
    { "bridge",  "enabled",  "bridge_on" },
    { "igate",   "enabled",  "igate_on" },
    { "archiver", "enabled",  "index_on" },
    { "archiver", "always_on", "index_always_on" },
    { "archiver", "archivers", "archivers" },
    /* The names these two had before 12.9.4's qualities replaced the word
     * `super`. Kept so an existing xprs.ini keeps working. */
    { "archiver", "super",    "index_super" },
    { "archiver", "supers",   "supers" },
    /* The section was called [indexer] until 2026-11-06. An xprs.ini written
     * by an older build, or by hand from older docs, still applies. */
    { "indexer", "enabled",  "index_on" },
    { "indexer", "always_on", "index_always_on" },
    { "indexer", "archivers", "archivers" },
    { "indexer", "super",    "index_super" },
    { "indexer", "supers",   "supers" },
    /* The hub this station DIALS OUT to. It was in the cache and nowhere in
     * this map, so it could only be set from a serial console -- which a box
     * beside a router does not have a cable to. An always-on archiver is
     * never port-forwarded; it dials out, and this is the line that says
     * where. */
    { "rns",     "hub",      "rns_hub" },
    { "rns",     "pace_ms",  "rns_pace_ms" },
    { "rns",     "announce_s", "rns_ann_s" },
    /* The radio's region decides the channel, the hourly airtime budget and
     * the slice held back for sos -- see docs/API.md. */
    { "lora",    "mode",     "lora_mode" },
    { "lora",    "profile",  "lora_profile" },
    { "lora",    "sf",       "lora_sf" },
    { "lora",    "bw_khz",   "lora_bw_khz" },
    { "lora",    "region",   "lora_region" },
    { "lora",    "frequency","lora_freq_hz" },
    { "lora",    "pace_ms",  "lora_pace_ms" },
    { "lora",    "duty_ms",  "lora_duty_ms" },
    { "lora",    "reserve_ms","lora_resv_ms" },
    { "lora",    "local",    "lora_local" },
    { "lora",    "survey_s", "lora_survey_s" },
    { "lora",    "detect_s", "lora_detect_s" },
    { "lora",    "rotate",   "lora_rotate" },
    { "lora",    "rotate_s", "lora_rotate_s" },
    { "lora",    "sync",     "lora_sync" },
#if !defined(ESP_PLATFORM) || defined(CONFIG_SPIRAM)
    { "both",    "channel",  "both_ch" },
#endif
    { "meshtastic", "repeat", "mt_repeat" },
    { "meshtastic", "bridge", "mt_bridge" },
    { "meshtastic", "broadcasts_per_hour", "mt_bcast_hr" },
    { "meshtastic", "nodeinfo_min", "mt_ni_min" },
    { "meshcore", "repeat", "mc_repeat" },
    { "meshcore", "bridge", "mc_bridge" },
    { "meshcore", "broadcasts_per_hour", "mc_bcast_hr" },
    { "meshcore", "advert_min", "mc_advert_min" },
    { "echo",    "enabled",  "echo_on" },
    { "echo",    "quiet_ms", "echo_quiet_ms" },
    { "echo",    "gap_ms",   "echo_gap_ms" },
    { "digipeater", "ble",   "digi_ble_on" },
    /* Bluetooth. On by default, and the one thing a router-side station
     * turns off: the controller is what pays for the hub socket. */
    { "ble",     "enabled",  "ble_on" },
    { "hotspot", "enabled",  "ap_on" },
    { "hotspot", "ssid",     "ap_ssid" },
    { "time",    "server",   "ntp" },
    { "time",    "tz",       "tz" },
    { "time",    "auto",     "tz_auto" },
    { "report",  "every",    "report_s" },
    { "update",  "key",      "fwkey" },
    { "update",  "source",   "fwurl" },
    { "update",  "channel",  "fwchan" },
    { "update",  "auto",     "fwauto" },
    /* Scripts are signed by a DIFFERENT key from firmware, on purpose. It
     * lets an operator delegate "may publish panels for this station" without
     * also delegating "may reflash the roof". Unset falls back to fwkey. */
    { "scripts", "enabled",  "scripts_on" },
    { "scripts", "key",      "scriptkey" },
    { "policy",  "use",      "use" },
    { "policy",  "first",    "first" },
    { "policy",  "serve",    "serve" },
    { "policy",  "alerts",   "alerts" },
    { "policy",  "room",     "room" },
    { "owners",  "one",      "own1" },
    { "owners",  "two",      "own2" },
    { "owners",  "three",    "own3" },
    { "owners",  "four",     "own4" },
};

static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

esp_err_t xcfg_ini_apply(const char *text, size_t len)
{
    char sec[16] = "";
    const char *p = text, *end = text + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', end - p);
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        char line[160];
        if (ll >= sizeof line) ll = sizeof line - 1;
        memcpy(line, p, ll);
        line[ll] = 0;
        p = nl ? nl + 1 : end;

        /* Comments die, whole-line or trailing. */
        char *cm = line;
        while ((cm = strpbrk(cm, ";#")) != NULL) { *cm = 0; break; }
        char *ln = trim(line);
        if (!ln[0]) continue;

        if (ln[0] == '[') {
            char *cl = strchr(ln, ']');
            if (cl) {
                *cl = 0;
                snprintf(sec, sizeof sec, "%s", trim(ln + 1));
            }
            continue;
        }
        char *eq = strchr(ln, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(ln), *v = trim(eq + 1);
        for (size_t i = 0; i < sizeof s_ini_map / sizeof s_ini_map[0]; i++) {
            if (strcasecmp(sec, s_ini_map[i].sec) == 0 &&
                strcasecmp(k, s_ini_map[i].ini) == 0) {
                /* A blank nsec line is the file's normal state, not an
                 * instruction to erase the stored identity. */
                if (strcmp(s_ini_map[i].key, "nsec") == 0 && !v[0]) break;
                xcfg_set(s_ini_map[i].key, v);
                break;
            }
        }
    }
    ESP_LOGI(TAG, "config.ini applied");
    return ESP_OK;
}

/* ---- the browser editor ------------------------------------------------- */

static httpd_handle_t s_httpd;
static bool s_own_server;     /* we started it, we stop it */
static bool s_registered;     /* the share's URIs are on the server */
static const char *s_log_cur, *s_log_prev;

void xcfg_share_attach(void *httpd_handle)
{
    if (s_registered) return;             /* attach before start */
    s_httpd = (httpd_handle_t)httpd_handle;
    s_own_server = false;
}

void xcfg_share_set_log(const char *current, const char *previous)
{
    s_log_cur = current;
    s_log_prev = previous;
}

/* Stream one file LINE-REVERSED: blocks read back to front, lines inside
 * each combined buffer emitted last-first, the partial line at a block's
 * start carried into the next round. Small fixed buffers -- the httpd
 * task's stack is no place for a file, and neither is the heap. */
static void send_file_reversed(httpd_req_t *req, const char *path)
{
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long pos = ftell(f);

    char carry[200];
    int carry_n = 0;
    char blk[512 + sizeof carry];
    while (pos > 0) {
        int n = pos > 512 ? 512 : (int)pos;
        pos -= n;
        if (fseek(f, pos, SEEK_SET) != 0) break;
        if (fread(blk, 1, n, f) != (size_t)n) break;
        memcpy(blk + n, carry, carry_n);
        int total = n + carry_n;

        /* Emit whole lines from the back; what precedes the first newline
         * belongs to a line that starts in an earlier block. */
        int end = total;
        int i = total;
        while (i > 0) {
            i--;
            if (blk[i] != '\n') continue;
            if (end > i + 1)
                httpd_resp_send_chunk(req, blk + i + 1, end - i - 1);
            httpd_resp_send_chunk(req, "\n", 1);
            end = i;
        }
        if (pos == 0) {
            if (end > 0) {
                httpd_resp_send_chunk(req, blk, end);
                httpd_resp_send_chunk(req, "\n", 1);
            }
        } else {
            carry_n = end > (int)sizeof carry ? (int)sizeof carry : end;
            /* Keep the TAIL of the partial line if it overflows the carry. */
            memcpy(carry, blk + end - carry_n, carry_n);
        }
    }
    fclose(f);
}

static esp_err_t h_log(httpd_req_t *req)
{
    /* Newest first: the current file backwards, then the previous one. */
    httpd_resp_set_type(req, "text/plain");
    send_file_reversed(req, s_log_cur);
    send_file_reversed(req, s_log_prev);
    return httpd_resp_send_chunk(req, NULL, 0);
}
static esp_timer_handle_t s_restart_timer;

static void restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static const char PAGE[] =
    "<!doctype html><meta name=viewport content='width=device-width'>"
    "<title>XPRS station</title>"
    "<style>body{font-family:monospace;background:#111;color:#ddd;"
    "max-width:720px;margin:2em auto;padding:0 1em}"
    "textarea{width:100%;height:24em;background:#000;color:#7f7;"
    "border:1px solid #444;padding:.6em;font:inherit}"
    "button{font:inherit;padding:.4em 1.4em;margin-top:.6em}</style>"
    "<h2>XPRS station config</h2>"
    "<p>Edit config.ini and press save. The station restarts with the new "
    "settings.</p>"
    "<textarea id=t spellcheck=false></textarea><br>"
    "<button onclick=save()>Save + restart</button> <span id=m></span>"
    "<script>"
    "fetch('/config.ini').then(r=>r.text()).then(t=>{document.getElementById('t').value=t});"
    "function save(){fetch('/config.ini',{method:'POST',"
    "body:document.getElementById('t').value}).then(r=>r.text())"
    ".then(t=>{document.getElementById('m').textContent=t})}"
    "</script>";

static esp_err_t h_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, PAGE, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_get_ini(httpd_req_t *req)
{
    /* Measured, then sized. This used to render into 1,024 bytes on the
     * httpd task's stack and send snprintf's RETURN value -- the length the
     * file would have had -- so once the template outgrew the buffer (a
     * 64-character fwkey and four owner lines did it) every download was
     * truncated at [time] and followed by seven hundred bytes of whatever
     * lay above that buffer on the stack. Over HTTP, to anyone on the LAN
     * while the share was on. */
    int need = xcfg_ini_render(NULL, 0);
    if (need < 0) return httpd_resp_send_500(req);
    char *buf = malloc((size_t)need + 1);
    if (!buf) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "no memory for config.ini right now\n");
    }
    int n = xcfg_ini_render(buf, (size_t)need + 1);
    if (n > need) n = need;
    httpd_resp_set_type(req, "text/plain");
    esp_err_t err = httpd_resp_send(req, buf, n);
    free(buf);
    return err;
}

static esp_err_t h_post_ini(httpd_req_t *req)
{
    /* On the heap: the httpd task's stack is no place for a file. */
    char *body = malloc(2048);
    if (!body) return httpd_resp_send_500(req);
    int total = 0;
    while (total < req->content_len && total < 2047) {
        int r = httpd_req_recv(req, body + total, 2047 - total);
        if (r <= 0) { free(body); return httpd_resp_send_500(req); }
        total += r;
    }
    body[total] = 0;
    xcfg_ini_apply(body, total);
    free(body);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Saved. Restarting...", HTTPD_RESP_USE_STRLEN);
    /* Let the reply reach the browser, then come back up with the new
     * settings applied. */
    if (!s_restart_timer) {
        const esp_timer_create_args_t args = {
            .callback = restart_cb, .name = "cfg_restart",
        };
        esp_timer_create(&args, &s_restart_timer);
    }
    esp_timer_start_once(s_restart_timer, 1500000);
    return ESP_OK;
}

esp_err_t xcfg_share_start(void)
{
    if (s_registered) return ESP_OK;
    if (!s_httpd) {
        httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
        cfg.server_port = 80;
        cfg.core_id = XPRS_WORK_CORE; /* handlers read flash (docs/esp32.md) */
        cfg.stack_size = 6144;
        cfg.lru_purge_enable = true;
        esp_err_t ret = httpd_start(&s_httpd, &cfg);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "editor failed to start: %s", esp_err_to_name(ret));
            return ret;
        }
        s_own_server = true;
    }
    static const httpd_uri_t u_page = { .uri = "/config", .method = HTTP_GET,
                                        .handler = h_page };
    static const httpd_uri_t u_get  = { .uri = "/config.ini",
                                        .method = HTTP_GET,
                                        .handler = h_get_ini };
    static const httpd_uri_t u_post = { .uri = "/config.ini",
                                        .method = HTTP_POST,
                                        .handler = h_post_ini };
    static const httpd_uri_t u_log = { .uri = "/log.txt", .method = HTTP_GET,
                                       .handler = h_log };
    httpd_register_uri_handler(s_httpd, &u_page);
    httpd_register_uri_handler(s_httpd, &u_get);
    httpd_register_uri_handler(s_httpd, &u_post);
    httpd_register_uri_handler(s_httpd, &u_log);
    s_registered = true;
    ESP_LOGI(TAG, "config editor serving on port 80");
    return ESP_OK;
}

void xcfg_share_stop(void)
{
    if (!s_registered) return;
    if (s_own_server) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
        s_own_server = false;
    } else {
        /* A shared server keeps running; only the share's doors close. */
        httpd_unregister_uri_handler(s_httpd, "/config", HTTP_GET);
        httpd_unregister_uri_handler(s_httpd, "/config.ini", HTTP_GET);
        httpd_unregister_uri_handler(s_httpd, "/config.ini", HTTP_POST);
        httpd_unregister_uri_handler(s_httpd, "/log.txt", HTTP_GET);
    }
    s_registered = false;
    ESP_LOGI(TAG, "config editor stopped");
}

bool xcfg_share_running(void)
{
    return s_registered;
}


/* ---- the cable: cfg get/set/del on a serial console ---------------------- */

/* Shape rules for values that are keys. own1..own4 hold an npub (63 chars,
 * bech32 charset); every *key (fwkey, the script publisher) holds 64 hex.
 * own1c is not a key but the callsign slot 1's owner goes by: a station
 * owned by cable cannot learn it from a command the owner has no reason to
 * send yet, and without it 11.9's owner: names a key-derived X3 nobody is. */
static const char *key_shape_error(const char *key, const char *val)
{
    size_t n = strlen(val);
    if (strncmp(key, "own", 3) == 0 && strlen(key) == 5 && key[4] == 'c') {
        if (n < 4 || n > 12) return "a callsign is 4 to 12 characters";
        for (const char *c = val; *c; c++)
            if (!isalnum((unsigned char)*c) && *c != '-') return "a callsign is letters, digits and -";
    } else if (strncmp(key, "own", 3) == 0) {
        if (n != 63 || strncmp(val, "npub1", 5) != 0) return "an npub is 63 chars starting npub1";
        for (const char *c = val + 5; *c; c++)
            if (!strchr("qpzry9x8gf2tvdw0s3jn54khce6mua7l", *c)) return "not a bech32 npub";
    } else if (n > 3 && strcmp(key + strlen(key) - 3, "key") == 0) {
        if (n != 64) return "a key is 64 hex chars";
        for (const char *c = val; *c; c++)
            if (!isxdigit((unsigned char)*c)) return "a key is 64 hex chars";
    }
    return NULL;
}

bool xcfg_console(const char *line)
{
    if (!line || strncmp(line, "cfg", 3) != 0) return false;
    if (line[3] != ' ' && line[3] != 0) return false;
    const char *p = line + 3;
    while (*p == ' ') p++;
    if (!*p) {
        printf("cfg get <key> | cfg set <key> <value> | cfg del <key>\n");
        return true;
    }
    char verb[8] = "", key[32] = "";
    int n = 0;
    if (sscanf(p, "%7s %31s %n", verb, key, &n) < 2) {
        printf("cfg: need a verb and a key\n");
        return true;
    }
    const char *val = p + n;
    if (strcmp(verb, "get") == 0) {
        const char *v = xcfg_get(key, "");
        printf("%s=%s\n", key, v);
    } else if (strcmp(verb, "set") == 0) {
        if (!*val) { printf("cfg set %s: no value\n", key); return true; }
        /* A key typed over a serial console can arrive with bytes missing
         * (USB-JTAG drops them on a long line), and a mangled owner or
         * publisher key locks the board to nobody. Check the shape first. */
        const char *bad = key_shape_error(key, val);
        if (bad) { printf("cfg set %s: refused, %s\n", key, bad); return true; }
        esp_err_t e = xcfg_set(key, val);
        printf("%s=%s (%s)\n", key, val, e == ESP_OK ? "saved" : esp_err_to_name(e));
    } else if (strcmp(verb, "del") == 0) {
        esp_err_t e = xcfg_set(key, "");
        printf("%s cleared (%s)\n", key, e == ESP_OK ? "saved" : esp_err_to_name(e));
    } else {
        printf("cfg: unknown verb '%s'\n", verb);
    }
    return true;
}
