/* What deserves LoRa airtime (lr_worth.h). Moved out of xprs_app.c, where
 * the reasoning was first written down, so the cards apply the same rule. */
#include "lr_worth.h"
#include "xprs.h"

#include <string.h>

/* Since the move to Meshtastic's LongFast a frame is one to two seconds on
 * the one EU channel both networks share, and XPRS.md 30.1 binds unsolicited
 * traffic to the strictest bearer a station transmits on. A bench of BLE and
 * LAN stations beaconing every minute, bridged onto that channel, kept two
 * stations at their full 10% and the channel busy enough that a Meshtastic
 * node's DM never got through (2026-09-19). So LoRa carries what somebody
 * is waiting for -- a message, a receipt, a call for help, a command and its
 * result, a key to verify them with -- and leaves presence to the bearers
 * that are cheap. A peek at the type, not a parse. */
bool lr_worth(const char *wire, int len, bool xprs_channel)
{
    if (xprs_channel) return true;
    static const char *const carried[] = {
        "message", "sos", "warning", "receipt", "reaction", "command",
        "result", "identity", "mailbox", "file", "request",
    };
    for (size_t i = 0; i < sizeof carried / sizeof carried[0]; i++)
        if (xprs_is_type(wire, len, carried[i])) return true;
    return false;
}

bool lr_scope_local(const char *wire, int len)
{
    return xprs_scope_reach_wire(wire, len) == XPRS_REACH_LOCAL;
}
