#include "observore_early.h"

bool observore_early_class(observore_class_t cls)
{
    switch (cls) {
        case OBSERVORE_CLASS_CAMERA:
        case OBSERVORE_CLASS_TRACKER:
        case OBSERVORE_CLASS_SMARTGLASSES:
        case OBSERVORE_CLASS_DRONE:
        case OBSERVORE_CLASS_ALPR:
        case OBSERVORE_CLASS_BODYCAM:
        case OBSERVORE_CLASS_DEAUTH:
        case OBSERVORE_CLASS_HUNTER:
        case OBSERVORE_CLASS_TAILING:
            return true;
        default:
            return false;
    }
}

bool observore_early_due(const observore_early_t *e, int64_t now_us,
                         int64_t in_patrol_us, int64_t min_patrol_us,
                         int64_t gap_us)
{
    return e->pending && in_patrol_us >= min_patrol_us &&
           (e->last_us == 0 || now_us - e->last_us >= gap_us);
}
