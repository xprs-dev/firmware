/*
 * ci_util.h -- see ci_util.c. The declarations are those of
 * apps/alerts/util.h and apps/sdk/wapp_stations.h, for the functions copied.
 */
#ifndef XPRS_CI_UTIL_H
#define XPRS_CI_UTIL_H

unsigned al_len(const char *s);
int      al_eq(const char *a, const char *b);
int      al_cmp(const char *a, const char *b);
int      al_starts(const char *s, const char *prefix);
void     al_cpy(char *d, const char *s, unsigned cap);
void     al_cat(char *d, const char *s, unsigned cap);
void     al_cat_u(char *d, unsigned long long v, unsigned cap);
char     al_up(char c);

/* YYYY-MM-DD_HH:MM:SS, UTC, and back. al_epoch is 0 for anything else. */
void al_stamp(char *out, unsigned cap, unsigned long long epoch);
unsigned long long al_epoch(const char *ts);

/* One field's value off a wire: up to the next space, or for m: to the end.
 * 1 when found. */
int al_field(const char *wire, const char *key, char *out, unsigned cap);

/* One JSON value by key (ci_read_ask's rows). 1 when found. */
int al_json(const char *json, const char *key, char *out, unsigned cap);

/* "lat,lon" in decimal degrees: 1 when it is one, and its parts times 1e7
 * into [lat7] [lon7] when they are not NULL. */
int wst_pos_parse(const char *pos, long *lat7, long *lon7);
int wst_pos_ok(const char *pos);

#endif
