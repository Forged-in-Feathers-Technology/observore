#pragma once

#include "observore_detect.h"
#include "observore_peer.h"

/* Sizing.
 *
 * The table lives in internal RAM and is walked linearly on every sighting,
 * so it is kept small enough that a full scan is cheap -- and, it turns out,
 * it is the largest single static allocation this firmware makes: 136 bytes a
 * slot, so 192 slots is 26 KB of the 98 KB of static DRAM in our own symbols.
 *
 * Per board, through Kconfig, because the boards differ by more than taste.
 * The 3.5" Cheap Yellow Display drives a 480x320 panel with no PSRAM to put a
 * framebuffer in and runs Wi-Fi and BLE together; once the heap figures were
 * measured against the pool allocations actually come from, its low-water
 * mark was 820 bytes. It took an unexplained SW_CPU_RESET on the bench and
 * could not serve its own status page.
 *
 * The host tests set their own value, so the suite does not change meaning
 * with whichever board was configured last. */
#ifndef OBSERVORE_MAX_DEVICES
#ifdef CONFIG_OBSERVORE_MAX_DEVICES
#define OBSERVORE_MAX_DEVICES CONFIG_OBSERVORE_MAX_DEVICES
#else
#define OBSERVORE_MAX_DEVICES 192
#endif
#endif

/* Follower heuristic: an unclassified BLE address seen at least this many
 * times, spanning at least this long, is reported as following you.  Two
 * sightings a second apart mean nothing; three sightings over five minutes
 * mean the device is going where you are going. */
#define OBSERVORE_FOLLOWER_MIN_HITS    3
#define OBSERVORE_FOLLOWER_MIN_SPAN_US (5 * 60 * 1000000LL)

/* How long a device that is trivially identifiable has to persist before
 * persistence alone means anything.
 *
 * A fixed public address and a stable broadcast name is what a washing machine
 * looks like, not what something following you looks like -- anything trying
 * not to be noticed randomises its address or stays nameless. But "identifiable"
 * is not "harmless": a cheap tracker with a fixed name from a public address
 * would still be following you, so the answer is a longer span rather than an
 * exemption. Five minutes catches a fixture in the next room; an hour does not,
 * and something that has been beside you for an hour is worth a word either
 * way. */
#define OBSERVORE_FOLLOWER_NAMED_SPAN_US (60 * 60 * 1000000LL)

/* A random address has to have come closer than this, at least once, before
 * persistence alone makes it a follower.
 *
 * A random address carries no vendor to reason with, so distance is the only
 * evidence left, and at the edge of range it is evidence of nothing. The case
 * that set this: a neighbour's gadget with a static random address sitting at
 * -82 to -90 dBm, drifting across the floor, announced afresh every time it
 * came back. Things genuinely near a person read -40 to -70. Vendor-identified
 * addresses keep the wider floor; a Ring at the edge of range is still a Ring. */
#define OBSERVORE_RANDOM_FOLLOWER_RSSI (-80)

/* What "came with you" needs beyond not having faded.
 *
 * Not fading is necessary and is not sufficient: a device that is faint
 * everywhere has nothing to fade. A neighbour's phone heard at -72 dBm from
 * the house and -72 dBm from the garden passes a fade test perfectly, and
 * looks exactly like something in a pocket to a rule that only measures
 * change. Two walks produced five promotions, of which the two faintest had
 * never been anywhere near anybody.
 *
 * So proximity as well: something carried is close, and -70 dBm is already
 * generous for a phone in the other pocket or a bag. And repetition, because
 * a thing that travelled with you is heard throughout the journey rather
 * than once by chance -- which is what separates a companion from a stranger
 * the board happened to pass. */
#define OBSERVORE_TAILING_NEAR_RSSI (-70)
#define OBSERVORE_TAILING_MIN_HITS  5

/* How long a device stays "already announced" after it drops out of the
 * table. It is still tracked and still scored when it comes back -- the level
 * is honest -- but the digest does not repeat it. Six hours covers a device
 * fading and returning through an evening without covering one that has
 * genuinely gone and come back the next day. */
#define OBSERVORE_ANNOUNCED_TTL_US (6LL * 3600 * 1000000)
#define OBSERVORE_ANNOUNCED_MAX    32

/* Scoring. */
/* Neither a decay interval nor a per-device cooldown appears here any more.
 * The score is a sum over what is currently tracked rather than an
 * accumulator, so there is nothing to throttle and nothing to bleed off: a
 * device counts once while it is present and stops counting when the table
 * forgets it. See observore_track_status(). */
#define OBSERVORE_SCORE_MAX               99

/* The most the follower class may contribute, together, ever.
 *
 * Two is the top of clear, and that is the whole point: a follower is by
 * definition UNIDENTIFIED, so it may fill the list and it may not move the
 * verdict. The detector says "clear" while naming everything it can see,
 * which is an honest pair of statements -- nothing here is identified as
 * surveillance, and here is what is here.
 *
 * This took four attempts, and the first three were wrong about what a
 * follower means. Duration is not evidence: everybody in a restaurant has
 * been near you for an hour. Rotation is not evidence either, which is the
 * one that took hardware to see -- every modern phone rotates its Bluetooth
 * address every quarter of an hour, so "survived a rotation" is not a device
 * evading notice, it is a device behaving normally, and a house full of them
 * put a board at score 17 and alert. Capping the class at the top of caution
 * fixed the number and left the verdict wrong in a quieter way: two boards
 * soaked overnight in an ordinary room sat at exactly the cap for eight
 * hours, amber the whole time, with nothing identified on either. A warning
 * that is always on is not a warning.
 *
 * The ceiling doubles as an invariant. Two is less than the gap between
 * caution and alert, so no quantity of unidentified devices can push an
 * identified one over the line either -- a tracker and a crowd read the same
 * as a tracker. Nothing unidentified ever produces an alert. */
#define OBSERVORE_FOLLOWER_SCORE_CAP      2

/* Within that cap a device that has merely been present counts one, and one
 * that has survived rotating its address counts the class weight -- so the
 * ordering still says "this one has been followed across a rotation" while
 * the ceiling keeps the class inside clear. */
#define OBSERVORE_FOLLOWER_PRESENT_POINTS 1

/* A device that has not been heard from in this long is evicted. */
#define OBSERVORE_DEVICE_TTL_US (30 * 60 * 1000000LL)

/* Adverts weaker than this are ignored: they are far enough away to be
 * someone else's problem, and they dominate the false-positive rate. */
#define OBSERVORE_RSSI_FLOOR (-90)

/* Following a device across an address rotation.
 *
 * A phone rotates its BLE address roughly every fifteen minutes. Keyed by
 * address alone, the tracker saw each rotation as a new device, so a
 * neighbour's handset sitting still all night produced a fresh follower alert
 * every quarter hour -- and a device that genuinely followed someone for two
 * hours was invisible, because none of its addresses lasted long enough.
 *
 * A new random address whose advert fingerprint matches a slot that went
 * quiet in the last ROTATION_WINDOW, at a similar signal strength, is taken to
 * be that slot's device. The quiet requirement is what keeps two identical
 * phones apart: the old address stops transmitting when the new one starts,
 * so a slot still being heard from a moment ago is not the one that rotated. */
#define OBSERVORE_ROTATION_WINDOW_US (20 * 60 * 1000000LL)
#define OBSERVORE_ROTATION_QUIET_US  (10 * 1000000LL)
#define OBSERVORE_ROTATION_RSSI_DB   15

typedef enum {
    OBSERVORE_LEVEL_CLEAR = 0,   /* nothing identified                      */
    OBSERVORE_LEVEL_CAUTION,     /* equipment that could watch              */
    OBSERVORE_LEVEL_ALERT,       /* equipment that is watching              */
} observore_level_t;

/* The ceiling on unidentified devices is load-bearing, so it is checked
 * rather than trusted: the heaviest capability class plus the entire follower
 * class must still fall short of an alert. Retune any of the three and this
 * stops the build rather than quietly letting a crowd escalate a Flipper. */
_Static_assert(OBSERVORE_FOLLOWER_SCORE_CAP + OBSERVORE_SCORE_CAUTION <
                   OBSERVORE_SCORE_ALERT,
               "unidentified devices must not be able to carry an identified "
               "one over the line into alert");

/* The same invariant for the mesh: all strangers together, on top of the whole
 * follower class, still fall short of an alert. The mix of local evidence a
 * stranger lands on cannot be asserted here, so observore_peer_weigh() also
 * clamps strangers to the room that is left under alert when it runs. */
_Static_assert(OBSERVORE_FOLLOWER_SCORE_CAP + OBSERVORE_PEER_STRANGER_CAP <
                   OBSERVORE_SCORE_ALERT,
               "strangers plus followers stay out of alert");

typedef struct {
    uint16_t      score;
    observore_level_t level;
    uint16_t      device_count;
    uint32_t      total_sightings;
    uint32_t      class_counts[OBSERVORE_CLASS_MAX];
    /* How many monitors are switched off. Carried in the status rather than
     * fetched separately so that nothing can report a verdict without it:
     * "clear" and "clear, four monitors off" are different claims, and the
     * second one is the honest one. */
    int           monitors_off;
    /* How much the census took off the number, and in what way.
     *
     * `census_quieted` is devices that contributed nothing because they are
     * household and identifiable; `census_dampened` is devices that
     * contributed half because they are household but their advert shape may
     * name a kind of device rather than one.
     *
     * Here for the same reason `monitors_off` is: a verdict that has had
     * things removed from it has to be able to say so. The device has twice
     * been quietened into uselessness without the screen admitting it, and
     * the fix both times was not a better rule but a visible one. */
    int           census_quieted;
    int           census_dampened;
    /* The parts of `census_quieted` and `census_dampened` that the owner's
     * other nodes caused: devices this node alone would still report. Carried
     * for the same reason `census_quieted` is -- suppression has to say where
     * it came from. */
    int           census_quieted_mesh;
    int           census_dampened_mesh;
    /* How much other nodes' warnings added to `score`, and from whom.
     *
     * Carried in the status for the same reason `monitors_off` and
     * `census_quieted` are: a verdict that another node has added to must be
     * able to say so, or a score that is high for a reason nobody can find in
     * the device list reads as a fault. `peer_points` is the whole addition,
     * split into what trusted nodes and what strangers contributed. Per-sender
     * detail is deliberately not in this struct, which lives on small task
     * stacks; observore_peer_weigh_now() has it. */
    uint8_t       peer_points;
    uint8_t       peer_trusted_points;
    uint8_t       peer_stranger_points;
} observore_status_t;

void observore_track_init(void);

/* Why the board is scoring, in words: up to three distinct labels of the
 * devices that count, heaviest first, comma separated. Uses the score's own
 * rules, so a switched-off monitor or a household device is never named.
 * Labels come from fixed tables, never from anything scanned; followers are
 * named generically because theirs carry a vendor. A label that would not fit
 * is left out whole. Empty when nothing on this board is scoring. */
void observore_track_reasons(char *out, size_t cap);

/* How many journeys the device has made, from the motion sensor.
 *
 * Pushed in rather than pulled, so the tracker depends on a number instead
 * of on a sensor: the host tests drive this directly, and a board with no
 * accelerometer simply never calls it and never promotes anything to
 * OBSERVORE_CLASS_TAILING. */
void observore_track_set_journeys(uint32_t journeys);

/* Which local day the census should judge against, from the sweep.
 *
 * Pushed in rather than read from the clock, like the journey count: the
 * tracker then depends on a number rather than on the time of day, and the
 * host tests can exercise the verdict without a timezone in the way.
 *
 * Until something sets it, the day is OBSERVORE_CENSUS_NO_DAY and the census
 * quiets nothing at all. A board whose clock has never been set cannot tell
 * one day from another, so it cannot know what is furniture. */
void observore_track_set_day(int day);

/* The day the score is judging the census against: what observore_track_set_day()
 * last pushed in, OBSERVORE_CENSUS_NO_DAY until something has. A surface that
 * marks a device as quieted or dampened must judge against this day and not
 * read the clock again, so that a row's mark and the points it carries agree
 * even in the moment between a day change and the next sweep. */
int observore_track_day(void);

/* Whether the board is at the far end of a journey: open once the
 * surroundings confirm it is somewhere else, closed half a minute later.
 *
 * This is what makes "came with you" mean anything, and the timing is the
 * whole of it. Presence before and after a journey describes an entire
 * household, because a round trip comes home. Presence from the moment the
 * board was picked up is no better: that window starts at the front door,
 * surrounded by everything that lives in the house, and the strongest
 * reading in it is taken on the way out -- which is how a garden walk
 * promoted two kitchen devices that had never left.
 *
 * What a device has to show is presence *at the far end*: heard there,
 * repeatedly, close by, and no fainter than it is at home. */
void observore_track_set_at_far_end(bool at_far_end);

/* Feed one raw observation in.  Handles classification, the follower
 * heuristic, deduplication and scoring.  Returns true when this observation
 * produced or updated a reportable device.  `now_us` is the monotonic clock
 * in microseconds. */
bool observore_track_observe(const observore_observation_t *obs, int64_t now_us);

/* Evict devices that have not been heard from within the TTL.  Call
 * periodically; there is no decay left to apply. */
void observore_track_tick(int64_t now_us);

void observore_track_status(observore_status_t *out, int64_t now_us);

/* The two halves of the status that a warning's surface needs on its own.
 *
 * observore_track_local() gives the classes that count here right now (bit c
 * for class c) and the local score before any warning is added. It is what a
 * caller needs to ask the pure rule, observore_peer_weigh(), a question about
 * a warning set of its own.
 *
 * observore_track_peer_weight() gives every warning's share of the score, the
 * numbers the status carries as peer_points, from the same walk and the same
 * arguments, so a listing and the score cannot disagree. Callers: the console
 * and the publish loop (/api/peers, the "peer report" log line) and the glass.
 * Both take the tracker's lock and then the peer lock, in that order, and
 * nothing in the peer module calls back into the tracker. Neither copies the
 * warning table onto the caller's stack; the shares are written into `out`. */
void observore_track_local(uint32_t *counting_mask, uint16_t *base_score);
void observore_track_peer_weight(observore_peer_weight_t *out, int64_t now_us);

/* Snapshot the device table, most recently seen first.  Returns the number of
 * entries written.  Only classified devices are returned -- the unclassified
 * ones exist purely to feed the follower heuristic. */
size_t observore_track_snapshot(observore_event_t *out, size_t max);

/* Collect devices classified since the last call and mark them reported.
 * This is the serial event log: each detection is printed once, when it is
 * first identified, rather than on every repeat sighting. */
/* Snapshot the devices that were NOT classified, busiest first.  These are
 * the ones worth naming and muting before they ever trip the follower
 * heuristic -- your own phone, your own speakers, the neighbour's TV. */
size_t observore_track_nearby(observore_event_t *out, size_t max);

/* Every device currently tracked, classified or not.  Used to take a
 * baseline: mark everything in range as known. */
size_t observore_track_all(observore_event_t *out, size_t max);

/* Drop every device an ignore rule now covers, and report how many went.
 *
 * Muting suppresses what arrives next; it says nothing about what is already
 * in the table, which then sits there until it ages out half an hour later.
 * On a screen that reads as the ignore having failed -- the thing you just
 * dismissed is still in front of you. Called after a rule is added so the
 * table and the rules agree at the moment of the decision. */
size_t observore_track_forget_muted(void);

/* The same walk in bounded chunks, so a caller can process every tracked
 * device without a buffer big enough to hold them all at once. Copies up to
 * `max` in-use devices from slot `*cursor` onward, advances `*cursor` past the
 * last slot examined, and returns how many were copied. Start with *cursor = 0
 * and call until it returns fewer than `max`. Lets a board with no PSRAM take a
 * full baseline from a few-KB buffer instead of a ~23 KB one. */
size_t observore_track_all_from(observore_event_t *out, size_t max, size_t *cursor);

/* Collect devices classified since the last call and mark them reported.
 * This is the serial event log: each detection is reported once, when it is
 * first identified, rather than on every repeat sighting. */
size_t observore_track_drain_new(observore_event_t *out, size_t max);

void observore_track_clear(void);

const char *observore_level_name(observore_level_t level);
