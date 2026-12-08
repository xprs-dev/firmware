/**
 * @file xprsid.h
 * @brief Signing and checking an XPRS packet (`docs/XPRS.md` §9.1).
 *
 * Two pure functions. Everything about WHICH key belongs to whom stays with the
 * station — this file only knows how a signature is made and checked, which is
 * the part every station does identically and none should write twice.
 *
 * `sig:` covers the packet with `sig:` and `via:` removed — the same canonical
 * text the §5 identifier is derived from, so a relay appending itself cannot
 * invalidate a signature.
 */

#ifndef XPRS_ID_H
#define XPRS_ID_H

#include <stdint.h>
#include <stdbool.h>

#include "xprs.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Sign @p wire in place with @p priv.
 *
 * The codec rewrites it with `sig:` in its place: after `m:`, before `via:`
 * (§4), over the text xprs_signed_text gives (§9.1). Returns the new length,
 * or the old one when there is no room (§9.1.1), no key, the packet does not
 * parse or is signed already — an unsigned packet is legitimate and better
 * than a truncated one.
 */
int xprsid_sign(char *wire, int len, int cap, const uint8_t priv[32]);

/**
 * @brief Check `sig:` against @p pub, a 32-byte x-only key.
 * @return false for unsigned, malformed, or wrong. A caller deciding whether to
 *         act wants one answer, and "not proven" is the same as "no".
 */
bool xprsid_verify(const xprs_t *p, const uint8_t pub[32]);

#ifdef __cplusplus
}
#endif
#endif /* XPRS_ID_H */
