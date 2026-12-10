/* xprs_auth.c -- see the header. The order of the checks is the point:
 * cheap and silent first, expensive and answerable last, so a stranger
 * shouting at the station costs it a string compare and not a curve
 * operation. */
#include "xprs_auth.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "bech32.h"
#include "xprsid.h"
#include "xprssig.h"

#if defined(ESP_PLATFORM)
#include "esp_log.h"
#include "nostr_keys.h"
#include "xprs_config.h"
#define XAUTH_NOW() ((uint32_t)time(NULL))
#else
/* A target without the IDF (the SenseCAP P1-Pro). Three things this file
 * takes from the ESP32 stack, and the board supplies them instead: the
 * allow-list out of its own config store (xcfg_get), the callsign that a
 * key derives to (nostr_keys_derive_callsign, the same four characters of
 * the npub), and the clock (xauth_platform_now, epoch seconds or 0 for
 * none -- the gate refuses with 408 rather than guess). Logs to stdout. */
#include <stdio.h>
#define NOSTR_CALLSIGN_LEN 10
const char *xcfg_get(const char *key, const char *def);
esp_err_t nostr_keys_derive_callsign(const char *npub, char *callsign);
uint32_t xauth_platform_now(void);
#define XAUTH_NOW() xauth_platform_now()
#define ESP_LOGW(tag, fmt, ...) printf("%s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGE(tag, fmt, ...) printf("%s: " fmt "\n", tag, ##__VA_ARGS__)
#endif

static const char *TAG = "xauth";

/* Answered commands: id -> what we said, and when. Eight is plenty; a
 * command that is still being repeated ten minutes later is a network
 * problem, not a memory problem. */
static struct {
    char     id[8];
    uint32_t when;
    int      code;
} s_seen[8];

/* The base callsign: X1QZ3N-7 is X1QZ3N's device (3.1). */
static bool base_eq(const char *a, const char *b)
{
    while (*a && *b && *a != '-' && *b != '-') {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return false;
        a++; b++;
    }
    return (*a == 0 || *a == '-') && (*b == 0 || *b == '-');
}

static uint32_t now_sec(void)
{
    uint32_t t = XAUTH_NOW();
    return t > 1700000000u ? t : 0;   /* 0 = no clock */
}

/* `ts:` (YYYY-MM-DD_hh:mm:ss UTC, section 4.3) as epoch seconds, 0 when it
 * is not one. Local rather than borrowed from the index: this gate must be
 * usable on a board with no storage component at all. */
static uint32_t ts_epoch(const char *s)
{
    int y, mo, d, h, mi, se;
    if (!s || sscanf(s, "%4d-%2d-%2d_%2d:%2d:%2d",
                     &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    if (mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    /* Days from civil (Howard Hinnant), so no timegm and no timezone. */
    int yy = y - (mo <= 2);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (unsigned)((153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097 + (long)doe - 719468;
    return (uint32_t)(days * 86400L + h * 3600 + mi * 60 + se);
}

/* One allow-list entry, by index. Empty when unset. */
static const char *owner_npub(int i)
{
    static const char *const keys[XAUTH_OWNERS_MAX] = {
        "own1", "own2", "own3", "own4"
    };
    if (i < 0 || i >= XAUTH_OWNERS_MAX) return "";
#ifdef XAUTH_BENCH_NPUB
    /* Bench only: slot 0 is a compiled-in owner, never written to config.
     * Pairs with XOTA_BENCH_PUBHEX; same warning, same reason. */
    if (i == 0) { ESP_LOGE(TAG, "BENCH OWNER in use (XAUTH_BENCH_NPUB)"); return XAUTH_BENCH_NPUB; }
#endif
    return xcfg_get(keys[i], "");
}

/*
 * Section 3: everything after the prefix is the first characters of the
 * key's bech32 body, and a callsign may take two to five of them (the
 * phones' kMinCallsignLength..kMaxCallsignLength). So the callsign says how
 * many to compare; deriving a fixed four would refuse X3AB or X3ABCDE for
 * a key they do derive from. The device suffix (-7) is not part of it.
 */
bool xauth_call_matches_npub(const char *call, const char *npub)
{
    if (!call || !npub || strncmp(npub, "npub1", 5) != 0) return false;
    if ((call[0] != 'X' && call[0] != 'x') || !call[1]) return false;
    const char *suffix = call + 2;
    int n = 0;
    while (suffix[n] && suffix[n] != '-') n++;
    if (n < 2 || n > 5) return false;
    for (int i = 0; i < n; i++) {
        char a = suffix[i], b = npub[5 + i];
        if (!b) return false;
        if (a >= 'a' && a <= 'z') a -= 32;
        if (b >= 'a' && b <= 'z') b -= 32;
        if (a != b) return false;
    }
    return true;
}

/* What an owner calls themselves, learned from a command of theirs that
 * passed the gate: a key does not say whether its holder is a person (X1)
 * or a station (X3), so 11.9's owner: reports the callsign they signed
 * with (ownNc) rather than one derived back from the key. Every slot, not
 * only the first: a second owner added by cable was reported as X3EPZ2
 * when it was X1EPZ2, and its own phone did not recognise the station as
 * its own (2026-12-10). Written only when it changes. */
static void note_owner_call(const char *from)
{
#if defined(ESP_PLATFORM)
    static const char *const calls[XAUTH_OWNERS_MAX] = {
        "own1c", "own2c", "own3c", "own4c"
    };
    char call[16];
    int n = 0;
    while (from[n] && from[n] != '-' && n < (int)sizeof call - 1) { call[n] = from[n]; n++; }
    call[n] = 0;
    for (int i = 0; i < XAUTH_OWNERS_MAX; i++) {
        const char *npub = owner_npub(i);
        if (!npub[0] || !xauth_call_matches_npub(call, npub)) continue;
        if (strcasecmp(xcfg_get(calls[i], ""), call) != 0) xcfg_set(calls[i], call);
        return;
    }
#else
    (void)from;
#endif
}

bool xauth_is_owner(const char *call)
{
    if (!call || !call[0]) return false;
    for (int i = 0; i < XAUTH_OWNERS_MAX; i++) {
        const char *npub = owner_npub(i);
        if (!npub[0]) continue;
        if (xauth_call_matches_npub(call, npub)) return true;
    }
    return false;
}

/* The allow-listed key whose callsign is [call], as 32 x-only bytes.
 *
 * This is what makes the gate airtight without any trust-on-first-use: an
 * X3 callsign is DERIVED from its key (section 3), so a forger cannot
 * claim an allow-listed callsign without holding the private half. The
 * TOFU table the station keeps for other purposes is deliberately not
 * consulted here -- it learns from the air, and the air is where the
 * attacker is. */
static bool owner_key(const char *call, uint8_t out[32])
{
    for (int i = 0; i < XAUTH_OWNERS_MAX; i++) {
        const char *npub = owner_npub(i);
        if (!npub[0]) continue;
        if (!xauth_call_matches_npub(call, npub)) continue;
        char hrp[8] = "";
        uint8_t buf[64];
        size_t n = sizeof buf;
        if (bech32_decode(npub, hrp, buf, &n) != ESP_OK) return false;
        if (n != 32) return false;
        memcpy(out, buf, 32);
        return true;
    }
    return false;
}

bool xauth_owner_key_of(const char *call, uint8_t out[32])
{
    return call && out && owner_key(call, out);
}

uint32_t xauth_ts_epoch(const char *ts)
{
    return ts_epoch(ts);
}



void xauth_remember(const char *id, int code)
{
    if (!id || !id[0]) return;
    uint32_t t = now_sec();
    int slot = 0;
    for (int i = 0; i < 8; i++) {
        if (strcmp(s_seen[i].id, id) == 0) { slot = i; break; }
        if (!s_seen[i].id[0]) { slot = i; break; }
        if (s_seen[i].when < s_seen[slot].when) slot = i;
    }
    snprintf(s_seen[slot].id, sizeof s_seen[slot].id, "%s", id);
    s_seen[slot].when = t ? t : 1;
    s_seen[slot].code = code;
}

/* The road back for the commands lately heard relayed (XPRS.md 11.4): by
 * identifier, " relay:<last via>,...,<first via>", so an answer built
 * anywhere -- now or after a long install -- names the reverse path.
 * A command whose own copy was heard too, straight from its author, is
 * answered straight back: the author is in reach, and a relay is one more
 * hop that may lose the answer (a P1-Pro answered its owner's zdiag
 * through a station the owner's phone never heard back from). */
static struct { char id[XPRS_ID_LEN]; char back[64]; bool direct; } s_back[8];
static int s_back_next;

static int back_slot(const char *id)
{
    for (int i = 0; i < 8; i++)
        if (strcmp(s_back[i].id, id) == 0) return i;
    int i = s_back_next;
    s_back_next = (s_back_next + 1) % 8;
    snprintf(s_back[i].id, sizeof s_back[i].id, "%s", id);
    s_back[i].back[0] = 0;
    s_back[i].direct = false;
    return i;
}

static void note_back(const char *id, const char *via, int vlen)
{
    char rev[64];
    int n = 0;
    int end = vlen;
    while (end > 0 && n < (int)sizeof rev - 1) {          /* last hop first */
        int start = end;
        while (start > 0 && via[start - 1] != ',') start--;
        int len = end - start;
        if (len > 0 && n + len + 1 < (int)sizeof rev) {
            if (n > 0) rev[n++] = ',';
            memcpy(rev + n, via + start, (size_t)len);
            n += len;
        }
        end = start - 1;
    }
    rev[n] = 0;
    if (n == 0) return;
    int i = back_slot(id);
    if (!s_back[i].direct) snprintf(s_back[i].back, sizeof s_back[i].back, "%s", rev);
}

void xauth_note_back(const xprs_t *p)
{
    if (!p) return;
    int vlen = 0;
    const char *via = xprs_get(p, "via", &vlen);
    char vid[XPRS_ID_LEN];
    xprs_id(p, vid);
    if (via && vlen > 0) { note_back(vid, via, vlen); return; }
    /* Heard straight from its author: answered straight back, whatever
     * copy came first or comes later. */
    int i = back_slot(vid);
    s_back[i].back[0] = 0;
    s_back[i].direct = true;
}

const char *xauth_back(const char *id)
{
    if (!id || !id[0]) return "";
    for (int i = 0; i < 8; i++)
        if (strcmp(s_back[i].id, id) == 0) return s_back[i].direct ? "" : s_back[i].back;
    return "";
}

static bool seen_before(const char *id, uint32_t t, int *prev_code)
{
    for (int i = 0; i < 8; i++) {
        if (!s_seen[i].id[0] || strcmp(s_seen[i].id, id) != 0) continue;
        if (t && t - s_seen[i].when >= XAUTH_REPLAY_SEC) return false;
        if (prev_code) *prev_code = s_seen[i].code;
        return true;
    }
    return false;
}

xauth_verdict_t xauth_check(const xprs_t *p, const char *self_call,
                            char id_out[8], char from_out[16], int *prev_code)
{
    if (id_out) id_out[0] = 0;
    if (from_out) from_out[0] = 0;
    if (prev_code) *prev_code = 0;

    /* 1. Addressed to us. A broadcast is never an authorisation: a command
     *    nobody was named in is a command anybody may replay at anybody. */
    char dst[16] = "";
    if (!xprs_get_str(p, "d", dst, sizeof dst) || !dst[0]) return XAUTH_SILENT;
    if (!base_eq(dst, self_call)) return XAUTH_SILENT;

    /* 2. Heard directly or relayed, alike (XPRS.md 11.4: relaying is not
     *    carrying). A relayed copy is checked by the same signature,
     *    allow-list, window and identifier below; it proves who sent it,
     *    never who is in range, and nothing here acts on presence. Its
     *    answer, refusals included, goes back the way it came. */
    xauth_note_back(p);

    /* 3. Attributable and signed. */
    char from[16] = "";
    if (!xprs_get_str(p, "f", from, sizeof from) || !from[0]) return XAUTH_SILENT;
    if (from_out) snprintf(from_out, 16, "%s", from);
    if (xprs_get(p, "sig", NULL) == NULL) return XAUTH_SILENT;

    /* 4. On the allow-list, and the signature proves the callsign. A signer
     *    we cannot place gets nothing: not a 403, not a byte. */
    uint8_t pub[32];
    if (!owner_key(from, pub)) {
        ESP_LOGW(TAG, "command from %s: not on the allow list", from);
        return XAUTH_403;
    }
    if (!xprsid_verify(p, pub)) {
        /* "Does not verify" and "could not be verified" are different
         * facts. On a small board a 1.4 MB upload can leave the curve
         * maths with no memory, and answering a good signature with
         * silence -- the answer a forgery gets -- made a station look
         * unreachable when it was merely busy. */
        if (xprssig_last_result() == XPRSSIG_NO_MEM) {
            ESP_LOGW(TAG, "no memory to verify %s right now -- ask again", from);
            return XAUTH_429;
        }
        ESP_LOGW(TAG, "command claiming %s does not verify -- discarded", from);
        return XAUTH_SILENT;
    }

    /* 5. Fresh. A station with no clock cannot judge this and must not
     *    guess: an old command replayed at a clockless node is exactly the
     *    attack the window exists to stop. */
    uint32_t t = now_sec();
    if (!t) return XAUTH_408;
    char ts[24] = "";
    if (!xprs_get_str(p, "ts", ts, sizeof ts)) return XAUTH_408;
    uint32_t when = ts_epoch(ts);
    if (!when) return XAUTH_408;
    if (when > t + 60) return XAUTH_408;              /* from the future */
    /* t and when are unsigned: a command 1..60 s AHEAD of our clock passes the
     * future test above, and `t - when` would then underflow to a huge value
     * and read as ancient. A clockless station whose clock is learned from
     * owner traffic (the P1-Pro) sits behind real time and hits this on every
     * command. Only subtract when we are actually the later of the two. */
    if (t > when && t - when > XAUTH_WINDOW_SEC) return XAUTH_408;

    /* 6. Idempotent. The identifier is derived, so a repeat is the same
     *    command and gets the same answer without doing the work twice. */
    char id[XPRS_ID_LEN];
    xprs_id(p, id);
    if (id_out) snprintf(id_out, 8, "%s", id);
    if (seen_before(id, t, prev_code)) return XAUTH_REPEAT;

    note_owner_call(from);
    return XAUTH_OK;
}

xauth_verdict_t xauth_check_http(const char *auth_header, const char *self_call,
                                 const char *body_sha16, char from_out[16])
{
    if (!auth_header || !auth_header[0]) return XAUTH_SILENT;
    xprs_t p;
    int len = (int)strlen(auth_header);
    if (len > XPRS_MAX_WIRE) return XAUTH_SILENT;
    if (!xprs_parse(auth_header, len, &p)) return XAUTH_SILENT;

    char id[8];
    int prev = 0;
    xauth_verdict_t v = xauth_check(&p, self_call, id, from_out, &prev);
    if (v != XAUTH_OK && v != XAUTH_REPEAT) return v;

    /* The body binding. Without it an authorisation lifted from one
     * request would install anything: same signer, same window, different
     * bytes. With it the signature covers what is being asked for. */
    if (body_sha16 && body_sha16[0]) {
        char claimed[20] = "";
        if (!xprs_get_str(&p, "zsha", claimed, sizeof claimed)) return XAUTH_403;
        if (strncasecmp(claimed, body_sha16, 16) != 0) {
            ESP_LOGW(TAG, "auth header does not match this body");
            return XAUTH_403;
        }
    }
    /* An HTTP request is not the air: a repeat here is a retry, and the
     * caller wants it done, not echoed. */
    if (v == XAUTH_REPEAT) return XAUTH_OK;
    xauth_remember(id, 202);
    return XAUTH_OK;
}
