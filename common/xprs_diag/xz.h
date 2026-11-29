/*
 * xz -- the `zd:` key of the owner's station API (docs/station-api.md 1).
 *
 * Items separated by `,`, each `name=value`, a value's parts separated by
 * `/`. A part is percent-encoded where it would break that: `%` `,` `/` `=`
 * a space, and any byte outside printable ASCII. Pure C, no ESP-IDF, so the
 * host test (test_xz_host.sh) checks the very code the boards run.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Builds a `zd:` value in a caller's buffer. An item that does not fit is
 *  taken back whole and `full` is set; the buffer always holds whole items. */
typedef struct xz_s {
    char *buf;
    int   cap;
    int   len;
    int   item;       /* where the open item began, -1 when none */
    int   parts;      /* parts in the open item */
    bool  full;
} xz_t;

void xz_init(xz_t *z, char *buf, int cap);
/** Open an item `name=`. Closes the previous one. */
void xz_item(xz_t *z, const char *name);
/** Append one part to the open item, percent-encoded. */
void xz_part(xz_t *z, const char *s);
/** The same for a number. */
void xz_num(xz_t *z, uint64_t v);
/** Close the open item; returns false when it did not fit (and was taken
 *  back). xz_item and xz_done call it for you. */
bool xz_close(xz_t *z);
/** Close the last item; returns the length of the value. */
int  xz_done(xz_t *z);

/** One whole item `name=part` in one call (a single part). */
void xz_put(xz_t *z, const char *name, const char *part);
void xz_putn(xz_t *z, const char *name, uint64_t v);

/** Percent-encode [s] into [out]; returns the length, or -1 when it does
 *  not fit [cap] (NUL included). */
int  xz_enc(const char *s, char *out, int cap);
/** Decode [n] bytes of [s] into [out]; returns the length or -1. */
int  xz_dec(const char *s, int n, char *out, int cap);

/**
 * The value of the first item called [name] in [zd], decoded. For a value
 * of one part: an encoded `/` decodes like a separator would. Returns false
 * when there is none, or it does not fit [cap].
 */
bool xz_get(const char *zd, const char *name, char *out, int cap);

/** Does [zd] hold any item whose name is not in the NULL-terminated
 *  [known] list? The name is copied to [bad] for the answer's m:. */
bool xz_unknown(const char *zd, const char *const *known, char *bad, int cap);

/**
 * The next page: as many whole items of [items] as fit [room] bytes,
 * starting at *pos, copied to [out]. *pos moves past them. An item longer
 * than [room] on its own is skipped (it can never be sent) and counted in
 * *dropped when that is not NULL. Returns the page's length, 0 when
 * [items] is exhausted.
 */
int  xz_page(const char *items, int *pos, int room, char *out, int cap,
             int *dropped);

#ifdef __cplusplus
}
#endif
