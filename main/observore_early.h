/*
 * Whether to cut a patrol short because there is something to report.
 *
 * Readings and notifications otherwise wait for the next scheduled uplink
 * visit.  An early visit costs Wi-Fi detection time, and what triggers one can
 * be forged by anyone nearby, so it is bounded two ways: a patrol always runs
 * for a minimum time first, and early visits are spaced by a minimum gap.  A
 * stranger can spend that allowance and no more.
 *
 * Times are microseconds since boot.  No ESP-IDF here, so the host suite can
 * drive it.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "observore_types.h"

typedef struct {
    bool    pending;    /* something arrived that no visit has carried yet */
    int64_t last_us;    /* when the last early visit started; 0 for never */
} observore_early_t;

/* Classes worth leaving patrol for.  Followers, fixtures, accessories, other
 * detectors and fleet hardware wait for the ordinary visit: they are common
 * enough to spend the allowance that a drone or a body camera needs. */
bool observore_early_class(observore_class_t cls);

/* True when something is pending, this patrol has run for at least
 * min_patrol_us, and gap_us has passed since the last early visit. */
bool observore_early_due(const observore_early_t *e, int64_t now_us,
                         int64_t in_patrol_us, int64_t min_patrol_us,
                         int64_t gap_us);
