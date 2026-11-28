/*
 * xci.h -- a check-in point given by the station itself (XPRS.md 11.9.1).
 *
 * The owner sets the point with cmd:set (tag:, file:, m:, title:, until:),
 * the station keeps it in its configuration, answers chasers' cmd:checkin
 * with a signed certificate, and announces the point as a standing t:event
 * under the title check-ins-open (section 26).
 *
 * What a check-in IS -- the decision, the certificate, the announcement --
 * is ci.c, copied from the Check-in wapp so a station and a phone decide it
 * the same way. This file is the station's side around it: the setting, the
 * book of who checked in today, and the answer to one heard ask. Pure: no
 * HAL, no clock, no radio, so the host test runs exactly this. Signing,
 * sending, the key store and the configuration store are the caller's
 * (xprs_app.c).
 */
#ifndef XPRS_XCI_H
#define XPRS_XCI_H

#include "ci.h"

/* A value of the point, as the configuration store keeps it: 79 bytes and
 * the terminator, the store's own cap (xprs_config.c CFG_VAL_MAX). */
#define XCI_VAL_MAX     80

/* How long one announcement says the point stands, how often it is renewed
 * while it does, and how soon a closing one ends (the wapp's numbers). */
#define XCI_POINT_FOR_S   3600ULL
#define XCI_POINT_EVERY_S 900ULL
#define XCI_POINT_CLOSE_S 60ULL

/* The point as its owner set it. Every string empty when unset. */
typedef struct {
    char tag[XCI_VAL_MAX];      /* "checkin,park,in-person"; "" = closed */
    char file[XCI_VAL_MAX];     /* the station's badge, <digest>.<ext> */
    char m[XCI_VAL_MAX];        /* the welcome */
    char title[32];             /* the event running at the station */
    char efile[XCI_VAL_MAX];    /* that event's badge */
    unsigned long long until;   /* when the event ends, epoch; 0 = none */
} xci_point_t;

/* Open: tag: names checkin. */
int xci_open(const xci_point_t *pt);
/* In person only: tag: names in-person. */
int xci_in_person(const xci_point_t *pt);
/* An event runs now. */
int xci_event_on(const xci_point_t *pt, unsigned long long now);
/* The badge a certificate hands out now: the event's while one runs (when
 * it has one), else the station's. "" for none. */
const char *xci_badge(const xci_point_t *pt, unsigned long long now);

/* The check-in keys of one cmd:set, as heard; NULL for a key not carried.
 * A value one byte longer than XCI_VAL_MAX-1 is how a caller says "too
 * long" (it copies into a buffer of XCI_VAL_MAX + 1). */
typedef struct {
    const char *tag, *file, *m, *title, *until;
} xci_set_t;

/* Any key carried at all. */
int xci_set_any(const xci_set_t *s);

/* Check every value, then apply them to [pt]: 200, or 400 with [why] and
 * [pt] untouched -- a refused command leaves the point as it was (11.9).
 *   tag:   none | a comma list of labels (a-z 0-9 -) naming checkin
 *   file:  none | <digest>.<ext>
 *   m:     the welcome; none clears it
 *   title: the event's label (folded as ci_label folds it), with until:
 *          in the same command; none ends the event
 *   until: YYYY-MM-DD_HH:MM:SS; one in the past ends the event
 * A file: with title: or until: in the same command is the event's badge. */
int xci_apply(xci_point_t *pt, const xci_set_t *s, unsigned long long now,
              char *why, unsigned wcap);

/* What IS, for the t:result (11.9.1): "tag:<..|none>", " file:<badge>"
 * when the station has one, and while an event runs " title:<..>
 * until:<..>" -- the shape the core's XprsCheckinSettings.toKeys states.
 * m: is the caller's to add when it fits. Length. */
int xci_state(const xci_point_t *pt, unsigned long long now,
              char *out, unsigned cap);

/* The configuration store, by key; the keys are xci.c's (ci_tag, ...). */
typedef const char *(*xci_get_fn)(const char *key, const char *dflt);
typedef int         (*xci_put_fn)(const char *key, const char *value);
void xci_load(xci_point_t *pt, xci_get_fn get);
void xci_save(const xci_point_t *pt, xci_put_fn put);

/* The point's announcement, unsigned: t:event title:check-ins-open
 * tag:checkin[,<labels>] until: [file:] pos: [m:], m: cut to what fits one
 * signed packet. [closing]: the one that ends in a minute, without m:.
 * Length, or -1 when there is no position (no point without a place). */
int xci_announce(char *out, unsigned cap, const char *me,
                 const xci_point_t *pt, unsigned long long now,
                 const char *pos, int closing);

/* Who checked in today, and the certificates given last, so a second ask
 * the same day is 429 and the same ask again gets the same bytes. RAM: a
 * restart forgets, which costs at most a second check-in the same day. */
#define XCI_SEEN_N 48
#define XCI_CERT_N 4
typedef struct {
    struct { char call[16]; unsigned long long day; } seen[XCI_SEEN_N];
    unsigned seen_w;
    struct { char id[8]; int len; char wire[CI_WIRE_MAX + 8]; } cert[XCI_CERT_N];
    unsigned cert_w;
} xci_book_t;

int  xci_book_today(const xci_book_t *bk, const char *call, unsigned long long day);
/* The certificate given for ask [id], or NULL; its length into [len]. */
const char *xci_book_cert(const xci_book_t *bk, const char *id, int *len);
/* A certificate went out: [wire] is the signed bytes. */
void xci_book_note(xci_book_t *bk, const char *id, const char *call,
                   unsigned long long day, const char *wire, int len);

/* What the signature check said about an ask. */
enum { XCI_SIG_OK = 0, XCI_SIG_UNKNOWN, XCI_SIG_BAD, XCI_SIG_NONE };

/* One heard cmd:checkin addressed to this station. */
typedef struct {
    const char *id;       /* its section 5 identifier */
    const char *from;
    const char *scope;    /* the ask's scope:, "" when none */
    const char *ts;       /* its ts: */
    const char *bearer;   /* lora, ble, lan, espnow, rns... */
    const char *via;      /* "" when heard directly */
    int rssi;             /* 0 when none */
    int sig;              /* XCI_SIG_* */
} xci_heard_t;

/*
 * Decide one ask and build the answer into [out] (at least CI_WIRE_MAX+1).
 * -1: no answer at all -- the point is closed, the asker's key is not held
 * yet (they ask again within the minute), the station has no clock, or the
 * ask is not one. Otherwise the code, and [*again] says whether [out] is a
 * certificate already given (signed, to air again byte for byte) or a new
 * answer to sign. [tz_min] is the station's offset east of UTC, for "today";
 * [pos] where it says it is ("" when it does not: 500).
 */
int xci_answer(const xci_point_t *pt, const xci_book_t *bk,
               const xci_heard_t *h, unsigned long long now, int tz_min,
               const char *me, const char *pos,
               char *out, unsigned cap, int *len, int *again);

#endif
