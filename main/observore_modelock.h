#pragma once

/* The one lock behind every switch of the radio between patrol, console and
 * uplink, in builds that carry the census exchange.
 *
 * ESP-NOW must never be up while Wi-Fi is stopped and restarted, so a switch
 * and a census window have to take turns. The lock is main.c's recursive
 * s_mode_lock: enter_mode() takes it, so does the census window when it opens
 * and closes, and Improv's own join takes it through these two functions. They
 * live in main.c because the lock does, and this header exists apart from
 * observore_espnow.h because that header's contract is that it never switches
 * modes.
 *
 * A holder may keep it for a whole uplink join, up to
 * CONFIG_OBSERVORE_WIFI_CONNECT_TIMEOUT_S (default 15 s, 5 to 60). The main
 * loop and the button task wait behind it for that long, which is accepted
 * while someone provisions the node over the cable.
 *
 * Two rules for anyone who takes it. The order is mode lock first, then the
 * exchange lock, never the other way round. And never hold it while waiting
 * for a window to close, because closing a window needs it. */

#include <stdbool.h>
#include <stdint.h>

#include "sdkconfig.h"

#if CONFIG_OBSERVORE_MESH_CENSUS

/* Take the lock, waiting at most wait_ms. True once the caller holds it; false
 * on timeout, or when the lock does not exist yet. Recursive: a holder may
 * call it again, and every true answer needs its own observore_mode_unlock(). */
bool observore_mode_lock(uint32_t wait_ms);

/* Give back one hold taken with observore_mode_lock(). */
void observore_mode_unlock(void);

#endif
