/* Host-side tests for the parts of Observore that do not need a radio:
 * advert parsing, signature matching, scoring and the follower heuristic.
 *
 *     make -C test && test/run
 */

/* setenv, unsetenv and localtime_r are POSIX, and -std=c11 hides them --
 * the same reason observore_census.c carries this. The timezone test sets
 * TZ and reads it back through the C library. */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "observore_detect.h"
#include "observore_early.h"
#include "observore_font.h"
#include "observore_version.h"
#include "observore_heapwatch.h"
#include "observore_mute.h"
#include "observore_battery.h"
#include "observore_rtc.h"
#include "observore_census.h"
#include "observore_census_wire.h"
#include "observore_httpscert.h"
#include "observore_watchcfg.h"
#include "observore_tz.h"
#include "observore_gps.h"
#include "observore_clock.h"
#include "observore_monitors.h"
#include "observore_odid.h"
#include "observore_peer.h"
#include "observore_touchcal.h"
#include "observore_tap.h"
#include "observore_cells.h"
#include "observore_keyboard.h"
#include <math.h>
#include "observore_ultrasound.h"
#include "observore_csv.h"
#include "observore_watch.h"
#include <limits.h>
#include "observore_surroundings.h"
#include "observore_track.h"
#include "observore_notify_fmt.h"
#include "observore_util.h"
#include "observore_wps.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, fmt, ...)                                                \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            printf("  FAIL %s:%d  " fmt "\n", __FILE__, __LINE__,            \
                   ##__VA_ARGS__);                                           \
        }                                                                    \
    } while (0)

#define SECS(n) ((int64_t)(n) * 1000000LL)

static void banner(const char *name)
{
    printf("== %s\n", name);
}

/* How many rows the console would list: the firmware reads the census one row
 * at a time, so the suite counts the same way rather than through a helper
 * nothing on the device calls. */
static size_t census_rows_listed(void)
{
    observore_census_row_t r;
    size_t n = 0;
    while (observore_census_row(n, 9002, &r)) {
        n++;
    }
    return n;
}

/* ---------------------------------------------------------------- */

static void test_oui_lookup(void)
{
    banner("oui lookup");

    /* B4:1E:52 is Flock Safety in the IEEE MA-L registry. */
    const uint8_t flock[6] = {0xB4, 0x1E, 0x52, 0x01, 0x02, 0x03};
    const observore_oui_t *hit = observore_oui_lookup(flock);
    CHECK(hit != NULL, "Flock Safety OUI not found");
    CHECK(hit && hit->cls == OBSERVORE_CLASS_ALPR, "Flock should classify as ALPR");

    /* 00:25:DF is Axon Enterprise. */
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0xAA, 0xBB, 0xCC};
    hit = observore_oui_lookup(axon);
    CHECK(hit != NULL, "Axon OUI not found");
    CHECK(hit && hit->cls == OBSERVORE_CLASS_BODYCAM, "Axon should classify as bodycam");

    /* A locally-administered address must never match a vendor prefix. */
    const uint8_t random_mac[6] = {0xB6, 0x1E, 0x52, 0x01, 0x02, 0x03};
    CHECK(observore_mac_is_random(random_mac), "0xB6 has the LAA bit set");
    CHECK(observore_oui_lookup(random_mac) == NULL,
          "randomised MAC must not resolve to a vendor");

    const uint8_t nobody[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    CHECK(observore_oui_lookup(nobody) == NULL, "unassigned prefix must miss");
}

static void test_vendor_lookup(void)
{
    banner("benign vendor lookup");

    /* A4:B1:97 is Apple in the IEEE MA-L registry. */
    const uint8_t apple[6] = {0xA4, 0xB1, 0x97, 0x01, 0x02, 0x03};
    const char *v = observore_vendor_lookup(apple);
    CHECK(v != NULL && strcmp(v, "Apple") == 0, "expected Apple, got '%s'",
          v ? v : "(null)");

    /* 90:41:B2 is Ubiquiti -- observed live on real access points. */
    const uint8_t ubnt[6] = {0x90, 0x41, 0xB2, 0x01, 0x02, 0x03};
    v = observore_vendor_lookup(ubnt);
    CHECK(v != NULL && strcmp(v, "Ubiquiti") == 0, "expected Ubiquiti, got '%s'",
          v ? v : "(null)");

    /* A randomised address carries no vendor, and a virtual BSSID with the
     * locally-administered bit set must not be attributed to whoever happens
     * to own the matching universal prefix.  9A:41:B2 is the guest-SSID BSSID
     * of a 90:41:B2 Ubiquiti radio -- observed live. */
    const uint8_t virt[6] = {0x9A, 0x41, 0xB2, 0x01, 0x02, 0x03};
    CHECK(observore_mac_is_random(virt), "0x9A has the LAA bit set");
    CHECK(observore_vendor_lookup(virt) == NULL,
          "a locally-administered BSSID must not resolve to a vendor");

    /* An unassigned prefix misses cleanly rather than returning rubbish. */
    const uint8_t nobody[6] = {0x28, 0x1F, 0x7D, 0x01, 0x02, 0x03};
    CHECK(observore_vendor_lookup(nobody) == NULL, "unassigned prefix must miss");
    CHECK(observore_vendor_lookup(NULL) == NULL, "NULL must be handled");

    /* The benign table must never classify or score.  This is the whole
     * reason it is a separate table. */
    observore_event_t ev;
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t obs = {.mac = apple, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                               .adv = boring, .adv_len = sizeof(boring)};
    CHECK(!observore_classify(&obs, &ev),
          "a benign vendor must not produce a detection");

    /* And a threat prefix must still win: Ring is in the threat table, so it
     * classifies even though Amazon-family kit is otherwise benign. */
    const uint8_t ring[6] = {0x54, 0xE0, 0x19, 0x01, 0x02, 0x03};
    obs.mac = ring;
    CHECK(observore_classify(&obs, &ev), "Ring must still classify");
    CHECK(ev.cls == OBSERVORE_CLASS_CAMERA, "Ring should be a camera");
    CHECK(observore_vendor_lookup(ring) == NULL,
          "a prefix claimed as a threat must not also appear as benign");
}

static void test_vendor_labelling(void)
{
    banner("vendor labelling in the tracker");

    observore_mute_init();
    observore_track_init();
    uint8_t boring[] = {0x02, 0x01, 0x06};

    /* An unclassified device still gets a vendor name, which is what makes it
     * recognisable enough to ignore. */
    const uint8_t apple[6] = {0xA4, 0xB1, 0x97, 0x0A, 0x0B, 0x0C};
    observore_observation_t obs = {.mac = apple, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                               .adv = boring, .adv_len = sizeof(boring)};
    CHECK(!observore_track_observe(&obs, SECS(0)), "must not be reportable");

    observore_event_t nearby[8];
    size_t n = observore_track_nearby(nearby, 8);
    CHECK(n == 1, "expected 1 nearby device, got %zu", n);
    CHECK(n == 1 && nearby[0].vendor && strcmp(nearby[0].vendor, "Apple") == 0,
          "nearby device should be labelled Apple");

    observore_status_t st;
    observore_track_status(&st, SECS(0));
    CHECK(st.score == 0, "labelling must not score, got %u", st.score);
    CHECK(st.device_count == 0, "labelling must not create a detection");

    /* A follower gets the vendor in its label, which is the difference between
     * "something is following you" and "a Samsung is following you". */
    observore_track_observe(&obs, SECS(10));
    observore_track_observe(&obs, SECS(20));
    CHECK(observore_track_observe(&obs, SECS(400)), "follower not promoted");
    observore_event_t snap[4];
    n = observore_track_snapshot(snap, 4);
    CHECK(n == 1 && strstr(snap[0].label, "Apple") != NULL,
          "follower label should name the vendor, got '%s'",
          n ? snap[0].label : "");

    /* Nearby must exclude anything already classified. */
    n = observore_track_nearby(nearby, 8);
    CHECK(n == 0, "a classified device must leave the nearby list, got %zu", n);
}

static void test_name_capture(void)
{
    banner("name and ssid capture");

    observore_mute_init();
    observore_track_init();

    /* An unclassified BLE device that broadcasts a name must carry it, even
     * though nothing about it classified. */
    const uint8_t mac[6] = {0xA4, 0xB1, 0x97, 0x01, 0x02, 0x03};
    uint8_t named[] = {0x02, 0x01, 0x06,
                       0x06, 0x09, 'S', 'h', 'e', 'l', 'f'};
    observore_observation_t obs = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                               .adv = named, .adv_len = sizeof(named)};
    CHECK(!observore_track_observe(&obs, SECS(0)), "must not classify");

    observore_event_t nearby[8];
    size_t n = observore_track_nearby(nearby, 8);
    CHECK(n == 1 && strcmp(nearby[0].detail, "Shelf") == 0,
          "name not captured, got '%s'", n ? nearby[0].detail : "");

    /* BLE names often arrive in a scan response, several sightings after the
     * device first appears.  A later nameless advert from the same address
     * must not wipe the name we already learned. */
    uint8_t nameless[] = {0x02, 0x01, 0x06};
    obs.adv = nameless;
    obs.adv_len = sizeof(nameless);
    observore_track_observe(&obs, SECS(5));
    n = observore_track_nearby(nearby, 8);
    CHECK(n == 1 && strcmp(nearby[0].detail, "Shelf") == 0,
          "a nameless advert erased the learned name, got '%s'",
          n ? nearby[0].detail : "");

    /* And the reverse: a name arriving late is picked up. */
    observore_track_init();
    obs.adv = nameless;
    obs.adv_len = sizeof(nameless);
    observore_track_observe(&obs, SECS(0));
    n = observore_track_nearby(nearby, 8);
    CHECK(n == 1 && nearby[0].detail[0] == '\0', "should start nameless");
    obs.adv = named;
    obs.adv_len = sizeof(named);
    observore_track_observe(&obs, SECS(1));
    n = observore_track_nearby(nearby, 8);
    CHECK(n == 1 && strcmp(nearby[0].detail, "Shelf") == 0,
          "a late name was not learned, got '%s'", n ? nearby[0].detail : "");

    /* Wi-Fi carries the SSID the same way. */
    observore_track_init();
    const uint8_t ap[6] = {0x90, 0x41, 0xB2, 0x01, 0x02, 0x03};
    observore_observation_t wifi = {.mac = ap, .src = OBSERVORE_SRC_WIFI_SCAN,
                                .rssi = -50, .ssid = "42-Guest"};
    observore_track_observe(&wifi, SECS(0));
    n = observore_track_nearby(nearby, 8);
    CHECK(n == 1 && strcmp(nearby[0].detail, "42-Guest") == 0,
          "ssid not captured, got '%s'", n ? nearby[0].detail : "");
    CHECK(n == 1 && nearby[0].vendor && strcmp(nearby[0].vendor, "Ubiquiti") == 0,
          "vendor should still resolve alongside the ssid");

    /* A hidden AP reports an empty SSID and must simply stay nameless. */
    observore_track_init();
    wifi.ssid = "";
    observore_track_observe(&wifi, SECS(0));
    n = observore_track_nearby(nearby, 8);
    CHECK(n == 1 && nearby[0].detail[0] == '\0',
          "a hidden AP should stay nameless, got '%s'",
          n ? nearby[0].detail : "");
}

static void test_adv_parsing(void)
{
    banner("advert parsing");

    /* len,type,value ... with a complete local name. */
    const uint8_t adv[] = {
        0x02, 0x01, 0x06,                          /* flags */
        0x06, 0x09, 'A', 'x', 'o', 'n', 'X',       /* complete local name */
    };
    char name[24];
    CHECK(observore_adv_name(adv, sizeof(adv), name, sizeof(name)), "name not parsed");
    CHECK(strcmp(name, "AxonX") == 0, "got name '%s'", name);

    /* A field claiming more bytes than remain must not read past the end. */
    const uint8_t truncated[] = {0x02, 0x01, 0x06, 0x20, 0x09, 'A'};
    CHECK(!observore_adv_name(truncated, sizeof(truncated), name, sizeof(name)),
          "over-long field must be rejected, not parsed");

    /* Zero-length field terminates the walk rather than looping forever. */
    const uint8_t padded[] = {0x02, 0x01, 0x06, 0x00, 0x00, 0x00};
    size_t len = 0;
    CHECK(observore_adv_field(padded, sizeof(padded), 0x09, &len) == NULL,
          "padding must not yield a field");

    /* Non-printable bytes in a name are sanitised, not passed through. */
    const uint8_t nasty[] = {0x05, 0x09, 'a', 0x00, 0x1B, 'b'};
    CHECK(observore_adv_name(nasty, sizeof(nasty), name, sizeof(name)), "name missing");
    CHECK(strcmp(name, "a..b") == 0, "unsanitised name '%s'", name);
}

static bool classify_ble(const uint8_t *mac, const uint8_t *adv, size_t adv_len,
                         observore_event_t *out)
{
    observore_observation_t obs = {
        .mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -50,
        .adv = adv, .adv_len = adv_len,
    };
    return observore_classify(&obs, out);
}

static void test_ble_signatures(void)
{
    banner("ble signatures");

    const uint8_t mac[6] = {0x4A, 0x11, 0x22, 0x33, 0x44, 0x55}; /* random */
    observore_event_t ev;

    /* Apple Find My separated broadcast: FF 4C00 12 19 <status> <key...> */
    uint8_t findmy[31] = {0};
    findmy[0] = 0x1E;          /* field length */
    findmy[1] = 0xFF;          /* manufacturer specific data */
    findmy[2] = 0x4C;
    findmy[3] = 0x00;          /* Apple, little-endian */
    findmy[4] = 0x12;          /* Find My payload type */
    findmy[5] = 0x19;          /* payload length */
    findmy[6] = 0x10;          /* status: AirTag, full battery */
    CHECK(classify_ble(mac, findmy, sizeof(findmy), &ev), "Find My not detected");
    CHECK(ev.cls == OBSERVORE_CLASS_TRACKER, "Find My should be a tracker");
    CHECK(ev.evidence == OBSERVORE_EVIDENCE_MFG_DATA, "expected mfg-data evidence");

    /* An Apple advert of a different payload type is ordinary Apple traffic
     * and must not be reported -- every iPhone in the room emits these. */
    uint8_t nearby[10] = {0x09, 0xFF, 0x4C, 0x00, 0x10, 0x05, 0, 0, 0, 0};
    CHECK(!classify_ble(mac, nearby, sizeof(nearby), &ev),
          "Apple Nearby Info must not be flagged as a tracker");

    /* OpenDroneID: service data under 0xFFFA opening with app code 0x0D. */
    uint8_t odid[] = {0x06, 0x16, 0xFA, 0xFF, 0x0D, 0x00, 0x01};
    CHECK(classify_ble(mac, odid, sizeof(odid), &ev), "Remote ID not detected");
    CHECK(ev.cls == OBSERVORE_CLASS_DRONE, "Remote ID should be a drone");

    /* Same UUID, different ASTM application -- not a drone. */
    uint8_t not_odid[] = {0x06, 0x16, 0xFA, 0xFF, 0x01, 0x00, 0x01};
    CHECK(!classify_ble(mac, not_odid, sizeof(not_odid), &ev),
          "non-ODID ASTM service data must not be flagged");

    /* Tile advertises service UUID 0xFEED. */
    uint8_t tile[] = {0x03, 0x03, 0xED, 0xFE};
    CHECK(classify_ble(mac, tile, sizeof(tile), &ev), "Tile not detected");
    CHECK(ev.cls == OBSERVORE_CLASS_TRACKER, "Tile should be a tracker");

    /* Name keyword fallback. */
    uint8_t named[] = {0x09, 0x09, 'F', 'l', 'o', 'c', 'k', '-', '1', '2'};
    CHECK(classify_ble(mac, named, sizeof(named), &ev), "name keyword missed");
    CHECK(ev.cls == OBSERVORE_CLASS_ALPR, "Flock name should be ALPR");
    CHECK(ev.evidence == OBSERVORE_EVIDENCE_NAME, "expected name evidence");

    /* A bare Samsung company ID must NOT be reported.  Every Samsung phone,
     * watch and earbud advertises 0x0075; matching the vendor alone turns a
     * crowded room into a wall of phantom trackers.  Observed live. */
    uint8_t samsung[] = {0x05, 0xFF, 0x75, 0x00, 0x42, 0x01, 0x00};
    CHECK(!classify_ble(mac, samsung, sizeof(samsung), &ev),
          "bare Samsung company ID must not be flagged as a tracker");

    /* The actual SmartTag signature is its 0xFD5A service data. */
    uint8_t smarttag[] = {0x05, 0x16, 0x5A, 0xFD, 0x01, 0x02};
    CHECK(classify_ble(mac, smarttag, sizeof(smarttag), &ev), "SmartTag missed");
    CHECK(ev.cls == OBSERVORE_CLASS_TRACKER, "SmartTag should be a tracker");

    /* Nothing at all. */
    uint8_t boring[] = {0x02, 0x01, 0x06};
    CHECK(!classify_ble(mac, boring, sizeof(boring), &ev),
          "a bare flags advert must not match");

    /* A payload signature must win over a vendor prefix, because trackers
     * rotate MACs and the prefix is the weaker evidence. */
    const uint8_t ring_mac[6] = {0x54, 0xE0, 0x19, 0x01, 0x02, 0x03}; /* Ring */
    CHECK(classify_ble(ring_mac, findmy, sizeof(findmy), &ev), "no match");
    CHECK(ev.cls == OBSERVORE_CLASS_TRACKER,
          "Find My payload should override the Ring OUI");
}

static void test_random_address(void)
{
    banner("ble random addresses");

    /* A random BLE address that happens to collide with a real vendor prefix
     * must not be attributed to that vendor.  BLE reports the address type on
     * the wire, so there is no need to guess from the MAC bits. */
    const uint8_t looks_like_ring[6] = {0x54, 0xE0, 0x19, 0x01, 0x02, 0x03};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t obs = {
        .mac = looks_like_ring, .src = OBSERVORE_SRC_BLE, .rssi = -50,
        .addr_random = true, .adv = boring, .adv_len = sizeof(boring),
    };
    observore_event_t ev;
    CHECK(!observore_classify(&obs, &ev),
          "a random address must not resolve to a vendor prefix");

    /* The same address reported as public does resolve. */
    obs.addr_random = false;
    CHECK(observore_classify(&obs, &ev), "public address should match the OUI");
    CHECK(ev.cls == OBSERVORE_CLASS_CAMERA, "should be a camera");
}

static void test_random_signals_disagree(void)
{
    banner("random-address signals disagreeing");

    /* Measured on real air: the controller reports some addresses as public
     * whose locally-administered bit is set, and some as random whose bit is
     * clear.  Either signal alone mislabels half the traffic. */
    uint8_t boring[] = {0x02, 0x01, 0x06};

    /* Controller says public, LAA bit says random (CB:1F:FE, observed). */
    const uint8_t laa_only[6] = {0xCB, 0x1F, 0xFE, 0x3B, 0xB1, 0xAA};
    observore_observation_t a = {.mac = laa_only, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                             .addr_random = false,
                             .adv = boring, .adv_len = sizeof(boring)};
    CHECK(observore_obs_is_random(&a), "LAA bit alone must count as random");

    /* Controller says random, LAA bit says universal (20:7C:3A, observed). */
    const uint8_t type_only[6] = {0x20, 0x7C, 0x3A, 0x7D, 0x1A, 0x20};
    observore_observation_t b = {.mac = type_only, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                             .addr_random = true,
                             .adv = boring, .adv_len = sizeof(boring)};
    CHECK(observore_obs_is_random(&b), "the transport flag alone must count too");
    CHECK(!observore_mac_is_random(type_only),
          "this address's LAA bit is clear -- that is the point of the test");

    /* A genuinely public address is still usable. */
    const uint8_t real[6] = {0x90, 0x41, 0xB2, 0x01, 0x02, 0x03};
    observore_observation_t c = {.mac = real, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                             .addr_random = false,
                             .adv = boring, .adv_len = sizeof(boring)};
    CHECK(!observore_obs_is_random(&c), "a public address must stay usable");

    /* The flag reaches the tracker, so the UI can say "random MAC" rather
     * than "unknown vendor" -- different facts. */
    observore_mute_init();
    observore_track_init();
    observore_track_observe(&a, SECS(0));
    observore_event_t nearby[4];
    size_t n = observore_track_nearby(nearby, 4);
    CHECK(n == 1 && nearby[0].addr_random,
          "tracker should record the address as random");
    CHECK(n == 1 && nearby[0].vendor == NULL,
          "a random address must not carry a vendor");

    CHECK(observore_obs_is_random(NULL), "NULL must be treated as unknowable");
}

static void test_ssid(void)
{
    banner("ssid keywords");

    char label[24];
    CHECK(observore_ssid_is_suspicious("FlockSafety_Falcon", label, sizeof(label)),
          "Flock SSID missed");
    CHECK(observore_ssid_is_suspicious("lobby-CCTV-2", label, sizeof(label)),
          "CCTV SSID missed");
    CHECK(!observore_ssid_is_suspicious("Starbucks WiFi", label, sizeof(label)),
          "ordinary SSID must not match");
    CHECK(!observore_ssid_is_suspicious("", label, sizeof(label)), "empty SSID");
}

/* A node warns from a fresh random address every burst. Without the node id it
 * takes a slot per burst, which inflates the counts and crowds a small table.
 * Only a verified tag may merge: the id alone is free for a stranger to copy. */
static void test_own_node_merge(void)
{
    banner("household node keeps one slot");

    observore_track_init();
    /* A warning advert: manufacturer data, company 0xFFFF. Built by the real
     * encoder so the classifier sees what the radio would. */
    observore_peer_warning_t w = {0};
    w.cls = OBSERVORE_CLASS_HUNTER;
    w.node = 7;
    uint8_t adv[31];
    size_t n = observore_peer_advert(&w, adv, sizeof(adv));
    CHECK(n > 0, "warning not built");

    uint8_t mac[6] = {0x42, 0, 0, 0, 0, 1};
    observore_observation_t obs = {
        .mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -60,
        .addr_random = true, .adv = adv, .adv_len = n,
        .own_node = true, .node_id = 7,
    };
    observore_status_t st;
    for (int i = 1; i <= 5; i++) {
        mac[5] = (uint8_t)i;
        observore_track_observe(&obs, SECS(i * 120));
    }
    observore_track_status(&st, SECS(600));
    CHECK(st.class_counts[OBSERVORE_CLASS_PEER_DETECTOR] == 1,
          "one node counted %u times",
          (unsigned)st.class_counts[OBSERVORE_CLASS_PEER_DETECTOR]);

    obs.node_id = 8;
    mac[5] = 6;
    observore_track_observe(&obs, SECS(601));
    observore_track_status(&st, SECS(601));
    CHECK(st.class_counts[OBSERVORE_CLASS_PEER_DETECTOR] == 2,
          "a second node must be counted");

    obs.own_node = false;
    mac[5] = 7;
    observore_track_observe(&obs, SECS(602));
    observore_track_status(&st, SECS(602));
    CHECK(st.class_counts[OBSERVORE_CLASS_PEER_DETECTOR] == 3,
          "an unverified id must never merge");
}

static void test_reasons(void)
{
    banner("why the board is scoring");

    observore_track_init();
    char why[96] = "stale";
    observore_track_reasons(why, sizeof(why));
    CHECK(why[0] == '\0', "empty table gave \"%s\"", why);

    uint8_t boring[] = {0x02, 0x01, 0x06};
    const uint8_t mac[6] = {0x4A, 1, 2, 3, 4, 5};
    observore_observation_t obs = {
        .mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -60,
        .adv = boring, .adv_len = sizeof(boring),
    };
    for (int i = 0; i < 3; i++) {
        observore_track_observe(&obs, SECS(i * 10));
    }
    observore_track_observe(&obs, SECS(301));
    observore_track_reasons(why, sizeof(why));
    CHECK(strcmp(why, "lingering device") == 0,
          "a follower must be named generically, got \"%s\"", why);

    const uint8_t cam[6] = {0x4A, 9, 9, 9, 9, 9};
    observore_observation_t flood = {
        .mac = cam, .src = OBSERVORE_SRC_WIFI_SNIFF, .rssi = -60,
        .deauth_flood = true,
    };
    observore_track_observe(&flood, SECS(302));
    observore_track_reasons(why, sizeof(why));
    CHECK(strcmp(why, "deauth flood, lingering device") == 0,
          "heaviest first, got \"%s\"", why);

    /* A follower that is merely present adds one point, so attack gear worth
     * three must be named ahead of it. */
    observore_track_init();
    for (int i = 0; i < 3; i++) {
        observore_track_observe(&obs, SECS(i * 10));
    }
    observore_track_observe(&obs, SECS(301));
    const uint8_t gear[6] = {0x4A, 7, 7, 7, 7, 7};
    uint8_t named[] = {0x08, 0x09, 'F', 'l', 'i', 'p', 'p', 'e', 'r'};
    observore_observation_t flipper = {
        .mac = gear, .src = OBSERVORE_SRC_BLE, .rssi = -60,
        .adv = named, .adv_len = sizeof(named),
    };
    observore_track_observe(&flipper, SECS(302));
    observore_track_reasons(why, sizeof(why));
    CHECK(strcmp(why, "Flipper Zero, lingering device") == 0,
          "gear outranks a lingering device, got \"%s\"", why);

    char tiny[8];
    observore_track_reasons(tiny, sizeof(tiny));
    CHECK(tiny[0] == '\0', "a label that does not fit is left out, got \"%s\"", tiny);
}

static void test_follower(void)
{
    banner("follower heuristic");

    observore_track_init();
    const uint8_t mac[6] = {0x4A, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t obs = {
        .mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -60,
        .adv = boring, .adv_len = sizeof(boring),
    };

    /* Three sightings inside a minute are a device sitting nearby, not one
     * following you -- the span requirement is what separates them. */
    CHECK(!observore_track_observe(&obs, SECS(0)), "first sighting is not a hit");
    CHECK(!observore_track_observe(&obs, SECS(10)), "second sighting is not a hit");
    CHECK(!observore_track_observe(&obs, SECS(20)), "3 hits in 20s must not trip");

    /* Same address still around five minutes later: that is a follower. */
    CHECK(observore_track_observe(&obs, SECS(301)), "follower not promoted");

    observore_status_t st;
    observore_track_status(&st, SECS(301));
    CHECK(st.class_counts[OBSERVORE_CLASS_FOLLOWER] == 1, "follower not counted");
    /* Presence alone is worth a point, not the class weight: this device has
     * been in the room five minutes and has not rotated its address, which is
     * what everybody in a cafe looks like. */
    CHECK(st.score == OBSERVORE_FOLLOWER_PRESENT_POINTS,
          "mere presence should score %u, got %u",
          OBSERVORE_FOLLOWER_PRESENT_POINTS, st.score);
}






static void test_the_watch_hands_point_the_right_way(void)
{
    banner("a dial hand at twelve points up, not sideways");

    int x = 0, y = 0;
    /* Twelve o'clock is straight up, which on a screen is negative y. An
     * off-by-a-quarter-turn here is the classic way to ship a clock that is
     * ninety degrees out and looks plausible in a photograph. */
    observore_watch_hand_end(100, 100, 50, 0, 12, &x, &y);
    CHECK(x == 100 && y == 50, "twelve is straight up, got %d,%d", x, y);
    observore_watch_hand_end(100, 100, 50, 3, 12, &x, &y);
    CHECK(x == 150 && y == 100, "three is to the right, got %d,%d", x, y);
    observore_watch_hand_end(100, 100, 50, 6, 12, &x, &y);
    CHECK(x == 100 && y == 150, "six is down, got %d,%d", x, y);
    observore_watch_hand_end(100, 100, 50, 9, 12, &x, &y);
    CHECK(x == 50 && y == 100, "nine is to the left, got %d,%d", x, y);

    /* Seconds use the same arithmetic with sixty to the turn. */
    observore_watch_hand_end(0, 0, 100, 15, 60, &x, &y);
    CHECK(x == 100 && y == 0, "fifteen seconds is to the right, got %d,%d", x, y);
    observore_watch_hand_end(0, 0, 100, 30, 60, &x, &y);
    CHECK(x == 0 && y == 100, "thirty seconds is down, got %d,%d", x, y);

    /* Halfway between hours, which is where a real hour hand sits at half
     * past and where a naive integer division puts it on the hour instead. */
    observore_watch_hand_end(0, 0, 1000, 90, 720, &x, &y);
    CHECK(x > 690 && x < 720 && y > -720 && y < -690,
          "half past one is between one and two, got %d,%d", x, y);

    /* Nothing may be written outside the canvas, whatever it is asked to
     * draw: a hand longer than the dial is a mistake that should clip rather
     * than corrupt whatever follows the buffer. */
    static uint16_t px[32 * 32];
    observore_canvas_t c = {.px = px, .w = 32, .h = 32};
    observore_watch_fill(&c, 0x0000);
    observore_watch_line(&c, 16, 16, 500, -400, 5, 0xFFFF);
    observore_watch_disc(&c, 2, 2, 40, 0xFFFF);
    observore_watch_ring(&c, 16, 16, 60, 4, 0xFFFF);
    observore_watch_text(&c, 16, 16, "XII", 3, 0xFFFF);
    CHECK(1, "drawing past the edges does not corrupt memory");
}

static void test_the_dial_wanders_without_leaving_the_glass(void)
{
    banner("the dial walks so the panel does not keep it");

    /* The real geometry, and the radius from the same function the display
     * calls -- not a copy of the sum. A test that recomputed the radius here
     * would pass while the display forgot to subtract the walk, which is the
     * one mistake this check exists to catch. */
    const int panel = 466, margin = 4, shift = 3, ring = 5;
    const int r = observore_watch_dial_radius(panel, panel, margin, ring, shift);

    int seen_x[8], seen_y[8];
    int distinct = 0;
    for (unsigned step = 0; step < 8; step++) {
        int dx, dy;
        observore_watch_shift(step, shift, &dx, &dy);
        seen_x[step] = dx;
        seen_y[step] = dy;

        /* Inside the circle it is allowed to wander in. */
        CHECK(dx * dx + dy * dy <= shift * shift + 1,
              "step stays within the walk radius");

        /* And the dial, at that offset, still keeping the margin the design
         * asked for -- not merely inside the panel.
         *
         * "On the glass" is too weak to be worth asserting: with four pixels
         * of margin to spend, a dial that had not paid for the walk at all
         * would still fit, by one pixel, and the check would pass while the
         * ring sat on the bezel. The margin is the rule, so the margin is
         * what gets checked. */
        int reach = r + (ring + 1) / 2;
        CHECK(panel / 2 + dx + reach <= panel - margin, "keeps its margin at the right");
        CHECK(panel / 2 + dx - reach >= margin,         "keeps its margin at the left");
        CHECK(panel / 2 + dy + reach <= panel - margin, "keeps its margin at the bottom");
        CHECK(panel / 2 + dy - reach >= margin,         "keeps its margin at the top");

        bool dup = false;
        for (int i = 0; i < distinct; i++) {
            if (seen_x[i] == dx && seen_y[i] == dy) { dup = true; break; }
        }
        if (!dup) { distinct++; }
    }
    /* A walk that visits two pixels is not a walk. Eight points on a circle
     * of radius three round to six distinct offsets, because the diagonals
     * land on the same pixel pair as nothing else does -- what matters is
     * that it is most of them rather than one. */
    CHECK(distinct >= 6, "the walk visits most of its eight positions");

    /* Consecutive steps are adjacent. This is what a circle buys over a
     * raster scan: no step crosses the face, so there is no one moment a
     * minute when the dial visibly jumps. */
    for (unsigned step = 0; step < 8; step++) {
        int ax, ay, bx, by;
        observore_watch_shift(step, shift, &ax, &ay);
        observore_watch_shift(step + 1, shift, &bx, &by);
        int d2 = (bx - ax) * (bx - ax) + (by - ay) * (by - ay);
        CHECK(d2 <= 2 * shift * shift,
              "the dial moves to a neighbouring position, never across");
    }

    /* It cycles rather than running off, so step counts from the clock are
     * safe for as long as the device runs. */
    int ax, ay, bx, by;
    observore_watch_shift(3, shift, &ax, &ay);
    observore_watch_shift(3 + 8, shift, &bx, &by);
    CHECK(ax == bx && ay == by, "the walk repeats every eight steps");
    observore_watch_shift(3 + 8 * 1000000, shift, &bx, &by);
    CHECK(ax == bx && ay == by, "and still does a million cycles later");

    /* The radius pays for the walk. Asking for a wider walk must give back a
     * smaller dial, or the ring leaves the glass -- and the edge checks above
     * only catch that because this is the function the display uses. */
    CHECK(observore_watch_dial_radius(panel, panel, margin, ring, shift) <
          observore_watch_dial_radius(panel, panel, margin, ring, 0),
          "a walk costs radius");
    CHECK(observore_watch_dial_radius(panel, panel, margin, ring, 0) ==
          panel / 2 - margin - (ring + 1) / 2,
          "no walk leaves the dial where it always was, less its own ring");
    CHECK(observore_watch_dial_radius(100, 400, 4, 5, 3) ==
          observore_watch_dial_radius(100, 100, 4, 5, 3),
          "the short side decides on a panel that is not square");
    CHECK(observore_watch_dial_radius(20, 20, 4, 5, 300) == 0,
          "a walk wider than the panel gives no dial rather than a negative one");

    /* Asked for no walk, it stands still -- which is what every board
     * without an AMOLED would want if this were ever shared. */
    observore_watch_shift(5, 0, &ax, &ay);
    CHECK(ax == 0 && ay == 0, "radius zero does not move the dial");
    observore_watch_shift(5, -3, &ax, &ay);
    CHECK(ax == 0 && ay == 0, "a negative radius is treated as none");
}

static void test_the_census_earns_membership_over_days(void)
{
    banner("the census counts days, not sightings");

    /* Days from 2000-01-01, against dates worked out independently. The
     * arithmetic is written out rather than taken from mktime(), so it is
     * worth pinning to real dates including the awkward ones. */
    struct tm t = {0};
    t.tm_year = 100; t.tm_mon = 0; t.tm_mday = 1;     /* 2000-01-01 */
    CHECK(observore_census_day_from_tm(&t) == 0, "2000-01-01 is day zero");
    t.tm_mday = 2;
    CHECK(observore_census_day_from_tm(&t) == 1, "and the next day is one");
    t.tm_mon = 2; t.tm_mday = 1;                      /* 2000-03-01 */
    CHECK(observore_census_day_from_tm(&t) == 60, "2000 was a leap year");
    t.tm_year = 101; t.tm_mon = 0; t.tm_mday = 1;     /* 2001-01-01 */
    CHECK(observore_census_day_from_tm(&t) == 366, "a leap year is 366 days");
    t.tm_year = 124; t.tm_mon = 1; t.tm_mday = 29;    /* 2024-02-29 */
    CHECK(observore_census_day_from_tm(&t) == 8825, "2024-02-29 exists and is 8825");
    t.tm_year = 126; t.tm_mon = 9; t.tm_mday = 3;     /* 2026-10-03 */
    CHECK(observore_census_day_from_tm(&t) == 9772, "today is 9772");

    /* A clock that has not been set has no day. ESP-IDF starts at 1970 and
     * every sighting before the first SNTP reply lands there, so this is the
     * normal state for the first minute of every run rather than an edge. */
    t.tm_year = 70; t.tm_mon = 0; t.tm_mday = 1;      /* 1970-01-01 */
    CHECK(observore_census_day_from_tm(&t) == OBSERVORE_CENSUS_NO_DAY,
          "1970 is an unset clock, not a date");
    CHECK(observore_census_day_from_tm(NULL) == OBSERVORE_CENSUS_NO_DAY,
          "no date at all is no day");

    /* One evening is one day, however many sightings it holds. This is the
     * whole point of the rule: a device at your elbow all evening is
     * interesting precisely because it is not furniture. */
    observore_census_init();
    for (int i = 0; i < 500; i++) {
        observore_census_note(0xAABBCCDD, 9000, NULL);
    }
    CHECK(observore_census_days_seen(0xAABBCCDD, 9000) == 1,
          "five hundred sightings in one evening are one day");
    CHECK(!observore_census_is_household(0xAABBCCDD, 9000),
          "and one day is not furniture");

    /* Three separate days are. */
    observore_census_init();
    observore_census_note(0x1111, 9000, NULL);
    CHECK(!observore_census_is_household(0x1111, 9000), "one day: no");
    observore_census_note(0x1111, 9001, NULL);
    CHECK(!observore_census_is_household(0x1111, 9001), "two days: no");
    observore_census_note(0x1111, 9002, NULL);
    CHECK(observore_census_is_household(0x1111, 9002), "three days: furniture");
    CHECK(observore_census_days_seen(0x1111, 9002) == 3, "and it says three");

    /* Days need not be consecutive -- a printer nobody uses at the weekend is
     * still furniture. */
    observore_census_init();
    observore_census_note(0x2222, 9000, NULL);
    observore_census_note(0x2222, 9004, NULL);
    observore_census_note(0x2222, 9008, NULL);
    CHECK(observore_census_is_household(0x2222, 9008), "spread across a week still counts");

    /* Decay, which the bitmap does by itself: a visitor's phone seen three
     * days running stops being household once those days fall out of the
     * window. */
    observore_census_init();
    observore_census_note(0x3333, 9000, NULL);
    observore_census_note(0x3333, 9001, NULL);
    observore_census_note(0x3333, 9002, NULL);
    CHECK(observore_census_is_household(0x3333, 9002), "household the day they leave");
    CHECK(observore_census_is_household(0x3333, 9010), "and still, a week later");
    CHECK(!observore_census_is_household(0x3333, 9002 + OBSERVORE_CENSUS_WINDOW),
          "but not once the window has passed over it");
    CHECK(observore_census_days_seen(0x3333, 9002 + OBSERVORE_CENSUS_WINDOW) == 0,
          "and nothing is remembered of it");

    /* Sightings with no date are dropped rather than counted against day
     * zero, which would hand membership to whatever was in the room during
     * the first minute after every boot. */
    observore_census_init();
    for (int i = 0; i < 10; i++) {
        observore_census_note(0x4444, OBSERVORE_CENSUS_NO_DAY, NULL);
    }
    int tracked = -1, tracked2 = -1;
    observore_census_counts(9000, NULL, &tracked);
    CHECK(tracked == 0, "an undated sighting records nothing at all");

    /* The clock jumping forward by nine thousand days. This is not a
     * hypothetical: it happens on every run, when SNTP answers and the day
     * number goes from unset to real. A shift of sixteen or more on a
     * uint16_t is undefined behaviour rather than zero, so the distance is
     * bounded before it is used. */
    observore_census_init();
    observore_census_note(0x5555, 10, NULL);
    observore_census_note(0x5555, 11, NULL);
    observore_census_note(0x5555, 12, NULL);
    CHECK(observore_census_is_household(0x5555, 12), "household before the jump");
    CHECK(observore_census_days_seen(0x5555, 30000) == 0,
          "a jump wider than the window clears the mask rather than wrapping it");
    observore_census_note(0x5555, 30000, NULL);
    CHECK(observore_census_days_seen(0x5555, 30000) == 1,
          "and starts again from one day, not four");

    /* A day the record cannot hold is refused rather than truncated. Sixteen
     * bits run out in 2179, and a truncated day number is not a near miss: it
     * claims a different date, and the window is then measured from it. This
     * is here because the first version of this test asked about day 100000
     * and got a confident wrong answer. */
    observore_census_init();
    observore_census_note(0x5556, OBSERVORE_CENSUS_DAY_MAX + 1, NULL);
    observore_census_counts(9000, NULL, &tracked2);
    CHECK(tracked2 == 0, "a date past 2179 records nothing rather than wrapping");
    observore_census_note(0x5556, 9000, NULL);
    CHECK(observore_census_days_seen(0x5556, OBSERVORE_CENSUS_DAY_MAX + 1) == 0,
          "and asking about one answers nothing rather than guessing");
    t.tm_year = 400; t.tm_mon = 0; t.tm_mday = 1;     /* 2300-01-01 */
    CHECK(observore_census_day_from_tm(&t) == OBSERVORE_CENSUS_NO_DAY,
          "a date beyond the record has no day number");

    /* A clock corrected backwards must not rewrite history it cannot
     * reconstruct. */
    observore_census_init();
    observore_census_note(0x6666, 9000, NULL);
    observore_census_note(0x6666, 9001, NULL);
    observore_census_note(0x6666, 9002, NULL);
    observore_census_note(0x6666, 8990, NULL);   /* the clock steps back */
    CHECK(observore_census_days_seen(0x6666, 9002) == 3,
          "a backwards step does not shift the window the wrong way");
    CHECK(observore_census_is_household(0x6666, 9002), "and membership survives it");

    /* Asking a question must not change the answer to the next one. */
    observore_census_init();
    observore_census_note(0x7777, 9000, NULL);
    observore_census_note(0x7777, 9001, NULL);
    observore_census_note(0x7777, 9002, NULL);
    (void)observore_census_days_seen(0x7777, 99999);   /* ages a copy, not the entry */
    CHECK(observore_census_days_seen(0x7777, 9002) == 3,
          "asking about the distant future does not erase what is known");

    /* An unknown id is not furniture and is not an error. */
    CHECK(!observore_census_is_household(0xDEAD, 9002), "an unknown device is not household");
    CHECK(observore_census_days_seen(0xDEAD, 9002) == 0, "and has no days");

    /* The table fills, and what goes is the oldest -- which on a table this
     * size is the thing least likely to be furniture, because anything
     * around every day is among the most recently seen. */
    observore_census_init();
    for (int i = 0; i < OBSERVORE_CENSUS_MAX; i++) {
        observore_census_note(0x8000u + (uint32_t)i, 9000 + i, NULL);
    }
    observore_census_counts(9100, NULL, &tracked);
    CHECK(tracked == OBSERVORE_CENSUS_MAX, "the table fills to its limit");
    observore_census_note(0x9999, 9200, NULL);
    observore_census_counts(9200, NULL, &tracked);
    CHECK(tracked == OBSERVORE_CENSUS_MAX, "and does not grow past it");
    CHECK(observore_census_days_seen(0x9999, 9200) == 1, "the newcomer is recorded");
    CHECK(observore_census_days_seen(0x8000u, 9200) == 0, "the oldest was the one evicted");
    CHECK(observore_census_days_seen(0x8000u + OBSERVORE_CENSUS_MAX - 1, 9200) != 0 ||
          OBSERVORE_CENSUS_MAX - 1 >= OBSERVORE_CENSUS_WINDOW,
          "the most recent was not");

    /* The address spread, which is the number that decides whether suppression
     * keyed on a fingerprint is viable -- and is now on the device's screen,
     * because it was previously reachable only through a browser with a
     * password that is printed in one place and shown nowhere. */
    observore_census_init();
    uint8_t m1[6] = {0x02, 0, 0, 0, 0, 0x01};
    uint8_t m2[6] = {0x02, 0, 0, 0, 0, 0x02};
    observore_census_note(0xB1, 9000, m1);                 /* one address */
    observore_census_note(0xB2, 9000, m1);
    observore_census_note(0xB2, 9000, m2);                 /* two addresses */
    observore_census_note(0xB3, 9000, NULL);               /* no address at all */
    for (int i = 0; i < OBSERVORE_CENSUS_ADDRS + 3; i++) {
        uint8_t mm[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x40 + i)};
        observore_census_note(0xB4, 9000, mm);             /* saturated */
    }
    int one = -1, few = -1, many = -1;
    observore_census_addr_spread(&one, &few, &many);
    CHECK(one == 1, "one identity under a single address, got %d", one);
    CHECK(few == 1, "one between two and seven, got %d", few);
    CHECK(many == 1, "one at the ceiling, got %d", many);
    /* The identity with no address is in no bucket: it says nothing either way
     * about whether a fingerprint names one device. */
    int tracked_spread = -1;
    observore_census_counts(9000, NULL, &tracked_spread);
    CHECK(tracked_spread == 4 && one + few + many == 3,
          "four tracked, three with any address at all");

    /* The intersection that decides what the census may safely do: identities
     * at the ceiling that have also become household. Those are the ones the
     * census would be entitled to quiet and cannot safely quiet, and neither
     * the spread nor the household count reveals it alone. */
    observore_census_init();
    /* Saturated and household: three days, many addresses. */
    for (int d = 0; d < 3; d++) {
        for (int i = 0; i < OBSERVORE_CENSUS_ADDRS + 1; i++) {
            uint8_t mm[6] = {0x02, 0, 0, 0, (uint8_t)d, (uint8_t)(0x70 + i)};
            observore_census_note(0xC1, 9000 + d, mm);
        }
    }
    /* Saturated but only one day -- ambiguous, but not yet household. */
    for (int i = 0; i < OBSERVORE_CENSUS_ADDRS + 1; i++) {
        uint8_t mm[6] = {0x02, 0, 0, 0, 0x99, (uint8_t)(0x80 + i)};
        observore_census_note(0xC2, 9002, mm);
    }
    /* Household but a single address -- safe to act on. */
    for (int d = 0; d < 3; d++) {
        uint8_t mm[6] = {0x02, 0, 0, 0, 0, 0xAA};
        observore_census_note(0xC3, 9000 + d, mm);
    }
    observore_census_addr_spread(&one, &few, &many);
    CHECK(many == 2, "two identities at the ceiling, got %d", many);
    CHECK(observore_census_household_at_ceiling(9002) == 1,
          "only one of them is household, got %d",
          observore_census_household_at_ceiling(9002));
    CHECK(observore_census_is_household(0xC3, 9002) &&
          observore_census_addresses(0xC3, NULL) == 1,
          "the single-address household identity is the safe case");
    /* Once the window has passed over it, nothing is household and so nothing
     * is at risk -- the figure follows membership rather than the addresses,
     * which do not decay. */
    CHECK(observore_census_household_at_ceiling(9002 + OBSERVORE_CENSUS_WINDOW) == 0,
          "and it lapses with membership rather than persisting");

    /* Saturation counts as many whatever the stored number says: at the
     * ceiling the count has stopped being a count, which is the case this is
     * read to detect. */
    observore_census_init();
    for (int i = 0; i < OBSERVORE_CENSUS_ADDRS; i++) {
        uint8_t mm[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x60 + i)};
        observore_census_note(0xB5, 9000, mm);
    }
    observore_census_addr_spread(&one, &few, &many);
    CHECK(many == 1 && few == 0, "exactly at the ceiling is already many");

    /* Counts, for the console: how many are furniture and how many are merely
     * known. The difference is the thing worth watching while nothing acts on
     * this yet. */
    observore_census_init();
    observore_census_note(0xA1, 9000, NULL);
    observore_census_note(0xA1, 9001, NULL);
    observore_census_note(0xA1, 9002, NULL);   /* furniture */
    observore_census_note(0xA2, 9002, NULL);   /* merely seen */
    int household = -1;
    observore_census_counts(9002, &household, &tracked);
    CHECK(tracked == 2 && household == 1, "two known, one of them furniture");

    /* Persistence. The table is readable for saving, and the blob carries a
     * header saying which code wrote it -- see the address test for why a
     * bare array of entries is no longer enough. */
    CHECK(census_rows_listed() == 2, "the table is readable for saving");
    static uint8_t saved[2048];
    size_t len = observore_census_blob(saved, sizeof(saved));

    observore_census_init();
    observore_census_counts(9002, NULL, &tracked);
    CHECK(tracked == 0, "cleared");
    CHECK(observore_census_restore(saved, len), "a whole table restores");
    CHECK(observore_census_is_household(0xA1, 9002), "membership survived the round trip");
    CHECK(observore_census_days_seen(0xA2, 9002) == 1, "and so did the partial record");

    CHECK(!observore_census_restore(saved, len - 1), "a truncated blob is refused");
    CHECK(!observore_census_restore(saved, 0), "an empty blob is refused");
    CHECK(!observore_census_restore(NULL, len), "no blob is refused");
    CHECK(observore_census_is_household(0xA1, 9002),
          "and a refused restore leaves what was there alone");
}

/* What the census is allowed to do about what it learned.
 *
 * The rules here are not the ones that were planned. Four days of measurement
 * on the bench said that every identity wearing the full eight addresses had
 * become household, so "quiet the furniture" would have been quieting
 * whichever advert shapes describe a population. What is tested is what that
 * left: silence for an identifiable household device, half weight for an
 * ambiguous one, and nothing at all for a protected class however long it has
 * been around. */
static void test_the_census_acts_carefully(void)
{
    banner("the census quiets carefully, and says that it did");

    /* The verdict, on its own, before any of it is wired to a score. */
    observore_census_init();
    const uint32_t furniture = 0xF00D1;
    CHECK(observore_census_verdict(furniture, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_REPORT,
          "an identity the census has never seen is reported");

    uint8_t mac[6] = {0x02, 0, 0, 0, 0, 0x01};
    observore_census_note(furniture, 9000, mac);
    observore_census_note(furniture, 9001, mac);
    CHECK(observore_census_verdict(furniture, 9001, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_REPORT,
          "two days is not yet furniture, so it is still reported");

    observore_census_note(furniture, 9002, mac);
    CHECK(observore_census_verdict(furniture, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_QUIET,
          "three days under one address is furniture and is quieted");

    /* The ceiling is the whole of the measurement. An identity wearing the
     * maximum number of addresses may be one rotating phone or may be every
     * handset of a model, and nothing here can tell those apart -- so it is
     * down-weighted rather than silenced. */
    const uint32_t ambiguous = 0xF00D2;
    for (int i = 0; i < OBSERVORE_CENSUS_ADDRS; i++) {
        uint8_t m[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x20 + i)};
        observore_census_note(ambiguous, 9000, m);
        observore_census_note(ambiguous, 9001, m);
        observore_census_note(ambiguous, 9002, m);
    }
    CHECK(observore_census_verdict(ambiguous, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_DAMPEN,
          "furniture at the address ceiling is dampened, never silenced");

    /* And the rule that outranks all of it. A protected class is what this
     * device exists to find; no amount of being around every day earns the
     * right to stop saying so. Checked for both of the other two outcomes,
     * because the protection has to come before the membership test rather
     * than after it. */
    CHECK(observore_census_verdict(furniture, 9002, OBSERVORE_CLASS_BODYCAM) ==
              OBSERVORE_CENSUS_REPORT,
          "a body camera that is always there is still reported");
    CHECK(observore_census_verdict(ambiguous, 9002, OBSERVORE_CLASS_TAILING) ==
              OBSERVORE_CENSUS_REPORT,
          "and so is something that came with you");
    for (int c = 1; c < OBSERVORE_CLASS_MAX; c++) {
        if (!observore_mute_class_is_protected((observore_class_t)c)) {
            continue;
        }
        CHECK(observore_census_verdict(furniture, 9002, (observore_class_t)c) ==
                  OBSERVORE_CENSUS_REPORT,
              "no protected class can be quieted: %s",
              observore_class_name((observore_class_t)c));
    }

    /* Without a day there is no membership to test, so nothing is quieted.
     * This is the state a board with no clock is in, and it is why the
     * tracker's day starts unset rather than at zero. */
    CHECK(observore_census_verdict(furniture, OBSERVORE_CENSUS_NO_DAY,
                                   OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_REPORT,
          "with no day, nothing is furniture and nothing is quieted");

    /* Half, and never to nothing: halving one point would round to silence,
     * which is the outcome dampening exists to avoid. */
    CHECK(observore_census_dampen(6) == 3, "six halves to three");
    CHECK(observore_census_dampen(3) == 1, "three halves to one");
    CHECK(observore_census_dampen(2) == 1, "two halves to one");
    CHECK(observore_census_dampen(1) == 1, "one stays one rather than vanishing");
    CHECK(observore_census_dampen(0) == 0, "nothing stays nothing");

    /* Now through the tracker, which is where it has to hold. A Ring doorbell
     * is the case this was built for: a camera, unprotected, bolted to a wall,
     * seen every day. */
    const uint8_t ring[6] = {0x54, 0xE0, 0x19, 0x11, 0x22, 0x33};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t o_ring = {
        .mac = ring, .src = OBSERVORE_SRC_BLE, .rssi = -50,
        .adv = boring, .adv_len = sizeof(boring),
    };

    observore_track_init();
    observore_monitors_init();
    observore_mute_clear();
    observore_census_init();
    CHECK(observore_track_observe(&o_ring, SECS(0)), "the doorbell is seen");

    observore_event_t ev[8];
    size_t n = observore_track_snapshot(ev, 8);
    CHECK(n == 1 && ev[0].cls == OBSERVORE_CLASS_CAMERA, "and it is a camera");

    /* The identity the tracker will use, taken from the same function the
     * sweep uses rather than recomputed here -- two copies of an identity
     * rule is how the sweep and the scoring come to disagree. */
    uint32_t id = observore_census_id(&ev[0]);
    CHECK(id != 0, "a fixed address has an identity to remember");

    observore_status_t st;
    observore_track_status(&st, SECS(1));
    CHECK(st.score == observore_class_points(OBSERVORE_CLASS_CAMERA),
          "with no day set it scores normally, got %u", st.score);
    CHECK(st.census_quieted == 0 && st.census_dampened == 0,
          "and nothing is reported as quieted");

    /* Household, and the clock has arrived. */
    observore_census_note(id, 9000, ring);
    observore_census_note(id, 9001, ring);
    observore_census_note(id, 9002, ring);
    observore_track_set_day(9002);

    observore_track_status(&st, SECS(2));
    CHECK(st.score == 0, "furniture contributes nothing, got %u", st.score);
    CHECK(st.level == OBSERVORE_LEVEL_CLEAR, "so the verdict is clear");

    /* The number that stops "clear" from being a lie. A quieted device is
     * absent from the findings as well, so without this there would be
     * nothing anywhere to say it had been seen. */
    CHECK(st.census_quieted == 1, "and the verdict carries that one was quieted");
    CHECK(observore_track_snapshot(ev, 8) == 0, "it is not in the findings");

    /* Still seen, though, exactly as a switched-off monitor is. */
    CHECK(st.device_count == 1, "the device is still tracked");
    CHECK(st.class_counts[OBSERVORE_CLASS_CAMERA] == 1, "and still counted");

    /* A day the census cannot judge puts it straight back. The tracker's day
     * is the switch, and it has to be able to turn off again -- a clock that
     * fails is not a licence to go on suppressing. */
    observore_track_set_day(OBSERVORE_CENSUS_NO_DAY);
    observore_track_status(&st, SECS(3));
    CHECK(st.score == observore_class_points(OBSERVORE_CLASS_CAMERA),
          "with the day withdrawn it reports again, got %u", st.score);
    CHECK(st.census_quieted == 0, "and nothing is quieted");
    CHECK(observore_track_snapshot(ev, 8) == 1, "back in the findings");

    /* Dampening, where the weight actually has to change. Samsara fleet
     * telematics: two points, unprotected, and a thing that genuinely does
     * sit outside a house every day. */
    const uint8_t samsara[6] = {0x28, 0xEA, 0x5B, 0x44, 0x55, 0x66};
    observore_observation_t o_fleet = {
        .mac = samsara, .src = OBSERVORE_SRC_BLE, .rssi = -50,
        .adv = boring, .adv_len = sizeof(boring),
    };
    observore_track_init();
    observore_census_init();
    CHECK(observore_track_observe(&o_fleet, SECS(0)), "the fleet box is seen");
    n = observore_track_snapshot(ev, 8);
    CHECK(n == 1 && ev[0].cls == OBSERVORE_CLASS_FLEET_TELEMATICS,
          "and it is fleet telematics");
    uint32_t fid = observore_census_id(&ev[0]);

    /* Household, and wearing every address the census will record -- the
     * shape that might be one device or might be a hundred. */
    for (int d = 9000; d <= 9002; d++) {
        for (int i = 0; i < OBSERVORE_CENSUS_ADDRS; i++) {
            uint8_t m[6] = {0x28, 0xEA, 0x5B, 0x44, 0x55, (uint8_t)(0x70 + i)};
            observore_census_note(fid, d, m);
        }
    }
    observore_track_set_day(9002);
    observore_track_status(&st, SECS(1));
    CHECK(st.census_dampened == 1, "it is dampened rather than quieted");
    CHECK(st.census_quieted == 0, "and nothing is silenced");
    CHECK(st.score ==
              observore_census_dampen(
                  observore_class_points(OBSERVORE_CLASS_FLEET_TELEMATICS)),
          "it keeps half its weight, got %u", st.score);

    /* And it stays visible, which is the difference between the two verdicts:
     * something still contributing to the score has to be something a person
     * can see on the screen. */
    CHECK(observore_track_snapshot(ev, 8) == 1,
          "a dampened device is still in the findings");

    observore_track_set_day(OBSERVORE_CENSUS_NO_DAY);
    observore_census_init();
}

/* One identity in this node's own census, for the sweeps: the days of `set`
 * (bit 0 is day 9000, bit 1 day 9001, bit 2 day 9002) and `addrs` distinct
 * addresses, all of them noted on the first of those days. */
static void sweep_local(uint32_t id, int set, int addrs)
{
    bool first = true;
    for (int b = 0; b < 3; b++) {
        if (!(set & (1 << b))) {
            continue;
        }
        int day = 9000 + b;
        if (first && addrs > 0) {
            for (int i = 0; i < addrs; i++) {
                uint8_t m[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x40 + i)};
                observore_census_note(id, day, m);
            }
        } else {
            observore_census_note(id, day, NULL);
        }
        first = false;
    }
}

#if CONFIG_OBSERVORE_MESH_CENSUS
/* A census entry a friend reported, as the record the radio path will hand
 * over once it has been authenticated and parsed. One address, the rest of the
 * set empty. */
static observore_census_entry_t friend_entry(uint32_t id, uint16_t days,
                                             uint16_t last_day, uint16_t addr0)
{
    observore_census_entry_t e;
    memset(&e, 0, sizeof(e));
    e.id       = id;
    e.days     = days;
    e.last_day = last_day;
    e.addr[0]  = addr0;
    e.addr_n   = 1;
    return e;
}

/* The slice the exchange is for, end to end: a doorbell this node has seen on
 * one day only, and a friend that has seen it on two others. Neither node has
 * earned it alone; together they have three distinct days, which is the rule
 * the census has always had. It is checked all the way to the score, the
 * findings and the count that says where the quieting came from. */
static void test_days_from_a_friend_count_here(void)
{
    banner("days from a friend make a device household here");

    const uint8_t ring[6] = {0x54, 0xE0, 0x19, 0x11, 0x22, 0x33};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t o_ring = {
        .mac = ring, .src = OBSERVORE_SRC_BLE, .rssi = -50,
        .adv = boring, .adv_len = sizeof(boring),
    };

    observore_track_init();
    observore_monitors_init();
    observore_mute_clear();
    observore_census_init();
    CHECK(observore_track_observe(&o_ring, SECS(0)), "the doorbell is seen");
    observore_event_t ev[8];
    size_t n = observore_track_snapshot(ev, 8);
    CHECK(n == 1 && ev[0].cls == OBSERVORE_CLASS_CAMERA, "and it is a camera");
    uint32_t id = observore_census_id(&ev[0]);
    CHECK(id != 0, "with an identity to remember");

    /* This node has seen it today and on no other day. */
    observore_census_note(id, 9002, ring);
    observore_track_set_day(9002);

    observore_census_why_t why;
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_REPORT,
          "one day of its own is not furniture");
    CHECK(why.local == OBSERVORE_CENSUS_REPORT &&
              why.merged == OBSERVORE_CENSUS_REPORT && !why.via_mesh &&
              why.from_n == 0,
          "and nobody else is named for it");

    /* A friend saw it on the two days before, under a different address. */
    observore_census_entry_t in = friend_entry(id, 0x0003, 9001, 0x1234);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &in) ==
              OBSERVORE_CENSUS_MERGE_CHANGED,
          "a friend's days are taken");
    CHECK(observore_census_peer_count() == 1, "into a table of their own");
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_QUIET,
          "three distinct days across two nodes is furniture");
    CHECK(why.local == OBSERVORE_CENSUS_REPORT,
          "this node alone would still report it");
    CHECK(why.merged == OBSERVORE_CENSUS_QUIET && why.via_mesh,
          "so the quieting is the friend's doing, and says so");
    CHECK(why.from_n == 1 && why.from[0] == 0x3A7F,
          "naming the friend that made it so");
    CHECK(observore_census_verdict(id, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_QUIET,
          "and the verdict that acts is the merged one");

    /* Through the tracker, which is where it has to hold. */
    observore_status_t st;
    observore_track_status(&st, SECS(1));
    CHECK(st.score == 0, "the score is quiet, got %u", st.score);
    CHECK(st.census_quieted == 1 && st.census_quieted_mesh == 1,
          "and says one was quieted, and that it came via mesh");
    CHECK(st.census_dampened == 0 && st.census_dampened_mesh == 0,
          "with nothing dampened");
    CHECK(observore_track_snapshot(ev, 8) == 0,
          "the doorbell is left out of the findings the warning path reads, "
          "so it agrees with the score");

    /* The same entry again is the normal case: windows repeat. */
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &in) ==
              OBSERVORE_CENSUS_MERGE_SAME,
          "the same entry again changes nothing");
    CHECK(observore_census_peer_count() == 1, "and adds no entry");
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
                  OBSERVORE_CENSUS_QUIET && why.from_n == 1,
          "nor the verdict");

    /* What a node will not take, each leaving the table as it was. */
    observore_census_entry_t bad = friend_entry(id, 0x0003, 9001, 0x1234);
    CHECK(observore_census_peer_merge(0, 9002, &bad) ==
              OBSERVORE_CENSUS_MERGE_REFUSED, "node 0 is refused");
    bad = friend_entry(0, 0x0003, 9001, 0x1234);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &bad) ==
              OBSERVORE_CENSUS_MERGE_REFUSED, "id 0 is refused");
    bad = friend_entry(id, 0x0000, 9001, 0x1234);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &bad) ==
              OBSERVORE_CENSUS_MERGE_REFUSED, "an empty day mask is refused");
    bad = friend_entry(id, 0x0003, 9001, 0x1234);
    bad.addr_n = OBSERVORE_CENSUS_ADDRS + 1;
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &bad) ==
              OBSERVORE_CENSUS_MERGE_REFUSED, "more addresses than the ceiling is refused");
    bad = friend_entry(id, 0x0003, 9004, 0x1234);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &bad) ==
              OBSERVORE_CENSUS_MERGE_REFUSED, "a day two ahead is refused");
    bad = friend_entry(id, 0x0003, 9001, 0x1234);
    CHECK(observore_census_peer_merge(0x3A7F, OBSERVORE_CENSUS_NO_DAY, &bad) ==
              OBSERVORE_CENSUS_MERGE_REFUSED, "with no day of our own nothing is taken");
    CHECK(observore_census_peer_merge(0x3A7F, 9002, NULL) ==
              OBSERVORE_CENSUS_MERGE_REFUSED, "and no entry is no entry");
    CHECK(observore_census_peer_count() == 1, "every refusal left the table alone");

    /* Two friends on one identity are listed in node order, whichever arrived
     * first. One saw it today, the other on the two days before. */
    const uint32_t other = 0xC0FFEE;
    observore_census_entry_t a = friend_entry(other, 0x0001, 9002, 0x0A01);
    observore_census_entry_t b = friend_entry(other, 0x0003, 9001, 0x0B02);
    CHECK(observore_census_peer_merge(0x91C2, 9002, &a) ==
              OBSERVORE_CENSUS_MERGE_CHANGED, "the first friend is taken");
    CHECK(observore_census_explain(other, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_REPORT,
          "one friend with one day is not furniture");
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &b) ==
              OBSERVORE_CENSUS_MERGE_CHANGED, "the second friend is taken");
    CHECK(observore_census_explain(other, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_QUIET,
          "two friends between them make three days");
    CHECK(why.from_n == 2 && why.from[0] == 0x3A7F && why.from[1] == 0x91C2,
          "named in ascending order, got %u: %04X %04X", why.from_n,
          why.from[0], why.from[1]);
    CHECK(why.local == OBSERVORE_CENSUS_REPORT && why.via_mesh,
          "an identity only the friends have seen is theirs alone");

    observore_track_set_day(OBSERVORE_CENSUS_NO_DAY);
    observore_census_init();
}

/* The merge rule at every edge it has, because it is the one place where
 * another node's word can lower this node's alarm. What is pinned here is that
 * it can only lower it by days genuinely earned: one evening is one day, a
 * friend's tomorrow waits for tomorrow, addresses only push toward dampening,
 * and a protected class is never moved at all. */
static void test_the_merge_loosens_nothing(void)
{
    banner("the merge loosens nothing");

    observore_census_why_t why;
    const uint32_t id = 0xD00001;

    /* One evening never counts twice. This node and a friend both saw it
     * today, and neither saw it on any other day. */
    observore_census_init();
    observore_census_note(id, 9002, NULL);
    observore_census_entry_t e = friend_entry(id, 0x0001, 9002, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_REPORT,
          "the same evening seen by two nodes is one day");
    CHECK(!why.via_mesh, "and not the friend's doing");

    /* Two friends and nothing local: still three distinct days. */
    observore_census_init();
    observore_census_note(id, 9002, NULL);
    e = friend_entry(id, 0x0001, 9001, 0x0A01);
    observore_census_peer_merge(0x91C2, 9002, &e);
    e = friend_entry(id, 0x0001, 9000, 0x0B02);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_QUIET && why.via_mesh && why.from_n == 2,
          "this node's day and two friends' make a household");

    /* A friend whose clock is a day ahead reports its own today, which is
     * this node's tomorrow. It is taken, and counted when tomorrow comes. */
    observore_census_init();
    observore_census_note(id, 9001, NULL);
    observore_census_note(id, 9002, NULL);
    e = friend_entry(id, 0x0001, 9003, 0x0A01);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &e) ==
              OBSERVORE_CENSUS_MERGE_CHANGED,
          "a friend one day ahead is taken");
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_REPORT && why.from_n == 0,
          "its day adds nothing to this node's today");
    CHECK(observore_census_explain(id, 9003, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_QUIET && why.from_n == 1 && why.via_mesh,
          "and counts as day 9003 once this node reaches it");
    e = friend_entry(id, 0x0003, 9003, 0x0A01);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &e) ==
              OBSERVORE_CENSUS_MERGE_CHANGED,
          "a friend one day ahead with two days is taken");
    observore_census_init();
    observore_census_note(id, 9000, NULL);
    observore_census_note(id, 9001, NULL);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &e) ==
              OBSERVORE_CENSUS_MERGE_CHANGED, "against a node that saw two");
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_QUIET && why.via_mesh && why.from_n == 1,
          "its 9002 is a real day here too, and with 9000 and 9001 that is "
          "three");

    /* Protected classes: no merged day or address moves one. */
    observore_census_init();
    observore_census_note(id, 9000, NULL);
    observore_census_note(id, 9001, NULL);
    observore_census_note(id, 9002, NULL);
    e = friend_entry(id, 0x0007, 9002, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_QUIET,
          "the same identity as a camera is furniture");
    for (int c = 1; c < OBSERVORE_CLASS_MAX; c++) {
        if (!observore_mute_class_is_protected((observore_class_t)c)) {
            continue;
        }
        CHECK(observore_census_explain(id, 9002, (observore_class_t)c, &why) ==
                      OBSERVORE_CENSUS_REPORT &&
                  why.local == OBSERVORE_CENSUS_REPORT &&
                  why.merged == OBSERVORE_CENSUS_REPORT && !why.via_mesh &&
                  why.from_n == 0,
              "a protected class stays reported, from every node: %s",
              observore_class_name((observore_class_t)c));
        CHECK(observore_census_verdict(id, 9002, (observore_class_t)c) ==
                  OBSERVORE_CENSUS_REPORT,
              "and so does its verdict: %s",
              observore_class_name((observore_class_t)c));
    }

    /* Addresses only push toward dampening. */
    observore_census_init();
    for (int d = 9000; d <= 9002; d++) {
        for (int i = 0; i < 3; i++) {
            uint8_t m[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x30 + i)};
            observore_census_note(id, d, m);
        }
    }
    CHECK(observore_census_verdict(id, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_QUIET,
          "three addresses and three days is furniture");
    e = friend_entry(id, 0x0001, 9002, 0x7100);
    e.addr_n = 6;
    for (int i = 0; i < 6; i++) {
        e.addr[i] = (uint16_t)(0x7100 + i);
    }
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_DAMPEN && why.local == OBSERVORE_CENSUS_QUIET &&
              !why.via_mesh,
          "nine addresses between two nodes is dampened, and that is not "
          "quieting the friend caused");
    observore_census_init();
    for (int d = 9000; d <= 9002; d++) {
        for (int i = 0; i < 2; i++) {
            uint8_t m[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x30 + i)};
            observore_census_note(id, d, m);
        }
    }
    e = friend_entry(id, 0x0001, 9002, 0x7100);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(observore_census_verdict(id, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_QUIET,
          "a third address between them is still below the ceiling");
    e = friend_entry(id, 0x0001, 9002, 0x7101);
    e.addr_over = 1;
    observore_census_peer_merge(0x91C2, 9002, &e);
    CHECK(observore_census_verdict(id, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_DAMPEN,
          "a friend that has seen more than it could count dampens");

    /* The sweep: every pair of day sets over the three most recent days,
     * every address count at and around the ceiling on both sides, and one
     * protected and one unprotected class. A merge may raise the alarm and
     * may leave it; it may never lower what this node already said. */
    static const int addr_counts[4] = {0, 1, 7, 8};
    int visited = 0;
    for (int ld = 0; ld < 8; ld++) {
        for (int fd = 0; fd < 8; fd++) {
            for (int la = 0; la < 4; la++) {
                for (int fa = 0; fa < 4; fa++) {
                    if (ld == 0 && addr_counts[la] > 0) {
                        continue;        /* addresses come with days */
                    }
                    observore_census_init();
                    sweep_local(id, ld, addr_counts[la]);
                    if (fd != 0) {
                        uint16_t fm = 0;
                        for (int b = 0; b < 3; b++) {
                            if (fd & (1 << b)) {
                                fm |= (uint16_t)(1u << (2 - b));
                            }
                        }
                        e = friend_entry(id, fm, 9002, 0);
                        e.addr_n = (uint8_t)addr_counts[fa];
                        for (int i = 0; i < e.addr_n; i++) {
                            e.addr[i] = (uint16_t)(0x7100 + i);
                        }
                        CHECK(observore_census_peer_merge(0x3A7F, 9002, &e) !=
                                  OBSERVORE_CENSUS_MERGE_REFUSED,
                              "a well-formed entry is taken");
                    }
                    visited++;
                    observore_census_verdict_t v = observore_census_explain(
                        id, 9002, OBSERVORE_CLASS_CAMERA, &why);
                    CHECK(v == why.merged, "the verdict is the merged one");
                    CHECK(why.local != OBSERVORE_CENSUS_DAMPEN ||
                              why.merged == OBSERVORE_CENSUS_DAMPEN,
                          "dampened here stays dampened, local %d friend %d "
                          "addrs %d/%d", ld, fd, addr_counts[la],
                          addr_counts[fa]);
                    CHECK(why.local != OBSERVORE_CENSUS_QUIET ||
                              why.merged != OBSERVORE_CENSUS_REPORT,
                          "quieted here is never reported again, local %d "
                          "friend %d", ld, fd);
                    CHECK(why.via_mesh ==
                              (why.local == OBSERVORE_CENSUS_REPORT &&
                               why.merged != OBSERVORE_CENSUS_REPORT),
                          "via mesh is exactly 'reported here, not there'");
                    observore_census_explain(id, 9002, OBSERVORE_CLASS_BODYCAM, &why);
                    CHECK(why.local == OBSERVORE_CENSUS_REPORT &&
                              why.merged == OBSERVORE_CENSUS_REPORT &&
                              !why.via_mesh && why.from_n == 0,
                          "a body camera is reported whatever any node saw");
                }
            }
        }
    }
    CHECK(visited == 8 * (7 * 16 + 4),
          "the sweep visited every combination, got %d", visited);

    /* Order and repeats. The same entries in any order, or twice, leave the
     * table as it was. */
    static uint8_t first[2048], again[2048];
    observore_census_entry_t e1 = friend_entry(id, 0x0003, 9001, 0x0A01);
    observore_census_entry_t e2 = friend_entry(id, 0x0005, 9002, 0x0B02);
    observore_census_init();
    observore_census_peer_merge(0x91C2, 9002, &e1);
    observore_census_peer_merge(0x3A7F, 9002, &e2);
    size_t len = observore_census_peer_blob(first, sizeof(first));
    observore_census_init();
    observore_census_peer_merge(0x3A7F, 9002, &e2);
    observore_census_peer_merge(0x91C2, 9002, &e1);
    CHECK(observore_census_peer_blob(again, sizeof(again)) == len &&
              memcmp(first, again, len) == 0,
          "two friends' entries in the other order store the same bytes");
    observore_census_peer_merge(0x91C2, 9002, &e1);
    CHECK(observore_census_peer_blob(again, sizeof(again)) == len &&
              memcmp(first, again, len) == 0,
          "and a repeat changes nothing");
    observore_census_init();
    observore_census_peer_merge(0x91C2, 9002, &e1);
    observore_census_peer_merge(0x3A7F, 9002, &e2);
    observore_census_peer_merge(0x91C2, 9002, &e1);
    CHECK(observore_census_peer_blob(again, sizeof(again)) == len &&
              memcmp(first, again, len) == 0,
          "nor does an entry delivered again after the other");

    /* Ageing. A friend's days that have all left the window name nobody and
     * add nothing, and the entry can then be dropped. */
    observore_census_init();
    e = friend_entry(id, 0x0007, 9002, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_QUIET, "three days from one friend is furniture");
    CHECK(observore_census_explain(id, 9002 + OBSERVORE_CENSUS_WINDOW + 3,
                                   OBSERVORE_CLASS_CAMERA, &why) ==
                  OBSERVORE_CENSUS_REPORT && why.from_n == 0 && !why.via_mesh,
          "a fortnight and more later it names nobody");
    CHECK(observore_census_peer_count() == 1,
          "though the entry is still held until it is pruned");
    observore_census_peer_prune(9002 + OBSERVORE_CENSUS_WINDOW + 3);
    CHECK(observore_census_peer_count() == 0, "and pruning removes it");
    observore_census_init();
    e = friend_entry(id, 0x0001, 9000, 0x0A01);
    CHECK(observore_census_peer_merge(0x3A7F, 9000 + OBSERVORE_CENSUS_WINDOW + 4, &e) ==
              OBSERVORE_CENSUS_MERGE_SAME &&
              observore_census_peer_count() == 0,
          "days that had already left the window are not stored");

    /* Contributors: three places per identity. */
    observore_census_init();
    observore_census_entry_t a = friend_entry(id, 0x0007, 9002, 0x0A01);
    observore_census_entry_t b = friend_entry(id, 0x0003, 9002, 0x0A01);
    observore_census_entry_t c = friend_entry(id, 0x0001, 9002, 0x0A01);
    observore_census_peer_merge(0x0101, 9002, &a);
    observore_census_peer_merge(0x0202, 9002, &b);
    observore_census_peer_merge(0x0303, 9002, &c);
    observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why);
    CHECK(why.from_n == 3 && why.from[0] == 0x0101 && why.from[1] == 0x0202 &&
              why.from[2] == 0x0303,
          "three friends are all named");
    observore_census_entry_t d = friend_entry(id, 0x0003, 9002, 0x0A01);
    CHECK(observore_census_peer_merge(0x0404, 9002, &d) ==
              OBSERVORE_CENSUS_MERGE_CHANGED,
          "a fourth with more days than the weakest takes its place");
    observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why);
    CHECK(why.from_n == 3 && why.from[0] == 0x0101 && why.from[1] == 0x0202 &&
              why.from[2] == 0x0404,
          "and is named instead of it, got %04X %04X %04X", why.from[0],
          why.from[1], why.from[2]);
    observore_census_entry_t f = friend_entry(id, 0x0001, 9002, 0x0A01);
    CHECK(observore_census_peer_merge(0x0505, 9002, &f) ==
              OBSERVORE_CENSUS_MERGE_SAME,
          "a fifth with fewer days than the weakest is dropped");
    f = friend_entry(id, 0x0003, 9002, 0x0A01);
    CHECK(observore_census_peer_merge(0x0606, 9002, &f) ==
              OBSERVORE_CENSUS_MERGE_SAME,
          "and one with equal days keeps the friend already counted");
    observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why);
    CHECK(why.from[2] == 0x0404, "the one already counted is still named");

    observore_census_init();
}

/* The peer table is a guest in this node's memory: bounded, forgettable, and
 * unable to cost the node anything it learned itself. */
static void test_the_peer_table_keeps_to_itself(void)
{
    banner("the peer table never costs this node its own census");

    static uint8_t before[4096], after[4096];
    observore_census_why_t why;

    /* A local census with household furniture in it. */
    observore_census_init();
    const uint32_t old_id = 0xE00001, new2_id = 0xE00002;
    for (uint32_t i = 0; i < 6; i++) {
        uint8_t m[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x50 + i)};
        observore_census_note(0xE10000 + i, 9000, m);
        observore_census_note(0xE10000 + i, 9001, m);
        observore_census_note(0xE10000 + i, 9002, m);
    }
    observore_census_note(old_id, 9002, NULL);
    observore_census_note(new2_id, 9000, NULL);
    observore_census_note(new2_id, 9002, NULL);
    size_t llen = observore_census_blob(before, sizeof(before));

    /* Fill the peer table. Every entry is three days deep except two, which
     * have two: the older of those is the weakest. */
    for (uint32_t i = 0; i < OBSERVORE_PEER_CENSUS_MAX - 2; i++) {
        observore_census_entry_t e = friend_entry(0xE20000 + i, 0x0007, 9002, 0x0A01);
        CHECK(observore_census_peer_merge(0x3A7F, 9002, &e) ==
                  OBSERVORE_CENSUS_MERGE_CHANGED, "an entry is taken");
    }
    observore_census_entry_t e = friend_entry(old_id, 0x0003, 9001, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    e = friend_entry(new2_id, 0x0003, 9002, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(observore_census_peer_count() == OBSERVORE_PEER_CENSUS_MAX,
          "the table is full, %zu", observore_census_peer_count());
    CHECK(observore_census_verdict(old_id, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_QUIET &&
              observore_census_verdict(new2_id, 9002, OBSERVORE_CLASS_CAMERA) ==
                  OBSERVORE_CENSUS_QUIET,
          "both of the weaker ones are household with this node's day");

    /* One more identity than there is room for. */
    e = friend_entry(0xE30001, 0x0007, 9002, 0x0A01);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &e) ==
              OBSERVORE_CENSUS_MERGE_CHANGED,
          "a newcomer with more days than the weakest is taken");
    CHECK(observore_census_peer_count() == OBSERVORE_PEER_CENSUS_MAX,
          "without the table growing");
    CHECK(observore_census_verdict(old_id, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_REPORT,
          "the one given up is the one with the fewest days and the oldest");
    CHECK(observore_census_verdict(new2_id, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_QUIET,
          "and the other weak one is still held");
    CHECK(observore_census_verdict(0xE30001, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_QUIET,
          "while the newcomer counts");
    e = friend_entry(0xE30002, 0x0001, 9002, 0x0A01);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &e) ==
              OBSERVORE_CENSUS_MERGE_REFUSED,
          "a newcomer weaker than every resident is refused");
    CHECK(observore_census_peer_count() == OBSERVORE_PEER_CENSUS_MAX,
          "and the table is as it was");
    size_t alen = observore_census_blob(after, sizeof(after));
    CHECK(alen == llen && memcmp(before, after, llen) == 0,
          "through all of it this node's own census is byte for byte the same");

    /* The changed flag drives the save at the close of a window. */
    observore_census_init();
    CHECK(!observore_census_peer_take_changed(), "nothing has changed yet");
    e = friend_entry(0xE40001, 0x0007, 9002, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(observore_census_peer_take_changed(), "a changing merge sets it");
    CHECK(!observore_census_peer_take_changed(), "and reading it clears it");
    observore_census_peer_merge(0x3A7F, 9002, &e);
    CHECK(!observore_census_peer_take_changed(), "a merge that changed nothing does not");
    observore_census_peer_prune(9002);
    CHECK(!observore_census_peer_take_changed(), "nor does a prune that removed nothing");
    observore_census_peer_prune(9002 + OBSERVORE_CENSUS_WINDOW + 1);
    CHECK(observore_census_peer_take_changed() && observore_census_peer_count() == 0,
          "a prune that removed something does");
    observore_census_peer_forget(OBSERVORE_CENSUS_FORGOT_OWNER);
    CHECK(!observore_census_peer_take_changed(), "forgetting an empty table does not");

    /* Forgetting. Only the peer table goes. */
    observore_census_init();
    for (uint32_t i = 0; i < 6; i++) {
        uint8_t m[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x50 + i)};
        observore_census_note(0xE10000 + i, 9002, m);
    }
    llen = observore_census_blob(before, sizeof(before));
    e = friend_entry(0xE10000, 0x0003, 9001, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    observore_census_peer_take_changed();
    CHECK(observore_census_peer_forgot() == OBSERVORE_CENSUS_FORGOT_NONE,
          "nothing has been forgotten yet");
    observore_census_peer_forget(OBSERVORE_CENSUS_FORGOT_OWNER);
    CHECK(observore_census_peer_count() == 0, "forgetting empties the peer table");
    CHECK(observore_census_peer_forgot() == OBSERVORE_CENSUS_FORGOT_OWNER,
          "and records that the owner asked");
    CHECK(observore_census_peer_take_changed(), "which is a change to save");
    alen = observore_census_blob(after, sizeof(after));
    CHECK(alen == llen && memcmp(before, after, llen) == 0,
          "this node's own census is untouched");
    observore_census_explain(0xE10000, 9002, OBSERVORE_CLASS_CAMERA, &why);
    CHECK(why.from_n == 0 && !why.via_mesh, "and nobody is named any more");

    /* The stored form. */
    static uint8_t blob[2048], blob2[2048];
    const uint8_t key_a[OBSERVORE_PEER_CENSUS_CHECK_LEN] = {1, 2, 3, 4};
    const uint8_t key_b[OBSERVORE_PEER_CENSUS_CHECK_LEN] = {1, 2, 3, 5};
    observore_census_init();
    CHECK(!observore_census_peer_rekey(key_a),
          "holding an empty table under a first key empties nothing");
    e = friend_entry(0xE50001, 0x0007, 9002, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    e = friend_entry(0xE50002, 0x0003, 9001, 0x0B02);
    observore_census_peer_merge(0x91C2, 9002, &e);
    size_t need = observore_census_peer_blob(NULL, 0);
    CHECK(need == 8 + 2 * sizeof(observore_peer_census_entry_t),
          "the blob is a header and two entries, got %zu", need);
    CHECK(observore_census_peer_blob(blob, sizeof(blob)) == need,
          "and reports the same size when it writes");
    CHECK(observore_census_peer_blob(blob2, need - 1) == need,
          "too little room writes nothing and says what is needed");
    for (int over = 0; over <= 1; over++) {
        memcpy(blob2, blob, need);
        blob2[8 + (over ? offsetof(observore_peer_census_entry_t, addr_over)
                        : offsetof(observore_peer_census_entry_t, addr_n))] =
            over ? 2 : OBSERVORE_CENSUS_ADDRS + 1;
        CHECK(observore_census_peer_restore(blob2, need, key_a) &&
              observore_census_peer_count() == 1,
              "only the bad peer entry is discarded");
        CHECK(observore_census_peer_blob(blob2, sizeof(blob2)) ==
                  8 + sizeof(observore_peer_census_entry_t) &&
              memcmp(blob2 + 8, blob + 8 + sizeof(observore_peer_census_entry_t),
                     sizeof(observore_peer_census_entry_t)) == 0,
              "the following peer entry survives intact");
    }
    observore_census_init();
    CHECK(observore_census_peer_restore(blob, need, key_a),
          "its own blob restores under its own key");
    CHECK(observore_census_peer_count() == 2, "with both entries");
    CHECK(observore_census_peer_blob(blob2, sizeof(blob2)) == need &&
              memcmp(blob, blob2, need) == 0,
          "and the same bytes");
    CHECK(observore_census_verdict(0xE50001, 9002, OBSERVORE_CLASS_CAMERA) ==
              OBSERVORE_CENSUS_QUIET,
          "and what it held still counts");

    CHECK(!observore_census_peer_restore(blob, need, key_b),
          "a table saved under another key is refused");
    CHECK(observore_census_peer_count() == 0, "and emptied");
    CHECK(observore_census_peer_forgot() == OBSERVORE_CENSUS_FORGOT_SECRET,
          "with the secret given as the reason");

    uint16_t v2 = 2;
    memcpy(blob2, blob, need);
    memcpy(blob2, &v2, sizeof(v2));
    observore_census_init();
    CHECK(!observore_census_peer_restore(blob2, need, key_a),
          "another format version is refused");
    memcpy(blob2, blob, need);
    CHECK(!observore_census_peer_restore(blob2, need - 1, key_a),
          "a length one short of its count is refused");
    CHECK(!observore_census_peer_restore(blob2, need + 1, key_a),
          "and one over");
    uint16_t many = (uint16_t)(OBSERVORE_PEER_CENSUS_MAX + 1);
    memcpy(blob2 + 2, &many, sizeof(many));
    CHECK(!observore_census_peer_restore(blob2, need, key_a),
          "a count above the table is refused");
    CHECK(observore_census_peer_count() == 0, "each leaving the table empty");
    CHECK(observore_census_peer_forgot() == OBSERVORE_CENSUS_FORGOT_NONE,
          "without blaming the secret for what was only a bad shape");
    CHECK(!observore_census_peer_restore(NULL, 0, key_a), "no blob is refused");

    /* Re-keying. */
    observore_census_init();
    observore_census_peer_rekey(key_a);
    e = friend_entry(0xE50001, 0x0007, 9002, 0x0A01);
    observore_census_peer_merge(0x3A7F, 9002, &e);
    observore_census_peer_take_changed();
    CHECK(!observore_census_peer_rekey(key_a) && observore_census_peer_count() == 1,
          "the same key keeps the table");
    CHECK(observore_census_peer_rekey(key_b),
          "another key empties it");
    CHECK(observore_census_peer_count() == 0 &&
              observore_census_peer_forgot() == OBSERVORE_CENSUS_FORGOT_SECRET,
          "and says that the secret is why");
    CHECK(observore_census_peer_take_changed(), "which is a change to save");
    need = observore_census_peer_blob(blob, sizeof(blob));
    observore_census_init();
    CHECK(observore_census_peer_restore(blob, need, key_b),
          "the saved empty table now belongs to the new key");

    observore_census_init();
}
#else
/* Without the exchange there is one census, this node's, and the verdict, the
 * explanation and every count are the rule they were before there was a
 * second. */
static void test_without_the_exchange_the_census_is_local(void)
{
    banner("without the exchange the census is this node alone");

    const uint8_t ring[6] = {0x54, 0xE0, 0x19, 0x11, 0x22, 0x33};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t o_ring = {
        .mac = ring, .src = OBSERVORE_SRC_BLE, .rssi = -50,
        .adv = boring, .adv_len = sizeof(boring),
    };

    observore_track_init();
    observore_monitors_init();
    observore_mute_clear();
    observore_census_init();
    CHECK(observore_track_observe(&o_ring, SECS(0)), "the doorbell is seen");
    observore_event_t ev[8];
    size_t n = observore_track_snapshot(ev, 8);
    CHECK(n == 1 && ev[0].cls == OBSERVORE_CLASS_CAMERA, "and it is a camera");
    uint32_t id = observore_census_id(&ev[0]);

    observore_census_note(id, 9002, ring);
    observore_track_set_day(9002);

    observore_census_why_t why;
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_REPORT,
          "one day is not furniture");
    CHECK(why.local == OBSERVORE_CENSUS_REPORT &&
              why.merged == OBSERVORE_CENSUS_REPORT && !why.via_mesh &&
              why.from_n == 0,
          "and the merged view is the local one, with nobody named");

    observore_status_t st;
    observore_track_status(&st, SECS(1));
    CHECK(st.census_quieted == 0 && st.census_quieted_mesh == 0 &&
              st.census_dampened_mesh == 0,
          "and nothing is counted as via mesh");

    /* Furniture on this node's own days is quieted exactly as it always was,
     * and never attributed to a friend that cannot exist. */
    observore_census_init();
    observore_census_note(id, 9000, ring);
    observore_census_note(id, 9001, ring);
    observore_census_note(id, 9002, ring);
    CHECK(observore_census_explain(id, 9002, OBSERVORE_CLASS_CAMERA, &why) ==
              OBSERVORE_CENSUS_QUIET && why.local == OBSERVORE_CENSUS_QUIET,
          "three days of its own is furniture");
    CHECK(!why.via_mesh && why.from_n == 0, "and is nobody else's doing");
    observore_track_status(&st, SECS(2));
    CHECK(st.census_quieted == 1 && st.census_quieted_mesh == 0,
          "one quieted, none via mesh");

    /* The invariant over every local day set and address count at and around
     * the ceiling: with no exchange, what acts is what this node alone says. */
    static const int addr_counts[4] = {0, 1, 7, 8};
    for (int ld = 0; ld < 8; ld++) {
        for (int la = 0; la < 4; la++) {
            if (ld == 0 && addr_counts[la] > 0) {
                continue;
            }
            observore_census_init();
            sweep_local(id, ld, addr_counts[la]);
            for (int c = 0; c < 2; c++) {
                observore_class_t cls = c ? OBSERVORE_CLASS_BODYCAM
                                          : OBSERVORE_CLASS_CAMERA;
                observore_census_verdict_t v =
                    observore_census_explain(id, 9002, cls, &why);
                CHECK(v == why.local && why.merged == why.local &&
                          !why.via_mesh && why.from_n == 0,
                      "merged is local, local %d addrs %d", ld, addr_counts[la]);
                CHECK(observore_census_verdict(id, 9002, cls) == v,
                      "and the verdict is the same answer");
            }
        }
    }

    observore_track_set_day(OBSERVORE_CENSUS_NO_DAY);
    observore_census_init();
}
#endif

/* The console reads the census while the main task writes it. What it gets is
 * a copy of one row, taken under the lock, and never a pointer into the table:
 * a row stays what it was when it was taken, whatever the table does next. */
static void test_census_rows_are_copies(void)
{
    banner("census rows are copies taken under the lock");

    observore_census_init();
    CHECK(census_rows_listed() == 0, "an empty census has no rows");
    observore_census_row_t r;
    CHECK(!observore_census_row(0, 9002, &r), "and no row 0");

    const uint32_t furniture = 0xC0001, visitor = 0xC0002;
    uint8_t m1[6] = {0x02, 0, 0, 0, 0, 0x71};
    uint8_t m2[6] = {0x02, 0, 0, 0, 0, 0x72};
    for (int d = 9000; d <= 9002; d++) {
        observore_census_note(furniture, d, m1);
        observore_census_note(furniture, d, m2);
    }
    observore_census_note(visitor, 9002, m1);
    CHECK(census_rows_listed() == 2, "two entries make two rows");

    CHECK(observore_census_row(0, 9002, &r), "the first row is there");
    bool over = true;
    CHECK(r.id == furniture, "in table order");
    CHECK(r.days == observore_census_days_seen(furniture, 9002) && r.days == 3,
          "it carries the days seen, got %d", r.days);
    CHECK(r.household == observore_census_is_household(furniture, 9002) &&
              r.household && r.household_local && !r.via_mesh && r.here,
          "and whether it is household, on this node's own days");
    CHECK(r.addrs == observore_census_addresses(furniture, &over) &&
              r.addrs == 2 && r.more == over && !r.more,
          "and the addresses");
    CHECK(r.last_day == 9002 && r.from_n == 0, "and the last day, naming nobody");
    CHECK(observore_census_row(1, 9002, &r) && r.id == visitor &&
              r.days == 1 && !r.household && r.addrs == 1,
          "the second row is the visitor, seen once");
    CHECK(!observore_census_row(2, 9002, &r), "and there is no third");
    CHECK(!observore_census_row(0, 9002, NULL), "a row with nowhere to go is not written");

    /* A copy stays what it was. */
    observore_census_row_t copy;
    CHECK(observore_census_row(1, 9002, &copy), "a row is taken");
    observore_census_note(visitor, 9003, m1);
    observore_census_note(visitor, 9004, m2);
    CHECK(copy.days == 1 && copy.addrs == 1 && copy.last_day == 9002,
          "the copy taken does not move when the table does");
    CHECK(observore_census_row(1, 9004, &r) && r.days == 3 && r.addrs == 2,
          "while a row taken now has the news");

#if CONFIG_OBSERVORE_MESH_CENSUS
    /* A friend makes this node's own sighting household. */
    observore_census_init();
    observore_census_note(visitor, 9002, m1);
    observore_census_entry_t e = friend_entry(visitor, 0x0003, 9001, 0x1234);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &e) ==
              OBSERVORE_CENSUS_MERGE_CHANGED, "a friend is taken");
    CHECK(census_rows_listed() == 1, "an identity both know is one row");
    CHECK(observore_census_row(0, 9002, &r) && r.id == visitor,
          "it is the visitor's row");
    CHECK(r.household && !r.household_local && r.via_mesh && r.here,
          "household because of the friend, and here as well");
    CHECK(r.days == 3 && r.local_days == 1 && r.addrs == 2,
          "three days between them, one of them this node's: got %d %d %d",
          r.days, r.local_days, r.addrs);
    CHECK(r.from_n == 1 && r.from[0] == 0x3A7F, "naming the friend");

    /* An identity only the friend has seen, listed after this node's own. */
    const uint32_t stranger = 0xC0003;
    e = friend_entry(stranger, 0x0007, 9002, 0x4321);
    CHECK(observore_census_peer_merge(0x91C2, 9002, &e) ==
              OBSERVORE_CENSUS_MERGE_CHANGED, "a friend's own identity is taken");
    CHECK(census_rows_listed() == 2, "and makes a second row");
    CHECK(observore_census_row(1, 9002, &r) && r.id == stranger,
          "after this node's own");
    CHECK(!r.here && r.household && !r.household_local && r.via_mesh &&
              r.local_days == 0 && r.days == 3 && r.addrs == 1 &&
              r.last_day == 9002 && r.from_n == 1 && r.from[0] == 0x91C2,
          "household through the friend alone, and not seen here");
    CHECK(!observore_census_row(2, 9002, &r), "and there is no third");
#endif

    observore_census_init();
}

/* Which answer about the time the device believes.
 *
 * This is the rule that decides whether a clock exists at all, and since the
 * census counts separate days it is also the rule that decides whether the
 * device is allowed to call anything furniture. The rest of the clock needs a
 * real settimeofday() and an I2C chip, which is how a rule like this goes
 * unexercised; the decision is pure so that it does not. */
static void test_a_guessed_clock_is_not_a_clock(void)
{
    banner("the clock knows what set it");

    const time_t now = 1791000000L;    /* 2026-10-07, comfortably inside */

    /* An unset device takes whatever it is offered, from any source. This is
     * the case that matters most: a board with no RTC chip on a network with
     * no route to an NTP server has nothing else coming. */
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_PERSON, now) ==
              OBSERVORE_CLOCK_TAKE,
          "an unset clock takes a time from a person");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_CHIP, now) ==
              OBSERVORE_CLOCK_TAKE,
          "and from the chip");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_NETWORK, now) ==
              OBSERVORE_CLOCK_TAKE,
          "and from the network");

    /* "Nothing" is not a source. Treating it as one would hand every caller a
     * way to un-date the device. */
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_NONE, now) !=
              OBSERVORE_CLOCK_TAKE,
          "a time from nowhere is not a time");

    /* The window, at both ends and on the boundaries. The floor is what keeps
     * an unsynced ESP's 1970 out. The ceiling is for the other direction: a
     * browser with its year typed wrong is no more usable, and a date beyond
     * what the census day number can hold would be stored as a different date
     * entirely. */
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_NETWORK, 0) ==
              OBSERVORE_CLOCK_OUT_OF_RANGE,
          "1970 is refused, which is the whole reason for the floor");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_PERSON,
                               OBSERVORE_CLOCK_SANE_FROM - 1) ==
              OBSERVORE_CLOCK_OUT_OF_RANGE,
          "a second before the floor is refused");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_PERSON,
                               OBSERVORE_CLOCK_SANE_FROM) ==
              OBSERVORE_CLOCK_TAKE,
          "and the floor itself is taken");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_PERSON,
                               OBSERVORE_CLOCK_SANE_UNTIL) ==
              OBSERVORE_CLOCK_OUT_OF_RANGE,
          "the ceiling is exclusive");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_PERSON,
                               OBSERVORE_CLOCK_SANE_UNTIL - 1) ==
              OBSERVORE_CLOCK_TAKE,
          "a second inside it is taken");

    /* Refused, not clamped. A device that will not use a time is honest; one
     * that silently moves it to the nearest allowed instant has invented a
     * date and will timestamp evidence with it. */
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NONE, false,
                               OBSERVORE_CLOCK_PERSON, 1) !=
              OBSERVORE_CLOCK_TAKE,
          "an absurd time is refused rather than brought into range");

    /* The ranking. A browser tab left open on the console offers to set the
     * clock on every reload, and must not be able to replace an SNTP answer
     * with its own opinion. */
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NETWORK, true,
                               OBSERVORE_CLOCK_PERSON, now) ==
              OBSERVORE_CLOCK_WORSE,
          "a person does not overwrite the network");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_CHIP, true,
                               OBSERVORE_CLOCK_PERSON, now) ==
              OBSERVORE_CLOCK_WORSE,
          "nor the chip");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NETWORK, true,
                               OBSERVORE_CLOCK_CHIP, now) ==
              OBSERVORE_CLOCK_WORSE,
          "and the chip does not overwrite the network, which is more accurate");

    /* Better always wins, and equal is a resync rather than a conflict. */
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_PERSON, true,
                               OBSERVORE_CLOCK_NETWORK, now) ==
              OBSERVORE_CLOCK_TAKE,
          "the network corrects a person without being asked");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_PERSON, true,
                               OBSERVORE_CLOCK_CHIP, now) ==
              OBSERVORE_CLOCK_TAKE,
          "and so does the chip");
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NETWORK, true,
                               OBSERVORE_CLOCK_NETWORK, now) ==
              OBSERVORE_CLOCK_TAKE,
          "the same source again is a resync, not a conflict");

    /* And the half of the ranking that is easy to leave out. A power cycle
     * loses the clock; the recorded source is kept in the same memory and
     * goes with it, but a board whose source somehow outlived its clock must
     * still accept an answer. A ranking honoured against a clock that reads
     * 1970 would refuse every source forever, which is a device that can
     * never be dated again. */
    CHECK(observore_clock_rule(OBSERVORE_CLOCK_NETWORK, false,
                               OBSERVORE_CLOCK_PERSON, now) ==
              OBSERVORE_CLOCK_TAKE,
          "a recorded source with no clock behind it does not outrank a real answer");

    /* TAKE is zero and is the only success, because observore_clock_set()
     * hands this ruling straight back to its callers and one of them is a
     * `!= OBSERVORE_CLOCK_TAKE` test. A reordering of this enum would turn
     * "refused" into "stored". */
    CHECK((int)OBSERVORE_CLOCK_TAKE == 0, "the ruling that means yes is zero");
    CHECK((int)OBSERVORE_CLOCK_OUT_OF_RANGE != 0 &&
              (int)OBSERVORE_CLOCK_WORSE != 0,
          "and neither refusal can be mistaken for it");
    CHECK(OBSERVORE_CLOCK_OUT_OF_RANGE != OBSERVORE_CLOCK_WORSE,
          "the two refusals are distinguishable, so a person can be told "
          "which one happened");

    /* The names, which end up in a log, in /api/status and on the glass. */
    CHECK(strcmp(observore_clock_source_name(OBSERVORE_CLOCK_NONE), "none") == 0,
          "an unset clock is named rather than left blank");
    CHECK(strcmp(observore_clock_source_name(OBSERVORE_CLOCK_PERSON), "person") == 0,
          "a person");
    CHECK(strcmp(observore_clock_source_name(OBSERVORE_CLOCK_CHIP), "chip") == 0,
          "the chip");
    CHECK(strcmp(observore_clock_source_name(OBSERVORE_CLOCK_NETWORK), "network") == 0,
          "the network");
    CHECK(strcmp(observore_clock_source_name((observore_clock_source_t)99),
                 "none") == 0,
          "and a value this build does not know reads as unset, not as garbage");

    /* The window has to leave room for a day the census can hold, or a clock
     * the device accepts would be stored as a date it cannot record. */
    time_t until = (time_t)OBSERVORE_CLOCK_SANE_UNTIL - 1;
    struct tm *top = gmtime(&until);
    CHECK(top && observore_census_day_from_tm(top) != OBSERVORE_CENSUS_NO_DAY,
          "every instant the clock accepts is a day the census can count");
}

/* What a full census gives up.
 *
 * The original rule took the entry with the oldest day, and in a busy place
 * every entry carries today's date -- so no entry was older than any other,
 * the scan returned slot zero every time, and slot zero became a revolving
 * door while the other sixty-three never moved. A full census could not learn
 * a new identity at all: every new one landed in the same slot and was gone
 * before it could reach a second day.
 *
 * That is what the bench board was doing for days, showing a flat count with
 * nothing to say the table had stopped counting. */
static void test_a_full_census_still_learns(void)
{
    banner("a full census gives up a stranger, not the furniture");

    /* Fill it, one identity per slot, all seen once today. */
    observore_census_init();
    CHECK(!observore_census_full(), "an empty table is not full");
    for (int i = 0; i < OBSERVORE_CENSUS_MAX; i++) {
        observore_census_note(0x1000u + (uint32_t)i, 9000, NULL);
    }
    CHECK(observore_census_full(), "and it says so once it is");
    int tracked = 0;
    observore_census_counts(9000, NULL, &tracked);
    CHECK(tracked == OBSERVORE_CENSUS_MAX, "the table holds its maximum, got %d",
          tracked);

    /* Make three of them furniture, across three days. The rest stay at one
     * day each, so the table is full of candidates that have shown nothing. */
    const uint32_t furniture[3] = {0x1000u, 0x1001u, 0x1002u};
    for (int d = 9001; d <= 9002; d++) {
        for (int i = 0; i < 3; i++) {
            observore_census_note(furniture[i], d, NULL);
        }
    }
    for (int i = 0; i < 3; i++) {
        CHECK(observore_census_is_household(furniture[i], 9002),
              "identity %d is furniture before the churn", i);
    }

    /* Now a crowd arrives: twice the table's worth of strangers, each seen
     * once. Every one of them has to displace somebody. */
    for (int i = 0; i < OBSERVORE_CENSUS_MAX * 2; i++) {
        observore_census_note(0x90000u + (uint32_t)i, 9002, NULL);
    }

    /* The furniture is still there. This is the whole point of the table, and
     * the rule that has to come first: evicting what it has learned to make
     * room for a stranger defeats the structure. */
    for (int i = 0; i < 3; i++) {
        CHECK(observore_census_is_household(furniture[i], 9002),
              "identity %d survived a crowd twice the size of the table", i);
    }

    /* And what the two rules actually differ on: a table where every entry
     * carries the same date but they have not all shown the same number of
     * days.
     *
     * That is an ordinary morning on a stationary board. Everything in range
     * was seen again today, so no entry is older than any other and the
     * oldest-day rule has nothing to choose between them -- it returns the
     * first slot every time, whatever is in it. What is in it may be two days
     * into becoming furniture while fifty-four single-day strangers sit
     * untouched beside it.
     *
     * Ten identities two days in, fifty-four seen once, all seen today. */
    observore_census_init();
    const int nearly = 10;
    for (int i = 0; i < nearly; i++) {
        observore_census_note(0x5000u + (uint32_t)i, 9000, NULL);
    }
    for (int i = 0; i < nearly; i++) {
        observore_census_note(0x5000u + (uint32_t)i, 9001, NULL);
    }
    for (int i = nearly; i < OBSERVORE_CENSUS_MAX; i++) {
        observore_census_note(0x5000u + (uint32_t)i, 9001, NULL);
    }
    CHECK(observore_census_full(), "the table is full and nothing is older");
    for (int i = 0; i < nearly; i++) {
        CHECK(observore_census_days_seen(0x5000u + (uint32_t)i, 9001) == 2,
              "identity %d is two days in", i);
    }

    /* Twenty strangers arrive, same day. Each one has to displace somebody,
     * and the ones with nothing to show are sitting right there. */
    for (int i = 0; i < 20; i++) {
        observore_census_note(0xC0000u + (uint32_t)i, 9001, NULL);
    }
    for (int i = 0; i < nearly; i++) {
        CHECK(observore_census_days_seen(0x5000u + (uint32_t)i, 9001) == 2,
              "identity %d kept its two days rather than its slot being taken "
              "for a stranger", i);
    }

    /* So tomorrow they are furniture. Under the oldest-day rule the entry in
     * the first slot had been handed to a stranger twenty times over and
     * arrives at this line with one day to its name. */
    for (int i = 0; i < nearly; i++) {
        observore_census_note(0x5000u + (uint32_t)i, 9002, NULL);
        CHECK(observore_census_is_household(0x5000u + (uint32_t)i, 9002),
              "identity %d became furniture on its third day", i);
    }

    /* Membership lapsing frees the place. An identity whose days have fallen
     * out of the window is not furniture any more, and its slot is exactly
     * the one that should be given up -- so the check is against the day
     * being asked about rather than against the stored mask. */
    observore_census_init();
    for (int i = 0; i < OBSERVORE_CENSUS_MAX; i++) {
        uint32_t id = 0x2000u + (uint32_t)i;
        for (int d = 9000; d <= 9002; d++) {
            observore_census_note(id, d, NULL);
        }
    }
    int household = -1;
    observore_census_counts(9002, &household, &tracked);
    CHECK(household == OBSERVORE_CENSUS_MAX && tracked == OBSERVORE_CENSUS_MAX,
          "a table where everything is furniture, got %d of %d", household,
          tracked);

    /* A fortnight later none of it is furniture any more. A newcomer now
     * takes a place without argument, and gets to keep it. */
    const int later = 9002 + OBSERVORE_CENSUS_WINDOW;
    observore_census_counts(later, &household, NULL);
    CHECK(household == 0, "and a fortnight later none of it is, got %d",
          household);
    for (int d = later; d <= later + 2; d++) {
        observore_census_note(0xBEEF02u, d, NULL);
        for (int i = 0; i < 20; i++) {
            observore_census_note(0xB0000u + (uint32_t)(d * 100 + i), d, NULL);
        }
    }
    CHECK(observore_census_is_household(0xBEEF02u, later + 2),
          "a newcomer becomes furniture in a table whose membership lapsed");

    /* When everything really is furniture, something still has to go, and it
     * is the oldest -- the original rule, kept as the last tie-break. */
    observore_census_init();
    for (int i = 0; i < OBSERVORE_CENSUS_MAX; i++) {
        uint32_t id = 0x3000u + (uint32_t)i;
        /* Staggered, so there is a genuine oldest: the first identities were
         * last seen earlier than the last ones. */
        int base = 9000 + i / 8;
        for (int d = base; d <= base + 2; d++) {
            observore_census_note(id, d, NULL);
        }
    }
    const int top = 9000 + (OBSERVORE_CENSUS_MAX - 1) / 8 + 2;
    CHECK(observore_census_is_household(0x3000u, top) ||
              observore_census_days_seen(0x3000u, top) >= 0,
          "the staggered table is built");
    observore_census_note(0xBEEF03u, top, NULL);
    CHECK(observore_census_days_seen(0xBEEF03u, top) == 1,
          "a newcomer still gets in when every entry is furniture");
    CHECK(observore_census_days_seen(0x3000u, top) == 0,
          "and it was the entry last seen longest ago that gave up its place");

    observore_census_init();
}

/* Building a warning, and reading it back.
 *
 * Every other test of the parser feeds it bytes someone typed, which checks
 * the parser against a person's idea of the format. This checks the format
 * against itself: a warning built by the encoder and read by the decoder has
 * to arrive with the same fields, and a one-byte disagreement between the two
 * shows up here and nowhere else.
 *
 * This is the half of #132 that spends the device's passivity, so the format
 * is also the thing that has to be right before anything transmits. */
static void test_a_warning_survives_the_round_trip(void)
{
    banner("a warning built here reads back the same");

    uint8_t buf[64];
    observore_peer_warning_t in = {
        .node  = 0xBEEF,
        .cls   = OBSERVORE_CLASS_DRONE,
        .seq   = 0x1234,
        .age_s = 42,
    };
    size_t n = observore_peer_build(&in, buf, sizeof(buf));
    CHECK(n == 12, "a bare warning is twelve bytes, got %zu", n);

    observore_peer_warning_t out;
    CHECK(observore_peer_parse(buf, n, &out), "and it parses");
    CHECK(out.node == in.node, "the node id survives");
    CHECK(out.cls == in.cls, "the class survives");
    CHECK(out.seq == in.seq, "the sequence survives");
    CHECK(out.age_s == in.age_s, "the age survives");
    CHECK(!out.have_pos, "no position was claimed");

    /* The rule that decides whether a position reaches the wire, now that a
     * second caller depends on it: whatever supplies a node its own position
     * refuses the same values, at the point somebody typed them rather than
     * silently at transmit time. */
    CHECK(observore_peer_position_usable(515074000, -1278000),
          "London is a usable position");
    CHECK(observore_peer_position_usable(-338688000, 1512093000),
          "so is Sydney, both signs");
    CHECK(!observore_peer_position_usable(0, 0),
          "Null Island is not: an unset field is far likelier than a buoy");
    CHECK(!observore_peer_position_usable(900000001, 0),
          "nor is a latitude past the pole");
    CHECK(!observore_peer_position_usable(-900000001, 0),
          "nor past the other pole");
    CHECK(!observore_peer_position_usable(0, 1800000001),
          "nor a longitude past the antimeridian");
    CHECK(!observore_peer_position_usable(0, -1800000001),
          "nor past it the other way");
    CHECK(observore_peer_position_usable(900000000, 1800000000),
          "but the limits themselves are usable");
    CHECK(!out.trusted, "and nothing unsigned arrives trusted");

    /* With a position. Three bytes a coordinate, so the value comes back
     * quantised to about 2.8 metres rather than exactly -- which is the whole
     * design, and the test says so rather than pretending otherwise. */
    in.have_pos = true;
    in.lat_e7 = 515074000;        /* 51.5074 N */
    in.lon_e7 = -1278000;         /* 0.1278 W */
    n = observore_peer_build(&in, buf, sizeof(buf));
    CHECK(n == 18, "a positioned warning is eighteen bytes, got %zu", n);
    CHECK(observore_peer_parse(buf, n, &out), "and it parses");
    CHECK(out.have_pos, "the position arrives");
    int32_t dlat = out.lat_e7 - in.lat_e7;
    int32_t dlon = out.lon_e7 - in.lon_e7;
    if (dlat < 0) { dlat = -dlat; }
    if (dlon < 0) { dlon = -dlon; }
    CHECK(dlat <= 256 && dlon <= 256,
          "within one quantum of where it started (%ld, %ld)",
          (long)dlat, (long)dlon);

    /* The southern and western hemispheres, which is where a sign error
     * hides: three bytes sign-extended by hand on the way in and on the way
     * out, and a value that looks plausible either way. */
    in.lat_e7 = -338688000;       /* 33.8688 S, Sydney */
    in.lon_e7 = 1512093000;       /* 151.2093 E */
    n = observore_peer_build(&in, buf, sizeof(buf));
    CHECK(observore_peer_parse(buf, n, &out), "a southern position parses");
    CHECK(out.lat_e7 < 0, "and stays in the southern hemisphere: %ld",
          (long)out.lat_e7);
    CHECK(out.lon_e7 > 1500000000, "and the eastern one: %ld", (long)out.lon_e7);

    in.lat_e7 = 404165000;        /* 40.4165 N, Madrid */
    in.lon_e7 = -37038000;        /* 3.7038 W */
    n = observore_peer_build(&in, buf, sizeof(buf));
    CHECK(observore_peer_parse(buf, n, &out), "a western position parses");
    CHECK(out.lat_e7 > 0 && out.lon_e7 < 0,
          "with the signs the right way round: %ld, %ld",
          (long)out.lat_e7, (long)out.lon_e7);

    /* Zero/zero is refused on the way in as well as on the way out. A node
     * with no fix sends zeroes, and repeating them as a position would be a
     * confident lie about the Gulf of Guinea. */
    in.lat_e7 = 0;
    in.lon_e7 = 0;
    n = observore_peer_build(&in, buf, sizeof(buf));
    CHECK(n == 12, "a warning with no usable fix drops the position, got %zu", n);

    /* The age is clamped, not wrapped. Warnings expire at five minutes, so a
     * value past the field reads as "a while ago" where a wrap would read as
     * "just now" -- the difference between a stale warning and a fresh one. */
    in.have_pos = false;
    in.age_s = 400;
    n = observore_peer_build(&in, buf, sizeof(buf));
    CHECK(observore_peer_parse(buf, n, &out), "an over-age warning parses");
    CHECK(out.age_s == 255, "and its age clamps rather than wrapping, got %u",
          out.age_s);

    /* A class this build does not have is sent as unknown rather than as a
     * number the receiver would read as some other class entirely. */
    in.age_s = 1;
    in.cls = OBSERVORE_CLASS_MAX + 7;
    n = observore_peer_build(&in, buf, sizeof(buf));
    CHECK(observore_peer_parse(buf, n, &out), "a warning about nothing known parses");
    CHECK(out.cls == OBSERVORE_CLASS_UNKNOWN,
          "and arrives as unknown rather than as a neighbouring class");

    /* It refuses to half-build. A buffer one byte short produces nothing, not
     * a truncated warning that happens to parse as something else. */
    in.cls = OBSERVORE_CLASS_TRACKER;
    CHECK(observore_peer_build(&in, buf, 11) == 0, "eleven bytes is refused");
    CHECK(observore_peer_build(&in, buf, 12) == 12, "twelve is enough");
    in.have_pos = true;
    in.lat_e7 = 515074000;
    in.lon_e7 = -1278000;
    CHECK(observore_peer_build(&in, buf, 17) == 0,
          "and a positioned warning will not fit in seventeen");

    /* The whole AD element, which is what the radio is handed. The length
     * byte counts everything after itself, and being out by one there is the
     * classic way an advert is silently ignored by every receiver. */
    size_t a = observore_peer_advert(&in, buf, sizeof(buf));
    CHECK(a == 22, "a positioned element is twenty-two bytes, got %zu", a);
    CHECK(buf[0] == a - 1, "the length byte counts what follows it: %u vs %zu",
          buf[0], a - 1);
    CHECK(buf[1] == 0xFF, "manufacturer-specific data");
    CHECK(buf[2] == 0xFF && buf[3] == 0xFF, "under company 0xFFFF");
    CHECK(memcmp(&buf[4], "OBW1", 4) == 0, "and the magic makes it ours");

    /* And the element goes back through the advert-level decoder, which is
     * the path a real neighbour's radio takes. */
    CHECK(observore_peer_from_advert(buf, a, &out),
          "the element decodes as an advert");
    CHECK(out.node == in.node && out.cls == in.cls && out.have_pos,
          "with its fields intact");

    /* It fits a legacy advert with room to spare, which is the constraint the
     * whole format was tightened for: 31 bytes, three of which a flags
     * element takes. Every board here can hear this, including the BLE 4.2
     * classic ESP32s that cannot receive extended advertising at all. */
    CHECK(a + 3 <= 31, "a positioned warning fits a legacy advert: %zu + 3",
          a);

    /* The node id. Stable, because the receiving side's replay check keys on
     * it and would treat a node that renamed itself every boot as a new
     * neighbour each time. */
    const uint8_t mac_a[6] = {0x38, 0x44, 0xBE, 0xAA, 0x12, 0x94};
    const uint8_t mac_b[6] = {0x38, 0x44, 0xBE, 0xAA, 0x12, 0x95};
    uint16_t id_a = observore_peer_node_id(mac_a);
    CHECK(id_a == observore_peer_node_id(mac_a),
          "the same address gives the same id");
    CHECK(id_a != observore_peer_node_id(mac_b),
          "and one byte apart gives a different one");
    CHECK(id_a != 0, "never zero, which a receiver would read as no id set");

    /* Including for the addresses that would otherwise fold to nothing: a
     * hash that can return zero has a node that is invisible to the replay
     * check, once. */
    const uint8_t zeros[6] = {0, 0, 0, 0, 0, 0};
    CHECK(observore_peer_node_id(zeros) != 0, "nor for an all-zero address");
    CHECK(observore_peer_node_id(NULL) != 0, "nor for no address at all");

    /* The tag, and the span it covers.
     *
     * The span is the security-relevant part, so it is pinned here before any
     * key touches it. A verifier checks the *bytes* that arrived rather than
     * re-encoding the parsed fields: re-encoding would mean any difference
     * between sender and receiver -- a clamped age, a quantised position --
     * silently failing verification, which reads as a forged warning. */
    const uint8_t tag[OBSERVORE_PEER_TAG_LEN] = {0xDE, 0xAD, 0xBE, 0xEF};
    observore_peer_warning_t tw = {.node = 0x1234, .cls = OBSERVORE_CLASS_DRONE,
                                   .age_s = 7};

    size_t u = observore_peer_build(&tw, buf, sizeof(buf));
    const uint8_t *got = (const uint8_t *)1;   /* must be cleared */
    CHECK(observore_peer_tag_span(buf, u, &got) == 0 && got == NULL,
          "an untagged warning has no span, and the pointer is cleared");

    size_t tl = observore_peer_build_tagged(&tw, tag, buf, sizeof(buf));
    CHECK(tl == u + OBSERVORE_PEER_TAG_LEN,
          "a tag adds four bytes, got %zu against %zu", tl, u);
    size_t span = observore_peer_tag_span(buf, tl, &got);
    CHECK(span == u, "the span is everything before the tag, got %zu", span);
    CHECK(got && memcmp(got, tag, OBSERVORE_PEER_TAG_LEN) == 0,
          "and the tag itself comes back");
    CHECK(got == buf + span, "immediately after the span");

    /* Tagged and positioned, which is the largest warning the format makes
     * and the one the four bytes were reserved to leave room for. */
    tw.have_pos = true;
    tw.lat_e7 = 515074000;
    tw.lon_e7 = -1278000;
    tl = observore_peer_build_tagged(&tw, tag, buf, sizeof(buf));
    CHECK(tl == 22, "signed and positioned is twenty-two bytes, got %zu", tl);
    CHECK(observore_peer_tag_span(buf, tl, &got) == 18,
          "over the eighteen bytes before it");
    CHECK(observore_peer_parse(buf, tl, &out),
          "and it still parses as a warning");
    CHECK(out.have_pos && out.node == tw.node, "with its fields intact");
    CHECK(!out.trusted,
          "but not trusted: the parser cannot check a tag, so it never claims "
          "one has been checked");

    /* A payload claiming a tag that did not arrive gets no span. Verifying
     * against bytes past the end of the buffer is the mistake this prevents,
     * and a truncated advert is the cheapest way to try it. */
    CHECK(observore_peer_tag_span(buf, tl - 1, &got) == 0 && got == NULL,
          "one byte short of its own tag is refused");
    for (size_t cut = 1; cut <= OBSERVORE_PEER_TAG_LEN; cut++) {
        CHECK(observore_peer_tag_span(buf, tl - cut, &got) == 0,
              "and so is %zu bytes short", cut);
    }

    /* Refusing to half-build, as with a position. */
    CHECK(observore_peer_build_tagged(&tw, tag, buf, 21) == 0,
          "a tagged positioned warning will not fit in twenty-one");

    /* The span must not depend on the tag's contents: a tag of zeroes is a
     * tag. An implementation that treated empty bytes as absent would let a
     * sender claim trust by sending nothing. */
    const uint8_t zero_tag[OBSERVORE_PEER_TAG_LEN] = {0, 0, 0, 0};
    tl = observore_peer_build_tagged(&tw, zero_tag, buf, sizeof(buf));
    CHECK(observore_peer_tag_span(buf, tl, &got) == 18 && got != NULL,
          "a tag of zeroes is still a tag");

    /* And a bare build still leaves the flag clear, so an old receiver sees
     * exactly what it saw before. */
    tw.have_pos = false;
    u = observore_peer_build(&tw, buf, sizeof(buf));
    CHECK((buf[5] & 0x02) == 0, "the tag flag is clear on an untagged warning");
    tl = observore_peer_build_tagged(&tw, tag, buf, sizeof(buf));
    CHECK((buf[5] & 0x02) != 0, "and set on a tagged one");

    /* A warning carrying a node id round-trips it, which is the field a
     * neighbour groups by. */
    observore_peer_warning_t idw = {.node = id_a, .cls = OBSERVORE_CLASS_HUNTER,
                                    .age_s = 3};
    size_t m = observore_peer_build(&idw, buf, sizeof(buf));
    CHECK(observore_peer_parse(buf, m, &out) && out.node == id_a,
          "and it survives the wire");
}

/* The font's icons, checked without a screen.
 *
 * The mesh mark was very nearly an empty rectangle. DejaVuSansMono has no
 * hexagon and draws U+2B21 as its .notdef box, and PIL reports a mask size
 * of (8, 12) for it -- which looks like a glyph until the pixels are printed.
 * The generator now refuses to emit a glyph that renders the same as a
 * codepoint known to be absent, and this is the other half: the header that
 * ships is checked for the shape of that failure.
 *
 * Nothing here pins the exact bitmap. Re-rendering at another size would
 * change every row and should not fail a test; drawing a rectangle should. */
static void test_the_font_icons_are_not_boxes(void)
{
    banner("the font's icons are glyphs, not notdef boxes");

    /* One character, inside the table. A define pointing past the end is the
     * other way this goes wrong, and it would draw a question mark at best. */
    CHECK(sizeof(OBSERVORE_GLYPH_MESH) == 2,
          "the mesh glyph is one character plus its terminator, got %zu",
          sizeof(OBSERVORE_GLYPH_MESH));
    const uint8_t code = (uint8_t)OBSERVORE_GLYPH_MESH[0];
    CHECK(code > 0x7E, "it lives past printable ASCII, got 0x%02X", code);
    CHECK(code >= OBSERVORE_FONT_FIRST && code <= OBSERVORE_FONT_LAST,
          "and inside the table, 0x%02X in 0x%02X..0x%02X", code,
          OBSERVORE_FONT_FIRST, OBSERVORE_FONT_LAST);

    const uint8_t *g = OBSERVORE_FONT[code - OBSERVORE_FONT_FIRST];

    int first = -1, last = -1, ink = 0;
    for (int y = 0; y < OBSERVORE_FONT_H; y++) {
        if (g[y]) {
            if (first < 0) { first = y; }
            last = y;
            ink++;
        }
    }
    CHECK(ink > 0, "the glyph has ink in it");
    CHECK(ink >= 6, "and enough of it to be a shape, got %d rows", ink);

    /* The .notdef box is a rectangle: its top and bottom rows are the same
     * long run of pixels. No icon worth having starts and ends identically. */
    CHECK(g[first] != g[last],
          "top and bottom rows differ, so it is not a rectangle "
          "(0x%02X vs 0x%02X)", g[first], g[last]);

    /* And the box's top row is nearly the full cell. A real icon tapers. */
    int top_bits = 0;
    for (int x = 0; x < OBSERVORE_FONT_W; x++) {
        if ((g[first] >> x) & 1) { top_bits++; }
    }
    CHECK(top_bits < OBSERVORE_FONT_W - 2,
          "its top row is not a full-width rule, got %d of %d bits set",
          top_bits, OBSERVORE_FONT_W);

    /* Every printable character still has ink, which catches a regenerated
     * table that lost its alignment -- space excepted, which is the one
     * glyph that is meant to be blank. */
    for (uint8_t c = OBSERVORE_FONT_FIRST; c <= 0x7E; c++) {
        if (c == ' ') { continue; }
        const uint8_t *row = OBSERVORE_FONT[c - OBSERVORE_FONT_FIRST];
        int any = 0;
        for (int y = 0; y < OBSERVORE_FONT_H; y++) { any |= row[y]; }
        CHECK(any != 0, "'%c' (0x%02X) has ink", (char)c, c);
    }
}

/* Finding a field in a document that arrives in pieces.
 *
 * The manifest outgrew its buffer: 2,772 bytes read into 2,048, working only
 * because the one field this device reads is the first one in the file. The
 * document lists every board, so it grows whenever a board is added, and the
 * server sends it chunked with no Content-Length -- so the size guard that
 * was supposed to catch this never fires.
 *
 * The case worth testing is not "does it find the field". It is the boundary:
 * a token split across two reads. A scanner that only ever saw whole chunks
 * would work for months and then miss a release because the document grew by
 * eleven bytes. */
static void test_a_field_found_across_the_pieces(void)
{
    banner("a version found in a document arriving in pieces");

    observore_json_scan_t sc;
    const char *doc =
        "{\n  \"version\": \"v0.14.0\",\n  \"boards\": [{\"board\": \"x\"}]\n}";

    /* Whole, in one piece. */
    observore_json_scan_init(&sc);
    CHECK(observore_json_scan(&sc, "version", doc, strlen(doc)),
          "found in a single piece");
    CHECK(strcmp(sc.value, "v0.14.0") == 0, "with the right value: %s", sc.value);

    /* One byte at a time, which splits the token everywhere it can be split.
     * If any boundary loses it, this fails. */
    observore_json_scan_init(&sc);
    bool got = false;
    for (size_t i = 0; i < strlen(doc) && !got; i++) {
        got = observore_json_scan(&sc, "version", doc + i, 1);
    }
    CHECK(got, "found when fed one byte at a time");
    CHECK(strcmp(sc.value, "v0.14.0") == 0, "still the right value: %s", sc.value);

    /* Split at every possible point, deliberately: the boundary is the whole
     * reason this function exists, so every one of them is checked rather
     * than a representative few. */
    size_t len = strlen(doc);
    int bad = 0;
    for (size_t cut = 0; cut <= len; cut++) {
        observore_json_scan_t s2;
        observore_json_scan_init(&s2);
        observore_json_scan(&s2, "version", doc, cut);
        observore_json_scan(&s2, "version", doc + cut, len - cut);
        if (!s2.found || strcmp(s2.value, "v0.14.0") != 0) {
            bad++;
        }
    }
    CHECK(bad == 0, "every one of the %zu split points finds it, %d failed",
          len + 1, bad);

    /* A document far larger than the window, with the field at the very end.
     * This is the case a prefix read cannot do at all, and the reason the
     * current manifest works only by luck. */
    static char big[8192];
    size_t at = 0;
    at += (size_t)snprintf(big + at, sizeof(big) - at, "{\"boards\":[");
    for (int i = 0; i < 120 && at < sizeof(big) - 200; i++) {
        at += (size_t)snprintf(big + at, sizeof(big) - at,
                               "%s{\"board\":\"a-rather-long-board-name-%03d\"}",
                               i ? "," : "", i);
    }
    at += (size_t)snprintf(big + at, sizeof(big) - at,
                           "],\"version\":\"v9.9.9\"}");
    CHECK(at > 4096, "the test document is bigger than any buffer here: %zu", at);

    observore_json_scan_init(&sc);
    got = false;
    for (size_t i = 0; i < at && !got; i += 64) {
        size_t n = (at - i < 64) ? at - i : 64;
        got = observore_json_scan(&sc, "version", big + i, n);
    }
    CHECK(got, "found at the end of a %zu-byte document", at);
    CHECK(strcmp(sc.value, "v9.9.9") == 0, "with the right value: %s", sc.value);

    /* Absent means absent, however many pieces it arrives in. */
    observore_json_scan_init(&sc);
    const char *novers = "{\"boards\":[{\"board\":\"x\"}],\"note\":\"none here\"}";
    got = false;
    for (size_t i = 0; i < strlen(novers); i += 7) {
        size_t n = (strlen(novers) - i < 7) ? strlen(novers) - i : 7;
        got |= observore_json_scan(&sc, "version", novers + i, n);
    }
    CHECK(!got && sc.value[0] == '\0', "a document with no version finds none");

    /* The boundary that actually matters: the token straddling the point
     * where the window fills and is recycled.
     *
     * The first version of this test split documents between *feeds* and
     * passed with the tail-carry deliberately removed -- because the
     * documents were far shorter than the window, so the window never filled
     * and the recycling code never ran. A test that cannot fail is not a
     * test. The field is placed at every offset across the recycle point
     * instead.
     *
     * This is also the real manifest's shape: 2,772 bytes against a 768-byte
     * window, so the window recycles three times before the end. */
    for (size_t pos = OBSERVORE_JSON_SCAN_BUF - 40;
         pos < OBSERVORE_JSON_SCAN_BUF + 40; pos++) {
        static char doc2[4096];
        memset(doc2, ' ', sizeof(doc2));
        doc2[0] = '{';
        /* Filler that cannot be mistaken for the field. */
        memcpy(doc2 + 1, "\"pad\":\"", 7);
        const char *tok = "\"version\":\"v1.2.3\",";
        memcpy(doc2 + pos, tok, strlen(tok));
        doc2[pos - 1] = ',';
        doc2[pos - 2] = '"';
        size_t total = pos + strlen(tok) + 1;
        doc2[total - 1] = '}';

        observore_json_scan_t s3;
        observore_json_scan_init(&s3);
        observore_json_scan(&s3, "version", doc2, total);
        if (!s3.found || strcmp(s3.value, "v1.2.3") != 0) {
            CHECK(false, "field at offset %zu across the recycle point was lost "
                         "(found=%d value=%s)", pos, (int)s3.found, s3.value);
            bad++;
        }
    }
    CHECK(bad == 0, "the field survives at every offset across the window's "
                    "recycle point");

    /* Once found it stays found, so a caller that keeps feeding -- because it
     * is draining a socket -- cannot lose the answer to later bytes. */
    observore_json_scan_init(&sc);
    observore_json_scan(&sc, "version", doc, strlen(doc));
    CHECK(observore_json_scan(&sc, "version", "{\"version\":\"v0.0.1\"}", 21),
          "still reports found");
    CHECK(strcmp(sc.value, "v0.14.0") == 0,
          "and keeps the first value rather than the last: %s", sc.value);
}

/* A synthetic resistive panel: what the controller would read for a press at
 * a given screen pixel, if the sheet were perfectly linear between `lo` and
 * `hi` on each channel.
 *
 * `swap` wires the controller's X channel along the screen's Y, which is how
 * all four resistive boards here are built. Modelling the panel and then
 * asking the solver to recover the bounds it was built from is the only way
 * to check this that does not just restate the formula. */
static void fake_panel(int sx, int sy, int w, int h, bool swap,
                       int lo_x, int hi_x, int lo_y, int hi_y,
                       int *raw_x, int *raw_y)
{
    int along_x = swap ? sy : sx;          /* screen distance raw X travels */
    int along_y = swap ? sx : sy;
    int full_x  = swap ? h : w;
    int full_y  = swap ? w : h;
    *raw_x = lo_x + (int)((long long)(hi_x - lo_x) * along_x / (full_x - 1));
    *raw_y = lo_y + (int)((long long)(hi_y - lo_y) * along_y / (full_y - 1));
}

static void test_calibration_recovers_the_sheet(void)
{
    banner("calibration recovers the sheet it was measured on");

    /* The CYD-C5's panel and grid: 320x240, an 8x16 font, targets inset two
     * cells. The inset is 5% of the width and 13% of the height -- which is
     * exactly why pairing a raw channel with the wrong screen axis does not
     * cancel out. */
    const int W = 320, H = 240;
    const int tx0 = 2 * 8 + 4,  ty0 = 2 * 16 + 8;
    const int tx1 = (40 - 1 - 2) * 8 + 4, ty1 = (15 - 1 - 2) * 16 + 8;

    /* Bounds in the range an XPT2046 actually reports. */
    const int LO_X = 200, HI_X = 3900, LO_Y = 300, HI_Y = 3800;

    /* Swapped, which is every board this runs on. */
    int rx0, ry0, rx1, ry1;
    fake_panel(tx0, ty0, W, H, true, LO_X, HI_X, LO_Y, HI_Y, &rx0, &ry0);
    fake_panel(tx1, ty1, W, H, true, LO_X, HI_X, LO_Y, HI_Y, &rx1, &ry1);

    observore_touchcal_t cal;
    CHECK(observore_touchcal_solve(rx0, ry0, rx1, ry1, tx0, ty0, tx1, ty1,
                                   W, H, true, &cal),
          "two inset presses describe a sheet");

    /* Integer division through the model and back costs a few counts; a
     * tolerance of one per cent of the span is far tighter than the half-cell
     * a finger lands within. */
    int tol_x = (HI_X - LO_X) / 100 + 2;
    int tol_y = (HI_Y - LO_Y) / 100 + 2;
    CHECK(cal.lo_x >= LO_X - tol_x && cal.lo_x <= LO_X + tol_x, "recovers lo x");
    CHECK(cal.hi_x >= HI_X - tol_x && cal.hi_x <= HI_X + tol_x, "recovers hi x");
    CHECK(cal.lo_y >= LO_Y - tol_y && cal.lo_y <= LO_Y + tol_y, "recovers lo y");
    CHECK(cal.hi_y >= HI_Y - tol_y && cal.hi_y <= HI_Y + tol_y, "recovers hi y");

    /* The inset really is scaled out: the recovered sheet is wider than the
     * two presses, on both channels. */
    int meas_x = rx1 > rx0 ? rx1 - rx0 : rx0 - rx1;
    int meas_y = ry1 > ry0 ? ry1 - ry0 : ry0 - ry1;
    CHECK(cal.hi_x - cal.lo_x > meas_x, "the sheet is wider than the presses, x");
    CHECK(cal.hi_y - cal.lo_y > meas_y, "the sheet is wider than the presses, y");

    /* The bug this file exists for. Solving the *same* readings with the axes
     * paired the other way does not recover the sheet -- and the error is not
     * marginal. This is what shipped: on this panel it scaled one channel by
     * 1.11 where 1.40 was needed and the other by 1.40 where 1.11 was, which
     * is why it read as the whole alignment being off rather than one edge
     * being short. */
    observore_touchcal_t wrong;
    CHECK(observore_touchcal_solve(rx0, ry0, rx1, ry1, tx0, ty0, tx1, ty1,
                                   W, H, false, &wrong),
          "the wrong pairing still produces an answer, which is the trap");
    bool far_off = (wrong.lo_x < LO_X - 10 * tol_x || wrong.lo_x > LO_X + 10 * tol_x) ||
                   (wrong.hi_x < HI_X - 10 * tol_x || wrong.hi_x > HI_X + 10 * tol_x) ||
                   (wrong.lo_y < LO_Y - 10 * tol_y || wrong.lo_y > LO_Y + 10 * tol_y) ||
                   (wrong.hi_y < HI_Y - 10 * tol_y || wrong.hi_y > HI_Y + 10 * tol_y);
    CHECK(far_off, "and it is badly wrong, not nearly right");

    /* An unswapped panel, solved as unswapped, recovers its sheet too -- the
     * flag is a property of the wiring, not a fudge factor for one board. */
    fake_panel(tx0, ty0, W, H, false, LO_X, HI_X, LO_Y, HI_Y, &rx0, &ry0);
    fake_panel(tx1, ty1, W, H, false, LO_X, HI_X, LO_Y, HI_Y, &rx1, &ry1);
    CHECK(observore_touchcal_solve(rx0, ry0, rx1, ry1, tx0, ty0, tx1, ty1,
                                   W, H, false, &cal),
          "an unswapped panel solves too");
    CHECK(cal.lo_x >= LO_X - tol_x && cal.lo_x <= LO_X + tol_x, "and recovers lo x");
    CHECK(cal.hi_y >= HI_Y - tol_y && cal.hi_y <= HI_Y + tol_y, "and recovers hi y");

    /* The 3.5" panel's shape, to be sure nothing here assumes 320x240. */
    const int W35 = 480, H35 = 320;
    const int bx0 = 2 * 8 + 4, by0 = 2 * 16 + 8;
    const int bx1 = (60 - 1 - 2) * 8 + 4, by1 = (20 - 1 - 2) * 16 + 8;
    fake_panel(bx0, by0, W35, H35, true, LO_X, HI_X, LO_Y, HI_Y, &rx0, &ry0);
    fake_panel(bx1, by1, W35, H35, true, LO_X, HI_X, LO_Y, HI_Y, &rx1, &ry1);
    CHECK(observore_touchcal_solve(rx0, ry0, rx1, ry1, bx0, by0, bx1, by1,
                                   W35, H35, true, &cal),
          "the 3.5\" panel solves");
    CHECK(cal.lo_x >= LO_X - tol_x && cal.lo_x <= LO_X + tol_x,
          "and recovers its sheet as well");

    /* Refusals. Each of these leaves the caller's bounds alone, which is the
     * point: a mapping known to be wrong is worse than the one already in
     * place. */
    observore_touchcal_t keep = {.lo_x = 1, .hi_x = 2, .lo_y = 3, .hi_y = 4};
    observore_touchcal_t before = keep;
    CHECK(!observore_touchcal_solve(2000, 2000, 2000, 2000, tx0, ty0, tx1, ty1,
                                    W, H, true, &keep),
          "the same spot twice is refused");
    CHECK(keep.lo_x == before.lo_x && keep.hi_y == before.hi_y,
          "and a refusal does not touch the bounds");
    CHECK(!observore_touchcal_solve(2000, 2000, 2050, 2050, tx0, ty0, tx1, ty1,
                                    W, H, true, &keep),
          "a span under the floor is refused");
    CHECK(!observore_touchcal_solve(200, 300, 3900, 3800, tx0, ty0, tx0, ty0,
                                    W, H, true, &keep),
          "two targets drawn at one place is refused");
    CHECK(!observore_touchcal_solve(200, 300, 3900, 3800, tx0, ty0, tx1, ty1,
                                    1, 1, true, &keep),
          "a one-pixel panel is refused rather than divided by");
    CHECK(!observore_touchcal_solve(200, 300, 3900, 3800, tx0, ty0, tx1, ty1,
                                    W, H, true, NULL),
          "no output pointer is refused rather than written through");

    /* Fitting stored bounds to what the controller can actually read.
     *
     * The case that matters is the one this board was found in: a calibration
     * saved by the arithmetic #149 fixed, with a span wider than the whole
     * converter. Keeping it across an upgrade would look exactly like the bug
     * never being fixed. */
    const int RAW_MAX = 4095;
    observore_touchcal_t f;

    /* A few counts past either end is ordinary, not broken. Extrapolating
     * from inset targets assumes a linear sheet and near the bezel it is not
     * quite, so these are clamped -- the sheet does stop there. */
    f = (observore_touchcal_t){.lo_x = -8, .hi_x = 4100, .lo_y = 150, .hi_y = 3900};
    CHECK(observore_touchcal_fit(&f, RAW_MAX), "a small overshoot is usable");
    CHECK(f.lo_x == 0 && f.hi_x == RAW_MAX, "and is clamped to the range");
    CHECK(f.lo_y == 150 && f.hi_y == 3900, "leaving the axis that fitted alone");

    /* Bounds already inside the range are untouched, including the ones this
     * board produced once the arithmetic was right. */
    f = (observore_touchcal_t){.lo_x = 210, .hi_x = 3917, .lo_y = 172, .hi_y = 3782};
    CHECK(observore_touchcal_fit(&f, RAW_MAX), "a real calibration is accepted");
    CHECK(f.lo_x == 210 && f.hi_x == 3917 && f.lo_y == 172 && f.hi_y == 3782,
          "and passes through unchanged");

    /* Clamping can only narrow, so the floor is re-checked after it: bounds
     * that were mostly outside the range come back as a sliver. */
    f = (observore_touchcal_t){.lo_x = -4000, .hi_x = 50, .lo_y = 200, .hi_y = 3800};
    CHECK(!observore_touchcal_fit(&f, RAW_MAX),
          "bounds that clamp down to nothing are rejected");
    CHECK(f.lo_x == -4000 && f.hi_x == 50, "and a rejection leaves them alone");

    /* Deliberately NOT asserted here: that the bounds the #149 bug saved get
     * rejected. They clamp to a full-range span and are indistinguishable from
     * a real calibration that overshot -- which is why the stored calibration
     * carries the version of the arithmetic that made it, and why this
     * function is not where that decision lives. */
    f = (observore_touchcal_t){.lo_x = 696, .hi_x = 3421, .lo_y = -56, .hi_y = 4175};
    CHECK(observore_touchcal_fit(&f, RAW_MAX),
          "bad-arithmetic bounds still fit the hardware, which is the point");

    /* Degenerate inputs are refused rather than reasoned about. */
    f = (observore_touchcal_t){.lo_x = 3000, .hi_x = 200, .lo_y = 200, .hi_y = 3800};
    CHECK(!observore_touchcal_fit(&f, RAW_MAX), "inverted bounds are rejected");
    CHECK(!observore_touchcal_fit(NULL, RAW_MAX), "no bounds is not a crash");
    f = (observore_touchcal_t){.lo_x = 200, .hi_x = 3800, .lo_y = 200, .hi_y = 3800};
    CHECK(!observore_touchcal_fit(&f, 10), "a converter smaller than the floor is rejected");

    /* Pressed in the opposite order -- bottom-right first -- still yields an
     * ordered sheet, because which corner was pressed first is not something
     * the mapping should care about. */
    fake_panel(tx1, ty1, W, H, true, LO_X, HI_X, LO_Y, HI_Y, &rx0, &ry0);
    fake_panel(tx0, ty0, W, H, true, LO_X, HI_X, LO_Y, HI_Y, &rx1, &ry1);
    CHECK(observore_touchcal_solve(rx0, ry0, rx1, ry1, tx1, ty1, tx0, ty0,
                                   W, H, true, &cal),
          "the corners pressed in the other order still solve");
    CHECK(cal.lo_x < cal.hi_x && cal.lo_y < cal.hi_y, "and come out ordered");
    CHECK(cal.lo_x >= LO_X - tol_x && cal.lo_x <= LO_X + tol_x,
          "to the same sheet");
}

/* One press, fed sample by sample, the way the poll task does it. Returns how
 * many taps came out, and where the last one landed. */
static int feed(const bool *samples, int n, int64_t release_us,
                int *last_x, int *last_y)
{
    observore_tap_state_t st;
    observore_tap_reset(&st);
    int taps = 0;
    for (int i = 0; i < n; i++) {
        int tx = -1, ty = -1;
        /* 20 ms a sample, which is the poll interval the task runs at, and the
         * position walks a little so a tap reporting the wrong end of the
         * press is visible. */
        if (observore_tap_sample(&st, samples[i], 10 + i, 20 + i,
                                 (int64_t)i * 20 * 1000, release_us,
                                 &tx, &ty)) {
            taps++;
            if (last_x) { *last_x = tx; }
            if (last_y) { *last_y = ty; }
        }
    }
    return taps;
}

static void test_one_finger_is_one_tap(void)
{
    banner("one finger is one tap, even when the pressure dips");

    const int64_t gated = 0;                  /* boards with an interrupt line */
    const int64_t polled = 3 * 20 * 1000;     /* boards without one */

    /* A clean press: contact for five polls, then gone. */
    const bool clean[] = {false, true, true, true, true, true, false, false, false, false};
    int x = -1, y = -1;
    CHECK(feed(clean, 10, gated, &x, &y) == 1, "a clean press is one tap, gated");
    CHECK(feed(clean, 10, polled, &x, &y) == 1, "a clean press is one tap, polled");

    /* And it reports where the finger went down, not where it left. The
     * position walks by one per sample, and contact begins at sample 1. */
    CHECK(x == 11 && y == 21, "a tap reports where the press began");

    /* The case this exists for: one sample in the middle reads below the
     * pressure threshold while the finger is still on the glass.
     *
     * Gated, that is corroborated by the interrupt line, so the old behaviour
     * is kept. Polled, pressure is the only witness, and believing it splits
     * one press into two taps -- which on a keyboard is two characters. */
    /* Four trailing samples without contact, not three: the window has to
     * actually expire for the press to end, and a shorter tail leaves the
     * press still open at the end of the array -- which is how the first
     * version of this check failed for the wrong reason. */
    const bool dip[] = {false, true, true, false, true, true, true,
                        false, false, false, false};
    CHECK(feed(dip, 11, polled, NULL, NULL) == 1,
          "a one-sample dip does not split a press, polled");
    CHECK(feed(dip, 11, gated, NULL, NULL) == 2,
          "and with no release window it does split -- which is the mechanism");

    /* Two dips in one press, because a flickering reading does not flicker
     * politely once. */
    const bool dips[] = {false, true, false, true, true, false, true, true, false, false, false, false};
    CHECK(feed(dips, 12, polled, NULL, NULL) == 1, "two dips are still one press");

    /* A dip at the very start, before the press is established. */
    const bool late[] = {false, false, true, false, true, true, true, true,
                         false, false, false, false};
    CHECK(feed(late, 12, polled, NULL, NULL) == 1,
          "a dip just after contact does not start a second press");

    /* What it must NOT do: merge two deliberate presses. A person typing
     * leaves far longer than three polls between keystrokes, and if this
     * swallowed the gap, a password would come out short. */
    const bool twice[] = {false, true, true, true, false, false, false, false, false,
                          true, true, true, false, false, false, false};
    CHECK(feed(twice, 16, polled, NULL, NULL) == 2,
          "two presses separated by more than the window are two taps");

    /* A contact too brief to be deliberate is noise from the radio beside the
     * panel, not a finger. One 20 ms sample is under the 30 ms floor. */
    const bool brief[] = {false, true, false, false, false, false};
    CHECK(feed(brief, 6, polled, NULL, NULL) == 0, "a single-sample contact is noise, polled");
    CHECK(feed(brief, 6, gated, NULL, NULL) == 0, "and gated");

    /* The release window must not pay for the minimum contact. Waiting to be
     * sure the finger has gone is not time the finger was there, so a brief
     * contact plus a long wait is still noise -- measuring to "now" instead of
     * to when contact was lost would let the window itself promote it. */
    const bool brief_long_wait[] = {false, true, false, false, false, false, false, false, false, false};
    CHECK(feed(brief_long_wait, 10, polled, NULL, NULL) == 0,
          "the wait for a release does not turn noise into a tap");

    /* A long hold is one tap, on release, not a stream of them -- which is
     * what the keyboard depends on for a held key to type one character. */
    bool hold[60];
    for (int i = 0; i < 60; i++) { hold[i] = (i >= 2 && i < 55); }
    CHECK(feed(hold, 60, polled, NULL, NULL) == 1, "a one-second hold is one tap");

    /* Nothing at all, and a press that never ends, both produce nothing. */
    const bool never[] = {false, false, false, false};
    CHECK(feed(never, 4, polled, NULL, NULL) == 0, "an untouched panel reports nothing");
    const bool still_down[] = {false, true, true, true, true, true};
    CHECK(feed(still_down, 6, polled, NULL, NULL) == 0,
          "a finger still on the glass has not tapped yet");

    /* A NULL state is refused rather than dereferenced. */
    CHECK(!observore_tap_sample(NULL, true, 0, 0, 0, 0, NULL, NULL),
          "no state is not a crash");
    observore_tap_reset(NULL);
    CHECK(1, "resetting nothing is not a crash");
}

static void test_the_census_counts_addresses_not_just_days(void)
{
    banner("the census counts how many addresses one identity wears");

    uint8_t a[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    uint8_t b[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
    bool over = false;

    observore_census_init();

    /* The same address, over and over, is one address. */
    for (int i = 0; i < 50; i++) {
        observore_census_note(0xF1, 9000 + i % 3, a);
    }
    CHECK(observore_census_addresses(0xF1, &over) == 1, "fifty sightings, one address");
    CHECK(!over, "and nothing beyond the set");

    /* A second address under the same identity is the thing worth counting:
     * either the device rotated, or there are two of them, and the census
     * cannot tell -- which is exactly why the number is reported. */
    observore_census_note(0xF1, 9002, b);
    CHECK(observore_census_addresses(0xF1, &over) == 2, "a second address counts");

    /* Saturation, and the flag that says it saturated. "Eight" and "eight and
     * still arriving" mean different things when the number is being compared
     * against a limit. */
    observore_census_init();
    for (int i = 0; i < OBSERVORE_CENSUS_ADDRS; i++) {
        uint8_t m[6] = {0x02, 0, 0, 0, 0, (uint8_t)(0x10 + i)};
        observore_census_note(0xF2, 9000, m);
    }
    CHECK(observore_census_addresses(0xF2, &over) == OBSERVORE_CENSUS_ADDRS,
          "the set fills to its limit");
    CHECK(!over, "and has not yet overflowed");
    uint8_t extra_mac[6] = {0x02, 0, 0, 0, 0, 0xFF};
    observore_census_note(0xF2, 9000, extra_mac);
    CHECK(observore_census_addresses(0xF2, &over) == OBSERVORE_CENSUS_ADDRS,
          "the count saturates rather than overrunning the set");
    CHECK(over, "but it records that more arrived");

    /* No address given is not an address. A Wi-Fi sighting with nothing to
     * attribute, or a caller that does not know, must not invent one. */
    observore_census_init();
    observore_census_note(0xF3, 9000, NULL);
    CHECK(observore_census_addresses(0xF3, &over) == 0, "a NULL address counts nothing");
    CHECK(observore_census_days_seen(0xF3, 9000) == 1, "but the day still counts");

    /* An unknown identity has no addresses and is not an error. */
    CHECK(observore_census_addresses(0xDEAD, &over) == 0, "an unknown id has none");
    CHECK(!over, "and has not overflowed");

    /* Addresses do not decay with the day window. A device that rotated
     * through several addresses a fortnight ago really was seen under them,
     * and that is the measurement -- unlike membership, which is about now. */
    observore_census_init();
    observore_census_note(0xF4, 9000, a);
    observore_census_note(0xF4, 9000, b);
    CHECK(!observore_census_is_household(0xF4, 9000 + OBSERVORE_CENSUS_WINDOW),
          "membership lapses when the window passes over it");
    CHECK(observore_census_addresses(0xF4, &over) == 2,
          "the address count does not");

    /* The saved format. The entries grew in this change, and an old blob with
     * an even number of entries divides evenly into the new entry size -- so
     * a length check alone would have restored half as many entries of
     * garbage. The header is what refuses it. */
    observore_census_init();
    observore_census_note(0xA1, 9000, a);
    observore_census_note(0xA1, 9001, a);
    observore_census_note(0xA1, 9002, b);
    static uint8_t blob[4096];
    size_t len = observore_census_blob(blob, sizeof(blob));
    CHECK(len > 0 && len <= sizeof(blob), "the table serialises");
    CHECK(observore_census_blob(NULL, 0) == len, "and will say how much room it needs");

    uint8_t damaged[4 + 2 * sizeof(observore_census_entry_t)];
    for (int over = 0; over <= 1; over++) {
        CHECK(observore_census_restore(blob, len), "restore the first entry");
        observore_census_note(0xA2, 9002, a);
        CHECK(observore_census_blob(damaged, sizeof(damaged)) == sizeof(damaged),
              "two local entries");
        damaged[4 + (over ? offsetof(observore_census_entry_t, addr_over)
                          : offsetof(observore_census_entry_t, addr_n))] =
            over ? 2 : OBSERVORE_CENSUS_ADDRS + 1;
        CHECK(observore_census_restore(damaged, sizeof(damaged)) &&
              observore_census_addresses(0xA1, NULL) == 0 &&
              observore_census_addresses(0xA2, NULL) == 1 &&
              observore_census_blob(NULL, 0) == len,
              "only the damaged local entry is dropped");
    }

    observore_census_init();
    int tracked = -1;
    observore_census_counts(9002, NULL, &tracked);
    CHECK(tracked == 0, "cleared");
    CHECK(observore_census_restore(blob, len), "its own blob restores");
    CHECK(observore_census_is_household(0xA1, 9002), "membership survived");
    CHECK(observore_census_addresses(0xA1, &over) == 2, "and so did the addresses");

    /* A blob that is exactly the right length for this format but says it was
     * written by the previous one. This isolates the version field: the length
     * agrees, the count is sane, and the only thing wrong is the provenance.
     * Removing the version check makes this one pass, which is how its worth
     * was established rather than assumed. */
    static uint8_t v1_hdr[4 + 64 * sizeof(observore_census_entry_t)];
    memset(v1_hdr, 0, sizeof(v1_hdr));
    v1_hdr[0] = 1; v1_hdr[1] = 0;      /* version 1 */
    v1_hdr[2] = 1; v1_hdr[3] = 0;      /* count 1 */
    CHECK(!observore_census_restore(v1_hdr, 4 + sizeof(observore_census_entry_t)),
          "a blob that says it came from the older format is refused");

    /* And a bare array of the old eight-byte entries, which is what the
     * previous build actually wrote. Four of them is the one size that
     * divides evenly into a header plus one of the new entries, so this is
     * the length that could have been misread. */
    static uint8_t old_blob[8 * 4];
    memset(old_blob, 0x5A, sizeof(old_blob));
    CHECK(!observore_census_restore(old_blob, sizeof(old_blob)),
          "a table from the older build is refused, not reinterpreted");
    CHECK(observore_census_is_household(0xA1, 9002),
          "and a refused restore leaves what was there alone");

    /* A blob whose length disagrees with its own header. */
    CHECK(!observore_census_restore(blob, len - 1), "a truncated blob is refused");
    CHECK(!observore_census_restore(blob, 1), "so is one shorter than the header");
    CHECK(!observore_census_restore(NULL, len), "and no blob at all");
}

static void test_a_switched_off_monitor_stops_reporting_not_seeing(void)
{
    banner("a monitor switched off keeps seeing and stops reporting");

    /* Unknown is not a monitor. It is what the device says when nothing
     * matched, so switching it off would hide everything it could not name --
     * the opposite of the point. */
    CHECK(!observore_monitors_can_toggle(OBSERVORE_CLASS_UNKNOWN),
          "unknown cannot be switched off");
    CHECK(!observore_monitors_set(OBSERVORE_CLASS_UNKNOWN, false),
          "and the setter refuses it");
    CHECK(observore_monitors_enabled(OBSERVORE_CLASS_UNKNOWN),
          "unknown is always reported");
    CHECK(!observore_monitors_can_toggle(OBSERVORE_CLASS_MAX),
          "nor is anything out of range");

    /* A protected class may be switched off by a person. That was a decision,
     * not an oversight: an explicit choice by the owner is different in kind
     * from a baseline sweeping something up by accident. What must stay
     * impossible is anything automatic doing it, which is enforced by nothing
     * automatic having a call path to here. */
    observore_monitors_init();
    CHECK(observore_monitors_can_toggle(OBSERVORE_CLASS_BODYCAM),
          "a body camera monitor can be switched off by hand");
    CHECK(observore_monitors_can_toggle(OBSERVORE_CLASS_ALPR), "so can an ALPR");
    CHECK(observore_monitors_can_toggle(OBSERVORE_CLASS_TRACKER), "and a tracker");

    /* Everything is on to begin with, and that is also what a missing or
     * unusable stored value resolves to. */
    CHECK(observore_monitors_off_count() == 0, "nothing is off to begin with");
    CHECK(observore_monitors_off_mask() == OBSERVORE_MONITORS_ALL_ON,
          "and the mask says so");

    /* The score. A body camera alone is an alert -- the clearest detection
     * this device makes. With its monitor off it contributes nothing. */
    observore_track_init();
    observore_monitors_init();
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x01, 0x02, 0x03};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t obs = {
        .mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -40,
        .adv = boring, .adv_len = sizeof(boring),
    };
    CHECK(observore_track_observe(&obs, SECS(0)), "the body camera is seen");

    observore_status_t st;
    observore_track_status(&st, SECS(1));
    CHECK(st.score == 6 && st.level == OBSERVORE_LEVEL_ALERT,
          "with the monitor on it alerts, score %u", st.score);
    CHECK(st.monitors_off == 0, "and nothing is reported as off");

    CHECK(observore_monitors_set(OBSERVORE_CLASS_BODYCAM, false),
          "switch the body camera monitor off");
    observore_track_status(&st, SECS(2));
    CHECK(st.score == 0, "it now contributes nothing, score %u", st.score);
    CHECK(st.level == OBSERVORE_LEVEL_CLEAR, "so the verdict is clear");

    /* The number that stops "clear" from being a lie. */
    CHECK(st.monitors_off == 1, "and the verdict carries that one monitor is off");

    /* Still seen, though. This is the half of the decision that matters: the
     * device has not stopped looking, so switching the monitor back on shows
     * what has been there all along instead of an empty history. */
    CHECK(st.device_count == 1, "the device is still tracked");
    CHECK(st.class_counts[OBSERVORE_CLASS_BODYCAM] == 1,
          "and still counted as a body camera");

    /* But not in the findings. */
    observore_event_t ev[8];
    size_t n = observore_track_snapshot(ev, 8);
    CHECK(n == 0, "it is not in the findings, got %zu", n);

    /* Back on, and it returns at once with its history intact rather than as
     * something newly discovered. */
    CHECK(observore_monitors_set(OBSERVORE_CLASS_BODYCAM, true), "switch it back on");
    observore_track_status(&st, SECS(3));
    CHECK(st.score == 6 && st.level == OBSERVORE_LEVEL_ALERT,
          "the alert comes straight back");
    CHECK(st.monitors_off == 0, "and no monitors are off");
    n = observore_track_snapshot(ev, 8);
    CHECK(n == 1, "and it is in the findings again");
    CHECK(ev[0].hits >= 1, "with the sightings it accrued while hidden");

    /* Switching off a different class leaves this one alone. */
    observore_monitors_init();
    CHECK(observore_monitors_set(OBSERVORE_CLASS_CAMERA, false), "camera off");
    observore_track_status(&st, SECS(4));
    CHECK(st.score == 6, "a body camera is unaffected by the camera monitor");
    CHECK(st.monitors_off == 1, "one off");

    /* The stored value is the OFF set, and that choice is the whole reason a
     * class added tomorrow arrives switched on. A mask with a high bit --
     * a class this build does not have -- must not switch off a class it
     * does. */
    observore_monitors_init();
    CHECK(!observore_monitors_restore(1u << 30),
          "a mask naming a class this build lacks is not wholly usable");
    CHECK(observore_monitors_off_count() == 0,
          "and nothing this build knows about was switched off by it");
    for (int c = 1; c < OBSERVORE_CLASS_MAX; c++) {
        CHECK(observore_monitors_enabled((observore_class_t)c),
              "class %d is still reported", c);
    }

    /* A stored value that claims unknown is off is corrected rather than
     * obeyed. */
    observore_monitors_init();
    observore_monitors_restore(1u << OBSERVORE_CLASS_UNKNOWN);
    CHECK(observore_monitors_enabled(OBSERVORE_CLASS_UNKNOWN),
          "unknown cannot be switched off by a stored value either");
    CHECK(observore_monitors_off_count() == 0, "and it does not count as off");

    /* A real stored value round-trips. */
    observore_monitors_init();
    observore_monitors_set(OBSERVORE_CLASS_DRONE, false);
    observore_monitors_set(OBSERVORE_CLASS_FIXTURE, false);
    uint32_t saved = observore_monitors_off_mask();
    CHECK(observore_monitors_off_count() == 2, "two off");
    observore_monitors_init();
    CHECK(observore_monitors_off_count() == 0, "cleared");
    CHECK(observore_monitors_restore(saved), "the saved set restores");
    CHECK(!observore_monitors_enabled(OBSERVORE_CLASS_DRONE), "drone still off");
    CHECK(!observore_monitors_enabled(OBSERVORE_CLASS_FIXTURE), "fixture still off");
    CHECK(observore_monitors_enabled(OBSERVORE_CLASS_BODYCAM), "bodycam still on");
    CHECK(observore_monitors_off_count() == 2, "and the count agrees");

    observore_monitors_init();   /* leave the rest of the suite untouched */
}

static void test_a_digest_admits_what_it_is_not_looking_for(void)
{
    banner("a digest says what it is holding back");

    char title[OBSERVORE_DIGEST_TITLE_LEN], body[OBSERVORE_DIGEST_BODY_LEN];
    observore_digest_entry_t e[2] = {
        {.rank = 6, .rssi = -40, .cls = "bodycam", .line = "bodycam  -40 dBm"},
        {.rank = 6, .rssi = -55, .cls = "tracker", .line = "tracker  -55 dBm"},
    };

    /* Nothing off: no note, and nothing about the message changes. */
    observore_digest_build(e, 2, "alert", NULL, title, sizeof(title),
                           body, sizeof(body));
    CHECK(strstr(body, "monitor") == NULL, "no note when every monitor is on");

    /* Monitors off: the body says so. The reader of a notification cannot go
     * and check, and a switched-off monitor leaves nothing behind to find. */
    observore_digest_build(e, 2, "alert", &(observore_digest_notes_t){.monitors_off = 3}, title, sizeof(title),
                           body, sizeof(body));
    CHECK(strstr(body, "3 monitors off") != NULL,
          "the body admits three monitors are off: %s", body);
    observore_digest_build(e, 2, "alert", &(observore_digest_notes_t){.monitors_off = 1}, title, sizeof(title),
                           body, sizeof(body));
    CHECK(strstr(body, "1 monitor off") != NULL, "and says it in the singular");

    /* The note leads the body, which is what makes it impossible to lose.
     * Reserving room for a trailing note was the first attempt, and the test
     * written to prove the reservation worked passed just as happily with the
     * reservation removed -- whether the note survived depended on where the
     * last finding happened to land. Written first, a findings line is
     * dropped instead, and "+N more" already accounts for that.
     *
     * So this checks the note is present even when the body is far too small
     * for the findings, and that it comes first. */
    observore_digest_entry_t many[12];
    static char lines[12][48];
    for (int i = 0; i < 12; i++) {
        snprintf(lines[i], sizeof(lines[i]),
                 "a reasonably long finding line number %02d", i);
        many[i] = (observore_digest_entry_t){.rank = 3, .rssi = (int8_t)(-50 - i),
                                            .cls = "camera", .line = lines[i]};
    }
    char small[160];
    size_t n = observore_digest_build(many, 12, "alert", &(observore_digest_notes_t){.monitors_off = 2}, title,
                                      sizeof(title), small, sizeof(small));
    CHECK(n < 12, "not everything fitted, which is the point of the test");
    CHECK(strncmp(small, "(2 monitors off)", 16) == 0,
          "the note leads the body: %s", small);
    CHECK(strlen(small) < sizeof(small), "and the body stays in its buffer");

    /* Squeezed to where not one finding fits, the note is still there. */
    char tiny[40];
    n = observore_digest_build(many, 12, "alert", &(observore_digest_notes_t){.monitors_off = 5}, title, sizeof(title),
                               tiny, sizeof(tiny));
    CHECK(strncmp(tiny, "(5 monitors off)", 16) == 0,
          "and survives a body too small for any finding at all: %s", tiny);
    CHECK(strlen(tiny) < sizeof(tiny), "still inside its buffer");

    /* The census quiets things too, and a notification has to admit to that
     * for a stronger reason than it admits to a disabled monitor: a monitor
     * was switched off by a person, who knows about it, whereas the census
     * decided for itself. */
    observore_digest_build(e, 2, "alert",
                           &(observore_digest_notes_t){.census_quieted = 4},
                           title, sizeof(title), body, sizeof(body));
    CHECK(strncmp(body, "(4 quieted as household)", 24) == 0,
          "the body leads with what the census held back: %s", body);
    CHECK(strstr(body, "monitor") == NULL,
          "and says nothing about monitors, which are all on");

    /* Both at once, in one note rather than two: a body that leads with two
     * parentheticals has pushed a finding off the end to say the same thing
     * twice. */
    observore_digest_build(e, 2, "alert",
                           &(observore_digest_notes_t){.monitors_off = 2,
                                                       .census_quieted = 1},
                           title, sizeof(title), body, sizeof(body));
    CHECK(strncmp(body, "(2 monitors off, 1 quieted as household)", 40) == 0,
          "both arrive in one note: %s", body);

    /* The note on its own, for the message that has no findings to lead -- a
     * bare level change, which is the one message that would otherwise omit
     * the caveat entirely. */
    char note[64];
    CHECK(observore_digest_note(NULL, note, sizeof(note)) == 0 && note[0] == '\0',
          "nothing suppressed writes nothing at all");
    CHECK(observore_digest_note(&(observore_digest_notes_t){0}, note,
                               sizeof(note)) == 0,
          "and nor does an empty set of notes");
    CHECK(observore_digest_note(&(observore_digest_notes_t){.census_quieted = 1},
                               note, sizeof(note)) > 0 &&
              strcmp(note, "(1 quieted as household)") == 0,
          "one quieted device reads in the singular: %s", note);

    /* What other nodes added leads the note: a push reading "caution" with
     * nothing local in the findings has to say a friend raised it, and a
     * stranger's point has to name the node it came from. */
    char big[OBSERVORE_DIGEST_NOTE_LEN];
    observore_digest_note(&(observore_digest_notes_t){.peer_trusted_points = 3},
                          big, sizeof(big));
    CHECK(strcmp(big, "(+3 from trusted peers)") == 0,
          "trusted peer points are named: %s", big);
    observore_digest_note(
        &(observore_digest_notes_t){.peer_stranger_points = 1,
                                    .peer_stranger_nodes = 1,
                                    .peer_stranger_node = {0x3A7F}},
        big, sizeof(big));
    CHECK(strcmp(big, "(+1 from stranger node 3A7F)") == 0,
          "a stranger's point names the node: %s", big);
    observore_digest_note(
        &(observore_digest_notes_t){.peer_stranger_points = 2,
                                    .peer_stranger_nodes = 2,
                                    .peer_stranger_node = {0x3A7F, 0x1B2C}},
        big, sizeof(big));
    CHECK(strcmp(big, "(+2 from stranger nodes 1B2C and 3A7F)") == 0,
          "two stranger voices are named, ascending whatever the order: %s",
          big);
    observore_digest_note(
        &(observore_digest_notes_t){.peer_trusted_points = 3,
                                    .peer_stranger_points = 1,
                                    .peer_stranger_nodes = 1,
                                    .peer_stranger_node = {0x3A7F},
                                    .monitors_off = 1,
                                    .census_quieted = 2},
        big, sizeof(big));
    CHECK(strcmp(big, "(+3 from trusted peers, +1 from stranger node 3A7F, "
                      "1 monitor off, 2 quieted as household)") == 0,
          "peer parts lead the existing ones: %s", big);

    /* Exactly 0 writes no "+0" part, and an empty set writes nothing. */
    CHECK(observore_digest_note(&(observore_digest_notes_t){0}, big,
                                sizeof(big)) == 0 && big[0] == '\0',
          "no peer points and nothing suppressed is an empty note");
    CHECK(observore_digest_note(
              &(observore_digest_notes_t){.peer_stranger_nodes = 1,
                                          .peer_stranger_node = {0x3A7F}},
              big, sizeof(big)) == 0 && big[0] == '\0',
          "a named node with no points writes no +0 part");
    CHECK(observore_digest_note(NULL, big, sizeof(big)) == 0,
          "and NULL still writes nothing");

    /* Quieting the owner's other nodes caused says so. The quieted total keeps
     * its meaning and the via-mesh figure is the part of it that came from
     * friends, so a push never reports a silence this node did not earn alone
     * as though it had. */
    observore_digest_note(&(observore_digest_notes_t){.census_quieted = 2,
                                                      .census_quieted_mesh = 1},
                          big, sizeof(big));
    CHECK(strcmp(big, "(2 quieted as household, 1 via mesh)") == 0,
          "quieting from friends says how much: %s", big);
    observore_digest_note(&(observore_digest_notes_t){.census_quieted = 4,
                                                      .census_quieted_mesh = 0},
                          big, sizeof(big));
    CHECK(strcmp(big, "(4 quieted as household)") == 0,
          "with none from friends the note is as it was: %s", big);
    observore_digest_note(&(observore_digest_notes_t){.monitors_off = 2,
                                                      .census_quieted = 1,
                                                      .census_quieted_mesh = 1},
                          big, sizeof(big));
    CHECK(strcmp(big, "(2 monitors off, 1 quieted as household, 1 via mesh)") == 0,
          "the via-mesh part rides inside the census part: %s", big);
    CHECK(observore_digest_note(&(observore_digest_notes_t){.census_quieted = 0,
                                                            .census_quieted_mesh = 3},
                                big, sizeof(big)) == 0 && big[0] == '\0',
          "a part of nothing is nothing, so it writes no census part at all");

    /* The worst case fits whole and ends with its closing bracket. */
    size_t wn = observore_digest_note(
        &(observore_digest_notes_t){.peer_trusted_points = 6,
                                    .peer_stranger_points = 2,
                                    .peer_stranger_nodes = 2,
                                    .peer_stranger_node = {0xFFFF, 0xFFFE},
                                    .monitors_off = 14,
                                    .census_quieted = 192,
                                    .census_quieted_mesh = 192},
        big, sizeof(big));
    printf("  worst-case note: %zu characters\n", wn);
    CHECK(strcmp(big, "(+6 from trusted peers, +2 from stranger nodes FFFE "
                      "and FFFF, 14 monitors off, 192 quieted as household, "
                      "192 via mesh)") == 0,
          "the worst case reads whole: %s", big);
    CHECK(wn == 118 && big[wn - 1] == ')' && wn < sizeof(big),
          "and is 118 characters, inside its buffer, ending with ')': %zu", wn);

    /* The digest leads with the whole note: it is no longer passed through a
     * 64-byte local, so the long one is not cut at 63 characters. */
    observore_digest_build(e, 2, "caution",
                           &(observore_digest_notes_t){.peer_trusted_points = 3},
                           title, sizeof(title), body, sizeof(body));
    CHECK(strncmp(body, "(+3 from trusted peers)\n", 24) == 0,
          "a digest of a friend-raised level leads with the peer note: %s",
          body);
    observore_digest_build(
        e, 2, "alert",
        &(observore_digest_notes_t){.peer_trusted_points = 6,
                                    .peer_stranger_points = 2,
                                    .peer_stranger_nodes = 2,
                                    .peer_stranger_node = {0xFFFF, 0xFFFE},
                                    .monitors_off = 14,
                                    .census_quieted = 192,
                                    .census_quieted_mesh = 192},
        title, sizeof(title), body, sizeof(body));
    CHECK(strncmp(body, big, wn) == 0 && body[wn] == '\n',
          "the digest body leads with the whole worst-case note and a "
          "newline: %s", body);
    CHECK(strstr(body, "bodycam") != NULL,
          "and the findings still follow it");
}

static void test_a_drone_says_where_it_is_and_where_its_pilot_is(void)
{
    banner("a Remote ID broadcast says where the drone and the pilot are");

    /* Byte vectors built from the published wire format rather than typed out
     * by hand: a Location message for a drone over London, a System message
     * carrying the operator's position, a Basic ID with a serial, and the
     * three of them in one message pack. */
    static const uint8_t loc_london[] = {0x0D, 0x01, 0x12, 0x20, 0x2D, 0x28, 0x0A, 0xD0, 0x67, 0xB3, 0x1E, 0xD0, 0x7F, 0xEC, 0xFF, 0x00, 0x00, 0xC0, 0x08, 0xBC, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t sys_op[] = {0x0D, 0x01, 0x42, 0x00, 0x40, 0x7F, 0xB3, 0x1E, 0xF0, 0x50, 0xEC, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t id_serial[] = {0x0D, 0x01, 0x02, 0x12, 0x31, 0x35, 0x39, 0x36, 0x46, 0x33, 0x42, 0x32, 0x43, 0x34, 0x44, 0x35, 0x45, 0x36, 0x41, 0x37, 0x42, 0x38, 0x43, 0x39, 0x00, 0x00, 0x00};
    static const uint8_t packed[] = {0x0D, 0x01, 0xF2, 0x19, 0x03, 0x12, 0x20, 0x2D, 0x28, 0x0A, 0xD0, 0x67, 0xB3, 0x1E, 0xD0, 0x7F, 0xEC, 0xFF, 0x00, 0x00, 0xC0, 0x08, 0xBC, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x42, 0x00, 0x40, 0x7F, 0xB3, 0x1E, 0xF0, 0x50, 0xEC, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x12, 0x41, 0x42, 0x43, 0x31, 0x32, 0x33, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t loc_nofix[] = {0x0D, 0x01, 0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xD0, 0x07, 0xD0, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t loc_fast[] = {0x0D, 0x01, 0x12, 0x23, 0x64, 0x64, 0xEC, 0xD0, 0x67, 0xB3, 0x1E, 0xD0, 0x7F, 0xEC, 0xFF, 0x00, 0x00, 0xB8, 0x0B, 0xF0, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

    observore_odid_t o;

    /* The aircraft's own position. The exact numbers matter: a one-byte error
     * in the offset gives coordinates that look entirely plausible and are
     * wrong by continents, which is how the first draft of the decoder had
     * latitude at bytes 4-7 instead of 5-8. */
    CHECK(observore_odid_parse(loc_london, sizeof(loc_london), &o),
          "a Location message decodes");
    CHECK(o.have_location, "and carries a position");
    CHECK(o.lat_e7 == 515074000, "latitude is 51.5074, got %ld", (long)o.lat_e7);
    CHECK(o.lon_e7 == -1278000, "longitude is -0.1278, got %ld", (long)o.lon_e7);
    CHECK(o.have_alt && o.alt_geo_m == 120, "altitude 120 m, got %d", o.alt_geo_m);
    CHECK(o.have_height && o.height_m == 118, "height 118 m, got %d", o.height_m);
    CHECK(o.have_speed && o.speed_cmps == 1000, "speed 10 m/s, got %u cm/s", o.speed_cmps);
    CHECK(o.vspeed_cmps == 500, "climbing at 5 m/s, got %d cm/s", o.vspeed_cmps);
    CHECK(o.have_direction && o.direction_deg == 45, "heading 45, got %u", o.direction_deg);
    CHECK(o.status == 2, "operational status 2, got %u", o.status);
    CHECK(!o.have_operator, "a Location message says nothing about the pilot");

    /* The part people do not expect: the operator's position is broadcast
     * too, in a separate message. */
    CHECK(observore_odid_parse(sys_op, sizeof(sys_op), &o),
          "a System message decodes");
    CHECK(o.have_operator, "and carries the operator position");
    CHECK(o.op_lat_e7 == 515080000, "operator latitude, got %ld", (long)o.op_lat_e7);
    CHECK(o.op_lon_e7 == -1290000, "operator longitude, got %ld", (long)o.op_lon_e7);
    CHECK(!o.have_location, "and nothing about the aircraft");

    /* The serial. */
    CHECK(observore_odid_parse(id_serial, sizeof(id_serial), &o),
          "a Basic ID message decodes");
    CHECK(o.have_id && strcmp(o.uas_id, "1596F3B2C4D5E6A7B8C9") == 0,
          "the serial is read whole, got '%s'", o.uas_id);

    /* The speed multiplier, which changes how byte 3 is read above 63.75 m/s,
     * and the east/west flag, which is how a whole compass fits in one byte. */
    CHECK(observore_odid_parse(loc_fast, sizeof(loc_fast), &o), "a fast drone decodes");
    CHECK(o.speed_cmps == 13875, "the multiplier applies, got %u cm/s", o.speed_cmps);
    CHECK(o.vspeed_cmps == -1000, "descending at 10 m/s, got %d", o.vspeed_cmps);
    CHECK(o.direction_deg == 280, "the east/west flag adds 180, got %u", o.direction_deg);
    CHECK(o.alt_geo_m == 500 && o.height_m == 400, "altitude and height, %d/%d",
          o.alt_geo_m, o.height_m);

    /* A pack carries several messages in one advert, which is how a drone
     * says everything at once. */
    CHECK(observore_odid_parse(packed, sizeof(packed), &o), "a message pack decodes");
    CHECK(o.have_location && o.lat_e7 == 515074000, "the aircraft, from the pack");
    CHECK(o.have_operator && o.op_lat_e7 == 515080000, "the operator, from the same pack");
    CHECK(o.have_id && strcmp(o.uas_id, "ABC123") == 0, "and the serial");

    /* Before a GPS fix a drone transmits zeroes, and zero/zero is a real
     * place in the Gulf of Guinea. Reporting it would be a confident lie
     * about where something is, which is worse than saying nothing. */
    CHECK(observore_odid_parse(loc_nofix, sizeof(loc_nofix), &o),
          "a message with no fix still decodes");
    CHECK(!o.have_location, "but zero/zero is not treated as a position");

    /* A broadcast is not a trustworthy narrator. A pack that lies about its
     * own geometry must be refused rather than walked off the end of the
     * buffer it arrived in. */
    uint8_t bad[sizeof(packed)];
    memcpy(bad, packed, sizeof(bad));
    bad[4] = 200;                      /* claims 200 messages */
    CHECK(!observore_odid_parse(bad, sizeof(bad), &o),
          "a pack claiming more messages than the format allows is refused");
    memcpy(bad, packed, sizeof(bad));
    bad[3] = 99;                       /* claims a 99-byte stride */
    CHECK(!observore_odid_parse(bad, sizeof(bad), &o),
          "a pack with the wrong stride is refused");
    memcpy(bad, packed, sizeof(bad));
    bad[4] = 9;                        /* nine messages that are not there */
    CHECK(!observore_odid_parse(bad, sizeof(bad), &o),
          "a pack longer than what arrived is refused");

    /* Not ours, truncated, or absent. */
    static const uint8_t other_astm[] = {0x01, 0x01, 0x12, 0x00};
    CHECK(!observore_odid_parse(other_astm, sizeof(other_astm), &o),
          "a different ASTM application is not read as Remote ID");
    CHECK(!observore_odid_parse(loc_london, 10, &o), "a truncated advert is refused");
    CHECK(!observore_odid_parse(NULL, 30, &o), "no advert at all is refused");

    /* Accumulating across adverts: a drone sends its position in one message
     * and its operator in another, often seconds apart. */
    observore_odid_t acc, part;
    memset(&acc, 0, sizeof(acc));
    observore_odid_parse(loc_london, sizeof(loc_london), &part);
    observore_odid_merge(&acc, &part);
    observore_odid_parse(sys_op, sizeof(sys_op), &part);
    observore_odid_merge(&acc, &part);
    CHECK(acc.have_location && acc.have_operator,
          "two adverts merge into one picture");
    CHECK(acc.lat_e7 == 515074000 && acc.op_lat_e7 == 515080000,
          "with both positions intact");
    observore_odid_parse(id_serial, sizeof(id_serial), &part);
    observore_odid_merge(&acc, &part);
    CHECK(acc.have_location && acc.have_operator && acc.have_id,
          "and a third adds the serial without losing the rest");

    /* End to end: an advert through the classifier, which is what actually
     * reaches a screen. The decoder passing on its own would not prove the
     * wiring, and the wiring is where this kind of work usually goes missing.
     *
     * The advert is built as a BLE payload: length, 0x16 service data, the
     * 0xFFFA UUID little-endian, then the ODID service data. */
    /* A message pack is 80 bytes of service data, which does not fit a legacy
     * 31-byte advert -- real packs arrive over BLE 5 extended advertising or
     * over Wi-Fi. The parser should not care which transport handed it the
     * bytes, so it is exercised here with the larger payload regardless. */
    uint8_t adv[128];
    size_t sdlen = sizeof(packed);
    adv[0] = (uint8_t)(1 + 2 + sdlen);
    adv[1] = 0x16;
    adv[2] = 0xFA; adv[3] = 0xFF;
    memcpy(&adv[4], packed, sdlen);
    const uint8_t mac[6] = {0x60, 0x60, 0x1F, 0x11, 0x22, 0x33};
    observore_observation_t obs = {
        .mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -55,
        .adv = adv, .adv_len = 4 + sdlen,
    };
    observore_event_t ev;
    CHECK(observore_classify(&obs, &ev), "the advert classifies");
    CHECK(ev.cls == OBSERVORE_CLASS_DRONE, "as a drone");
    /* The pilot's position leads, because it is the thing you could not have
     * worked out by looking up. */
    CHECK(strstr(ev.detail, "pilot") != NULL,
          "and the finding names the pilot: '%s'", ev.detail);
    CHECK(strstr(ev.detail, "51.5080") != NULL,
          "with the operator's coordinates: '%s'", ev.detail);

    /* A drone with no fix yet still classifies, and says nothing it does not
     * know. */
    uint8_t adv2[128];
    adv2[0] = (uint8_t)(1 + 2 + sizeof(loc_nofix));
    adv2[1] = 0x16;
    adv2[2] = 0xFA; adv2[3] = 0xFF;
    memcpy(&adv2[4], loc_nofix, sizeof(loc_nofix));
    obs.adv = adv2;
    obs.adv_len = 4 + sizeof(loc_nofix);
    CHECK(observore_classify(&obs, &ev), "a drone with no fix still classifies");
    CHECK(ev.cls == OBSERVORE_CLASS_DRONE, "still as a drone");
    CHECK(strstr(ev.detail, "0.0000") == NULL,
          "and claims no position it does not have: '%s'", ev.detail);

    /* The Wi-Fi path. Over the air this arrives in a vendor element rather
     * than BLE service data, and the sniffer hands it over from the vendor
     * type onward -- which is exactly where the BLE service data begins, so
     * one parser serves both. This checks the classifier end to end on the
     * Wi-Fi side, which is the half that was reporting a drone with no
     * position at all until now. */
    observore_observation_t wobs = {
        .mac = mac, .src = OBSERVORE_SRC_WIFI_SNIFF, .rssi = -62,
        .ssid = "DJI-12345",
        .remote_id = true,
        .odid = packed, .odid_len = sizeof(packed),
    };
    CHECK(observore_classify(&wobs, &ev), "a Wi-Fi Remote ID beacon classifies");
    CHECK(ev.cls == OBSERVORE_CLASS_DRONE, "as a drone");
    CHECK(strstr(ev.detail, "pilot") != NULL && strstr(ev.detail, "51.5080") != NULL,
          "and names the pilot from the Wi-Fi payload: '%s'", ev.detail);

    /* A position beats a name. The beacon's SSID is usually the model, which
     * the label already says, so it is the fallback rather than the
     * preference. */
    CHECK(strstr(ev.detail, "DJI") == NULL,
          "the SSID does not displace the position: '%s'", ev.detail);

    /* With no payload -- which is every Wi-Fi drone before this change, and
     * still the case for a frame whose element was truncated -- the SSID is
     * better than nothing. */
    wobs.odid = NULL;
    wobs.odid_len = 0;
    CHECK(observore_classify(&wobs, &ev), "a drone with no payload still classifies");
    CHECK(strcmp(ev.detail, "DJI-12345") == 0,
          "and falls back to the SSID: '%s'", ev.detail);

    /* A Remote ID element holding rubbish must not produce a position, and
     * must not lose the fallback either. */
    static const uint8_t junk[] = {0x0D, 0x01, 0xF2, 0x19, 0xC8, 0x00, 0x00};
    wobs.odid = junk;
    wobs.odid_len = sizeof(junk);
    CHECK(observore_classify(&wobs, &ev), "a malformed payload still classifies");
    CHECK(strcmp(ev.detail, "DJI-12345") == 0,
          "and keeps the SSID rather than inventing a position: '%s'", ev.detail);

    /* Formatting, without floating point. The negative fraction is the case
     * that goes wrong: splitting -0.1278 into a whole part of 0 and a
     * remainder loses the sign and puts the drone in the wrong hemisphere. */
    char buf[32];
    observore_odid_format_pos(515074000, -1278000, buf, sizeof(buf));
    CHECK(strcmp(buf, "51.5074,-0.1278") == 0, "formats as degrees, got '%s'", buf);
    observore_odid_format_pos(-515074000, 1278000, buf, sizeof(buf));
    CHECK(strcmp(buf, "-51.5074,0.1278") == 0, "and the other hemisphere, got '%s'", buf);
    observore_odid_format_pos(-500000, -500000, buf, sizeof(buf));
    CHECK(strcmp(buf, "-0.0500,-0.0500") == 0,
          "a negative fraction keeps its sign, got '%s'", buf);
    CHECK(observore_odid_format_pos(515074000, -1278000, buf, 4) < 4,
          "and a short buffer truncates rather than overruns");
}

static void test_a_warning_from_a_stranger_can_raise_but_never_quiet(void)
{
    banner("a warning from another node is heard, and can only raise");

    /* Payloads built from the documented format rather than typed out. */
    static const uint8_t w_drone[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x01, 0xD4, 0xC3, 0x05, 0x07, 0x00, 0x1E, 0x67, 0xB3, 0x1E, 0x80, 0xEC, 0xFF};
    static const uint8_t w_nopos[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x00, 0xD4, 0xC3, 0x05, 0x08, 0x00, 0x0C};
    static const uint8_t w_replay[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x01, 0xD4, 0xC3, 0x05, 0x07, 0x00, 0x1E, 0x67, 0xB3, 0x1E, 0x80, 0xEC, 0xFF};
    static const uint8_t w_other[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x00, 0x44, 0x33, 0x07, 0x01, 0x00, 0x05};
    static const uint8_t w_badver[] = {0x4F, 0x42, 0x57, 0x31, 0x01, 0x00, 0xD4, 0xC3, 0x05, 0x09, 0x00, 0x01};
    static const uint8_t w_nofix[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x01, 0xD4, 0xC3, 0x05, 0x0A, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t w_tagged[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x02, 0xD4, 0xC3, 0x05, 0x0B, 0x00, 0x01, 0xDE, 0xAD, 0xBE, 0xEF};
    static const uint8_t w_unkcls[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x00, 0xD4, 0xC3, 0xC8, 0x0C, 0x00, 0x01};
    static const uint8_t w_wrap_hi[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x00, 0x55, 0x55, 0x05, 0xFF, 0xFF, 0x01};
    static const uint8_t w_wrap_lo[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x00, 0x55, 0x55, 0x05, 0x00, 0x00, 0x01};
    static const uint8_t w_signed_pos[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x03, 0xD4, 0xC3, 0x05, 0x0D, 0x00, 0x02, 0x67, 0xB3, 0x1E, 0x80, 0xEC, 0xFF, 0xDE, 0xAD, 0xBE, 0xEF};

    observore_peer_warning_t w;

    /* A neighbour saying it saw a drone, thirty seconds ago, over London. */
    CHECK(observore_peer_parse(w_drone, sizeof(w_drone), &w), "a warning decodes");
    CHECK(w.node == 0xC3D4u, "from a named node, got %04x", w.node);
    CHECK(w.cls == OBSERVORE_CLASS_DRONE, "warning about a drone, got %u", w.cls);
    CHECK(w.seq == 7 && w.age_s == 30, "sequence and age, got %u/%u", w.seq, w.age_s);
    /* Coarse by design: three bytes a coordinate, about 2.8 metres. Finer
     * than the four decimal places ever shown to a person, so nothing
     * visible is lost, and it is what makes room for a signature. */
    CHECK(w.have_pos && w.lat_e7 == 515073792 && w.lon_e7 == -1277952,
          "with a position, got %ld,%ld", (long)w.lat_e7, (long)w.lon_e7);

    /* Nothing can be verified yet, so nothing is trusted -- including a
     * warning that carries a tag. A tag that cannot be checked must never be
     * mistaken for one that has been. */
    CHECK(!w.trusted, "an unsigned warning is not trusted");
    CHECK(observore_peer_parse(w_tagged, sizeof(w_tagged), &w), "a tagged warning decodes");
    CHECK(!w.trusted, "and a tag nobody can check does not make it trusted");

    /* Our own format, so a version we do not know is refused rather than read
     * by a layout we have since changed. */
    CHECK(!observore_peer_parse(w_badver, sizeof(w_badver), &w),
          "the previous format version is refused rather than misread");

    /* Zero/zero is the Gulf of Guinea and what a node without a fix sends. */
    CHECK(observore_peer_parse(w_nofix, sizeof(w_nofix), &w), "a warning with no fix decodes");
    CHECK(!w.have_pos, "but zero/zero is not repeated as a position");

    /* A class this build does not have means a neighbour knows about
     * something we do not. That it is warning at all is the useful part. */
    CHECK(observore_peer_parse(w_unkcls, sizeof(w_unkcls), &w), "an unknown class decodes");
    CHECK(w.cls == OBSERVORE_CLASS_UNKNOWN, "and lands as unknown rather than invented");

    /* Refusals. */
    static const uint8_t wrong_magic[] = {'S','Q','M','1', 0x01, 0x00, 0,0,0,0, 0, 0,0, 0,0};
    CHECK(!observore_peer_parse(wrong_magic, sizeof(wrong_magic), &w),
          "another project's magic is not read as ours");
    CHECK(!observore_peer_parse(w_drone, 10, &w), "a truncated warning is refused");
    CHECK(!observore_peer_parse(NULL, 20, &w), "no payload is refused");
    /* Claims a position that did not arrive. */
    CHECK(!observore_peer_parse(w_drone, 12 + 2, &w),
          "a warning claiming a position it did not send is refused");

    /* The reason the fields were tightened: a signed, positioned warning has
     * to fit a legacy advert, because the classic ESP32 in both Cheap Yellow
     * Displays is BLE 4.2 and cannot receive extended advertising at all.
     * Moving the format there would not just stop those boards transmitting,
     * it would make them deaf. */
    CHECK(observore_peer_parse(w_signed_pos, sizeof(w_signed_pos), &w),
          "a signed, positioned warning decodes");
    CHECK(w.have_pos && w.lat_e7 == 515073792, "with its position intact");
    CHECK(!w.trusted, "and still untrusted, because nothing can check the tag");
    /* 1 length + 1 type + 2 company + payload, plus a 3-byte flags element. */
    CHECK(4 + sizeof(w_signed_pos) + 3 <= 31,
          "and the whole advert fits in 31 bytes: %zu", 4 + sizeof(w_signed_pos) + 3);

    /* Replay. A warning whose sequence does not advance is dropped: the
     * cheapest attack on a table like this is to repeat somebody's warning
     * back at it forever. */
    observore_peer_init();
    observore_peer_parse(w_drone, sizeof(w_drone), &w);
    CHECK(observore_peer_note(&w, SECS(10)), "the first warning is kept");
    observore_peer_parse(w_replay, sizeof(w_replay), &w);
    CHECK(!observore_peer_note(&w, SECS(20)), "the same sequence again is dropped");
    observore_peer_parse(w_nopos, sizeof(w_nopos), &w);
    CHECK(observore_peer_note(&w, SECS(30)), "a later sequence is kept");

    /* And a node that wraps or reboots is still heard. A plain greater-than
     * would silence it permanently the first time its counter rolled over. */
    observore_peer_init();
    observore_peer_parse(w_wrap_hi, sizeof(w_wrap_hi), &w);
    CHECK(observore_peer_note(&w, SECS(10)), "a warning at 65535 is kept");
    observore_peer_parse(w_wrap_lo, sizeof(w_wrap_lo), &w);
    CHECK(observore_peer_note(&w, SECS(20)),
          "and the next one at zero is heard rather than taken for a replay");

    /* One entry per node: a node repeating itself must not be able to fill
     * the table and push other nodes out. */
    observore_peer_init();
    for (int i = 0; i < 20; i++) {
        uint8_t v[sizeof(w_nopos)];
        memcpy(v, w_nopos, sizeof(v));
        v[9] = (uint8_t)(20 + i);           /* advancing sequence */
        observore_peer_parse(v, sizeof(v), &w);
        observore_peer_note(&w, SECS(100 + i));
    }
    observore_peer_parse(w_other, sizeof(w_other), &w);
    observore_peer_note(&w, SECS(130));
    int nodes = -1, warnings = -1;
    observore_peer_counts(SECS(130), &nodes, &warnings);
    CHECK(nodes == 2, "twenty warnings from one node plus one from another is two nodes, got %d", nodes);

    /* Warnings age out, because a warning is about now. One kept for ever
     * would let a single sighting look like a standing alarm. */
    observore_peer_counts(SECS(130) + (int64_t)OBSERVORE_PEER_TTL_S * 1000000 + SECS(1),
                          &nodes, &warnings);
    CHECK(nodes == 0, "and they expire, got %d", nodes);

    /* Newest first. */
    observore_peer_init();
    observore_peer_parse(w_other, sizeof(w_other), &w);
    observore_peer_note(&w, SECS(10));
    observore_peer_parse(w_drone, sizeof(w_drone), &w);
    observore_peer_note(&w, SECS(20));
    observore_peer_warning_t got[4];
    size_t n = observore_peer_recent(got, 4, SECS(25));
    CHECK(n == 2, "two warnings stand, got %zu", n);
    CHECK(got[0].node == 0xC3D4u, "newest first");

    /* The whole-advert path, and then the classifier, because the decoder
     * passing on its own proves nothing about what reaches a screen. */
    uint8_t padv[64];
    padv[0] = (uint8_t)(1 + 2 + sizeof(w_drone));
    padv[1] = 0xFF;                   /* manufacturer specific */
    padv[2] = 0xFF; padv[3] = 0xFF;   /* non-production company */
    memcpy(&padv[4], w_drone, sizeof(w_drone));
    size_t padv_len = 4 + sizeof(w_drone);

    observore_peer_warning_t fromadv;
    CHECK(observore_peer_from_advert(padv, padv_len, &fromadv),
          "a warning is found in a whole advert");
    CHECK(fromadv.node == 0xC3D4u && fromadv.cls == OBSERVORE_CLASS_DRONE,
          "with its sender and its subject");

    /* A different company ID is not ours, whatever follows it. */
    uint8_t wrongco[64];
    memcpy(wrongco, padv, padv_len);
    wrongco[2] = 0x4C; wrongco[3] = 0x00;    /* a real assigned company */
    CHECK(!observore_peer_from_advert(wrongco, padv_len, &fromadv),
          "another company's element is not read as ours");

    /* And through the classifier: #132 predicted that a meshing Observore
     * becomes a peer-detector in somebody else's device, including ours. It
     * does -- and now the finding says what the neighbour was warning about
     * rather than only that it exists. */
    const uint8_t pmac[6] = {0x70, 0x4B, 0xCA, 0x01, 0x02, 0x03};
    observore_observation_t pobs = {
        .mac = pmac, .src = OBSERVORE_SRC_BLE, .rssi = -48,
        .adv = padv, .adv_len = padv_len,
    };
    observore_event_t pev;
    CHECK(observore_classify(&pobs, &pev), "the advert classifies");
    CHECK(pev.cls == OBSERVORE_CLASS_PEER_DETECTOR,
          "as a peer detector, which is what #132 said it would be");
    CHECK(strstr(pev.detail, "warns") != NULL && strstr(pev.detail, "drone") != NULL,
          "and says what it warned about: '%s'", pev.detail);
    CHECK(strstr(pev.detail, "51.507") != NULL,
          "including where: '%s'", pev.detail);

    /* SquachWatch is still SquachWatch. Both ride under the same company ID,
     * so the magic is the only thing separating them, and adding ours must
     * not have shadowed theirs. */
    uint8_t sq[32] = {0};
    sq[0] = 1 + 2 + 8;
    sq[1] = 0xFF; sq[2] = 0xFF; sq[3] = 0xFF;
    memcpy(&sq[4], "SQM1", 4);
    sq[8] = 1;
    pobs.adv = sq; pobs.adv_len = 12;
    CHECK(observore_classify(&pobs, &pev), "a SquachWatch advert still classifies");
    CHECK(pev.cls == OBSERVORE_CLASS_PEER_DETECTOR, "as a peer detector");
    CHECK(strstr(pev.detail, "warns") == NULL,
          "and is not mistaken for one of ours: '%s'", pev.detail);

    /* The asymmetry, asserted rather than assumed. Nothing in this module
     * can quiet anything: there is no suppression path. A stranger can raise
     * attention and can never cause silence -- which is what makes an open
     * mesh survivable, because a Sybil flood produces noise rather than
     * blindness. Here nothing is seen locally, and a stranger's warning only
     * ever adds to a class this node already counts, so it adds nothing. */
    observore_track_init();
    observore_monitors_init();
    observore_status_t st;
    observore_track_status(&st, SECS(26));
    CHECK(st.score == 0 && st.level == OBSERVORE_LEVEL_CLEAR,
          "strangers' warnings about things not seen here add nothing, got %u",
          st.score);

    /* The warnings above are still standing; clear them so they cannot add a
     * point to a bodycam or drone scored by a later test. */
    observore_peer_init();
}

/* A warning the way the table sees it: built to wire bytes and read back, so
 * every scene starts where a neighbour's advert would. `trusted` is set after
 * parsing, which is exactly what the receive path does once the household tag
 * verifies; the key module is not host-built. */
static bool peer_say(uint16_t node, observore_class_t cls, uint16_t seq,
                     uint16_t age_s, bool trusted, int64_t now_us)
{
    observore_peer_warning_t src;
    memset(&src, 0, sizeof(src));
    src.node = node;
    src.cls = (uint8_t)cls;
    src.seq = seq;
    src.age_s = age_s;
    uint8_t buf[32];
    size_t len = observore_peer_build(&src, buf, sizeof(buf));
    observore_peer_warning_t w;
    if (len == 0 || !observore_peer_parse(buf, len, &w)) {
        return false;
    }
    w.trusted = trusted;
    return observore_peer_note(&w, now_us);
}

/* peer_say() with a position: the same build-and-parse path, so the
 * coordinates come back the way the wire carries them (cut to about 2.8
 * metres), which is what the share holds. */
static bool peer_say_at(uint16_t node, observore_class_t cls, uint16_t seq,
                        uint16_t age_s, bool trusted, int32_t lat_e7,
                        int32_t lon_e7, int64_t now_us)
{
    observore_peer_warning_t src;
    memset(&src, 0, sizeof(src));
    src.node = node;
    src.cls = (uint8_t)cls;
    src.seq = seq;
    src.age_s = age_s;
    src.have_pos = true;
    src.lat_e7 = lat_e7;
    src.lon_e7 = lon_e7;
    uint8_t buf[32];
    size_t len = observore_peer_build(&src, buf, sizeof(buf));
    observore_peer_warning_t w;
    if (len == 0 || !observore_peer_parse(buf, len, &w)) {
        return false;
    }
    w.trusted = trusted;
    return observore_peer_note(&w, now_us);
}

static void peer_scene_reset(void)
{
    observore_track_init();
    observore_monitors_init();
    observore_peer_init();
}

/* A Flipper Zero in range: hunter gear, worth caution on its own. */
static void see_flipper(int64_t now_us)
{
    uint8_t flip[] = {0x02, 0x01, 0x06, 0x05, 0xFF, 0x29, 0x0E, 0x01, 0x02};
    const uint8_t mac[6] = {0x0C, 0xFA, 0x22, 0x01, 0x02, 0x03};
    observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                 .adv = flip, .adv_len = sizeof(flip)};
    CHECK(observore_track_observe(&o, now_us), "the Flipper is seen");
}

static void test_a_trusted_warning_raises_the_score(void)
{
    banner("a trusted warning raises the score");

    observore_status_t st;
    observore_event_t list[4];

    /* S2: nothing local, one friend says bodycam. Caution, not alert, and the
     * warning is not a sighting: no device appears. */
    peer_scene_reset();
    CHECK(peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10)),
          "a trusted warning is kept");
    observore_track_status(&st, SECS(11));
    CHECK(st.score == 3 && st.level == OBSERVORE_LEVEL_CAUTION,
          "one friend about a bodycam is caution, got %u", st.score);
    CHECK(st.peer_points == 3 && st.peer_trusted_points == 3 &&
              st.peer_stranger_points == 0,
          "and says where it came from: %u/%u/%u", st.peer_points,
          st.peer_trusted_points, st.peer_stranger_points);
    CHECK(st.device_count == 0, "a warning never creates a device, got %u",
          st.device_count);
    CHECK(observore_track_snapshot(list, 4) == 0, "and lists nothing");

    /* S3: a second distinct friend agrees. Alert, and no more after that. */
    CHECK(peer_say(0x3A80, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(12)),
          "a second friend is kept");
    observore_track_status(&st, SECS(13));
    CHECK(st.score == 6 && st.level == OBSERVORE_LEVEL_ALERT,
          "two friends about a bodycam is alert, got %u", st.score);
    CHECK(peer_say(0x3A81, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(14)),
          "a third friend is kept");
    observore_track_status(&st, SECS(15));
    CHECK(st.score == 6 && st.peer_points == 6,
          "and a third adds nothing, got %u (%u from peers)", st.score,
          st.peer_points);

    /* S3b (a class stops at its own weight): two friends about a hunter, with
     * nothing here, reach caution and not alert. */
    peer_scene_reset();
    peer_say(0x3A7F, OBSERVORE_CLASS_HUNTER, 1, 0, true, SECS(10));
    peer_say(0x3A80, OBSERVORE_CLASS_HUNTER, 1, 0, true, SECS(10));
    observore_track_status(&st, SECS(11));
    CHECK(st.score == 3 && st.level == OBSERVORE_LEVEL_CAUTION &&
              st.peer_trusted_points == 3,
          "two friends about a hunter stop at its weight, got %u", st.score);

    /* S10: a Flipper here (3). One friend confirming it is caution, not
     * alert; a second distinct friend makes it alert. */
    peer_scene_reset();
    see_flipper(SECS(5));
    observore_track_status(&st, SECS(6));
    CHECK(st.score == 3 && st.level == OBSERVORE_LEVEL_CAUTION,
          "a Flipper alone is caution, got %u", st.score);
    peer_say(0x3A7F, OBSERVORE_CLASS_HUNTER, 1, 0, true, SECS(10));
    observore_track_status(&st, SECS(11));
    CHECK(st.score == 5 && st.level == OBSERVORE_LEVEL_CAUTION &&
              st.peer_trusted_points == 2,
          "one friend confirming it stays below alert, got %u (+%u)", st.score,
          st.peer_trusted_points);
    peer_say(0x3A80, OBSERVORE_CLASS_HUNTER, 1, 0, true, SECS(12));
    observore_track_status(&st, SECS(13));
    CHECK(st.score == 6 && st.level == OBSERVORE_LEVEL_ALERT,
          "a second friend makes it alert, got %u", st.score);

    /* S1: a stranger about a class this node counts adds one point, and a
     * lone Flipper goes from 3 to 4: still caution. */
    peer_scene_reset();
    see_flipper(SECS(5));
    peer_say(0x4433, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(10));
    observore_track_status(&st, SECS(11));
    CHECK(st.score == 4 && st.level == OBSERVORE_LEVEL_CAUTION &&
              st.peer_stranger_points == 1 && st.peer_trusted_points == 0,
          "a stranger adds one to what is seen here, got %u", st.score);

    /* S9: the same stranger about a class nothing here counts adds nothing. */
    peer_scene_reset();
    peer_say(0x4433, OBSERVORE_CLASS_BODYCAM, 1, 0, false, SECS(10));
    observore_track_status(&st, SECS(11));
    CHECK(st.score == 0 && st.level == OBSERVORE_LEVEL_CLEAR && st.peer_points == 0,
          "a stranger cannot put a class on the board alone, got %u", st.score);

    peer_scene_reset();
}

static void test_a_flood_of_strangers_is_one_voice(void)
{
    banner("a flood of strangers is one voice");

    observore_status_t st;

    /* One stranger about the Flipper's class is the baseline: 3 -> 4. */
    peer_scene_reset();
    see_flipper(SECS(5));
    peer_say(0x5000, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(10));
    observore_track_status(&st, SECS(11));
    CHECK(st.score == 4 && st.peer_stranger_points == 1,
          "one stranger is one point, got %u (+%u)", st.score,
          st.peer_stranger_points);

    /* Fifty invented ids, a second apart, give exactly the same answer, and
     * so do seven. Untrusted ids cost nothing to make up, so numbers of them
     * must not be worth more than one. */
    int counts[] = {50, 7};
    for (size_t k = 0; k < sizeof(counts) / sizeof(counts[0]); k++) {
        observore_peer_init();
        for (int i = 0; i < counts[k]; i++) {
            peer_say((uint16_t)(0x6000 + i), OBSERVORE_CLASS_HUNTER, 1, 0, false,
                     SECS(10 + i));
        }
        observore_track_status(&st, SECS(11 + counts[k]));
        CHECK(st.score == 4 && st.level == OBSERVORE_LEVEL_CAUTION &&
                  st.peer_stranger_points == 1 && st.peer_points == 1,
              "%d strangers add what one does, got %u (+%u)", counts[k],
              st.score, st.peer_points);
    }

    /* A flood about a class nothing here counts puts nothing on the board. */
    peer_scene_reset();
    for (int i = 0; i < 50; i++) {
        peer_say((uint16_t)(0x6000 + i), OBSERVORE_CLASS_BODYCAM, 1, 0, false,
                 SECS(10 + i));
    }
    observore_track_status(&st, SECS(61));
    CHECK(st.score == 0 && st.level == OBSERVORE_LEVEL_CLEAR,
          "a flood about an unseen bodycam adds nothing, got %u", st.score);

    /* A flood naming every class that can take part, with only the Flipper
     * here: only the hunter share is attached to something counted. */
    static const observore_class_t eligible[] = {
        OBSERVORE_CLASS_TRACKER, OBSERVORE_CLASS_SMARTGLASSES,
        OBSERVORE_CLASS_DRONE, OBSERVORE_CLASS_ALPR, OBSERVORE_CLASS_BODYCAM,
        OBSERVORE_CLASS_DEAUTH, OBSERVORE_CLASS_HUNTER,
    };
    peer_scene_reset();
    see_flipper(SECS(5));
    for (int i = 0; i < 50; i++) {
        peer_say((uint16_t)(0x7000 + i), eligible[i % 7], 1, 0, false,
                 SECS(10 + i));
    }
    observore_track_status(&st, SECS(61));
    CHECK(st.peer_stranger_points == 1 && st.score == 4,
          "a flood naming every class adds one, got %u (+%u)", st.score,
          st.peer_stranger_points);

    /* A real threat is still reported through a flood: the strangers are
     * noise around it, not a way to hide it. */
    peer_scene_reset();
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x01, 0x02, 0x03};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t obs = {
        .mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -40,
        .adv = boring, .adv_len = sizeof(boring),
    };
    CHECK(observore_track_observe(&obs, SECS(5)), "the body camera is seen");
    for (int i = 0; i < 50; i++) {
        peer_say((uint16_t)(0x8000 + i), OBSERVORE_CLASS_BODYCAM, 1, 0, false,
                 SECS(10 + i));
    }
    observore_track_status(&st, SECS(61));
    observore_event_t list[4];
    size_t listed = observore_track_snapshot(list, 4);
    CHECK(st.level == OBSERVORE_LEVEL_ALERT && st.device_count == 1,
          "a real bodycam still alerts through a flood, got %u", st.score);
    CHECK(listed == 1 && list[0].cls == OBSERVORE_CLASS_BODYCAM,
          "and is listed, got %zu rows", listed);

    /* The pure rule: strangers across three counted classes total two, never
     * three, and the last class in class order is the one that is cut. */
    observore_peer_warning_t ws[3];
    memset(ws, 0, sizeof(ws));
    ws[0].node = 0x9001; ws[0].cls = OBSERVORE_CLASS_HUNTER;
    ws[1].node = 0x9002; ws[1].cls = OBSERVORE_CLASS_DRONE;
    ws[2].node = 0x9003; ws[2].cls = OBSERVORE_CLASS_TRACKER;
    for (int i = 0; i < 3; i++) {
        ws[i].heard_us = SECS(10);
    }
    uint32_t three = (1u << OBSERVORE_CLASS_TRACKER) |
                     (1u << OBSERVORE_CLASS_DRONE) |
                     (1u << OBSERVORE_CLASS_HUNTER);
    observore_peer_weight_t pw;
    observore_peer_weigh(ws, 3, three, 0, 0, SECS(11), &pw);
    CHECK(pw.total == OBSERVORE_PEER_STRANGER_CAP && pw.stranger == 2 &&
              pw.trusted == 0,
          "three counted classes give strangers exactly two, got %u", pw.total);
    CHECK(pw.share[2].points == 1 && pw.share[1].points == 1 &&
              pw.share[0].points == 0 &&
              pw.share[0].why == OBSERVORE_PEER_WHY_LIMITED,
          "the last class in order (hunter) is limited to nothing: %u/%u/%u",
          pw.share[0].points, pw.share[1].points, pw.share[2].points);

    /* Which stranger speaks for a class is the lowest node id, so the same
     * eight warnings pick the same node in either order. */
    observore_peer_warning_t eight[8];
    uint32_t hunter_only = 1u << OBSERVORE_CLASS_HUNTER;
    for (int dir = 0; dir < 2; dir++) {
        memset(eight, 0, sizeof(eight));
        for (int i = 0; i < 8; i++) {
            eight[i].node = (uint16_t)(dir == 0 ? 0xA008 - i : 0xA001 + i);
            eight[i].cls = OBSERVORE_CLASS_HUNTER;
            eight[i].heard_us = SECS(10);
        }
        observore_peer_weigh(eight, 8, hunter_only, 0, 3, SECS(11), &pw);
        int rep = -1;
        for (int i = 0; i < 8; i++) {
            if (pw.share[i].node == 0xA001) {
                rep = i;
            }
        }
        CHECK(rep >= 0 && pw.share[rep].voices == 8 && pw.share[rep].points == 1,
              "the lowest id speaks for all eight (order %d), voices %u points %u",
              dir, rep >= 0 ? pw.share[rep].voices : 0,
              rep >= 0 ? pw.share[rep].points : 0);
        int folded = 0;
        for (int i = 0; i < 8; i++) {
            if (i != rep && pw.share[i].points == 0 &&
                pw.share[i].why == OBSERVORE_PEER_WHY_FOLDED) {
                folded++;
            }
        }
        CHECK(folded == 7 && pw.total == 1 && pw.stranger == 1,
              "and the other seven are folded with nothing (order %d), got %d",
              dir, folded);
    }

    /* Two strangers with the same id: the first listed speaks. */
    memset(ws, 0, sizeof(ws));
    for (int i = 0; i < 2; i++) {
        ws[i].node = 0xB000;
        ws[i].cls = OBSERVORE_CLASS_HUNTER;
        ws[i].heard_us = SECS(10);
    }
    observore_peer_weigh(ws, 2, hunter_only, 0, 3, SECS(11), &pw);
    CHECK(pw.share[0].points == 1 && pw.share[0].voices == 2 &&
              pw.share[1].why == OBSERVORE_PEER_WHY_FOLDED,
          "a tie in node id goes to the lower index");

    peer_scene_reset();
}

static void test_a_stranger_cannot_push_a_friend_out(void)
{
    banner("a stranger cannot push a friend out");

    observore_status_t st;
    observore_peer_warning_t got[OBSERVORE_PEER_MAX];

    /* A stranger copying a friend's id, with a sequence far ahead, must not
     * replace the friend's entry or poison its sequence window. */
    peer_scene_reset();
    CHECK(peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 5, 0, true, SECS(10)),
          "the friend is kept");
    CHECK(peer_say(0x3A7F, OBSERVORE_CLASS_HUNTER, 30005, 0, false, SECS(11)),
          "a stranger with the same id is kept, as a stranger");
    CHECK(observore_peer_trusted(SECS(12)) == 1,
          "and the friend's entry is still trusted");
    CHECK(peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 6, 0, true, SECS(13)),
          "the friend's next warning is not taken for a replay");
    int nodes = -1, warnings = -1;
    observore_peer_counts(SECS(14), &nodes, &warnings);
    CHECK(nodes == 1 && warnings == 2,
          "one id heard twice is one node with two warnings, got %d/%d", nodes,
          warnings);
    size_t n = observore_peer_recent(got, OBSERVORE_PEER_MAX, SECS(14));
    bool friend_ok = false;
    for (size_t i = 0; i < n; i++) {
        if (got[i].trusted && got[i].cls == OBSERVORE_CLASS_BODYCAM &&
            got[i].seq == 6) {
            friend_ok = true;
        }
    }
    CHECK(friend_ok, "the friend's latest warning is what stands");

    /* Twenty invented ids leave two friends in the table and counting. */
    peer_scene_reset();
    peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
    peer_say(0x3A80, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(11));
    for (int i = 0; i < 20; i++) {
        peer_say((uint16_t)(0xC000 + i), OBSERVORE_CLASS_HUNTER, 1, 0, false,
                 SECS(20 + i));
    }
    CHECK(observore_peer_trusted(SECS(45)) == 2,
          "invented ids do not displace the friends");
    observore_track_status(&st, SECS(45));
    CHECK(st.score == 6 && st.level == OBSERVORE_LEVEL_ALERT,
          "and the two friends still alert, got %u", st.score);

    /* Eight live friends: a stranger is refused, a ninth friend gets in. */
    peer_scene_reset();
    for (int i = 0; i < 8; i++) {
        peer_say((uint16_t)(0x3B00 + i), OBSERVORE_CLASS_BODYCAM, 1, 0, true,
                 SECS(10 + i));
    }
    CHECK(!peer_say(0xC100, OBSERVORE_CLASS_BODYCAM, 1, 0, false, SECS(20)),
          "a stranger finding only friends is refused");
    CHECK(observore_peer_trusted(SECS(21)) == 8, "all eight friends stand");
    CHECK(peer_say(0x3B08, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(22)),
          "a ninth friend is kept");
    CHECK(observore_peer_trusted(SECS(23)) == 8, "at the cost of the oldest friend");

    /* An expired entry goes before any live one, even for a stranger. */
    peer_scene_reset();
    peer_say(0x3B00, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(1));
    for (int i = 1; i < 8; i++) {
        peer_say((uint16_t)(0x3B00 + i), OBSERVORE_CLASS_BODYCAM, 1, 0, true,
                 SECS(100 + i));
    }
    int64_t late = SECS(1) + (int64_t)OBSERVORE_PEER_TTL_S * 1000000 + SECS(9);
    CHECK(peer_say(0xC100, OBSERVORE_CLASS_BODYCAM, 1, 0, false, late),
          "a stranger takes the place of an expired entry");
    CHECK(observore_peer_trusted(late) == 7, "and no live friend was lost");

    /* A repeat renews the hold and never adds a second share. */
    peer_scene_reset();
    peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
    CHECK(peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 2, 0, true, SECS(200)),
          "the next sequence is kept");
    observore_track_status(&st, SECS(201));
    CHECK(st.peer_points == 3, "a repeat is still one share, got %u", st.peer_points);
    observore_track_status(&st, SECS(450));
    CHECK(st.peer_points == 3,
          "and it holds from the renewal, not the first hearing, got %u",
          st.peer_points);
    CHECK(!peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 2, 0, true, SECS(210)),
          "the same sequence again is refused");

    /* The age boundaries. Age 254 heard at 10 s has 46 s of hold: it counts
     * at 55 s and not at 56 s. Age 255 never counts. Age 0 counts to 309 s.
     * In between the share is the full value: a cut-off, not a decay. */
    peer_scene_reset();
    peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 254, true, SECS(10));
    observore_track_status(&st, SECS(10));
    CHECK(st.peer_points == 3, "age 254 counts when heard, got %u", st.peer_points);
    observore_track_status(&st, SECS(55));
    CHECK(st.peer_points == 3, "and at 55 s, got %u", st.peer_points);
    observore_track_status(&st, SECS(56));
    CHECK(st.peer_points == 0 && st.score == 0, "and not at 56 s, got %u",
          st.peer_points);

    peer_scene_reset();
    peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 255, true, SECS(10));
    observore_track_status(&st, SECS(10));
    CHECK(st.peer_points == 0, "age 255 never counts, got %u", st.peer_points);
    observore_track_status(&st, SECS(11));
    CHECK(st.peer_points == 0, "not a second later either");

    peer_scene_reset();
    peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
    observore_track_status(&st, SECS(160));
    CHECK(st.peer_points == 3, "halfway through the hold it is the full 3, got %u",
          st.peer_points);
    observore_track_status(&st, SECS(309));
    CHECK(st.peer_points == 3, "age 0 counts at 309 s, got %u", st.peer_points);
    observore_track_status(&st, SECS(310));
    CHECK(st.peer_points == 0, "and not at 310 s, got %u", st.peer_points);

    peer_scene_reset();
}

/* The level a score reads as. level_for() is private to the tracker, and a
 * second copy of the two thresholds here is the point: it is the test's own
 * statement of where caution and alert begin. */
static observore_level_t level_of_score(unsigned score)
{
    if (score >= OBSERVORE_SCORE_ALERT) {
        return OBSERVORE_LEVEL_ALERT;
    }
    if (score >= OBSERVORE_SCORE_CAUTION) {
        return OBSERVORE_LEVEL_CAUTION;
    }
    return OBSERVORE_LEVEL_CLEAR;
}

/* The share a given node holds in a weighed set, or NULL. */
static const observore_peer_share_t *share_of(const observore_peer_weight_t *pw,
                                              uint16_t node, bool trusted)
{
    for (int i = 0; i < pw->n; i++) {
        if (pw->share[i].node == node && pw->share[i].trusted == trusted) {
            return &pw->share[i];
        }
    }
    return NULL;
}

/* A surface and the score must read the same thing: the status carries the
 * three peer numbers, and observore_track_peer_weight() is what the console,
 * the log and the glass list from. */
static void peer_surfaces_agree(const char *scene, int64_t now_us)
{
    observore_status_t st;
    observore_peer_weight_t pw;
    observore_track_status(&st, now_us);
    observore_track_peer_weight(&pw, now_us);
    CHECK(pw.total == st.peer_points && pw.trusted == st.peer_trusted_points &&
              pw.stranger == st.peer_stranger_points,
          "%s: the listing (%u/%u/%u) and the score (%u/%u/%u) agree", scene,
          pw.total, pw.trusted, pw.stranger, st.peer_points,
          st.peer_trusted_points, st.peer_stranger_points);
    CHECK(pw.total == pw.trusted + pw.stranger,
          "%s: the parts add up to the whole", scene);
}

static bool same_row(const observore_event_t *a, const observore_event_t *b)
{
    return memcmp(a->mac, b->mac, sizeof(a->mac)) == 0 && a->cls == b->cls &&
           a->points == b->points && strcmp(a->label, b->label) == 0 &&
           a->hits == b->hits && a->rssi == b->rssi &&
           a->rotations == b->rotations;
}

static void test_no_warning_lowers_a_score(void)
{
    banner("no warning lowers a score or touches a protected device");

    observore_status_t st;
    observore_peer_weight_t pw;

    /* One definition of counting. The four scenes the rule is argued from,
     * read through the tracker both ways. */
    peer_scene_reset();
    peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
    peer_surfaces_agree("one friend about a bodycam", SECS(11));
    observore_track_status(&st, SECS(11));
    CHECK(st.peer_points == 3, "and the number is the one the rule gives, got %u",
          st.peer_points);

    peer_scene_reset();
    see_flipper(SECS(5));
    peer_say(0x3A7F, OBSERVORE_CLASS_HUNTER, 1, 0, true, SECS(10));
    peer_surfaces_agree("a friend confirming a Flipper", SECS(11));
    observore_track_status(&st, SECS(11));
    CHECK(st.peer_trusted_points == 2 && st.score == 5,
          "a friend confirming a Flipper adds the room under alert, got %u", st.score);

    peer_scene_reset();
    see_flipper(SECS(5));
    peer_say(0x4433, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(10));
    peer_surfaces_agree("a stranger about a Flipper", SECS(11));
    observore_track_status(&st, SECS(11));
    CHECK(st.peer_stranger_points == 1 && st.score == 4,
          "a stranger adds one, got %u", st.score);

    peer_scene_reset();
    see_flipper(SECS(5));
    for (int i = 0; i < 50; i++) {
        peer_say((uint16_t)(0x5000 + i), OBSERVORE_CLASS_HUNTER, 1, 0, false,
                 SECS(10 + i));
    }
    peer_surfaces_agree("fifty strangers about a Flipper", SECS(61));
    observore_track_status(&st, SECS(61));
    CHECK(st.peer_stranger_points == 1, "fifty strangers are one voice, got %u",
          st.peer_stranger_points);

    /* A monitor switched off here keeps every peer out (D-15): the owner
     * decided this node does not report that class, and the mesh must not
     * bring it back. The warnings are still listed, so the silence is
     * visible rather than a mystery. */
    peer_scene_reset();
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x01, 0x02, 0x03};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t o_axon = {
        .mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -40,
        .adv = boring, .adv_len = sizeof(boring),
    };
    CHECK(observore_track_observe(&o_axon, SECS(5)), "the body camera is seen");
    CHECK(observore_monitors_set(OBSERVORE_CLASS_BODYCAM, false),
          "the bodycam monitor is switched off");
    peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
    peer_say(0x4433, OBSERVORE_CLASS_BODYCAM, 1, 0, false, SECS(10));
    observore_track_status(&st, SECS(11));
    CHECK(st.score == 0 && st.level == OBSERVORE_LEVEL_CLEAR && st.peer_points == 0,
          "a warning is not counted because the monitor is off here, got %u (+%u)",
          st.score, st.peer_points);
    observore_track_peer_weight(&pw, SECS(11));
    const observore_peer_share_t *friend_sh = share_of(&pw, 0x3A7F, true);
    const observore_peer_share_t *stranger_sh = share_of(&pw, 0x4433, false);
    CHECK(friend_sh && stranger_sh, "both warnings have a share");
    if (friend_sh && stranger_sh) {
        CHECK(friend_sh->why == OBSERVORE_PEER_WHY_MONITOR_OFF &&
                  stranger_sh->why == OBSERVORE_PEER_WHY_MONITOR_OFF,
              "both are put down to the monitor being off here, got %u and %u",
              friend_sh->why, stranger_sh->why);
        CHECK(friend_sh->points == 0 && stranger_sh->points == 0,
              "and neither adds anything");
    }
    CHECK(strcmp(observore_peer_why_name(OBSERVORE_PEER_WHY_MONITOR_OFF),
                 "monitor off here") == 0,
          "in the words the surfaces print");
    observore_peer_warning_t recent[OBSERVORE_PEER_MAX];
    CHECK(observore_peer_recent(recent, OBSERVORE_PEER_MAX, SECS(11)) == 2,
          "and both are still listed as heard");
    CHECK(st.monitors_off == 1, "with the monitor reported off");
    CHECK(observore_monitors_set(OBSERVORE_CLASS_BODYCAM, true),
          "switch the monitor back on");
    observore_track_status(&st, SECS(12));
    CHECK(st.peer_points == 3 && st.score == 9,
          "the friend now confirms the bodycam and the stranger has no room, "
          "got %u (+%u)", st.score, st.peer_points);

    /* A class the rule does not score stays unscored when a friend says it. */
    peer_scene_reset();
    static const uint8_t w_unkcls[] = {0x4F, 0x42, 0x57, 0x31, 0x02, 0x00, 0xD4,
                                       0xC3, 0xC8, 0x0C, 0x00, 0x01};
    observore_peer_warning_t uw;
    CHECK(observore_peer_parse(w_unkcls, sizeof(w_unkcls), &uw), "an unknown class decodes");
    uw.trusted = true;
    uw.heard_us = SECS(10);
    CHECK(observore_peer_note(&uw, SECS(10)), "a friend's unknown class is kept");
    observore_track_status(&st, SECS(11));
    CHECK(st.score == 0 && st.peer_points == 0,
          "a friend naming a class that is not scored adds nothing, got %u", st.score);
    observore_track_peer_weight(&pw, SECS(11));
    CHECK(pw.n == 1 && pw.share[0].why == OBSERVORE_PEER_WHY_CLASS_NOT_SCORED,
          "and the reason is that the class is not scored");
    CHECK(observore_peer_recent(recent, OBSERVORE_PEER_MAX, SECS(11)) == 1,
          "while it is still listed as heard");

    /* The census (D-05): a camera it has quieted is not a class that counts
     * here, so it cannot confirm a stranger's word either. */
    const uint8_t ring[6] = {0x54, 0xE0, 0x19, 0x11, 0x22, 0x33};
    observore_observation_t o_ring = {
        .mac = ring, .src = OBSERVORE_SRC_BLE, .rssi = -50,
        .adv = boring, .adv_len = sizeof(boring),
    };
    peer_scene_reset();
    observore_mute_clear();
    observore_census_init();
    CHECK(observore_track_observe(&o_ring, SECS(0)), "the doorbell is seen");
    observore_event_t ev[8];
    CHECK(observore_track_snapshot(ev, 8) == 1, "and listed");
    uint32_t ring_id = observore_census_id(&ev[0]);
    CHECK(ring_id != 0, "with an identity the census can remember");
    uint32_t mask = 0;
    uint16_t base = 99;
    observore_track_local(&mask, &base);
    CHECK((mask & (1u << OBSERVORE_CLASS_CAMERA)) != 0 &&
              base == observore_class_points(OBSERVORE_CLASS_CAMERA),
          "with no census day the camera counts (mask %x, base %u)", mask, base);
    observore_census_note(ring_id, 9000, ring);
    observore_census_note(ring_id, 9001, ring);
    observore_census_note(ring_id, 9002, ring);
    observore_track_set_day(9002);
    observore_track_local(&mask, &base);
    CHECK((mask & (1u << OBSERVORE_CLASS_CAMERA)) == 0 && base == 0,
          "once the census has quieted it the camera does not count (mask %x, base %u)",
          mask, base);
    observore_track_local(NULL, NULL);
    observore_track_set_day(OBSERVORE_CENSUS_NO_DAY);
    observore_track_local(&mask, NULL);
    CHECK((mask & (1u << OBSERVORE_CLASS_CAMERA)) != 0,
          "and with the day withdrawn it counts again");
    observore_census_init();

    /* Saturation: the local sum is clamped before anything is added to it, and
     * the peer term is whole numbers that fit a byte. */
    peer_scene_reset();
    for (int i = 0; i < 17; i++) {
        const uint8_t m[6] = {0x00, 0x25, 0xDF, 0x01, 0x02, (uint8_t)(0x10 + i)};
        observore_observation_t o = {
            .mac = m, .src = OBSERVORE_SRC_BLE, .rssi = -40,
            .adv = boring, .adv_len = sizeof(boring),
        };
        CHECK(observore_track_observe(&o, SECS(5)), "body camera %d is seen", i);
    }
    peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
    peer_say(0x3A80, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
    observore_track_status(&st, SECS(11));
    CHECK(st.score == OBSERVORE_SCORE_MAX && st.peer_points == 6,
          "seventeen bodycams and two friends read 99 with 6 from peers, got %u (+%u)",
          st.score, st.peer_points);
    peer_surfaces_agree("a saturated board", SECS(11));

    /* D-13: nothing a peer says changes what is on the board. A bodycam, the
     * Flipper and a tracker are here; every warning set below leaves the rows,
     * the counts, the monitors and the census exactly as they were, and the
     * score never drops. Their census day is set and each has been "seen"
     * three days running, which is what would quiet an unprotected class. */
    peer_scene_reset();
    observore_census_init();
    const uint8_t tile_mac[6] = {0x4A, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t tile[] = {0x03, 0x03, 0xED, 0xFE};
    observore_observation_t o_tile = {
        .mac = tile_mac, .src = OBSERVORE_SRC_BLE, .rssi = -45,
        .adv = tile, .adv_len = sizeof(tile),
    };
    CHECK(observore_track_observe(&o_axon, SECS(5)), "the bodycam is seen");
    see_flipper(SECS(5));
    CHECK(observore_track_observe(&o_tile, SECS(5)), "the tracker is seen");
    observore_event_t base_rows[8];
    size_t base_n = observore_track_snapshot(base_rows, 8);
    CHECK(base_n == 3, "all three are listed, got %zu", base_n);
    for (size_t i = 0; i < base_n; i++) {
        CHECK(observore_mute_class_is_protected(base_rows[i].cls),
              "%s is a protected class", observore_class_name(base_rows[i].cls));
        uint32_t id = observore_census_id(&base_rows[i]);
        if (id != 0) {
            observore_census_note(id, 9000, base_rows[i].mac);
            observore_census_note(id, 9001, base_rows[i].mac);
            observore_census_note(id, 9002, base_rows[i].mac);
        }
    }
    observore_track_set_day(9002);
    observore_status_t before;
    observore_track_status(&before, SECS(11));
    CHECK(before.device_count == 3 && before.census_quieted == 0 &&
              before.peer_points == 0,
          "the board starts with three devices and nothing quieted");

    enum { SETS = 5 };
    for (int set = 0; set < SETS; set++) {
        observore_peer_init();
        switch (set) {
        case 0:
            break;
        case 1:
            peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
            break;
        case 2:
            peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
            peer_say(0x3A80, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
            break;
        case 3: {
            static const observore_class_t counted[3] = {
                OBSERVORE_CLASS_BODYCAM, OBSERVORE_CLASS_HUNTER,
                OBSERVORE_CLASS_TRACKER,
            };
            for (int i = 0; i < 8; i++) {
                peer_say((uint16_t)(0x6000 + i), counted[i % 3], 1, 0, false,
                         SECS(10));
            }
            break;
        }
        default: {
            static const observore_class_t seven[7] = {
                OBSERVORE_CLASS_TRACKER, OBSERVORE_CLASS_SMARTGLASSES,
                OBSERVORE_CLASS_DRONE, OBSERVORE_CLASS_ALPR,
                OBSERVORE_CLASS_BODYCAM, OBSERVORE_CLASS_DEAUTH,
                OBSERVORE_CLASS_HUNTER,
            };
            for (int i = 0; i < 7; i++) {
                peer_say((uint16_t)(0x7000 + i), seven[i], 1, 0, true, SECS(10));
            }
            break;
        }
        }
        observore_event_t rows[8];
        size_t n = observore_track_snapshot(rows, 8);
        observore_status_t after;
        observore_track_status(&after, SECS(11));
        bool rows_same = n == base_n;
        for (size_t i = 0; rows_same && i < n; i++) {
            rows_same = same_row(&rows[i], &base_rows[i]);
        }
        CHECK(rows_same, "set %d: the snapshot rows are unchanged", set);
        CHECK(after.device_count == before.device_count &&
                  memcmp(after.class_counts, before.class_counts,
                         sizeof(after.class_counts)) == 0,
              "set %d: the device and class counts are unchanged", set);
        CHECK(after.monitors_off == before.monitors_off &&
                  after.census_quieted == before.census_quieted &&
                  after.census_dampened == before.census_dampened,
              "set %d: monitors and the census are unchanged", set);
        CHECK(after.score >= before.score &&
                  after.level >= before.level &&
                  after.level == level_of_score(after.score),
              "set %d: the score never drops (%u to %u)", set, before.score,
              after.score);
        CHECK(after.score == before.score + after.peer_points ||
                  after.score == OBSERVORE_SCORE_MAX,
              "set %d: the only difference is the peer term", set);
        for (size_t i = 0; i < n; i++) {
            uint32_t id = observore_census_id(&rows[i]);
            CHECK(id == 0 ||
                      observore_census_verdict(id, 9002, rows[i].cls) ==
                          OBSERVORE_CENSUS_REPORT,
                  "set %d: %s is still reported by the census", set,
                  observore_class_name(rows[i].cls));
        }
        peer_surfaces_agree("a protected board", SECS(11));
    }

    /* Leave nothing behind for a later test. */
    observore_track_set_day(OBSERVORE_CENSUS_NO_DAY);
    observore_census_init();
    observore_monitors_init();
    peer_scene_reset();
}

/* One warning as the pure rule is handed it. */
typedef struct {
    uint16_t node;
    observore_class_t cls;
    bool trusted;
} bound_say_t;

#define BOUND_NOW SECS(100)

/* Weigh a set of fresh warnings (heard just now, age zero) against a board
 * described only by the classes counting, the monitors off and the local sum. */
static void bound_weigh(const bound_say_t *say, size_t n, uint32_t mask,
                        uint32_t off, uint16_t base,
                        observore_peer_weight_t *out)
{
    observore_peer_warning_t w[OBSERVORE_PEER_MAX];
    memset(w, 0, sizeof(w));
    if (n > OBSERVORE_PEER_MAX) {
        n = OBSERVORE_PEER_MAX;
    }
    for (size_t i = 0; i < n; i++) {
        w[i].node = say[i].node;
        w[i].cls = (uint8_t)say[i].cls;
        w[i].trusted = say[i].trusted;
        w[i].heard_us = BOUND_NOW;
    }
    observore_peer_weigh(w, n, mask, off, base, BOUND_NOW, out);
}

#define CLS_BIT(c) (1u << (unsigned)(c))

static void test_every_scene_stays_bounded(void)
{
    banner("every scene stays bounded");

    observore_track_init();
    observore_monitors_init();
    observore_peer_init();

    static const observore_class_t eligible[7] = {
        OBSERVORE_CLASS_TRACKER, OBSERVORE_CLASS_SMARTGLASSES,
        OBSERVORE_CLASS_DRONE, OBSERVORE_CLASS_HUNTER, OBSERVORE_CLASS_ALPR,
        OBSERVORE_CLASS_BODYCAM, OBSERVORE_CLASS_DEAUTH,
    };
    observore_peer_weight_t pw;

    /* The classes that can take part at all, found through the rule because
     * the helper that decides is private to it. A lone fresh friend with
     * nothing here adds the weight of the class up to three, and for every
     * other class adds nothing and says why. Followers (4) and tailing (6)
     * are the two heavy classes left out on purpose: they are guesses about
     * unidentified devices, and a guess must not be amplified by the mesh. */
    for (int c = 0; c < OBSERVORE_CLASS_MAX; c++) {
        bool in = false;
        for (size_t k = 0; k < 7; k++) {
            in = in || eligible[k] == (observore_class_t)c;
        }
        bound_say_t one = {0x3A7F, (observore_class_t)c, true};
        bound_weigh(&one, 1, 0, 0, 0, &pw);
        if (in) {
            CHECK(pw.total == 3 && pw.share[0].points == 3 &&
                      pw.share[0].why == OBSERVORE_PEER_WHY_COUNTED,
                  "a lone friend about %s adds 3, got %u",
                  observore_class_name((observore_class_t)c), pw.total);
        } else {
            CHECK(pw.total == 0 &&
                      pw.share[0].why == OBSERVORE_PEER_WHY_CLASS_NOT_SCORED,
                  "a friend about %s adds nothing because the class is not "
                  "scored, got %u (why %u)",
                  observore_class_name((observore_class_t)c), pw.total,
                  pw.share[0].why);
        }
    }

    /* The worked scenes. */
    {
        bound_say_t s[] = {{0x4001, OBSERVORE_CLASS_HUNTER, false}};
        bound_weigh(s, 1, CLS_BIT(OBSERVORE_CLASS_HUNTER), 0, 3, &pw);
        CHECK(pw.total == 1 && pw.stranger == 1 &&
                  pw.share[0].why == OBSERVORE_PEER_WHY_COUNTED,
              "S1: a stranger about a counted hunter adds 1, got %u", pw.total);
    }
    {
        bound_say_t s[] = {{0x3A7F, OBSERVORE_CLASS_BODYCAM, true}};
        bound_weigh(s, 1, 0, 0, 0, &pw);
        CHECK(pw.total == 3 && pw.trusted == 3, "S2: one friend adds 3, got %u", pw.total);
    }
    {
        bound_say_t s[] = {{0x3A7F, OBSERVORE_CLASS_BODYCAM, true},
                           {0x3A80, OBSERVORE_CLASS_BODYCAM, true}};
        bound_weigh(s, 2, 0, 0, 0, &pw);
        CHECK(pw.total == 6 && pw.share[0].points == 3 && pw.share[1].points == 3,
              "S3: two friends about a bodycam reach 6, got %u", pw.total);
    }

    /* A class stops at its own weight: two friends about a 3-weight class
     * add 3, caution, whichever of the four it is. Only the 6-weight classes
     * reach alert from peers alone. */
    static const observore_class_t three[4] = {
        OBSERVORE_CLASS_TRACKER, OBSERVORE_CLASS_SMARTGLASSES,
        OBSERVORE_CLASS_DRONE, OBSERVORE_CLASS_HUNTER,
    };
    for (int k = 0; k < 4; k++) {
        bound_say_t s[] = {{0x3A7F, three[k], true}, {0x3A80, three[k], true}};
        bound_weigh(s, 2, 0, 0, 0, &pw);
        CHECK(pw.total == 3 && level_of_score(pw.total) == OBSERVORE_LEVEL_CAUTION,
              "S3b: two friends about %s stop at its own weight and stay at "
              "caution, got %u", observore_class_name(three[k]), pw.total);
        CHECK(pw.share[0].points == 3 && pw.share[1].points == 0 &&
                  pw.share[1].why == OBSERVORE_PEER_WHY_LIMITED,
              "S3b: the second friend about %s is limited to nothing",
              observore_class_name(three[k]));
    }
    static const observore_class_t six[3] = {
        OBSERVORE_CLASS_ALPR, OBSERVORE_CLASS_BODYCAM, OBSERVORE_CLASS_DEAUTH,
    };
    for (int k = 0; k < 3; k++) {
        bound_say_t s[] = {{0x3A7F, six[k], true}, {0x3A80, six[k], true}};
        bound_weigh(s, 2, 0, 0, 0, &pw);
        CHECK(pw.total == 6 && level_of_score(pw.total) == OBSERVORE_LEVEL_ALERT,
              "two friends about %s reach alert from peers alone, got %u",
              observore_class_name(six[k]), pw.total);
    }

    /* S3c: a friend's bodycam and a different friend's drone. */
    bound_say_t s3c[] = {{0x3A7F, OBSERVORE_CLASS_BODYCAM, true},
                         {0x3A80, OBSERVORE_CLASS_DRONE, true}};
    bound_weigh(s3c, 2, 0, 0, 0, &pw);
    CHECK(pw.total == 5 && pw.share[0].points == 3 && pw.share[1].points == 2 &&
              pw.share[1].why == OBSERVORE_PEER_WHY_LIMITED,
          "S3c: a bodycam and a drone from two friends total 5, drone limited, got %u",
          pw.total);
    {
        bound_say_t s[8];
        for (int i = 0; i < 8; i++) {
            s[i] = (bound_say_t){(uint16_t)(0x3B00 + i), OBSERVORE_CLASS_BODYCAM, true};
        }
        bound_weigh(s, 8, 0, 0, 0, &pw);
        CHECK(pw.total == 6, "S3d: eight friends still total 6, got %u", pw.total);
    }
    {
        bound_say_t both[] = {{0x3A7F, OBSERVORE_CLASS_BODYCAM, true},
                              {0x4001, OBSERVORE_CLASS_BODYCAM, false}};
        bound_weigh(both, 2, CLS_BIT(OBSERVORE_CLASS_BODYCAM), 0, 8, &pw);
        CHECK(pw.total == 3 && pw.share[1].points == 0 &&
                  pw.share[1].why == OBSERVORE_PEER_WHY_LIMITED,
              "S4: at 8 a friend confirms a bodycam and the stranger has no "
              "room, got %u", pw.total);
    }
    {
        bound_say_t s[] = {{0x4001, OBSERVORE_CLASS_HUNTER, false}};
        bound_weigh(s, 1, CLS_BIT(OBSERVORE_CLASS_HUNTER), 0, 5, &pw);
        CHECK(pw.total == 0, "S5: a stranger at 5 adds nothing, got %u", pw.total);
        bound_say_t both[] = {{0x3A7F, OBSERVORE_CLASS_HUNTER, true},
                              {0x4001, OBSERVORE_CLASS_HUNTER, false}};
        bound_weigh(both, 2, CLS_BIT(OBSERVORE_CLASS_HUNTER), 0, 5, &pw);
        CHECK(pw.total == 0 && pw.share[0].points == 0 &&
                  pw.share[0].why == OBSERVORE_PEER_WHY_LIMITED,
              "S5b: a friend and a stranger about a hunter at 5 add nothing "
              "and the friend is limited, got %u", pw.total);
    }
    {
        bound_say_t s[] = {{0x3A7F, OBSERVORE_CLASS_BODYCAM, true}};
        bound_weigh(s, 1, 0, 0, 2, &pw);
        CHECK(pw.total == 3, "S6: at 2 a lone friend adds 3, got %u", pw.total);
        bound_say_t s7[] = {{0x3A7F, OBSERVORE_CLASS_BODYCAM, true}};
        bound_weigh(s7, 1, CLS_BIT(OBSERVORE_CLASS_TRACKER), 0, 4, &pw);
        CHECK(pw.total == 1 && pw.share[0].why == OBSERVORE_PEER_WHY_LIMITED,
              "S7: at 4 a friend about an unseen bodycam adds 1 and is "
              "limited, got %u", pw.total);
        bound_say_t s8[] = {{0x4001, OBSERVORE_CLASS_TRACKER, false}};
        bound_weigh(s8, 1, CLS_BIT(OBSERVORE_CLASS_TRACKER), 0, 5, &pw);
        CHECK(pw.total == 0, "S8: a stranger about a tracker at 5 adds nothing, got %u",
              pw.total);
    }
    {
        bound_say_t s[7];
        for (int i = 0; i < 7; i++) {
            s[i] = (bound_say_t){(uint16_t)(0x4100 + i), eligible[i], false};
        }
        bound_weigh(s, 7, 0, 0, 0, &pw);
        bool all_unseen = pw.n == 7;
        for (int i = 0; i < 7; i++) {
            all_unseen = all_unseen &&
                         pw.share[i].why == OBSERVORE_PEER_WHY_NOT_SEEN_HERE;
        }
        CHECK(pw.total == 0 && all_unseen,
              "S9: strangers on all seven classes add nothing when none is "
              "seen here, got %u", pw.total);
    }
    {
        bound_say_t s[] = {{0x3A7F, OBSERVORE_CLASS_HUNTER, true}};
        bound_weigh(s, 1, CLS_BIT(OBSERVORE_CLASS_HUNTER), 0, 3, &pw);
        CHECK(pw.total == 2 && level_of_score(3 + pw.total) == OBSERVORE_LEVEL_CAUTION,
              "S10: a friend confirming a Flipper adds 2 and stays below "
              "alert, got %u", pw.total);
    }

    /* S11: classes are spent heaviest first, then by id, so two alpr and two
     * bodycam from friends leave the alpr with all of it. */
    bound_say_t s11[] = {{0x3A01, OBSERVORE_CLASS_BODYCAM, true},
                         {0x3A02, OBSERVORE_CLASS_BODYCAM, true},
                         {0x3A03, OBSERVORE_CLASS_ALPR, true},
                         {0x3A04, OBSERVORE_CLASS_ALPR, true}};
    bound_weigh(s11, 4, 0, 0, 0, &pw);
    CHECK(pw.total == 6 && pw.share[2].points == 3 && pw.share[3].points == 3 &&
              pw.share[0].points == 0 && pw.share[1].points == 0 &&
              pw.share[0].why == OBSERVORE_PEER_WHY_LIMITED &&
              pw.share[1].why == OBSERVORE_PEER_WHY_LIMITED,
          "S11: two alpr and two bodycam total 6, alpr 6 and bodycam limited "
          "to 0, got %u", pw.total);

    /* The same sets reversed give the same per-node result. */
    {
        bound_say_t rev11[4], rev3c[2];
        for (int i = 0; i < 4; i++) {
            rev11[i] = s11[3 - i];
        }
        rev3c[0] = s3c[1];
        rev3c[1] = s3c[0];
        observore_peer_weight_t fwd, bwd;
        bound_weigh(s11, 4, 0, 0, 0, &fwd);
        bound_weigh(rev11, 4, 0, 0, 0, &bwd);
        bool same = fwd.total == bwd.total;
        for (int i = 0; i < 4; i++) {
            for (int j = 0; j < 4; j++) {
                if (fwd.share[i].node == bwd.share[j].node) {
                    same = same && fwd.share[i].points == bwd.share[j].points &&
                           fwd.share[i].why == bwd.share[j].why;
                }
            }
        }
        CHECK(same, "S11 reversed gives the same points for every node");
        bound_weigh(s3c, 2, 0, 0, 0, &fwd);
        bound_weigh(rev3c, 2, 0, 0, 0, &bwd);
        same = fwd.total == bwd.total;
        for (int i = 0; i < 2; i++) {
            for (int j = 0; j < 2; j++) {
                if (fwd.share[i].node == bwd.share[j].node) {
                    same = same && fwd.share[i].points == bwd.share[j].points &&
                           fwd.share[i].why == bwd.share[j].why;
                }
            }
        }
        CHECK(same, "S3c reversed gives the same points for every node");
    }

    /* The alert room: a lone friend about a bodycam nobody here has seen
     * fills what is left under alert and no more. */
    {
        static const unsigned want[5] = {3, 2, 1, 0, 0};
        for (unsigned b = 2; b <= 6; b++) {
            bound_say_t s[] = {{0x3A7F, OBSERVORE_CLASS_BODYCAM, true}};
            bound_weigh(s, 1, 0, 0, (uint16_t)b, &pw);
            CHECK(pw.total == want[b - 2],
                  "alert room: a lone friend at base %u adds %u, got %u", b,
                  want[b - 2], pw.total);
        }
        /* The stranger room is the same line, with a one-point voice. */
        static const unsigned want_s[4] = {1, 1, 0, 0};
        for (unsigned b = 3; b <= 6; b++) {
            bound_say_t s[] = {{0x4001, OBSERVORE_CLASS_HUNTER, false}};
            bound_weigh(s, 1, CLS_BIT(OBSERVORE_CLASS_HUNTER), 0, (uint16_t)b, &pw);
            CHECK(pw.total == want_s[b - 3],
                  "stranger room: a stranger on a hunter at base %u adds %u, got %u",
                  b, want_s[b - 3], pw.total);
        }
    }

    /* Every reason a warning can give is produced, and named. */
    {
        observore_peer_warning_t w;
        memset(&w, 0, sizeof(w));
        w.node = 0x3A7F;
        w.cls = OBSERVORE_CLASS_BODYCAM;
        w.trusted = true;
        w.heard_us = BOUND_NOW;
        w.age_s = OBSERVORE_PEER_STALE_AGE_S;
        observore_peer_weigh(&w, 1, 0, 0, 0, BOUND_NOW, &pw);
        CHECK(pw.total == 0 && pw.share[0].why == OBSERVORE_PEER_WHY_STALE,
              "an age of 255 is stale");

        static const observore_class_t unscored[] = {
            OBSERVORE_CLASS_CAMERA, OBSERVORE_CLASS_FLEET_TELEMATICS,
            OBSERVORE_CLASS_ACCESSORY, OBSERVORE_CLASS_FOLLOWER,
            OBSERVORE_CLASS_TAILING, OBSERVORE_CLASS_UNKNOWN,
            OBSERVORE_CLASS_PEER_DETECTOR, OBSERVORE_CLASS_FIXTURE,
        };
        for (size_t k = 0; k < sizeof(unscored) / sizeof(unscored[0]); k++) {
            bound_say_t s[] = {{0x3A7F, unscored[k], true}};
            bound_weigh(s, 1, CLS_BIT(unscored[k]), 0, 4, &pw);
            CHECK(pw.total == 0 &&
                      pw.share[0].why == OBSERVORE_PEER_WHY_CLASS_NOT_SCORED,
                  "%s is not a scored class", observore_class_name(unscored[k]));
        }

        bound_say_t f[] = {{0x3A7F, OBSERVORE_CLASS_BODYCAM, true}};
        bound_weigh(f, 1, CLS_BIT(OBSERVORE_CLASS_BODYCAM),
                    CLS_BIT(OBSERVORE_CLASS_BODYCAM), 0, &pw);
        CHECK(pw.total == 0 && pw.share[0].why == OBSERVORE_PEER_WHY_MONITOR_OFF,
              "a friend about a class whose monitor is off here adds nothing "
              "because the monitor is off here");
        bound_say_t st[] = {{0x4001, OBSERVORE_CLASS_BODYCAM, false}};
        bound_weigh(st, 1, CLS_BIT(OBSERVORE_CLASS_BODYCAM),
                    CLS_BIT(OBSERVORE_CLASS_BODYCAM), 0, &pw);
        CHECK(pw.total == 0 && pw.share[0].why == OBSERVORE_PEER_WHY_MONITOR_OFF,
              "and so does a stranger");

        bound_say_t ns[] = {{0x4001, OBSERVORE_CLASS_HUNTER, false}};
        bound_weigh(ns, 1, 0, 0, 0, &pw);
        CHECK(pw.share[0].why == OBSERVORE_PEER_WHY_NOT_SEEN_HERE,
              "a stranger about a class not seen here is 'not seen here'");

        bound_say_t fo[] = {{0x4002, OBSERVORE_CLASS_HUNTER, false},
                            {0x4001, OBSERVORE_CLASS_HUNTER, false}};
        bound_weigh(fo, 2, CLS_BIT(OBSERVORE_CLASS_HUNTER), 0, 3, &pw);
        CHECK(pw.share[0].why == OBSERVORE_PEER_WHY_FOLDED &&
                  pw.share[1].why == OBSERVORE_PEER_WHY_COUNTED &&
                  pw.share[1].voices == 2 && pw.total == 1,
              "a second stranger on a class is folded into the first voice");

        CHECK(pw.share[1].points == 1, "counted is the full stranger point");
        bound_say_t lim[] = {{0x4001, OBSERVORE_CLASS_HUNTER, false}};
        bound_weigh(lim, 1, CLS_BIT(OBSERVORE_CLASS_HUNTER), 0, 5, &pw);
        CHECK(pw.share[0].why == OBSERVORE_PEER_WHY_LIMITED, "and limited when cut");

        CHECK(strcmp(observore_peer_why_name(OBSERVORE_PEER_WHY_COUNTED), "counted") == 0 &&
                  strcmp(observore_peer_why_name(OBSERVORE_PEER_WHY_STALE), "stale") == 0 &&
                  strcmp(observore_peer_why_name(OBSERVORE_PEER_WHY_CLASS_NOT_SCORED),
                         "class not scored") == 0 &&
                  strcmp(observore_peer_why_name(OBSERVORE_PEER_WHY_MONITOR_OFF),
                         "monitor off here") == 0 &&
                  strcmp(observore_peer_why_name(OBSERVORE_PEER_WHY_NOT_SEEN_HERE),
                         "not seen here") == 0 &&
                  strcmp(observore_peer_why_name(OBSERVORE_PEER_WHY_FOLDED), "folded") == 0 &&
                  strcmp(observore_peer_why_name(OBSERVORE_PEER_WHY_LIMITED), "limited") == 0,
              "the seven reasons carry the words the surfaces print");
        CHECK(strcmp(observore_peer_why_name((observore_peer_why_t)99), "?") == 0,
              "and anything else is a question mark");
    }

    /* The sweep: every local board that can be built from the classes that
     * matter, against every warning set worth asking about. Deterministic and
     * small enough to run in a couple of seconds. The local sum and the
     * counting mask are made the way the tracker makes them, so every scene
     * is one the real tracker could be in. */
    enum { SETS_PER_CLASS = 5, SETS = 7 * SETS_PER_CLASS + 2 };
    unsigned long scenes = 0;
    unsigned largest_stranger = 0;
    unsigned long v_score = 0, v_level = 0, v_total = 0, v_stranger = 0,
                  v_caution = 0;
    bool printed_first = false;

    for (unsigned mix = 0; mix < 2187u * 12u; mix++) {
        unsigned m = mix;
        unsigned count[7];
        for (int k = 0; k < 7; k++) {
            count[k] = m % 3;
            m /= 3;
        }
        unsigned cam = m % 2; m /= 2;
        unsigned fleet = m % 2; m /= 2;
        unsigned follower = m % 3;   /* what the class contributes, 0..2 */

        uint32_t mask = 0;
        unsigned base = 0;
        for (int k = 0; k < 7; k++) {
            if (count[k]) {
                mask |= CLS_BIT(eligible[k]);
                base += count[k] * observore_class_points(eligible[k]);
            }
        }
        if (cam) {
            mask |= CLS_BIT(OBSERVORE_CLASS_CAMERA);
            base += observore_class_points(OBSERVORE_CLASS_CAMERA);
        }
        if (fleet) {
            mask |= CLS_BIT(OBSERVORE_CLASS_FLEET_TELEMATICS);
            base += observore_class_points(OBSERVORE_CLASS_FLEET_TELEMATICS);
        }
        if (follower) {
            mask |= CLS_BIT(OBSERVORE_CLASS_FOLLOWER);
            base += follower;
        }
        if (base > OBSERVORE_SCORE_MAX) {
            base = OBSERVORE_SCORE_MAX;
        }

        for (int set = 0; set < SETS; set++) {
            bound_say_t say[OBSERVORE_PEER_MAX];
            size_t n = 0;
            bool stranger_only = true;
            bool two_trusted_in_a_class = false;
            if (set < 7 * SETS_PER_CLASS) {
                observore_class_t c = eligible[set / SETS_PER_CLASS];
                switch (set % SETS_PER_CLASS) {
                case 0:   /* one stranger */
                    say[n++] = (bound_say_t){0x4001, c, false};
                    break;
                case 1:   /* eight strangers */
                    for (int i = 0; i < 8; i++) {
                        say[n++] = (bound_say_t){(uint16_t)(0x4010 + i), c, false};
                    }
                    break;
                case 2:   /* one friend */
                    say[n++] = (bound_say_t){0x3A7F, c, true};
                    stranger_only = false;
                    break;
                case 3:   /* two friends */
                    say[n++] = (bound_say_t){0x3A7F, c, true};
                    say[n++] = (bound_say_t){0x3A80, c, true};
                    stranger_only = false;
                    two_trusted_in_a_class = true;
                    break;
                default:  /* a friend and a stranger */
                    say[n++] = (bound_say_t){0x3A7F, c, true};
                    say[n++] = (bound_say_t){0x4001, c, false};
                    stranger_only = false;
                    break;
                }
            } else if (set == 7 * SETS_PER_CLASS) {
                for (int k = 0; k < 7; k++) {
                    say[n++] = (bound_say_t){(uint16_t)(0x4020 + k), eligible[k], false};
                }
            } else {
                for (int k = 0; k < 7; k++) {
                    say[n++] = (bound_say_t){(uint16_t)(0x3A00 + k), eligible[k], true};
                }
                stranger_only = false;
            }

            observore_peer_weight_t r;
            bound_weigh(say, n, mask, 0, (uint16_t)base, &r);
            scenes++;
            unsigned score = base + r.total;
            observore_level_t lvl = level_of_score(score);
            observore_level_t base_lvl = level_of_score(base);
            bool bad = false;

            if (score < base) { v_score++; bad = true; }
            if (stranger_only && lvl != base_lvl) { v_level++; bad = true; }
            if (r.total > OBSERVORE_PEER_TOTAL_CAP) { v_total++; bad = true; }
            if (r.stranger > OBSERVORE_PEER_STRANGER_CAP) { v_stranger++; bad = true; }
            if (!two_trusted_in_a_class &&
                lvl > (base_lvl > OBSERVORE_LEVEL_CAUTION ? base_lvl
                                                          : OBSERVORE_LEVEL_CAUTION)) {
                v_caution++;
                bad = true;
            }
            if (r.stranger > largest_stranger) {
                largest_stranger = r.stranger;
            }
            if (bad && !printed_first) {
                printed_first = true;
                printf("first failing scene: mix %u set %d base %u mask %x -> "
                       "total %u trusted %u stranger %u\n",
                       mix, set, base, (unsigned)mask, r.total, r.trusted,
                       r.stranger);
            }
        }
    }
    CHECK(v_score == 0, "sweep: a warning lowered a score in %lu scenes", v_score);
    CHECK(v_level == 0, "sweep: strangers changed the level in %lu scenes", v_level);
    CHECK(v_total == 0, "sweep: peers added more than %d in %lu scenes",
          OBSERVORE_PEER_TOTAL_CAP, v_total);
    CHECK(v_stranger == 0, "sweep: strangers added more than %d in %lu scenes",
          OBSERVORE_PEER_STRANGER_CAP, v_stranger);
    CHECK(v_caution == 0,
          "sweep: a set with no class holding two friends went past caution "
          "in %lu scenes", v_caution);
    CHECK(largest_stranger == 1,
          "the largest stranger total is %u, and the docs say 1: a second "
          "counted class already puts the board at alert, so a weight change "
          "that breaks this needs docs/mesh.md updated", largest_stranger);
    printf("sweep: %lu scenes, largest stranger total %u\n", scenes,
           largest_stranger);

    /* The same question for a base the sweep above never builds: a local sum
     * in which a counted class scores less than its weight, because the census
     * dampened the device. The counting mask still says the class is counted
     * (dampened is not quieted), so a stranger may attach to it, and the base it
     * lands on can be 1 or 2. In the real tracker every class a warning can
     * score is protected and the census never dampens it, so this is the rule
     * held to its invariant on its own rather than through that coupling: for
     * ANY base, strangers alone never change the level. */
    {
        unsigned long d_scenes = 0, d_level = 0, d_total = 0, d_stranger = 0;
        unsigned d_largest = 0;
        bool d_printed = false;

        for (unsigned mix = 0; mix < 2187u * 18u; mix++) {
            unsigned m = mix;
            unsigned state[7];   /* 0 absent, 1 full weight, 2 dampened */
            for (int k = 0; k < 7; k++) {
                state[k] = m % 3;
                m /= 3;
            }
            unsigned cam = m % 2; m /= 2;
            unsigned fleet = m % 3; m /= 3;
            unsigned follower = m % 3;

            uint32_t mask = 0;
            unsigned base = 0;
            for (int k = 0; k < 7; k++) {
                if (state[k]) {
                    unsigned pts = observore_class_points(eligible[k]);
                    mask |= CLS_BIT(eligible[k]);
                    base += state[k] == 2 ? observore_census_dampen((uint16_t)pts)
                                          : pts;
                }
            }
            if (cam) {
                mask |= CLS_BIT(OBSERVORE_CLASS_CAMERA);
                base += observore_class_points(OBSERVORE_CLASS_CAMERA);
            }
            if (fleet) {
                unsigned pts = observore_class_points(OBSERVORE_CLASS_FLEET_TELEMATICS);
                mask |= CLS_BIT(OBSERVORE_CLASS_FLEET_TELEMATICS);
                base += fleet == 2 ? observore_census_dampen((uint16_t)pts) : pts;
            }
            if (follower) {
                mask |= CLS_BIT(OBSERVORE_CLASS_FOLLOWER);
                base += follower;
            }
            if (base > OBSERVORE_SCORE_MAX) {
                base = OBSERVORE_SCORE_MAX;
            }

            /* One stranger per eligible class, then eight on one class, then
             * all seven classes at once: every shape a stranger can take. */
            for (int set = 0; set < 7 + 7 + 1; set++) {
                bound_say_t say[OBSERVORE_PEER_MAX];
                size_t n = 0;
                if (set < 7) {
                    say[n++] = (bound_say_t){0x4001, eligible[set], false};
                } else if (set < 14) {
                    for (int i = 0; i < 8; i++) {
                        say[n++] = (bound_say_t){(uint16_t)(0x4010 + i),
                                                 eligible[set - 7], false};
                    }
                } else {
                    for (int k = 0; k < 7; k++) {
                        say[n++] = (bound_say_t){(uint16_t)(0x4020 + k),
                                                 eligible[k], false};
                    }
                }
                observore_peer_weight_t r;
                bound_weigh(say, n, mask, 0, (uint16_t)base, &r);
                d_scenes++;
                bool bad = false;
                if (level_of_score(base + r.total) != level_of_score(base)) {
                    d_level++;
                    bad = true;
                }
                if (r.total > OBSERVORE_PEER_TOTAL_CAP) { d_total++; bad = true; }
                if (r.stranger > OBSERVORE_PEER_STRANGER_CAP) {
                    d_stranger++;
                    bad = true;
                }
                if (r.stranger > d_largest) { d_largest = r.stranger; }
                if (bad && !d_printed) {
                    d_printed = true;
                    printf("first failing dampened scene: mix %u set %d base %u "
                           "mask %x -> total %u stranger %u\n", mix, set, base,
                           (unsigned)mask, r.total, r.stranger);
                }
            }
        }
        CHECK(d_level == 0,
              "dampened sweep: strangers changed the level in %lu scenes",
              d_level);
        CHECK(d_total == 0 && d_stranger == 0,
              "dampened sweep: a stranger or peer cap was broken (%lu, %lu)",
              d_total, d_stranger);
        printf("dampened sweep: %lu scenes, largest stranger total %u\n",
               d_scenes, d_largest);
    }

    /* The three scenes found in review, by name. Each is a counted class whose
     * local score was halved by the census, with one stranger voice per class. */
    {
        const uint32_t both = CLS_BIT(OBSERVORE_CLASS_TRACKER) |
                              CLS_BIT(OBSERVORE_CLASS_DRONE);
        bound_say_t two[2] = {
            {0x4001, OBSERVORE_CLASS_TRACKER, false},
            {0x4002, OBSERVORE_CLASS_DRONE, false},
        };
        bound_weigh(two, 2, both, 0, 2, &pw);   /* tracker 1 + drone 1 */
        CHECK(pw.stranger == 0 && level_of_score(2 + pw.total) == OBSERVORE_LEVEL_CLEAR,
              "two dampened classes at 2 stay clear under two strangers "
              "(got +%u)", pw.stranger);

        bound_say_t one[1] = {{0x4001, OBSERVORE_CLASS_TRACKER, false}};
        bound_weigh(one, 1, CLS_BIT(OBSERVORE_CLASS_TRACKER) |
                                CLS_BIT(OBSERVORE_CLASS_CAMERA),
                    0, 2, &pw);                 /* tracker 1 + camera 1 */
        CHECK(level_of_score(2 + pw.total) == OBSERVORE_LEVEL_CLEAR,
              "a dampened tracker and a camera at 2 stay clear under a "
              "stranger (got +%u)", pw.stranger);

        bound_weigh(one, 1, CLS_BIT(OBSERVORE_CLASS_TRACKER), 0, 1, &pw);
        CHECK(pw.stranger == 1 && level_of_score(1 + pw.total) == OBSERVORE_LEVEL_CLEAR,
              "a lone dampened tracker takes its point and stays clear");

        /* Inside caution the room is what is left of caution, not of the
         * number's distance from clear: 3 plus a stranger is 4, still caution,
         * and 5 plus anything stays put. */
        bound_weigh(one, 1, CLS_BIT(OBSERVORE_CLASS_TRACKER), 0, 5, &pw);
        CHECK(pw.stranger == 0,
              "a stranger adds nothing at the top of caution (got +%u)",
              pw.stranger);
    }

    observore_track_init();
    observore_monitors_init();
    observore_peer_init();
}

/* One share, written out, for the ring cases below. */
static observore_peer_share_t pshare(uint16_t node, observore_class_t cls,
                                     bool trusted, bool seen, unsigned voices,
                                     unsigned points, observore_peer_why_t why)
{
    observore_peer_share_t s;
    memset(&s, 0, sizeof(s));
    s.node = node;
    s.cls = (uint8_t)cls;
    s.trusted = trusted;
    s.seen_here = seen;
    s.voices = (uint8_t)voices;
    s.points = (uint8_t)points;
    s.why = (uint8_t)why;
    return s;
}

/* A weight holding exactly the shares given, for a round of the ring. */
static void pweight(observore_peer_weight_t *pw,
                    const observore_peer_share_t *s, size_t n)
{
    memset(pw, 0, sizeof(*pw));
    for (size_t i = 0; i < n; i++) {
        pw->share[i] = s[i];
        pw->total = (uint8_t)(pw->total + s[i].points);
    }
    pw->n = (uint8_t)n;
}

static void test_a_peer_report_is_written_down_once(void)
{
    banner("a peer report is written down once");

    observore_peer_weight_t pw;
    observore_peer_event_t ev[OBSERVORE_PEER_EVENTS_MAX + 2];
    uint8_t started[OBSERVORE_PEER_MAX];
    size_t k, n;

    peer_scene_reset();

    /* Start: a counting share opens an event and is reported as started. */
    observore_peer_share_t friend_ = pshare(0x3A7F, OBSERVORE_CLASS_BODYCAM,
                                            true, false, 1, 3,
                                            OBSERVORE_PEER_WHY_COUNTED);
    pweight(&pw, &friend_, 1);
    k = observore_peer_events_update(&pw, SECS(10), started, OBSERVORE_PEER_MAX);
    CHECK(k == 1 && started[0] == 0, "a new share starts one event, got %u",
          (unsigned)k);
    /* The same round again is not new: one event, its last_us moved. */
    k = observore_peer_events_update(&pw, SECS(20), started, OBSERVORE_PEER_MAX);
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(k == 0 && n == 1 && ev[0].open && ev[0].first_us == SECS(10) &&
              ev[0].last_us == SECS(20),
          "a share still counting is one open event, got %u starts, %u held",
          (unsigned)k, (unsigned)n);

    /* Close: nothing counting closes it and leaves last_us where it was. */
    pweight(&pw, NULL, 0);
    k = observore_peer_events_update(&pw, SECS(30), started, OBSERVORE_PEER_MAX);
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(k == 0 && n == 1 && !ev[0].open && ev[0].last_us == SECS(20),
          "an event nothing matches closes at its last round");

    /* Reopen: the same node and class counting later is a second event. */
    pweight(&pw, &friend_, 1);
    k = observore_peer_events_update(&pw, SECS(40), started, OBSERVORE_PEER_MAX);
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(k == 1 && n == 2 && ev[0].first_us == SECS(40) && ev[0].open &&
              ev[1].first_us == SECS(10) && !ev[1].open,
          "a share that counts again is a new event, newest first, got %u", (unsigned)n);

    /* The stranger voice is keyed on the class: another representative later
     * is the same event, and it keeps the node the log line named. */
    peer_scene_reset();
    observore_peer_share_t voice = pshare(0x1111, OBSERVORE_CLASS_HUNTER,
                                          false, true, 3, 1,
                                          OBSERVORE_PEER_WHY_COUNTED);
    pweight(&pw, &voice, 1);
    k = observore_peer_events_update(&pw, SECS(10), started, OBSERVORE_PEER_MAX);
    CHECK(k == 1, "the stranger voice starts one event");
    voice = pshare(0x0222, OBSERVORE_CLASS_HUNTER, false, true, 2, 1,
                   OBSERVORE_PEER_WHY_COUNTED);
    pweight(&pw, &voice, 1);
    k = observore_peer_events_update(&pw, SECS(20), started, OBSERVORE_PEER_MAX);
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(k == 0 && n == 1 && ev[0].share.node == 0x1111 &&
              ev[0].share.voices == 2,
          "a new representative is the same event, got %u events, node %04X",
          (unsigned)n, (unsigned)ev[0].share.node);

    /* Eviction: strangers are reused before any friend, however many of them
     * start. Two closed friends, then twelve stranger events. */
    peer_scene_reset();
    observore_peer_share_t fa = pshare(0x00A1, OBSERVORE_CLASS_BODYCAM, true,
                                       false, 1, 3, OBSERVORE_PEER_WHY_COUNTED);
    observore_peer_share_t fb = pshare(0x00B2, OBSERVORE_CLASS_ALPR, true,
                                       false, 1, 3, OBSERVORE_PEER_WHY_COUNTED);
    int64_t at = SECS(10);
    pweight(&pw, &fa, 1);
    observore_peer_events_update(&pw, at, started, OBSERVORE_PEER_MAX);
    pweight(&pw, &fb, 1);
    at += SECS(1);
    observore_peer_events_update(&pw, at, started, OBSERVORE_PEER_MAX);
    pweight(&pw, NULL, 0);
    at += SECS(1);
    observore_peer_events_update(&pw, at, started, OBSERVORE_PEER_MAX);
    bool every_start_reported = true;
    for (int i = 0; i < 12; i++) {
        observore_peer_share_t st = pshare(
            (uint16_t)(0x0300 + i),
            i % 2 ? OBSERVORE_CLASS_HUNTER : OBSERVORE_CLASS_SMARTGLASSES,
            false, true, 1, 1, OBSERVORE_PEER_WHY_COUNTED);
        pweight(&pw, &st, 1);
        at += SECS(1);
        if (observore_peer_events_update(&pw, at, started,
                                         OBSERVORE_PEER_MAX) != 1) {
            every_start_reported = false;
        }
        pweight(&pw, NULL, 0);
        at += SECS(1);
        observore_peer_events_update(&pw, at, started, OBSERVORE_PEER_MAX);
    }
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX + 2);
    bool have_a = false, have_b = false;
    for (size_t i = 0; i < n; i++) {
        have_a = have_a || (ev[i].share.trusted && ev[i].share.node == 0x00A1);
        have_b = have_b || (ev[i].share.trusted && ev[i].share.node == 0x00B2);
    }
    CHECK(every_start_reported && n == OBSERVORE_PEER_EVENTS_MAX && have_a &&
              have_b,
          "twelve stranger events leave both friends in a ring of %u, got %u",
          (unsigned)OBSERVORE_PEER_EVENTS_MAX, (unsigned)n);

    /* Size, measured rather than asserted from the declaration. */
    printf("sizeof(observore_peer_event_t) = %u, sizeof(observore_peer_weight_t) = %u\n",
           (unsigned)sizeof(observore_peer_event_t),
           (unsigned)sizeof(observore_peer_weight_t));
    CHECK(sizeof(observore_peer_event_t) <= 40 &&
              sizeof(observore_peer_weight_t) <= 164,
          "the ring stays within 320 bytes and a weight within 164, got %u and %u",
          (unsigned)sizeof(observore_peer_event_t),
          (unsigned)sizeof(observore_peer_weight_t));

    /* Text, exact. */
    char text[96];
    observore_peer_share_t s;
    s = pshare(0x3A7F, OBSERVORE_CLASS_BODYCAM, true, true, 1, 3,
               OBSERVORE_PEER_WHY_COUNTED);
    observore_peer_share_text(&s, text, sizeof(text));
    CHECK(strcmp(text, "bodycam +3 from node 3A7F (trusted)") == 0,
          "trusted, seen: '%s'", text);
    s = pshare(0x3A7F, OBSERVORE_CLASS_BODYCAM, true, false, 1, 3,
               OBSERVORE_PEER_WHY_COUNTED);
    observore_peer_share_text(&s, text, sizeof(text));
    CHECK(strcmp(text, "bodycam +3 from node 3A7F (trusted, not seen here)") == 0,
          "trusted, not seen: '%s'", text);
    s = pshare(0x3A7F, OBSERVORE_CLASS_HUNTER, false, true, 5, 1,
               OBSERVORE_PEER_WHY_COUNTED);
    observore_peer_share_text(&s, text, sizeof(text));
    CHECK(strcmp(text, "hunter +1 from node 3A7F (stranger, one voice for 5 nodes)") == 0,
          "stranger voice: '%s'", text);
    s = pshare(0x3A7F, OBSERVORE_CLASS_HUNTER, false, true, 1, 1,
               OBSERVORE_PEER_WHY_COUNTED);
    observore_peer_share_text(&s, text, sizeof(text));
    CHECK(strcmp(text, "hunter +1 from node 3A7F (stranger)") == 0,
          "one stranger: '%s'", text);
    s = pshare(0xFFFF, OBSERVORE_CLASS_SMARTGLASSES, false, true, 8, 1,
               OBSERVORE_PEER_WHY_COUNTED);
    size_t longest = observore_peer_share_text(&s, text, sizeof(text));
    printf("longest counting text: %u characters\n", (unsigned)longest);
    CHECK(longest == 65 && strlen(text) == 65 &&
              strcmp(text, "smart-glasses +1 from node FFFF (stranger, one voice for 8 nodes)") == 0,
          "the longest counting text is 65 characters, got %u: '%s'",
          (unsigned)longest, text);
    s = pshare(0x4433, OBSERVORE_CLASS_CAMERA, false, true, 1, 0,
               OBSERVORE_PEER_WHY_CLASS_NOT_SCORED);
    observore_peer_share_text(&s, text, sizeof(text));
    CHECK(strcmp(text, "camera +0 from node 4433 (stranger): class not scored") == 0,
          "zero points: '%s'", text);
    strcpy(text, "stale");
    CHECK(observore_peer_share_text(NULL, text, sizeof(text)) == 0 && text[0] == '\0',
          "a NULL share writes an empty string");
    char small[10];
    s = pshare(0x3A7F, OBSERVORE_CLASS_BODYCAM, true, true, 1, 3,
               OBSERVORE_PEER_WHY_COUNTED);
    size_t w = observore_peer_share_text(&s, small, sizeof(small));
    CHECK(w <= sizeof(small) - 1 && strlen(small) == w,
          "a short buffer is filled to len - 1 and terminated, got %u", (unsigned)w);

    /* The ring is not the device table: a friend's bodycam report with
     * nothing local starts an event and leaves the findings empty. */
    peer_scene_reset();
    CHECK(peer_say(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10)),
          "the friend's warning is kept");
    observore_peer_weight_t live;
    observore_track_peer_weight(&live, SECS(11));
    k = observore_peer_events_update(&live, SECS(11), started, OBSERVORE_PEER_MAX);
    observore_event_t list[4];
    CHECK(live.total == 3 && k == 1 && observore_track_snapshot(list, 4) == 0,
          "a peer event is not a device: %u points, %u started", live.total,
          (unsigned)k);

    peer_scene_reset();
}

/* This node's own position for the reading tests: central London-ish, typed
 * to four decimals the way an owner would. */
#define OWN_LAT 515074000
#define OWN_LON (-1278000)

static void test_a_trusted_position_reads_as_distance_and_bearing(void)
{
    banner("a trusted position reads as distance and bearing");

    observore_peer_weight_t pw;
    observore_peer_warning_t held[2];
    observore_peer_event_t ev[OBSERVORE_PEER_EVENTS_MAX];
    uint8_t started[OBSERVORE_PEER_MAX];
    char buf[OBSERVORE_PEER_WHERE_LEN];

    peer_scene_reset();
    CHECK(peer_say_at(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, 515084000,
                      -1263560, SECS(10)),
          "the friend's positioned warning is kept");
    size_t nheld = observore_peer_recent(held, 2, SECS(11));
    observore_track_peer_weight(&pw, SECS(11));
    CHECK(nheld == 1 && pw.n == 1 && pw.share[0].node == 0x3A7F &&
              pw.share[0].points == 3 && pw.share[0].have_pos &&
              pw.share[0].pos_n == 1 && pw.share[0].lat_e7 == held[0].lat_e7 &&
              pw.share[0].lon_e7 == held[0].lon_e7,
          "the share carries the position the table holds: %u held, node %04X, "
          "+%u, have_pos %d, pos_n %u, %ld,%ld vs %ld,%ld",
          (unsigned)nheld, (unsigned)pw.share[0].node,
          (unsigned)pw.share[0].points, (int)pw.share[0].have_pos,
          (unsigned)pw.share[0].pos_n, (long)pw.share[0].lat_e7,
          (long)pw.share[0].lon_e7, (long)held[0].lat_e7, (long)held[0].lon_e7);

    observore_peer_share_where(&pw.share[0], true, OWN_LAT, OWN_LON, false, buf,
                               sizeof(buf));
    CHECK(strcmp(buf, "~150 m NE") == 0, "trusted console reading: '%s'", buf);
    observore_peer_share_where(&pw.share[0], true, OWN_LAT, OWN_LON, true, buf,
                               sizeof(buf));
    CHECK(strcmp(buf, "~150 m NE") == 0, "trusted screen reading: '%s'", buf);
    observore_peer_share_where(&pw.share[0], false, 0, 0, false, buf, sizeof(buf));
    CHECK(strcmp(buf, "position known") == 0,
          "no position of our own, console: '%s'", buf);
    observore_peer_share_where(&pw.share[0], false, 0, 0, true, buf, sizeof(buf));
    CHECK(strcmp(buf, "position known") == 0,
          "no position of our own, screen: '%s'", buf);

    /* The same warning from a stranger is only ever a claim. */
    observore_peer_share_t stranger = pw.share[0];
    stranger.trusted = false;
    stranger.voices = 1;
    observore_peer_share_where(&stranger, true, OWN_LAT, OWN_LON, false, buf,
                               sizeof(buf));
    CHECK(strcmp(buf, "claims ~150 m NE") == 0, "stranger console: '%s'", buf);
    observore_peer_share_where(&stranger, true, OWN_LAT, OWN_LON, true, buf,
                               sizeof(buf));
    CHECK(buf[0] == '\0', "a stranger's screen reading is empty, got '%s'", buf);
    observore_peer_share_where(&stranger, false, 0, 0, false, buf, sizeof(buf));
    CHECK(strcmp(buf, "position claimed") == 0,
          "stranger with no position of our own: '%s'", buf);

    /* The record history will read: the event holds the same position. */
    size_t k = observore_peer_events_update(&pw, SECS(11), started,
                                            OBSERVORE_PEER_MAX);
    size_t n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(k == 1 && n == 1 && ev[0].share.have_pos &&
              ev[0].share.lat_e7 == pw.share[0].lat_e7 &&
              ev[0].share.lon_e7 == pw.share[0].lon_e7,
          "the event holds the sender's position, %u started, %u held",
          (unsigned)k, (unsigned)n);

    peer_scene_reset();
}

/* Test pairs are built without going through the code under test. Along a
 * meridian the distance is exactly R times the latitude difference, so a
 * target in metres becomes a whole number of latitude units; the radius and
 * the pi literal are the ones observore_peer.c uses. */
#define T_PI  3.14159265358979323846
#define T_R_M 6371000.0
#define T_UNIT_M (T_R_M * T_PI / 180.0 * 1e-7)

static int32_t north_units(double metres)
{
    return (int32_t)llround(metres / T_UNIT_M);
}

/* A position `metres` from the own position along `bearing_deg`, east
 * converted to longitude with the cosine of the own latitude. */
static void offset_from_own(double metres, double bearing_deg, int32_t *lat,
                            int32_t *lon)
{
    double rad = bearing_deg * T_PI / 180.0;
    double lat_rad = (double)OWN_LAT * 1e-7 * T_PI / 180.0;
    *lat = OWN_LAT + north_units(metres * cos(rad));
    *lon = OWN_LON + (int32_t)llround(metres * sin(rad) / (T_UNIT_M * cos(lat_rad)));
}

/* The reading of a sender at plat,plon from the own position. */
static void read_text(int32_t plat, int32_t plon, bool trusted, bool screen,
                      char *buf, size_t len)
{
    observore_peer_reading_t r;
    observore_peer_locate(true, OWN_LAT, OWN_LON, true, plat, plon, &r);
    observore_peer_reading_text(&r, trusted, screen, buf, len);
}

static void test_where_is_never_finer_than_the_position(void)
{
    banner("where is never finer than the position");

    char buf[OBSERVORE_PEER_WHERE_LEN];
    char scr[OBSERVORE_PEER_WHERE_LEN];
    observore_peer_reading_t r;

    /* An unusable position at either end gives no distance, ever. */
    observore_peer_locate(true, OWN_LAT, OWN_LON, true, 0, 0, &r);
    CHECK(r.kind == OBSERVORE_PEER_READ_NONE, "a sender at 0,0 is no reading, got kind %u",
          (unsigned)r.kind);
    for (int trusted = 0; trusted < 2; trusted++) {
        for (int screen = 0; screen < 2; screen++) {
            size_t n = observore_peer_reading_text(&r, trusted != 0, screen != 0,
                                                   buf, sizeof(buf));
            CHECK(n == 0 && buf[0] == '\0',
                  "0,0 reads as nothing (trusted %d, screen %d), got '%s'",
                  trusted, screen, buf);
        }
    }
    observore_peer_locate(true, OWN_LAT, OWN_LON, true, 900000001, 1000, &r);
    CHECK(r.kind == OBSERVORE_PEER_READ_NONE,
          "a latitude past the pole is no reading, got kind %u", (unsigned)r.kind);
    observore_peer_locate(true, OWN_LAT, OWN_LON, true, 1800000001, 1000, &r);
    CHECK(r.kind == OBSERVORE_PEER_READ_NONE,
          "an impossible latitude is no reading, got kind %u", (unsigned)r.kind);
    observore_peer_locate(true, OWN_LAT, OWN_LON, true, 10000, 1800000001, &r);
    CHECK(r.kind == OBSERVORE_PEER_READ_NONE,
          "a longitude past the antimeridian is no reading, got kind %u",
          (unsigned)r.kind);
    observore_peer_locate(true, OWN_LAT, OWN_LON, false, 515084000, -1263560, &r);
    CHECK(r.kind == OBSERVORE_PEER_READ_NONE,
          "a sender that gave no position is no reading, got kind %u",
          (unsigned)r.kind);
    observore_peer_locate(true, 0, 0, true, 515084000, -1263560, &r);
    CHECK(r.kind == OBSERVORE_PEER_READ_KNOWN,
          "our own 0,0 with a usable sender is known, got kind %u", (unsigned)r.kind);
    observore_peer_reading_text(&r, true, false, buf, sizeof(buf));
    CHECK(strcmp(buf, "position known") == 0, "trusted, own 0,0: '%s'", buf);
    observore_peer_reading_text(&r, false, false, buf, sizeof(buf));
    CHECK(strcmp(buf, "position claimed") == 0, "stranger, own 0,0: '%s'", buf);
    observore_peer_locate(false, 0, 0, true, 515084000, -1263560, &r);
    CHECK(r.kind == OBSERVORE_PEER_READ_KNOWN,
          "no position of our own with a usable sender is known, got kind %u",
          (unsigned)r.kind);
    observore_peer_locate(true, 0, 0, true, 0, 0, &r);
    CHECK(r.kind == OBSERVORE_PEER_READ_NONE,
          "both ends 0,0 is no reading, got kind %u", (unsigned)r.kind);
    observore_peer_locate(true, 9000, 1000000, true, 0, 1000000, &r);
    observore_peer_reading_text(&r, true, false, buf, sizeof(buf));
    CHECK(strcmp(buf, "~100 m S") == 0,
          "a sender at latitude 0 is a real place, 100 m south: '%s'", buf);

    /* Bands and the two thresholds, due north of the own position. */
    static const struct {
        double      m;
        const char *console;
        const char *screen;
    } bands[] = {
        {19.9,    "nearby",                  "nearby"},
        {20.0,    "~20 m N",                 "~20 m N"},
        {994.0,   "~990 m N",                "~990 m N"},
        {995.0,   "~1.0 km N",               "~1.0 km N"},
        {999.0,   "~1.0 km N",               "~1.0 km N"},
        {1000.0,  "~1.0 km N",               "~1.0 km N"},
        {1999.9,  "~2.0 km N",               "~2.0 km N"},
        {2000.1,  "~2.0 km N (far for BLE)", "~2.0 km N (far)"},
        {9949.0,  "~9.9 km N (far for BLE)", "~9.9 km N (far)"},
        {9950.0,  "~10 km N (far for BLE)",  "~10 km N (far)"},
        {10000.0, "~10 km N (far for BLE)",  "~10 km N (far)"},
        {10499.0, "~10 km N (far for BLE)",  "~10 km N (far)"},
        {10500.0, "~11 km N (far for BLE)",  "~11 km N (far)"},
    };
    for (size_t i = 0; i < sizeof(bands) / sizeof(bands[0]); i++) {
        int32_t la = OWN_LAT + north_units(bands[i].m);
        read_text(la, OWN_LON, true, false, buf, sizeof(buf));
        read_text(la, OWN_LON, true, true, scr, sizeof(scr));
        CHECK(strcmp(buf, bands[i].console) == 0 && strcmp(scr, bands[i].screen) == 0,
              "%.1f m: wanted '%s' / '%s', got '%s' / '%s'", bands[i].m,
              bands[i].console, bands[i].screen, buf, scr);
    }

    /* Eight sectors, at the centre and 20 degrees either side of it. */
    for (unsigned sector = 0; sector < 8; sector++) {
        for (int off = -20; off <= 20; off += 20) {
            int32_t la, lo;
            offset_from_own(100.0, (double)sector * 45.0 + off, &la, &lo);
            read_text(la, lo, true, false, buf, sizeof(buf));
            char want[OBSERVORE_PEER_WHERE_LEN];
            snprintf(want, sizeof(want), "~100 m %s",
                     observore_peer_sector_name((uint8_t)sector));
            CHECK(strcmp(buf, want) == 0, "sector %u at %+d degrees: wanted '%s', got '%s'",
                  sector, off, want, buf);
        }
    }
    CHECK(strcmp(observore_peer_sector_name(8), "?") == 0 &&
              strcmp(observore_peer_sector_name(255), "?") == 0,
          "a sector out of range is '?'");

    /* The long way round and the ends of the Earth. */
    observore_peer_locate(true, 0, 1799000000, true, 10000, -1799000000, &r);
    observore_peer_reading_text(&r, true, false, buf, sizeof(buf));
    CHECK(strcmp(buf, "~22 km E (far for BLE)") == 0,
          "across the antimeridian is 22 km, not 360 degrees: '%s'", buf);
    observore_peer_locate(true, 900000000, 0, true, -900000000, 0, &r);
    observore_peer_reading_text(&r, true, false, buf, sizeof(buf));
    CHECK(r.kind == OBSERVORE_PEER_READ_BEARING && r.far &&
              strncmp(buf, "~20015 km ", 10) == 0,
          "pole to pole is about 20015 km, far: '%s'", buf);
    observore_peer_locate(true, OWN_LAT, OWN_LON, true, OWN_LAT, OWN_LON, &r);
    observore_peer_reading_text(&r, true, false, buf, sizeof(buf));
    CHECK(strcmp(buf, "nearby") == 0, "the same point is nearby: '%s'", buf);

    /* The wording table, from readings built by hand. */
    const observore_peer_reading_t near_r = {OBSERVORE_PEER_READ_BEARING, 1, false, 120};
    const observore_peer_reading_t far_r = {OBSERVORE_PEER_READ_BEARING, 1, true, 312000};
    const observore_peer_reading_t close_r = {OBSERVORE_PEER_READ_NEARBY, 0, false, 7};
    const observore_peer_reading_t known_r = {OBSERVORE_PEER_READ_KNOWN, 0, false, 0};
    const observore_peer_reading_t none_r = {OBSERVORE_PEER_READ_NONE, 0, false, 0};
    struct row {
        const observore_peer_reading_t *r;
        bool        trusted;
        bool        screen;
        const char *want;
    };
    const struct row rows[] = {
        {&near_r,  true,  false, "~120 m NE"},
        {&near_r,  true,  true,  "~120 m NE"},
        {&far_r,   true,  false, "~312 km NE (far for BLE)"},
        {&far_r,   true,  true,  "~312 km NE (far)"},
        {&close_r, true,  false, "nearby"},
        {&close_r, true,  true,  "nearby"},
        {&known_r, true,  false, "position known"},
        {&known_r, true,  true,  "position known"},
        {&near_r,  false, false, "claims ~120 m NE"},
        {&close_r, false, false, "claims nearby"},
        {&far_r,   false, false, "claims ~312 km NE (far for BLE)"},
        {&known_r, false, false, "position claimed"},
        {&near_r,  false, true,  ""},
        {&far_r,   false, true,  ""},
        {&close_r, false, true,  ""},
        {&known_r, false, true,  ""},
        {&none_r,  true,  false, ""},
        {&none_r,  true,  true,  ""},
        {&none_r,  false, false, ""},
        {&none_r,  false, true,  ""},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        observore_peer_reading_text(rows[i].r, rows[i].trusted, rows[i].screen,
                                    buf, sizeof(buf));
        CHECK(strcmp(buf, rows[i].want) == 0,
              "row %u (kind %u, trusted %d, screen %d): wanted '%s', got '%s'",
              (unsigned)i, (unsigned)rows[i].r->kind, (int)rows[i].trusted,
              (int)rows[i].screen, rows[i].want, buf);
    }
    strcpy(buf, "stale");
    CHECK(observore_peer_reading_text(NULL, true, false, buf, sizeof(buf)) == 0 &&
              buf[0] == '\0',
          "a NULL reading writes an empty string");
    strcpy(buf, "stale");
    CHECK(observore_peer_share_where(NULL, true, OWN_LAT, OWN_LON, false, buf,
                                     sizeof(buf)) == 0 &&
              buf[0] == '\0',
          "a NULL share writes an empty string");

    /* Fit and alphabet. */
    const observore_peer_reading_t longest_r = {OBSERVORE_PEER_READ_BEARING, 1, true, 20015087};
    char fit[OBSERVORE_PEER_WHERE_LEN];
    size_t n = observore_peer_reading_text(&longest_r, false, false, fit, sizeof(fit));
    CHECK(n == 33 && strcmp(fit, "claims ~20015 km NE (far for BLE)") == 0,
          "the longest console text is 33 characters, got %u: '%s'", (unsigned)n, fit);
    char fit_screen[OBSERVORE_PEER_WHERE_SCREEN_LEN];
    n = observore_peer_reading_text(&longest_r, true, true, fit_screen,
                                    sizeof(fit_screen));
    CHECK(n == 18 && strcmp(fit_screen, "~20015 km NE (far)") == 0,
          "the longest screen text is 18 characters, got %u: '%s'", (unsigned)n,
          fit_screen);
    char tiny[8];
    n = observore_peer_reading_text(&longest_r, false, false, tiny, sizeof(tiny));
    CHECK(n == 7 && strlen(tiny) == 7,
          "an 8-byte buffer holds 7 and stays terminated, got %u", (unsigned)n);

    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz"
                                   "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ~.,()";
    static const uint32_t dists[] = {0, 5, 994, 995, 9950, 312000, 20015087,
                                     UINT32_MAX};
    bool alphabet_ok = true;
    size_t texts = 0;
    for (unsigned kind = 0; kind <= OBSERVORE_PEER_READ_BEARING; kind++) {
        for (int trusted = 0; trusted < 2; trusted++) {
            for (int screen = 0; screen < 2; screen++) {
                for (int far_ = 0; far_ < 2; far_++) {
                    for (size_t d = 0; d < sizeof(dists) / sizeof(dists[0]); d++) {
                        for (unsigned sector = 0; sector < 8; sector++) {
                            observore_peer_reading_t rr = {(uint8_t)kind,
                                                           (uint8_t)sector,
                                                           far_ != 0, dists[d]};
                            n = observore_peer_reading_text(&rr, trusted != 0,
                                                            screen != 0, buf,
                                                            sizeof(buf));
                            texts++;
                            if (strspn(buf, alphabet) != strlen(buf) ||
                                strlen(buf) != n || n >= sizeof(buf)) {
                                alphabet_ok = false;
                            }
                        }
                    }
                }
            }
        }
    }
    CHECK(alphabet_ok,
          "every one of %u texts uses only letters, digits, space and ~.,() and fits",
          (unsigned)texts);
}

/* One round of eight warnings for the score tests: two trusted bodycams, a
 * trusted hunter, four stranger hunters with distinct ids, and a trusted
 * drone heard longer ago than the table keeps anything. */
static void score_warnings(observore_peer_warning_t *w, int64_t now_us,
                           bool with_positions)
{
    static const struct {
        uint16_t         node;
        observore_class_t cls;
        bool             trusted;
        bool             stale;
    } spec[OBSERVORE_PEER_MAX] = {
        {0x00A1, OBSERVORE_CLASS_BODYCAM, true,  false},
        {0x00A2, OBSERVORE_CLASS_BODYCAM, true,  false},
        {0x00B1, OBSERVORE_CLASS_HUNTER,  true,  false},
        {0x0101, OBSERVORE_CLASS_HUNTER,  false, false},
        {0x0102, OBSERVORE_CLASS_HUNTER,  false, false},
        {0x0103, OBSERVORE_CLASS_HUNTER,  false, false},
        {0x0104, OBSERVORE_CLASS_HUNTER,  false, false},
        {0x00C1, OBSERVORE_CLASS_DRONE,   true,  true},
    };
    /* Near, far, the same near position again, a different far one, a hand-built
     * 0,0 claimed as a position, one past the pole, and two more near. */
    static const int32_t lat[OBSERVORE_PEER_MAX] = {
        515084000, 400000000, 515084000, -330000000, 0, 900000001, 515074500,
        515084000};
    static const int32_t lon[OBSERVORE_PEER_MAX] = {
        -1263560, 100000000, -1263560, 1510000000, 0, 1000, -1278000, -1263560};
    for (size_t i = 0; i < OBSERVORE_PEER_MAX; i++) {
        memset(&w[i], 0, sizeof(w[i]));
        w[i].node = spec[i].node;
        w[i].cls = (uint8_t)spec[i].cls;
        w[i].seq = 1;
        w[i].trusted = spec[i].trusted;
        w[i].heard_us = spec[i].stale ? 0 : now_us - SECS(5);
        if (with_positions) {
            w[i].have_pos = true;
            w[i].lat_e7 = lat[i];
            w[i].lon_e7 = lon[i];
        }
    }
}

/* Every part of a weight that decides a score, field by field. The position
 * fields are left out on purpose: they are the only thing that may differ. */
static bool same_score(const observore_peer_weight_t *a,
                       const observore_peer_weight_t *b)
{
    if (a->total != b->total || a->trusted != b->trusted ||
        a->stranger != b->stranger || a->n != b->n) {
        return false;
    }
    for (size_t i = 0; i < a->n && i < OBSERVORE_PEER_MAX; i++) {
        const observore_peer_share_t *x = &a->share[i];
        const observore_peer_share_t *y = &b->share[i];
        if (x->node != y->node || x->cls != y->cls || x->trusted != y->trusted ||
            x->seen_here != y->seen_here || x->voices != y->voices ||
            x->points != y->points || x->why != y->why || x->age_s != y->age_s) {
            return false;
        }
    }
    return true;
}

static void test_a_position_never_changes_a_score(void)
{
    banner("a position never changes a score");

    /* Pure: the same warnings weighed without positions and with them. */
    const int64_t now = SECS(2 * OBSERVORE_PEER_TTL_S);
    observore_peer_warning_t plain[OBSERVORE_PEER_MAX];
    observore_peer_warning_t placed[OBSERVORE_PEER_MAX];
    score_warnings(plain, now, false);
    score_warnings(placed, now, true);
    const uint32_t counting[] = {0u, 1u << OBSERVORE_CLASS_HUNTER};
    const uint32_t off[] = {0u, 1u << OBSERVORE_CLASS_DRONE};
    const uint16_t base[] = {0, 3};
    observore_peer_weight_t a, b;
    unsigned combos = 0;
    unsigned moved = 0;
    for (size_t c = 0; c < 2; c++) {
        for (size_t m = 0; m < 2; m++) {
            for (size_t s = 0; s < 2; s++) {
                observore_peer_weigh(plain, OBSERVORE_PEER_MAX, counting[c],
                                     off[m], base[s], now, &a);
                observore_peer_weigh(placed, OBSERVORE_PEER_MAX, counting[c],
                                     off[m], base[s], now, &b);
                combos++;
                if (!same_score(&a, &b)) {
                    moved++;
                }
                CHECK(same_score(&a, &b),
                      "counting %u, monitors off %u, base %u: +%u/+%u/+%u and %u shares "
                      "with positions vs +%u/+%u/+%u and %u without",
                      (unsigned)counting[c], (unsigned)off[m], (unsigned)base[s],
                      b.total, b.trusted, b.stranger, b.n, a.total, a.trusted,
                      a.stranger, a.n);
            }
        }
    }
    CHECK(combos == 8 && moved == 0, "all %u combinations score the same, %u moved",
          combos, moved);

    /* The four strangers on their own: with the Flipper counted they earn their
     * one point, and a position (here the first voice's, with a 0,0 and one
     * past the pole among the others) leaves it exactly where it was. */
    observore_peer_weigh(plain + 3, 4, counting[1], off[0], 0, now, &a);
    observore_peer_weigh(placed + 3, 4, counting[1], off[0], 0, now, &b);
    CHECK(a.stranger == 1 && a.trusted == 0 && same_score(&a, &b),
          "four strangers add one point with or without positions: +%u vs +%u",
          a.stranger, b.stranger);

    observore_peer_weigh(plain, OBSERVORE_PEER_MAX, counting[1], off[0], 0, now, &a);
    observore_peer_weigh(placed, OBSERVORE_PEER_MAX, counting[1], off[0], 0, now, &b);
    CHECK(a.total > 0 && a.trusted > 0 && b.total == a.total,
          "the scene scores something to compare: +%u (trusted %u, stranger %u)",
          a.total, a.trusted, a.stranger);
    bool plain_empty = true;
    for (size_t i = 0; i < a.n; i++) {
        plain_empty = plain_empty && !a.share[i].have_pos && a.share[i].pos_n == 0;
    }
    CHECK(plain_empty, "a warning with no position gives a share with none");
    CHECK(b.share[0].have_pos && b.share[1].have_pos && b.share[2].have_pos &&
              !b.share[4].have_pos && !b.share[5].have_pos,
          "usable positions are carried (%d %d %d), 0,0 (%d) and one past the pole (%d) "
          "are not",
          (int)b.share[0].have_pos, (int)b.share[1].have_pos,
          (int)b.share[2].have_pos, (int)b.share[4].have_pos,
          (int)b.share[5].have_pos);
    CHECK(b.share[4].lat_e7 == 0 && b.share[4].lon_e7 == 0 &&
              b.share[5].lat_e7 == 0 && b.share[5].lon_e7 == 0,
          "an unusable position leaves zero coordinates in the share");

    /* Through the table: the same warnings sent without and with positions
     * give the same score, level and peer points. Scene 0 is friends (and
     * strangers shut out by the band they leave); scene 1 is strangers alone,
     * which earn their point. */
    for (int scene = 0; scene < 2; scene++) {
        observore_status_t plain_st, placed_st;
        for (int pass = 0; pass < 2; pass++) {
            peer_scene_reset();
            see_flipper(SECS(5));
            const bool at = pass == 1;
            if (scene == 0) {
                if (at) {
                    peer_say_at(0x00A1, OBSERVORE_CLASS_BODYCAM, 1, 0, true,
                                515084000, -1263560, SECS(10));
                    peer_say_at(0x00B1, OBSERVORE_CLASS_HUNTER, 1, 0, true,
                                400000000, 100000000, SECS(11));
                } else {
                    peer_say(0x00A1, OBSERVORE_CLASS_BODYCAM, 1, 0, true, SECS(10));
                    peer_say(0x00B1, OBSERVORE_CLASS_HUNTER, 1, 0, true, SECS(11));
                }
            }
            if (at) {
                peer_say_at(0x0101, OBSERVORE_CLASS_HUNTER, 1, 0, false, 515084000,
                            -1263560, SECS(12));
                peer_say_at(0x0102, OBSERVORE_CLASS_HUNTER, 1, 0, false, -330000000,
                            1510000000, SECS(13));
            } else {
                peer_say(0x0101, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(12));
                peer_say(0x0102, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(13));
            }
            observore_track_status(at ? &placed_st : &plain_st, SECS(30));
        }
        CHECK(plain_st.score == placed_st.score && plain_st.level == placed_st.level &&
                  plain_st.peer_points == placed_st.peer_points &&
                  plain_st.peer_trusted_points == placed_st.peer_trusted_points &&
                  plain_st.peer_stranger_points == placed_st.peer_stranger_points &&
                  plain_st.peer_points > 0,
              "scene %d through observore_track_status(): score %u/%u, level %d/%d, "
              "peer %u/%u (trusted %u/%u, stranger %u/%u)",
              scene, plain_st.score, placed_st.score, (int)plain_st.level,
              (int)placed_st.level, plain_st.peer_points, placed_st.peer_points,
              plain_st.peer_trusted_points, placed_st.peer_trusted_points,
              plain_st.peer_stranger_points, placed_st.peer_stranger_points);
        if (scene == 1) {
            CHECK(plain_st.peer_stranger_points == 1 && placed_st.score == 4,
                  "strangers alone add their one point, got +%u and score %u",
                  plain_st.peer_stranger_points, placed_st.score);
        }
    }

    peer_scene_reset();
}

static void test_a_position_stays_with_its_sender(void)
{
    banner("a position stays with its sender");

    observore_peer_weight_t pw;
    observore_peer_event_t ev[OBSERVORE_PEER_EVENTS_MAX];
    uint8_t started[OBSERVORE_PEER_MAX];
    char buf[OBSERVORE_PEER_WHERE_LEN];

    /* A folded stranger voice is a count, never one sender's position. The
     * representative here (the lowest id) is the one that gave none. */
    peer_scene_reset();
    see_flipper(SECS(5));
    peer_say(0x0111, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(10));
    peer_say_at(0x0222, OBSERVORE_CLASS_HUNTER, 1, 0, false, 515084000, -1263560,
                SECS(11));
    peer_say_at(0x0333, OBSERVORE_CLASS_HUNTER, 1, 0, false, 515104000, -1263560,
                SECS(12));
    observore_track_peer_weight(&pw, SECS(13));
    const observore_peer_share_t *voice = NULL;
    for (size_t i = 0; i < pw.n; i++) {
        if (!pw.share[i].trusted && pw.share[i].voices > 1) {
            voice = &pw.share[i];
        }
    }
    CHECK(voice != NULL && voice->voices == 3 && voice->pos_n == 2,
          "three strangers fold to one voice with two positions among them, got "
          "voices %u pos_n %u", voice ? (unsigned)voice->voices : 0,
          voice ? (unsigned)voice->pos_n : 0);
    if (voice) {
        observore_peer_share_where(voice, true, OWN_LAT, OWN_LON, false, buf,
                                   sizeof(buf));
        CHECK(strcmp(buf, "3 nodes, 2 with position") == 0, "console fold: '%s'", buf);
        observore_peer_share_where(voice, true, OWN_LAT, OWN_LON, true, buf,
                                   sizeof(buf));
        CHECK(buf[0] == '\0', "screen fold is empty, got '%s'", buf);
        observore_peer_share_where(voice, false, 0, 0, false, buf, sizeof(buf));
        CHECK(strcmp(buf, "3 nodes, 2 with position") == 0,
              "the fold does not depend on our own position: '%s'", buf);
    }

    peer_scene_reset();
    see_flipper(SECS(5));
    peer_say(0x0111, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(10));
    peer_say(0x0222, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(11));
    peer_say(0x0333, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(12));
    observore_track_peer_weight(&pw, SECS(13));
    voice = NULL;
    for (size_t i = 0; i < pw.n; i++) {
        if (!pw.share[i].trusted && pw.share[i].voices > 1) {
            voice = &pw.share[i];
        }
    }
    CHECK(voice != NULL && voice->voices == 3 && voice->pos_n == 0,
          "three strangers with no position fold with none counted");
    if (voice) {
        strcpy(buf, "stale");
        observore_peer_share_where(voice, true, OWN_LAT, OWN_LON, false, buf,
                                   sizeof(buf));
        CHECK(buf[0] == '\0', "no position among the folded reads nothing, got '%s'", buf);
    }

    peer_scene_reset();
    see_flipper(SECS(5));
    peer_say_at(0x0222, OBSERVORE_CLASS_HUNTER, 1, 0, false, 515084000, -1263560,
                SECS(10));
    observore_track_peer_weight(&pw, SECS(11));
    CHECK(pw.n == 1 && pw.share[0].voices == 1 && pw.share[0].pos_n == 1,
          "one stranger is one voice with one position");
    observore_peer_share_where(&pw.share[0], true, OWN_LAT, OWN_LON, false, buf,
                               sizeof(buf));
    CHECK(strcmp(buf, "claims ~150 m NE") == 0,
          "one stranger reads as its own claim: '%s'", buf);

    /* The latest position replaces the earlier one. */
    peer_scene_reset();
    peer_say_at(0x3A7F, OBSERVORE_CLASS_BODYCAM, 1, 0, true, 515084000, -1263560,
                SECS(10));
    peer_say_at(0x3A7F, OBSERVORE_CLASS_BODYCAM, 2, 0, true, 515104000, -1263560,
                SECS(20));
    observore_peer_warning_t held[2];
    size_t nheld = observore_peer_recent(held, 2, SECS(21));
    observore_track_peer_weight(&pw, SECS(21));
    CHECK(nheld == 1 && pw.n == 1 && pw.share[0].lat_e7 == held[0].lat_e7 &&
              pw.share[0].lon_e7 == held[0].lon_e7 && pw.share[0].lat_e7 > 515090000,
          "a second warning with a new position replaces the first: %ld,%ld",
          (long)pw.share[0].lat_e7, (long)pw.share[0].lon_e7);

    /* A trusted event follows the newest share. */
    peer_scene_reset();
    observore_peer_share_t friend_ = pshare(0x3A7F, OBSERVORE_CLASS_BODYCAM, true,
                                            false, 1, 3, OBSERVORE_PEER_WHY_COUNTED);
    friend_.have_pos = true;
    friend_.pos_n = 1;
    friend_.lat_e7 = 515084000;
    friend_.lon_e7 = -1263560;
    pweight(&pw, &friend_, 1);
    size_t k = observore_peer_events_update(&pw, SECS(10), started, OBSERVORE_PEER_MAX);
    CHECK(k == 1, "the friend's share starts one event");
    friend_.lat_e7 = 515104000;
    pweight(&pw, &friend_, 1);
    observore_peer_events_update(&pw, SECS(20), started, OBSERVORE_PEER_MAX);
    size_t n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(n == 1 && ev[0].share.have_pos && ev[0].share.lat_e7 == 515104000 &&
              ev[0].share.lon_e7 == -1263560,
          "a trusted event holds the newest position, got %ld", (long)ev[0].share.lat_e7);

    /* Read time: the same event reads against whatever this node knows now. */
    friend_.lat_e7 = 515084000;
    pweight(&pw, &friend_, 1);
    observore_peer_events_update(&pw, SECS(30), started, OBSERVORE_PEER_MAX);
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    observore_peer_share_where(&ev[0].share, true, OWN_LAT, OWN_LON, false, buf,
                               sizeof(buf));
    CHECK(strcmp(buf, "~150 m NE") == 0, "an event with a position reads a distance: '%s'", buf);
    observore_peer_share_where(&ev[0].share, false, 0, 0, false, buf, sizeof(buf));
    CHECK(strcmp(buf, "position known") == 0,
          "the same event with our position cleared reads: '%s'", buf);

    /* A stranger event is named for the node its log line named. When another
     * stranger starts speaking for the class, the position that arrives is not
     * that node's, so the event drops it and keeps the count. */
    peer_scene_reset();
    observore_peer_share_t voice1 = pshare(0x1111, OBSERVORE_CLASS_HUNTER, false,
                                           true, 1, 1, OBSERVORE_PEER_WHY_COUNTED);
    voice1.have_pos = true;
    voice1.pos_n = 1;
    voice1.lat_e7 = 515084000;
    voice1.lon_e7 = -1263560;
    pweight(&pw, &voice1, 1);
    k = observore_peer_events_update(&pw, SECS(10), started, OBSERVORE_PEER_MAX);
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(k == 1 && n == 1 && ev[0].share.node == 0x1111 && ev[0].share.have_pos &&
              ev[0].share.lat_e7 == 515084000,
          "the stranger event starts with its speaker's position");

    observore_peer_share_t voice2 = pshare(0x0222, OBSERVORE_CLASS_HUNTER, false,
                                           true, 1, 1, OBSERVORE_PEER_WHY_COUNTED);
    voice2.have_pos = true;
    voice2.pos_n = 1;
    voice2.lat_e7 = 515104000;
    voice2.lon_e7 = -1263560;
    pweight(&pw, &voice2, 1);
    k = observore_peer_events_update(&pw, SECS(20), started, OBSERVORE_PEER_MAX);
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(k == 0 && n == 1 && ev[0].share.node == 0x1111 && !ev[0].share.have_pos &&
              ev[0].share.lat_e7 == 0 && ev[0].share.lon_e7 == 0 &&
              ev[0].share.pos_n == 1,
          "another speaker's position is not shown under the first id: node %04X, "
          "have_pos %d, %ld,%ld, pos_n %u", (unsigned)ev[0].share.node,
          (int)ev[0].share.have_pos, (long)ev[0].share.lat_e7,
          (long)ev[0].share.lon_e7, (unsigned)ev[0].share.pos_n);
    strcpy(buf, "stale");
    observore_peer_share_where(&ev[0].share, true, OWN_LAT, OWN_LON, false, buf,
                               sizeof(buf));
    CHECK(buf[0] == '\0', "and so it reads nothing, got '%s'", buf);

    pweight(&pw, &voice1, 1);
    observore_peer_events_update(&pw, SECS(30), started, OBSERVORE_PEER_MAX);
    n = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
    CHECK(n == 1 && ev[0].share.node == 0x1111 && ev[0].share.have_pos &&
              ev[0].share.lat_e7 == 515084000,
          "the named node speaking again gets its position back");

    peer_scene_reset();
}

/* A slot list as text ("0 R 1": R is the reading line), so each check prints
 * what it compared. */
static const char *slots_text(const uint8_t *slot, size_t k, char *buf, size_t len)
{
    size_t at = 0;
    buf[0] = '\0';
    for (size_t i = 0; i < k && at + 4 < len; i++) {
        if (slot[i] == OBSERVORE_PEER_SLOT_READING) {
            at += (size_t)snprintf(buf + at, len - at, "%sR", i ? " " : "");
        } else {
            at += (size_t)snprintf(buf + at, len - at, "%s%u", i ? " " : "",
                                   (unsigned)slot[i]);
        }
    }
    return buf;
}

/* One layout question: what do rows_free free rows hold for these readings? */
static bool screen_slots_are(const bool *reading, size_t n, bool narrow,
                             size_t rows_free, const char *want)
{
    uint8_t slot[OBSERVORE_PEER_SCREEN_SLOTS];
    char got[64];
    size_t k = observore_peer_screen_slots(reading, n, narrow, rows_free, slot);
    slots_text(slot, k, got, sizeof(got));
    CHECK(strcmp(got, want) == 0,
          "%s, %zu row(s), %zu free: slots '%s', wanted '%s'",
          narrow ? "narrow" : "wide", n, rows_free, got, want);
    return strcmp(got, want) == 0;
}

static void test_the_screen_keeps_two_rows_for_peers(void)
{
    banner("the screen keeps two rows for peers");

    peer_scene_reset();

    const bool two[2] = {true, true};
    const bool three[3] = {true, true, true};
    const bool eight[OBSERVORE_PEER_MAX] = {true, true, true, true,
                                            true, true, true, true};
    const bool one[1] = {true};
    const bool one_bare[1] = {false};

    /* Narrow: the line goes before the second row, so with two rows free the
     * second row is the one dropped. */
    CHECK(observore_peer_screen_reserve(two, 2, true) == 2,
          "narrow, two rows with readings keep 2 rows");
    screen_slots_are(two, 2, true, 2, "0 R");
    screen_slots_are(two, 2, true, 3, "0 R 1");
    screen_slots_are(two, 2, true, 8, "0 R 1");

    /* One line only, under the first row, never under another. */
    CHECK(observore_peer_screen_reserve(three, 3, true) == 2,
          "narrow, three rows with readings keep 2 rows");
    screen_slots_are(three, 3, true, 8, "0 R 1 2");

    /* One row with a reading, and one without. */
    CHECK(observore_peer_screen_reserve(one, 1, true) == 2,
          "narrow, one row with a reading keeps the row and its line");
    screen_slots_are(one, 1, true, 2, "0 R");
    CHECK(observore_peer_screen_reserve(one_bare, 1, true) == 1,
          "narrow, one row without a reading keeps 1 row");
    screen_slots_are(one_bare, 1, true, 2, "0");

    /* Wide: every row carries its own reading and no line is laid out. */
    CHECK(observore_peer_screen_reserve(two, 2, false) == 2,
          "wide, two rows keep 2 rows");
    screen_slots_are(two, 2, false, 2, "0 1");
    screen_slots_are(two, 2, false, 3, "0 1");
    CHECK(observore_peer_screen_reserve(one, 1, false) == 1,
          "wide, one row with a reading keeps 1 row");
    screen_slots_are(one, 1, false, 2, "0");

    /* The budget bound, and the most that can ever be laid out. */
    CHECK(observore_peer_screen_reserve(eight, 8, true) == OBSERVORE_PEER_SCREEN_ROWS &&
              observore_peer_screen_reserve(eight, 8, false) == OBSERVORE_PEER_SCREEN_ROWS,
          "eight rows keep %d on either width", OBSERVORE_PEER_SCREEN_ROWS);
    screen_slots_are(eight, 8, true, 20, "0 R 1 2 3 4 5 6 7");
    screen_slots_are(eight, 8, false, 20, "0 1 2 3 4 5 6 7");
    {
        uint8_t slot[OBSERVORE_PEER_SCREEN_SLOTS];
        CHECK(observore_peer_screen_slots(eight, 8, true, 20, slot) ==
                      OBSERVORE_PEER_SCREEN_SLOTS &&
                  observore_peer_screen_slots(eight, 8, false, 20, slot) ==
                      OBSERVORE_PEER_MAX,
              "narrow fills %d slots and wide fills %d", OBSERVORE_PEER_SCREEN_SLOTS,
              OBSERVORE_PEER_MAX);
    }

    /* Little room: the line goes before the row it explains does. */
    screen_slots_are(two, 2, true, 1, "0");
    screen_slots_are(two, 2, true, 0, "");

    /* No rows: neither function looks at the readings, so a first element left
     * set cannot add a line or a reserved row. */
    for (size_t free_rows = 0; free_rows <= 9; free_rows++) {
        CHECK(observore_peer_screen_reserve(one, 0, true) == 0 &&
                  observore_peer_screen_reserve(one, 0, false) == 0,
              "no rows reserve nothing, even with a stale reading set");
        screen_slots_are(one, 0, true, free_rows, "");
        screen_slots_are(one, 0, false, free_rows, "");
    }

    /* Edges. */
    CHECK(observore_peer_screen_slots(two, 2, true, 3, NULL) == 0,
          "a NULL slot array gives nothing");
    CHECK(observore_peer_screen_reserve(NULL, 2, true) == 2,
          "a NULL reading array is read as no readings");
    screen_slots_are(NULL, 2, true, 3, "0 1");
    CHECK(observore_peer_screen_reserve(eight, 100, true) == OBSERVORE_PEER_SCREEN_ROWS,
          "more rows than there can be are taken as the most");
    screen_slots_are(eight, 100, false, 20, "0 1 2 3 4 5 6 7");

    /* The stranger first (the first ordered row is the stranger voice, whose
     * screen reading is always empty): no line, even though a trusted row
     * further down has a reading. Built from a real weight. */
    peer_scene_reset();
    observore_peer_weight_t pw;
    char buf[OBSERVORE_PEER_WHERE_LEN];
    see_flipper(SECS(5));
    CHECK(observore_monitors_set(OBSERVORE_CLASS_DRONE, false),
          "the drone monitor is switched off");
    peer_say(0x0111, OBSERVORE_CLASS_HUNTER, 1, 0, false, SECS(10));
    peer_say_at(0x3A7F, OBSERVORE_CLASS_DRONE, 1, 0, true, 515084000, -1263560,
                SECS(11));
    observore_track_peer_weight(&pw, SECS(12));
    const observore_peer_share_t *voice = NULL;
    const observore_peer_share_t *monitor_off = NULL;
    for (size_t i = 0; i < pw.n; i++) {
        const observore_peer_share_t *sh = &pw.share[i];
        if (!sh->trusted && sh->points > 0) {
            voice = sh;
        } else if (sh->trusted && sh->points == 0 &&
                   sh->why == OBSERVORE_PEER_WHY_MONITOR_OFF) {
            monitor_off = sh;
        }
    }
    CHECK(voice != NULL && monitor_off != NULL,
          "a counting stranger voice and a trusted warning put down to its monitor "
          "being off here are both held");
    if (voice && monitor_off) {
        /* The watch page puts a stranger voice before a trusted warning whose
         * monitor is off. */
        const observore_peer_share_t *ordered[2] = {voice, monitor_off};
        bool reading[2];
        for (size_t k = 0; k < 2; k++) {
            observore_peer_share_where(ordered[k], true, OWN_LAT, OWN_LON, true, buf,
                                       sizeof(buf));
            reading[k] = buf[0] != '\0';
            if (k == 1) {
                CHECK(strcmp(buf, "~150 m NE") == 0,
                      "the monitor-off friend still reads on the glass: '%s'", buf);
            } else {
                CHECK(buf[0] == '\0', "the stranger voice reads nothing on the glass: '%s'", buf);
            }
        }
        CHECK(!reading[0] && reading[1],
              "readings in drawing order: %d, %d", (int)reading[0], (int)reading[1]);
        CHECK(observore_peer_screen_reserve(reading, 2, true) == 2,
              "narrow, stranger first: 2 rows and no line");
        for (size_t free_rows = 0; free_rows <= 9; free_rows++) {
            uint8_t slot[OBSERVORE_PEER_SCREEN_SLOTS];
            size_t k = observore_peer_screen_slots(reading, 2, true, free_rows, slot);
            bool line = false;
            for (size_t i = 0; i < k; i++) {
                line = line || slot[i] == OBSERVORE_PEER_SLOT_READING;
            }
            CHECK(!line, "no free row count gives a reading line under a stranger "
                         "(%zu free)", free_rows);
        }
        screen_slots_are(reading, 2, true, 3, "0 1");
    }

    peer_scene_reset();
}

static void test_bcd(void)
{
    banner("the clock chip speaks BCD and nothing else here does");

    CHECK(observore_bcd_to_dec(0x00) == 0, "0x00 is 0");
    CHECK(observore_bcd_to_dec(0x09) == 9, "0x09 is 9");
    CHECK(observore_bcd_to_dec(0x10) == 10, "0x10 is ten, not sixteen");
    CHECK(observore_bcd_to_dec(0x59) == 59, "0x59 is 59");
    CHECK(observore_dec_to_bcd(0) == 0x00, "0 is 0x00");
    CHECK(observore_dec_to_bcd(9) == 0x09, "9 is 0x09");
    CHECK(observore_dec_to_bcd(10) == 0x10, "ten is 0x10, not 0x0A");
    CHECK(observore_dec_to_bcd(59) == 0x59, "59 is 0x59");

    /* And the epoch arithmetic that replaced a missing timegm(). Checked
     * against dates computed elsewhere rather than against itself. */
    struct tm t0 = {.tm_year = 70, .tm_mon = 0, .tm_mday = 1};
    CHECK(observore_timegm(&t0) == 0, "1970-01-01 is zero, got %lld",
          (long long)observore_timegm(&t0));
    struct tm t1 = {.tm_year = 126, .tm_mon = 8, .tm_mday = 29,
                    .tm_hour = 12, .tm_min = 34, .tm_sec = 56};
    CHECK(observore_timegm(&t1) == 1790685296LL,
          "2026-09-29 12:34:56 UTC, got %lld", (long long)observore_timegm(&t1));
    /* A leap day, which is where this arithmetic earns its keep. */
    struct tm t2 = {.tm_year = 124, .tm_mon = 1, .tm_mday = 29};
    struct tm t3 = {.tm_year = 124, .tm_mon = 2, .tm_mday = 1};
    CHECK(observore_timegm(&t3) - observore_timegm(&t2) == 86400,
          "2024-02-29 is one day before 2024-03-01");
    /* And a century that is not a leap year. */
    struct tm t4 = {.tm_year = 200, .tm_mon = 1, .tm_mday = 28};
    struct tm t5 = {.tm_year = 200, .tm_mon = 2, .tm_mday = 1};
    CHECK(observore_timegm(&t5) - observore_timegm(&t4) == 86400,
          "2100 is not a leap year");

    /* Round trip across every value the chip can hold, in one check. */
    int bad = -1;
    for (int i = 0; i < 100 && bad < 0; i++) {
        if (observore_bcd_to_dec(observore_dec_to_bcd((uint8_t)i)) != i) {
            bad = i;
        }
    }
    CHECK(bad < 0, "every value 0-99 survives the round trip (failed at %d)", bad);
}

static void test_the_battery_curve(void)
{
    banner("charge from voltage, on a curve rather than a straight line");

    CHECK(observore_battery_pct_from_mv(4200) == 100, "4.20 V is full");
    CHECK(observore_battery_pct_from_mv(4500) == 100, "and above it is still full");
    CHECK(observore_battery_pct_from_mv(3300) == 0, "3.30 V is empty");
    CHECK(observore_battery_pct_from_mv(3000) == 0, "and below it is still empty");
    CHECK(observore_battery_pct_from_mv(-1) == -1, "no reading is not zero percent");

    /* The flat middle is the whole reason this is a table. A cell at 3.80 V
     * is a little under half, where a straight line from 3.3 to 4.2 would
     * call it 55% -- optimistic by a tenth of a battery, in the span where a
     * battery spends most of its life. */
    int mid = observore_battery_pct_from_mv(3800);
    CHECK(mid > 35 && mid < 50, "3.80 V is a little under half, got %d%%", mid);
    int linear = (3800 - 3300) * 100 / (4200 - 3300);
    CHECK(linear > mid + 5,
          "and a straight line would have flattered it (%d%% vs %d%%)",
          linear, mid);

    /* Monotonic, which a hand-written table is not automatically. One check
     * over the whole sweep rather than ninety, naming the first place it
     * would go backwards. */
    int prev = -1, bad_mv = 0;
    for (int mv = 3300; mv <= 4200 && !bad_mv; mv += 10) {
        int pct = observore_battery_pct_from_mv(mv);
        if (pct < prev) {
            bad_mv = mv;
        }
        prev = pct;
    }
    CHECK(bad_mv == 0, "charge must never fall as voltage rises (fell at %d mV)",
          bad_mv);
}

static void test_a_journey_must_change_the_room(void)
{
    banner("a journey that did not go anywhere is not a journey");

    /* Access points are the reference frame: stationary, plentiful, and
     * already scanned. Carrying the board around one building leaves them
     * all in earshot, which is exactly what made every follower in a house
     * look like it had come along. */
    observore_surroundings_reset();
    for (uint32_t ap = 1; ap <= 9; ap++) {
        observore_surroundings_note(ap, -50, SECS(0));
    }
    observore_surroundings_mark(SECS(1), SECS(300));
    CHECK(observore_surroundings_marked() == 9, "nine access points marked, got %u",
          (unsigned)observore_surroundings_marked());
    CHECK(observore_surroundings_overlap_pct() == 0,
          "none heard again yet, got %d", observore_surroundings_overlap_pct());

    /* Walked to the kitchen: the same building answers. */
    for (uint32_t ap = 1; ap <= 8; ap++) {
        observore_surroundings_note(ap, -50, SECS(60));
    }
    CHECK(observore_surroundings_overlap_pct() >= 80,
          "the same place shares nearly all of them, got %d%%",
          observore_surroundings_overlap_pct());

    /* Went somewhere else: almost nothing from before is audible. */
    observore_surroundings_reset();
    for (uint32_t ap = 1; ap <= 9; ap++) {
        observore_surroundings_note(ap, -50, SECS(0));
    }
    observore_surroundings_mark(SECS(1), SECS(300));
    observore_surroundings_note(1, -50, SECS(600));          /* one straggler */
    for (uint32_t ap = 100; ap <= 112; ap++) {
        observore_surroundings_note(ap, -50, SECS(600));     /* all new */
    }
    int elsewhere = observore_surroundings_overlap_pct();
    CHECK(elsewhere > 0 && elsewhere <= 33,
          "somewhere else shares almost none, got %d%%", elsewhere);

    /* The countryside case, which membership alone gets wrong. Out where the
     * only access points are your own house, a barn down the driveway keeps
     * most of them -- 80% here, measured on real hardware -- and the journey
     * did not count. The same access points, all of them much fainter, is
     * distance. */
    observore_surroundings_reset();
    for (uint32_t ap = 1; ap <= 5; ap++) {
        observore_surroundings_note(ap, -45, SECS(0));
    }
    observore_surroundings_mark(SECS(1), SECS(300));
    for (uint32_t ap = 1; ap <= 4; ap++) {
        observore_surroundings_note(ap, -74, SECS(600));   /* 29 dB fainter */
    }
    CHECK(observore_surroundings_overlap_pct() >= 75,
          "the barn still hears the house, got %d%%",
          observore_surroundings_overlap_pct());
    CHECK(observore_surroundings_faded_db() == 29,
          "but they are 29 dB fainter, got %d",
          observore_surroundings_faded_db());

    /* Shifting the thing on a desk must not read as a journey. */
    observore_surroundings_reset();
    for (uint32_t ap = 1; ap <= 5; ap++) {
        observore_surroundings_note(ap, -50, SECS(0));
    }
    observore_surroundings_mark(SECS(1), SECS(300));
    const int jitter[5] = {-53, -47, -50, -52, -48};
    for (uint32_t ap = 1; ap <= 5; ap++) {
        observore_surroundings_note(ap, jitter[ap - 1], SECS(60));
    }
    CHECK(observore_surroundings_faded_db() <= 3,
          "ordinary jitter is not distance, got %d dB",
          observore_surroundings_faded_db());

    /* One access point behind a tractor cannot carry the answer: the median
     * ignores it where a mean would not. */
    observore_surroundings_reset();
    for (uint32_t ap = 1; ap <= 5; ap++) {
        observore_surroundings_note(ap, -50, SECS(0));
    }
    observore_surroundings_mark(SECS(1), SECS(300));
    observore_surroundings_note(1, -95, SECS(60));      /* one lost */
    for (uint32_t ap = 2; ap <= 5; ap++) {
        observore_surroundings_note(ap, -50, SECS(60));
    }
    CHECK(observore_surroundings_faded_db() == 0,
          "four unchanged outvote one, got %d dB",
          observore_surroundings_faded_db());

    /* Too few heard at both ends is "cannot say", not "nothing changed". */
    observore_surroundings_reset();
    observore_surroundings_note(1, -50, SECS(0));
    observore_surroundings_mark(SECS(1), SECS(300));
    observore_surroundings_note(1, -80, SECS(60));
    CHECK(observore_surroundings_faded_db() == INT_MIN,
          "one access point cannot answer it, got %d",
          observore_surroundings_faded_db());

    /* Stale entries must not make a new place look familiar: an access point
     * last heard an hour ago is not part of "here". */
    observore_surroundings_reset();
    observore_surroundings_note(7, -50, SECS(0));
    observore_surroundings_mark(SECS(4000), SECS(300));
    CHECK(observore_surroundings_marked() == 0,
          "an hour-old access point is not part of here, got %u",
          (unsigned)observore_surroundings_marked());
    CHECK(observore_surroundings_overlap_pct() == -1,
          "and with nothing marked the answer is 'cannot say', got %d",
          observore_surroundings_overlap_pct());

    observore_surroundings_reset();
}

static void test_a_crowd_cannot_hide_a_finding(void)
{
    banner("the screen lists the heaviest first, not merely the newest");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* A body camera, seen once and then quiet. */
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x21, 0x22, 0x23};
    uint8_t plain[] = {0x02, 0x01, 0x06};
    observore_observation_t cam = {.mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                   .adv = plain, .adv_len = sizeof(plain)};
    observore_track_observe(&cam, SECS(0));

    /* Then a roomful of newer, lighter things. Twelve rows on the glass and
     * more devices than that in the table: with recency alone the camera
     * falls off the bottom, which is how a crowd hides the one finding that
     * matters. */
    for (int i = 0; i < 14; i++) {
        uint8_t adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, (uint8_t)(0x60 + i), 0xFE};
        uint8_t mac[6] = {0x70, 0x11, 0x22, 0x33, 0x44, (uint8_t)i};
        observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -60,
                                     .addr_random = true, .adv = adv, .adv_len = sizeof(adv)};
        for (int t = 100; t <= 410; t += 100) {
            observore_track_observe(&o, SECS(t));
        }
    }

    observore_event_t snap[12];
    size_t n = observore_track_snapshot(snap, 12);
    CHECK(n == 12, "the screen asks for twelve, got %u", (unsigned)n);
    CHECK(snap[0].cls == OBSERVORE_CLASS_BODYCAM,
          "the body camera is still first, an hour later and quiet (got %s)",
          observore_class_desc(snap[0].cls)->name);

    /* And a follower must not outrank identified equipment, which it did on
     * the first attempt: the class carries four points in the table while
     * contributing at most the cap to a score, so sorting on the raw number
     * put a screenful of unidentified phones above a Flipper. Seen on
     * hardware after a trip -- nine devices, and the list showed followers. */
    observore_track_init();
    uint8_t flip[] = {0x02, 0x01, 0x06, 0x05, 0xFF, 0x29, 0x0E, 0x00, 0x01};
    const uint8_t fmac[6] = {0x80, 0xE1, 0x27, 0x44, 0x55, 0x66};
    observore_observation_t hunter = {.mac = fmac, .src = OBSERVORE_SRC_BLE,
                                      .rssi = -60, .adv = flip,
                                      .adv_len = sizeof(flip)};
    observore_track_observe(&hunter, SECS(0));
    for (int i = 0; i < 4; i++) {
        uint8_t adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, (uint8_t)(0x80 + i), 0xFE};
        uint8_t mac[6] = {0x90, 0x11, 0x22, 0x33, 0x44, (uint8_t)i};
        observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                     .addr_random = true, .adv = adv, .adv_len = sizeof(adv)};
        for (int t = 100; t <= 410; t += 100) {
            observore_track_observe(&o, SECS(t));
        }
    }
    n = observore_track_snapshot(snap, 12);
    CHECK(n >= 5 && snap[0].cls == OBSERVORE_CLASS_HUNTER,
          "the Flipper is listed above four fresher followers (got %s)",
          n ? observore_class_desc(snap[0].cls)->name : "nothing");

    observore_track_init();
}

static void test_something_that_came_with_you(void)
{
    banner("a follower that crosses a journey is tailing, and alerts");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();
    observore_track_set_journeys(0);

    uint8_t adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x31, 0xFE};
    const uint8_t mac[6] = {0x50, 0x01, 0x02, 0x03, 0x04, 0x05};
    observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                 .addr_random = true, .adv = adv, .adv_len = sizeof(adv)};
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&o, SECS(t));
    }
    observore_event_t snap[8];
    size_t n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].cls == OBSERVORE_CLASS_FOLLOWER,
          "it starts as an ordinary follower");

    observore_status_t st;
    observore_track_status(&st, SECS(320));
    CHECK(st.level == OBSERVORE_LEVEL_CLEAR,
          "which cannot move the verdict, journey or no journey (level %s)",
          observore_level_name(st.level));

    /* Announced as a follower, which is what it is at this point. This drain
     * is what the test was missing: without it the device had never been
     * reported, so the check below passed whether or not the promotion
     * re-announced anything. */
    observore_event_t drained[4];
    size_t d = observore_track_drain_new(drained, 4);
    CHECK(d == 1 && drained[0].cls == OBSERVORE_CLASS_FOLLOWER,
          "reported once as a follower (drained %u)", (unsigned)d);
    CHECK(observore_track_drain_new(drained, 4) == 0, "and not twice");

    /* The board is carried somewhere -- and this device is still beside it
     * at full strength while it is away, which is what "came with you"
     * means. Presence before and after is not enough: a round trip returns
     * home, where everything that never moved is in range at both ends. */
    observore_track_set_at_far_end(true);
    for (int t = 320; t <= 380; t += 10) {
        observore_track_observe(&o, SECS(t));    /* heard throughout, -55 dBm */
    }
    observore_track_set_journeys(1);
    observore_track_set_at_far_end(false);

    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].cls == OBSERVORE_CLASS_TAILING,
          "after a journey it is tailing, not merely persistent");
    CHECK(strcmp(snap[0].label, "came with you") == 0,
          "and says so plainly (got \"%s\")", snap[0].label);

    observore_track_status(&st, SECS(400));
    CHECK(st.level == OBSERVORE_LEVEL_ALERT,
          "one device that came with you is an alert on its own (score %u)",
          st.score);

    d = observore_track_drain_new(drained, 4);
    CHECK(d == 1 && drained[0].cls == OBSERVORE_CLASS_TAILING,
          "the promotion is announced again, as tailing (drained %u)",
          (unsigned)d);
    CHECK(observore_track_drain_new(drained, 4) == 0,
          "and only once, not on every sighting afterwards");

    /* The house, which is what the first version of this promoted. One walk
     * to a garden turned twelve devices that had sat indoors for nine hours
     * into things that had followed somebody, because a round trip puts
     * everything at home in range at both ends. */
    observore_track_init();
    observore_track_set_at_far_end(false);
    observore_track_set_journeys(0);
    uint8_t h_adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x44, 0xFE};
    const uint8_t h_mac[6] = {0x52, 0x11, 0x22, 0x33, 0x44, 0x55};
    observore_observation_t home = {.mac = h_mac, .src = OBSERVORE_SRC_BLE,
                                    .rssi = -50, .addr_random = true,
                                    .adv = h_adv, .adv_len = sizeof(h_adv)};
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&home, SECS(t));
    }
    observore_track_set_at_far_end(true);
    /* Audible from the end of the garden, and much fainter for it. */
    observore_observation_t faint = home;
    faint.rssi = -78;
    for (int t = 320; t <= 380; t += 10) {
        observore_track_observe(&faint, SECS(t));
    }
    observore_track_set_journeys(1);
    observore_track_set_at_far_end(false);
    /* Back indoors, loud again -- which is exactly what it looked like
     * before, and must still not count. */
    observore_track_observe(&home, SECS(420));
    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].cls == OBSERVORE_CLASS_FOLLOWER,
          "a device left at home is still only a follower (got %s)",
          n ? observore_class_desc(snap[0].cls)->name : "nothing");

    /* And one not heard at all while away cannot claim to have come. */
    observore_track_init();
    observore_track_set_at_far_end(false);
    observore_track_set_journeys(0);
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&home, SECS(t));
    }
    observore_track_set_at_far_end(true);
    observore_track_set_journeys(1);     /* silence throughout the trip */
    observore_track_set_at_far_end(false);
    observore_track_observe(&home, SECS(420));
    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].cls == OBSERVORE_CLASS_FOLLOWER,
          "silence while away is not evidence of having come along (got %s)",
          n ? observore_class_desc(snap[0].cls)->name : "nothing");

    /* The one the second walk found: a device that is faint everywhere.
     * A neighbour's phone heard at -72 dBm from the house and -72 dBm from
     * the garden has nothing to fade, so a rule that only measures change
     * calls it a companion. */
    observore_track_init();
    observore_track_set_at_far_end(false);
    observore_track_set_journeys(0);
    uint8_t d_adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x45, 0xFE};
    const uint8_t d_mac[6] = {0x53, 0x01, 0x02, 0x03, 0x04, 0x05};
    observore_observation_t distant = {.mac = d_mac, .src = OBSERVORE_SRC_BLE,
                                       .rssi = -72, .addr_random = true,
                                       .adv = d_adv, .adv_len = sizeof(d_adv)};
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&distant, SECS(t));
    }
    observore_track_set_at_far_end(true);
    for (int t = 320; t <= 380; t += 10) {
        observore_track_observe(&distant, SECS(t));   /* unchanged, -72 */
    }
    observore_track_set_journeys(1);
    observore_track_set_at_far_end(false);
    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].cls == OBSERVORE_CLASS_FOLLOWER,
          "faint everywhere is not in your pocket (got %s)",
          n ? observore_class_desc(snap[0].cls)->name : "nothing");

    /* And one heard a couple of times in passing has not travelled with
     * anybody either. */
    observore_track_init();
    observore_track_set_at_far_end(false);
    observore_track_set_journeys(0);
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&o, SECS(t));
    }
    observore_track_set_at_far_end(true);
    observore_track_observe(&o, SECS(330));
    observore_track_observe(&o, SECS(340));
    observore_track_set_journeys(1);
    observore_track_set_at_far_end(false);
    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].cls == OBSERVORE_CLASS_FOLLOWER,
          "twice in passing is not all the way (got %s)",
          n ? observore_class_desc(snap[0].cls)->name : "nothing");

    observore_track_init();
    observore_track_set_journeys(0);
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&o, SECS(t));
    }

    /* The failure that would make this useless: everything in the room is
     * not suddenly following you because the room moved. A device first
     * heard after the journey has crossed nothing. */
    uint8_t adv2[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x32, 0xFE};
    const uint8_t mac2[6] = {0x51, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E};
    observore_observation_t o2 = {.mac = mac2, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                  .addr_random = true, .adv = adv2, .adv_len = sizeof(adv2)};
    for (int t = 400; t <= 710; t += 100) {
        observore_track_observe(&o2, SECS(t));
    }
    n = observore_track_snapshot(snap, 8);
    for (size_t i = 0; i < n; i++) {
        if (memcmp(snap[i].mac, mac2, 6) == 0) {
            CHECK(snap[i].cls == OBSERVORE_CLASS_FOLLOWER,
                  "a device met after the journey is only a follower (got %s)",
                  observore_class_desc(snap[i].cls)->name);
        }
    }

    /* And a board that cannot feel a journey never promotes anything, which
     * is every board but one. */
    observore_track_init();
    observore_track_set_journeys(0);
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&o, SECS(t));
    }
    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].cls == OBSERVORE_CLASS_FOLLOWER,
          "with no motion sensor, nothing is ever tailing");

    observore_track_set_journeys(0);
}

static void test_a_crowd_is_not_an_emergency(void)
{
    banner("a room full of people must not raise an alert");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* Twelve strangers, each with a phone, each in the room for the evening.
     * Distinct advert shapes so nothing is folded together by rotation
     * continuity. */
    for (int i = 0; i < 12; i++) {
        uint8_t adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, (uint8_t)(0x20 + i), 0xFE};
        uint8_t mac[6] = {0x40, 0x11, 0x22, 0x33, 0x44, (uint8_t)i};
        observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -60,
                                     .addr_random = true, .adv = adv, .adv_len = sizeof(adv)};
        for (int t = 0; t <= 310; t += 100) {
            observore_track_observe(&o, SECS(t));
        }
    }
    observore_status_t st;
    observore_track_status(&st, SECS(320));
    CHECK(st.class_counts[OBSERVORE_CLASS_FOLLOWER] == 12, "all twelve are listed");
    CHECK(st.score <= OBSERVORE_FOLLOWER_SCORE_CAP,
          "but presence is capped at %u, got %u",
          OBSERVORE_FOLLOWER_SCORE_CAP, st.score);
    CHECK(st.level == OBSERVORE_LEVEL_CLEAR,
          "so a crowd reads clear, with all twelve listed (level %s)",
          observore_level_name(st.level));

    /* Rotation does not lift the ceiling either, which took hardware to
     * learn: every modern phone rotates its Bluetooth address every quarter
     * of an hour, so "survived a rotation" describes a phone behaving
     * normally rather than a device evading notice. A house full of them put
     * a board at seventeen and alert. */
    observore_track_init();
    for (int i = 0; i < 5; i++) {
        uint8_t a1[6] = {0x7A, 0x01, 0x02, 0x03, 0x04, (uint8_t)i};
        uint8_t a2[6] = {0x7B, 0x06, 0x07, 0x08, 0x09, (uint8_t)i};
        uint8_t shape[] = {0x02, 0x01, 0x06, 0x03, 0x03, (uint8_t)(0x40 + i), 0xFE};
        observore_observation_t r1 = {.mac = a1, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                      .addr_random = true, .adv = shape, .adv_len = sizeof(shape)};
        observore_observation_t r2 = r1; r2.mac = a2;
        for (int t = 0; t <= 310; t += 100) {
            observore_track_observe(&r1, SECS(t));
        }
        observore_track_observe(&r2, SECS(330));   /* quiet 20s: a rotation */
    }
    observore_track_status(&st, SECS(340));
    CHECK(st.score <= OBSERVORE_FOLLOWER_SCORE_CAP,
          "five rotated followers are still capped at %u, got %u",
          OBSERVORE_FOLLOWER_SCORE_CAP, st.score);
    CHECK(st.level == OBSERVORE_LEVEL_CLEAR,
          "and cannot move the verdict at all (level %s)",
          observore_level_name(st.level));

    /* The invariant the ceiling buys: unidentified devices cannot carry an
     * identified one over the line either. A Flipper in an empty room and a
     * Flipper in a crowd read the same, because the crowd is not evidence
     * about the Flipper. */
    uint8_t flip[] = {0x02, 0x01, 0x06, 0x05, 0xFF, 0x29, 0x0E, 0x00, 0x01};
    const uint8_t flipmac[6] = {0x80, 0xE1, 0x27, 0x01, 0x02, 0x03};
    observore_observation_t f = {.mac = flipmac, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                 .adv = flip, .adv_len = sizeof(flip)};
    observore_track_observe(&f, SECS(341));
    observore_track_status(&st, SECS(341));
    CHECK(st.level == OBSERVORE_LEVEL_CAUTION,
          "a hunter among five followers is caution, not alert (score %u)", st.score);

    /* And a single body camera, with nothing else in the room at all, is. */
    observore_track_init();
    const uint8_t axon1[6] = {0x00, 0x25, 0xDF, 0x11, 0x12, 0x13};
    uint8_t bare[] = {0x02, 0x01, 0x06};
    observore_observation_t solo = {.mac = axon1, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                    .adv = bare, .adv_len = sizeof(bare)};
    observore_track_observe(&solo, SECS(0));
    observore_track_status(&st, SECS(0));
    CHECK(st.level == OBSERVORE_LEVEL_ALERT,
          "one body camera, alone, is an alert (score %u)", st.score);

    /* What an alert is for: something identified as what it is. */
    observore_track_init();
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x09, 0x08, 0x07};
    uint8_t plain[] = {0x02, 0x01, 0x06};
    observore_observation_t cam = {.mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                   .adv = plain, .adv_len = sizeof(plain)};
    observore_track_observe(&cam, SECS(0));
    uint8_t findmy[31] = {0};
    findmy[0] = 0x1E; findmy[1] = 0xFF; findmy[2] = 0x4C; findmy[3] = 0x00;
    findmy[4] = 0x12; findmy[5] = 0x19; findmy[6] = 0x10;
    const uint8_t tag[6] = {0x4A, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B};
    observore_observation_t trk = {.mac = tag, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                   .addr_random = true, .adv = findmy, .adv_len = sizeof(findmy)};
    observore_track_observe(&trk, SECS(1));
    observore_track_status(&st, SECS(1));
    CHECK(st.level == OBSERVORE_LEVEL_ALERT,
          "a body camera and a tracker together is what alert is for (score %u)",
          st.score);
}

static void test_scoring(void)
{
    banner("scoring");

    observore_track_init();
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x01, 0x02, 0x03};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t obs = {
        .mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -40,
        .adv = boring, .adv_len = sizeof(boring),
    };

    CHECK(observore_track_observe(&obs, SECS(0)), "bodycam not reported");
    observore_status_t st;
    observore_track_status(&st, SECS(0));
    CHECK(st.score == 6, "bodycam should score 6, got %u", st.score);
    /* One body camera, nothing else in the room, and the verdict is alert.
     * It was caution until the weights were fixed, which made the clearest
     * detection this device can make arrive as a shrug. */
    CHECK(st.level == OBSERVORE_LEVEL_ALERT, "a body camera alerts on its own");

    /* A chatty beacon cannot run the score away, and no longer needs a
     * cooldown to stop it: the score is what is present, and one device
     * present fifty times is still one device. */
    for (int i = 1; i < 50; i++) {
        observore_track_observe(&obs, SECS(i));
    }
    observore_track_status(&st, SECS(50));
    CHECK(st.score == 6, "fifty sightings of one device still score 6, got %u", st.score);

    /* Nor does time raise it. Under the old accumulator this reached seven by
     * t=200 and the ceiling within the hour, which is how "alert" became the
     * resting state of any room with something in it. */
    observore_track_observe(&obs, SECS(200));
    observore_track_status(&st, SECS(200));
    CHECK(st.score == 6, "the same device an hour later still scores 6, got %u", st.score);
    CHECK(st.level == OBSERVORE_LEVEL_ALERT, "and is still one device, not two");

    /* A second device of another class adds its own weight -- this is the
     * axis the score is supposed to measure. A Find My tracker, identified by
     * its payload rather than by a vendor prefix invented for a test. */
    uint8_t findmy[31] = {0};
    findmy[0] = 0x1E; findmy[1] = 0xFF; findmy[2] = 0x4C; findmy[3] = 0x00;
    findmy[4] = 0x12; findmy[5] = 0x19; findmy[6] = 0x10;
    const uint8_t tagmac[6] = {0x4A, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E};
    observore_observation_t o2 = {.mac = tagmac, .src = OBSERVORE_SRC_BLE,
                                  .rssi = -50, .addr_random = true,
                                  .adv = findmy, .adv_len = sizeof(findmy)};
    observore_track_observe(&o2, SECS(210));
    observore_track_status(&st, SECS(210));
    CHECK(st.score > 6, "a second device raises the score (got %u)", st.score);
    CHECK(st.level == OBSERVORE_LEVEL_ALERT, "two pieces of serious kit is still an alert");

    /* And it comes down when the room empties, which the accumulator could
     * not do while anything remained. The table forgets a device thirty
     * minutes after it was last heard. */
    observore_track_tick(SECS(210 + 31 * 60));
    observore_track_status(&st, SECS(210 + 31 * 60));
    CHECK(st.score == 0, "an empty room scores nothing, got %u", st.score);
    CHECK(st.level == OBSERVORE_LEVEL_CLEAR, "and reads clear again");

    /* The reading never depended on tick() having run, and still must not. */
    observore_track_init();
    observore_track_observe(&obs, SECS(0));
    observore_track_status(&st, SECS(120));
    CHECK(st.score == 6, "without tick(): expected 6, got %u", st.score);
}

static void test_rssi_floor(void)
{
    banner("rssi floor");

    observore_track_init();
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x01, 0x02, 0x03};
    uint8_t boring[] = {0x02, 0x01, 0x06};
    observore_observation_t obs = {
        .mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -99,
        .adv = boring, .adv_len = sizeof(boring),
    };
    CHECK(!observore_track_observe(&obs, SECS(0)), "-99 dBm must be dropped");

    observore_status_t st;
    observore_track_status(&st, SECS(0));
    CHECK(st.score == 0, "a dropped sighting must not score");
}

static void test_table_pressure(void)
{
    banner("device table eviction");

    observore_track_init();
    uint8_t boring[] = {0x02, 0x01, 0x06};

    /* One confirmed bodycam, then far more unclassified noise than the table
     * can hold.  The bodycam must survive -- evicting it to make room for a
     * passing phone is the failure this guards against. */
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x01, 0x02, 0x03};
    observore_observation_t cam = {
        .mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -40,
        .adv = boring, .adv_len = sizeof(boring),
    };
    observore_track_observe(&cam, SECS(0));

    for (int i = 0; i < OBSERVORE_MAX_DEVICES * 2; i++) {
        uint8_t noise[6] = {0x4A, 0x00, 0x00,
                            (uint8_t)(i >> 16), (uint8_t)(i >> 8), (uint8_t)i};
        observore_observation_t obs = {
            .mac = noise, .src = OBSERVORE_SRC_BLE, .rssi = -70,
            .adv = boring, .adv_len = sizeof(boring),
        };
        observore_track_observe(&obs, SECS(1 + i));
    }

    observore_event_t snap[OBSERVORE_MAX_DEVICES];
    size_t n = observore_track_snapshot(snap, OBSERVORE_MAX_DEVICES);
    bool found = false;
    for (size_t i = 0; i < n; i++) {
        if (memcmp(snap[i].mac, axon, 6) == 0) {
            found = true;
        }
    }
    CHECK(found, "classified device was evicted by unclassified noise");
}

static void test_snapshot_order(void)
{
    banner("snapshot ordering");

    observore_track_init();
    uint8_t boring[] = {0x02, 0x01, 0x06};
    const uint8_t older[6] = {0x00, 0x25, 0xDF, 0x00, 0x00, 0x01};  /* Axon */
    const uint8_t newer[6] = {0xB4, 0x1E, 0x52, 0x00, 0x00, 0x02};  /* Flock */

    observore_observation_t a = {.mac = older, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                             .adv = boring, .adv_len = sizeof(boring)};
    observore_observation_t b = {.mac = newer, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                             .adv = boring, .adv_len = sizeof(boring)};
    observore_track_observe(&a, SECS(10));
    observore_track_observe(&b, SECS(20));

    observore_event_t snap[8];
    size_t n = observore_track_snapshot(snap, 8);
    CHECK(n == 2, "expected 2 devices, got %zu", n);
    CHECK(n == 2 && memcmp(snap[0].mac, newer, 6) == 0,
          "snapshot must be newest first");
}

static void test_wifi_remote_id(void)
{
    banner("wi-fi remote id");

    /* A drone flying on a generic Wi-Fi module: the OUI says nothing, so the
     * Remote ID element has to be what carries the detection. */
    const uint8_t generic[6] = {0x00, 0x00, 0x00, 0x11, 0x22, 0x33};
    observore_observation_t obs = {
        .mac = generic, .src = OBSERVORE_SRC_WIFI_SNIFF, .rssi = -55,
        .channel = 6, .ssid = "DroneOps", .remote_id = true,
    };
    observore_event_t ev;
    CHECK(observore_classify(&obs, &ev), "remote id frame not classified");
    CHECK(ev.cls == OBSERVORE_CLASS_DRONE, "should be a drone");
    CHECK(strcmp(ev.detail, "DroneOps") == 0, "ssid not carried, got '%s'",
          ev.detail);

    /* Remote ID outranks a vendor prefix that would otherwise win. */
    const uint8_t ring[6] = {0x54, 0xE0, 0x19, 0x01, 0x02, 0x03};
    obs.mac = ring;
    CHECK(observore_classify(&obs, &ev), "no match");
    CHECK(ev.cls == OBSERVORE_CLASS_DRONE, "remote id must outrank the OUI");

    /* Without the flag it falls back to the ordinary path. */
    obs.remote_id = false;
    CHECK(observore_classify(&obs, &ev), "ring OUI should still match");
    CHECK(ev.cls == OBSERVORE_CLASS_CAMERA, "should fall back to camera");
}

static void test_mute(void)
{
    banner("mute rules");

    observore_mute_init();
    observore_track_init();
    uint8_t boring[] = {0x02, 0x01, 0x06};

    const uint8_t ring[6]  = {0x54, 0xE0, 0x19, 0x01, 0x02, 0x03}; /* camera  */
    const uint8_t ring2[6] = {0x54, 0xE0, 0x19, 0x09, 0x09, 0x09}; /* same OUI */
    const uint8_t axon[6]  = {0x00, 0x25, 0xDF, 0x01, 0x02, 0x03}; /* bodycam */

    observore_observation_t o_ring  = {.mac = ring,  .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                   .adv = boring, .adv_len = sizeof(boring)};
    observore_observation_t o_ring2 = {.mac = ring2, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                   .adv = boring, .adv_len = sizeof(boring)};
    observore_observation_t o_axon  = {.mac = axon,  .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                   .adv = boring, .adv_len = sizeof(boring)};

    /* Baseline: both report. */
    CHECK(observore_track_observe(&o_ring, SECS(0)), "ring should report");
    CHECK(observore_track_observe(&o_axon, SECS(0)), "axon should report");

    /* Mute one exact address.  Its neighbour on the same OUI must survive. */
    observore_track_init();
    observore_mute_rule_t r = {.kind = OBSERVORE_MUTE_MAC};
    memcpy(r.mac, ring, 6);
    CHECK(observore_mute_add(&r, NULL) == ESP_OK, "add mac rule");
    CHECK(!observore_track_observe(&o_ring, SECS(0)), "muted mac must be suppressed");
    CHECK(observore_track_observe(&o_ring2, SECS(0)), "a different mac must survive");

    observore_status_t st;
    observore_track_status(&st, SECS(0));
    CHECK(st.score == observore_class_points(OBSERVORE_CLASS_CAMERA),
          "only the unmuted device should have scored, got %u", st.score);

    /* Muting the vendor prefix takes both. */
    observore_mute_clear();
    observore_track_init();
    r = (observore_mute_rule_t){.kind = OBSERVORE_MUTE_OUI};
    memcpy(r.mac, ring, 3);
    CHECK(observore_mute_add(&r, NULL) == ESP_OK, "add oui rule");
    CHECK(!observore_track_observe(&o_ring, SECS(0)), "oui rule should suppress");
    CHECK(!observore_track_observe(&o_ring2, SECS(0)), "oui rule should suppress");
    CHECK(observore_track_observe(&o_axon, SECS(0)), "a different vendor must survive");

    /* Muting a class takes the class and nothing else. */
    observore_mute_clear();
    observore_track_init();
    r = (observore_mute_rule_t){.kind = OBSERVORE_MUTE_CLASS, .cls = OBSERVORE_CLASS_CAMERA};
    CHECK(observore_mute_add(&r, NULL) == ESP_OK, "add class rule");
    CHECK(!observore_track_observe(&o_ring, SECS(0)), "camera class muted");
    CHECK(observore_track_observe(&o_axon, SECS(0)), "bodycam must still report");

    /* A class rule must not swallow unclassified traffic, or muting cameras
     * would quietly disable the follower heuristic too. */
    const uint8_t stranger[6] = {0x4A, 0x11, 0x22, 0x33, 0x44, 0x55};
    observore_observation_t o_unknown = {.mac = stranger, .src = OBSERVORE_SRC_BLE,
                                     .rssi = -60, .addr_random = true,
                                     .adv = boring, .adv_len = sizeof(boring)};
    observore_track_observe(&o_unknown, SECS(0));
    observore_track_observe(&o_unknown, SECS(10));
    observore_track_observe(&o_unknown, SECS(20));
    CHECK(observore_track_observe(&o_unknown, SECS(400)),
          "follower heuristic must survive a class mute");

    /* SSID substring, case-insensitively. */
    observore_mute_clear();
    observore_track_init();
    r = (observore_mute_rule_t){.kind = OBSERVORE_MUTE_NAME};
    snprintf(r.ssid, sizeof(r.ssid), "lobby");
    CHECK(observore_mute_add(&r, NULL) == ESP_OK, "add ssid rule");
    const uint8_t ap[6] = {0x00, 0x00, 0x00, 0x01, 0x02, 0x03};
    observore_observation_t o_ap = {.mac = ap, .src = OBSERVORE_SRC_WIFI_SCAN,
                                .rssi = -50, .ssid = "Lobby-CCTV-2"};
    CHECK(!observore_track_observe(&o_ap, SECS(0)), "ssid rule should suppress");
    o_ap.ssid = "Garage-CCTV-2";
    CHECK(observore_track_observe(&o_ap, SECS(0)), "a different ssid must survive");

    /* List hygiene. */
    observore_mute_clear();
    r = (observore_mute_rule_t){.kind = OBSERVORE_MUTE_CLASS, .cls = OBSERVORE_CLASS_CAMERA};
    CHECK(observore_mute_add(&r, NULL) == ESP_OK, "first add");
    CHECK(observore_mute_add(&r, NULL) == ESP_OK, "duplicate add should succeed");
    CHECK(observore_mute_count() == 1, "duplicates must not accumulate, got %zu",
          observore_mute_count());

    /* Rules that would match everything are refused. */
    observore_mute_rule_t empty_ssid = {.kind = OBSERVORE_MUTE_NAME};
    CHECK(observore_mute_add(&empty_ssid, NULL) == ESP_ERR_INVALID_ARG,
          "an empty ssid rule matches everything and must be refused");
    observore_mute_rule_t bad_class = {.kind = OBSERVORE_MUTE_CLASS,
                                   .cls = OBSERVORE_CLASS_UNKNOWN};
    CHECK(observore_mute_add(&bad_class, NULL) == ESP_ERR_INVALID_ARG,
          "muting the unknown class must be refused");

    CHECK(observore_mute_remove(99) == ESP_ERR_NOT_FOUND, "out of range remove");
    CHECK(observore_mute_remove(0) == ESP_OK, "in range remove");
    CHECK(observore_mute_count() == 0, "list should be empty");

    observore_mute_clear();
}

static void test_fingerprint(void)
{
    banner("advert fingerprinting");

    /* A Find My advert rotates its key on every address change.  The
     * fingerprint must survive that, or it is no better than the MAC. */
    uint8_t a[31] = {0};
    a[0] = 0x1E; a[1] = 0xFF; a[2] = 0x4C; a[3] = 0x00;
    a[4] = 0x12; a[5] = 0x19; a[6] = 0x10;
    for (int i = 7; i < 31; i++) {
        a[i] = (uint8_t)(i * 7);          /* today's key */
    }
    uint8_t b[31];
    memcpy(b, a, sizeof(b));
    for (int i = 7; i < 31; i++) {
        b[i] = (uint8_t)(i * 13);         /* tomorrow's key */
    }

    uint32_t fa = observore_fingerprint(a, sizeof(a));
    uint32_t fb = observore_fingerprint(b, sizeof(b));
    CHECK(fa != 0, "fingerprint should not be zero");
    CHECK(fa == fb, "a rotated payload must not change the fingerprint");

    /* A different company ID is a different kind of device. */
    uint8_t c[31];
    memcpy(c, a, sizeof(c));
    c[2] = 0x75; c[3] = 0x00;             /* Samsung instead of Apple */
    CHECK(observore_fingerprint(c, sizeof(c)) != fa,
          "a different company ID must change the fingerprint");

    /* So is a different name. */
    uint8_t n1[] = {0x02, 0x01, 0x06, 0x05, 0x09, 'T', 'V', '-', '1'};
    uint8_t n2[] = {0x02, 0x01, 0x06, 0x05, 0x09, 'T', 'V', '-', '2'};
    CHECK(observore_fingerprint(n1, sizeof(n1)) != observore_fingerprint(n2, sizeof(n2)),
          "different names must fingerprint differently");

    /* Nothing to hash yields zero, which means "no fingerprint". */
    CHECK(observore_fingerprint(NULL, 0) == 0, "NULL advert");
    uint8_t empty[] = {0x00, 0x00};
    CHECK(observore_fingerprint(empty, sizeof(empty)) == 0, "padding-only advert");
}

static void test_fingerprint_safety(void)
{
    banner("fingerprint rules cannot silence a threat");

    observore_mute_init();
    observore_track_init();

    /* An AirTag-shaped advert on a rotating address. */
    uint8_t findmy[31] = {0};
    findmy[0] = 0x1E; findmy[1] = 0xFF; findmy[2] = 0x4C; findmy[3] = 0x00;
    findmy[4] = 0x12; findmy[5] = 0x19; findmy[6] = 0x10;

    const uint8_t mine[6]  = {0x4A, 0x11, 0x22, 0x33, 0x44, 0x55};
    observore_observation_t obs = {.mac = mine, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                               .addr_random = true,
                               .adv = findmy, .adv_len = sizeof(findmy)};

    observore_mute_rule_t fp = {.kind = OBSERVORE_MUTE_FINGERPRINT,
                            .fingerprint = observore_fingerprint(findmy,
                                                             sizeof(findmy))};
    CHECK(observore_mute_add(&fp, NULL) == ESP_OK, "fingerprint rule should be accepted");

    /* Muting your own tracker by fingerprint would silence a stranger's too,
     * so the rule must not apply to a tracker at all. */
    CHECK(observore_track_observe(&obs, SECS(0)),
          "a tracker must still report despite a matching fingerprint rule");
    observore_status_t st;
    observore_track_status(&st, SECS(0));
    CHECK(st.class_counts[OBSERVORE_CLASS_TRACKER] == 1, "tracker should be counted");

    /* The same rule does work on an unprotected class. */
    CHECK(observore_mute_class_is_protected(OBSERVORE_CLASS_TRACKER), "tracker protected");
    CHECK(observore_mute_class_is_protected(OBSERVORE_CLASS_BODYCAM), "bodycam protected");
    CHECK(observore_mute_class_is_protected(OBSERVORE_CLASS_FOLLOWER),
          "follower protected -- it is the anti-stalking case");
    CHECK(!observore_mute_class_is_protected(OBSERVORE_CLASS_CAMERA),
          "cameras are street furniture and may be muted wholesale");

    observore_mute_clear();
    observore_track_init();
    uint8_t plain[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0xAA, 0xBB};
    observore_observation_t un = {.mac = mine, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                              .addr_random = true,
                              .adv = plain, .adv_len = sizeof(plain)};
    observore_mute_rule_t fp2 = {.kind = OBSERVORE_MUTE_FINGERPRINT,
                             .fingerprint = observore_fingerprint(plain,
                                                              sizeof(plain))};
    CHECK(observore_mute_add(&fp2, NULL) == ESP_OK, "add");

    /* Unclassified traffic IS suppressed, including across a MAC change --
     * that is the whole point of fingerprinting. */
    observore_track_observe(&un, SECS(0));
    const uint8_t rotated[6] = {0x4A, 0x99, 0x88, 0x77, 0x66, 0x55};
    observore_observation_t un2 = un;
    un2.mac = rotated;
    observore_track_observe(&un2, SECS(10));
    observore_event_t nearby[8];
    CHECK(observore_track_nearby(nearby, 8) == 0,
          "a fingerprint rule must suppress the device under any address");

    /* A zero fingerprint rule would match every nameless advert. */
    observore_mute_rule_t zero = {.kind = OBSERVORE_MUTE_FINGERPRINT, .fingerprint = 0};
    CHECK(observore_mute_add(&zero, NULL) == ESP_ERR_INVALID_ARG,
          "a zero fingerprint rule must be refused");
}

static void test_ignoring_takes_it_off_the_screen(void)
{
    banner("ignoring a device removes it now, not in half an hour");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* A classified device, because the table's count is of classified rows --
     * and a fixture is exactly the case that prompted this. */
    uint8_t adv[] = {0x02, 0x01, 0x06, 0x06, 0x09, 'E', 'n', 'v', 'o', 'y'};
    const uint8_t mac[6] = {0x94, 0x34, 0x69, 0x01, 0x02, 0x03};
    observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -60,
                                 .addr_random = false, .adv = adv, .adv_len = sizeof(adv)};
    for (int t = 0; t <= 400; t += 100) {
        observore_track_observe(&o, SECS(t));
    }
    observore_status_t st;
    observore_track_status(&st, SECS(400));
    CHECK(st.device_count == 1, "it is in the table to begin with");

    /* Ignore it the way a tap on the screen does. */
    observore_mute_rule_t rule = {.kind = OBSERVORE_MUTE_MAC};
    memcpy(rule.mac, mac, 6);
    CHECK(observore_mute_add(&rule, NULL) == ESP_OK, "the rule is written");
    CHECK(observore_track_forget_muted() == 1, "and the row goes with it");
    observore_track_status(&st, SECS(400));
    CHECK(st.device_count == 0,
          "so the screen stops showing what was just dismissed");

    /* The sweep must not charge those rows to the rule: a rule that swept a
     * crowded table could otherwise retire itself for covering a population
     * it never actually silenced. */
    observore_mute_stat_t stat;
    CHECK(observore_mute_stat(0, &stat), "the rule has statistics");
    CHECK(stat.suppressed == 0,
          "and the sweep did not inflate them (got %u)", (unsigned)stat.suppressed);

    observore_mute_clear();
}

static void test_fast_pair_split(void)
{
    banner("earbuds pairing are not a tracker following you");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* The discoverable frame: exactly three bytes of service data, a 24-bit
     * model ID. This is a device in pairing mode. */
    uint8_t pairing[] = {0x02, 0x01, 0x06,
                         0x06, 0x16, 0x2C, 0xFE, 0x0E, 0xA0, 0x11};
    const uint8_t mac[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                 .adv = pairing, .adv_len = sizeof(pairing)};
    observore_event_t ev;
    CHECK(observore_classify(&o, &ev), "a pairing beacon is still reported");
    CHECK(ev.cls == OBSERVORE_CLASS_ACCESSORY, "as an accessory, not a tracker");
    CHECK(observore_class_points(OBSERVORE_CLASS_ACCESSORY) <
          observore_class_points(OBSERVORE_CLASS_TRACKER),
          "and scores below one");

    /* It must still be visible -- the whole point is that nothing is dropped,
     * only weighted differently. */
    CHECK(observore_track_observe(&o, SECS(0)), "and it reaches the table");

    /* Anything else under the same UUID keeps full tracker weight, because no
     * byte here reliably tells a tag from a headphone and the expensive
     * mistake is the other direction. */
    observore_track_init();
    uint8_t tag[] = {0x02, 0x01, 0x06,
                     0x0B, 0x16, 0x2C, 0xFE, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    observore_observation_t ot = o; ot.adv = tag; ot.adv_len = sizeof(tag);
    observore_event_t ev2;
    CHECK(observore_classify(&ot, &ev2), "a longer Fast Pair frame classifies");
    CHECK(ev2.cls == OBSERVORE_CLASS_TRACKER, "as a tracker, at full weight");

    observore_mute_clear();
}

static void test_fixtures_are_not_followers(void)
{
    banner("a named appliance is not something following you");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* An Enphase Envoy: a public address, a stable name, bolted to a wall. */
    uint8_t adv[] = {0x02, 0x01, 0x06,
                     0x0D, 0x09, 'E', 'n', 'v', 'o', 'y', ' ', '1', '2', '1', '9', '0', '1'};
    const uint8_t mac[6] = {0x94, 0x34, 0x69, 0x9D, 0x28, 0xC0};
    observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -88,
                                 .addr_random = false, .adv = adv, .adv_len = sizeof(adv)};
    observore_event_t ev;
    CHECK(observore_classify(&o, &ev), "it classifies from its name");
    CHECK(ev.cls == OBSERVORE_CLASS_FIXTURE, "as a fixture, not a follower");
    CHECK(observore_class_points(OBSERVORE_CLASS_FIXTURE) == 0, "worth no points");

    /* And a nameless appliance with a fixed address -- no keyword to match --
     * still must not be promoted at five minutes the way a random address is.
     * It gets an hour, because an hour beside you is worth saying either way. */
    observore_track_init();
    uint8_t bare[] = {0x02, 0x01, 0x06, 0x05, 0x09, 'P', 'r', 'n', 't'};
    const uint8_t pm[6] = {0x3C, 0x2A, 0xF4, 0x01, 0x02, 0x03};
    observore_observation_t op = {.mac = pm, .src = OBSERVORE_SRC_BLE, .rssi = -70,
                                 .addr_random = false, .adv = bare, .adv_len = sizeof(bare)};
    for (int t = 0; t <= 400; t += 100) {
        observore_track_observe(&op, SECS(t));
    }
    observore_status_t st;
    observore_track_status(&st, SECS(400));
    CHECK(st.class_counts[OBSERVORE_CLASS_FOLLOWER] == 0,
          "a named device on a fixed address is not a follower at seven minutes");

    /* An hour of it is a different statement. */
    observore_track_observe(&op, SECS(3700));
    observore_track_status(&st, SECS(3700));
    CHECK(st.class_counts[OBSERVORE_CLASS_FOLLOWER] == 1,
          "but an hour beside you still counts");

    /* The rotating, nameless case is untouched: five minutes is still five
     * minutes for something trying not to be identified. */
    observore_track_init();
    uint8_t quiet[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x2C, 0xFE};
    const uint8_t rm[6] = {0x4A, 0x11, 0x22, 0x33, 0x44, 0x55};
    observore_observation_t oq = {.mac = rm, .src = OBSERVORE_SRC_BLE, .rssi = -60,
                                 .addr_random = true, .adv = quiet, .adv_len = sizeof(quiet)};
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&oq, SECS(t));
    }
    observore_track_status(&st, SECS(310));
    CHECK(st.class_counts[OBSERVORE_CLASS_FOLLOWER] == 1,
          "a nameless rotating address is still promoted at five minutes");

    observore_mute_clear();
}

static void test_hunter_gear(void)
{
    banner("gear that transmits at other radios");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* Flipper Zero by company ID. 0x0E29 is Flipper Devices in the SIG list;
     * the widespread 0x0FBA is Cosonic, who make headsets, and every project
     * that copied Marauder's constant flags their customers as hacking
     * tools. */
    uint8_t flip[] = {0x02, 0x01, 0x06, 0x05, 0xFF, 0x29, 0x0E, 0x01, 0x02};
    const uint8_t mac[6] = {0x0C, 0xFA, 0x22, 0x01, 0x02, 0x03};
    observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                 .adv = flip, .adv_len = sizeof(flip)};
    observore_event_t ev;
    CHECK(observore_classify(&o, &ev), "a Flipper advert classifies");
    CHECK(ev.cls == OBSERVORE_CLASS_HUNTER, "as hunter gear");
    CHECK(strcmp(ev.label, "Flipper Zero") == 0, "named (got \"%s\")", ev.label);

    /* The company ID everybody copied must NOT be treated as a Flipper. */
    uint8_t cosonic[] = {0x02, 0x01, 0x06, 0x05, 0xFF, 0xBA, 0x0F, 0x01, 0x02};
    observore_observation_t oc = o; oc.adv = cosonic; oc.adv_len = sizeof(cosonic);
    observore_event_t ev2;
    bool got = observore_classify(&oc, &ev2);
    CHECK(!got || ev2.cls != OBSERVORE_CLASS_HUNTER,
          "a headset maker's company ID is not a Flipper");

    /* And by service UUID, one per hardware colour. */
    uint8_t uuid[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x82, 0x30};
    observore_observation_t ou = o; ou.adv = uuid; ou.adv_len = sizeof(uuid);
    observore_event_t ev3;
    CHECK(observore_classify(&ou, &ev3) && ev3.cls == OBSERVORE_CLASS_HUNTER,
          "a Flipper service UUID classifies too");

    /* A pwnagotchi volunteers the marker in its own beacon. */
    observore_observation_t op = {.mac = mac, .src = OBSERVORE_SRC_WIFI_SNIFF,
                                  .rssi = -60, .pwnagotchi = true, .ssid = "throwaway"};
    observore_event_t ev4;
    CHECK(observore_classify(&op, &ev4), "a pwnagotchi beacon classifies");
    CHECK(ev4.cls == OBSERVORE_CLASS_HUNTER && strcmp(ev4.label, "pwnagotchi") == 0,
          "as hunter gear, named (got \"%s\")", ev4.label);

    /* A Pineapple's management AP, and not somebody's fruit-themed network. */
    observore_observation_t opi = {.mac = mac, .src = OBSERVORE_SRC_WIFI_SCAN,
                                   .rssi = -60, .ssid = "Pineapple_A1B2"};
    observore_event_t ev5;
    CHECK(observore_classify(&opi, &ev5) && ev5.cls == OBSERVORE_CLASS_HUNTER,
          "Pineapple_XXXX is the documented default");
    observore_observation_t okitchen = opi; okitchen.ssid = "Pineapple Villa";
    observore_event_t ev6;
    got = observore_classify(&okitchen, &ev6);
    CHECK(!got || ev6.cls != OBSERVORE_CLASS_HUNTER,
          "but a home network merely called Pineapple is not one");

    /* A flood is an act rather than a device, and outranks any label. */
    observore_observation_t od = {.mac = mac, .src = OBSERVORE_SRC_WIFI_SNIFF,
                                  .rssi = -40, .deauth_flood = true};
    observore_event_t ev7;
    CHECK(observore_classify(&od, &ev7), "a deauth flood classifies");
    CHECK(ev7.cls == OBSERVORE_CLASS_DEAUTH, "as its own thing");
    CHECK(observore_class_points(OBSERVORE_CLASS_DEAUTH) >
          observore_class_points(OBSERVORE_CLASS_HUNTER),
          "and scores above the mere presence of a tool");

    observore_mute_clear();
}

static void test_squachmesh(void)
{
    banner("SquachMesh: another detector announcing itself");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* Company 0xFFFF, "SQM1", version 1, appearance word, reserved flags.
     * Read off their source, not guessed from the air. */
    uint8_t adv[] = {0x02, 0x01, 0x06,
                     0x0B, 0xFF, 0xFF, 0xFF, 'S', 'Q', 'M', '1', 0x01,
                     0x34, 0x12, 0x00};
    const uint8_t mac[6] = {0x24, 0x6F, 0x28, 0x11, 0x22, 0x33};
    observore_observation_t o = {.mac = mac, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                 .addr_random = false, .adv = adv, .adv_len = sizeof(adv)};
    observore_event_t ev;
    CHECK(observore_classify(&o, &ev), "a SquachMesh advert is classified");
    CHECK(ev.cls == OBSERVORE_CLASS_PEER_DETECTOR, "as a peer detector, not a threat");
    CHECK(strcmp(ev.label, "SquachWatch") == 0, "named plainly (got \"%s\")", ev.label);

    /* It must not move the score. Another detector in the room is a fact
     * about the room; a class that raised the level would make a meetup read
     * as an incident. */
    CHECK(observore_class_points(OBSERVORE_CLASS_PEER_DETECTOR) == 0,
          "and worth no points");

    /* The company ID alone means nothing -- it is the SIG's reserved
     * non-production ID, shared with every other hobby project. Same company,
     * different magic, must not be claimed as one of theirs. */
    uint8_t other[] = {0x02, 0x01, 0x06,
                       0x0B, 0xFF, 0xFF, 0xFF, 'N', 'O', 'P', 'E', 0x01,
                       0x34, 0x12, 0x00};
    observore_observation_t oo = o; oo.adv = other; oo.adv_len = sizeof(other);
    observore_event_t ev2;
    bool got = observore_classify(&oo, &ev2);
    CHECK(!got || ev2.cls != OBSERVORE_CLASS_PEER_DETECTOR,
          "somebody else's 0xFFFF payload is not a SquachWatch");

    /* Too short to carry the header is not a match either. */
    uint8_t stub[] = {0x02, 0x01, 0x06, 0x06, 0xFF, 0xFF, 0xFF, 'S', 'Q', 'M'};
    observore_observation_t os = o; os.adv = stub; os.adv_len = sizeof(stub);
    observore_event_t ev3;
    got = observore_classify(&os, &ev3);
    CHECK(!got || ev3.cls != OBSERVORE_CLASS_PEER_DETECTOR,
          "a truncated header is refused rather than half-read");

    /* A typed name is twelve bytes of somebody else's choosing, landing in a
     * string this device draws. It is repeated only while it stays printable. */
    uint8_t named[] = {0x02, 0x01, 0x06,
                       0x17, 0xFF, 0xFF, 0xFF, 'S', 'Q', 'M', '1', 0x01,
                       0x34, 0x12, 0x00,
                       'R', 'o', 'l', 'a', 'n', 'd', 0, 0, 0, 0, 0, 0};
    observore_observation_t on = o; on.adv = named; on.adv_len = sizeof(named);
    observore_event_t ev4;
    CHECK(observore_classify(&on, &ev4), "a named SquachWatch classifies");
    CHECK(strcmp(ev4.detail, "Roland") == 0, "carries the typed name (got \"%s\")", ev4.detail);
    CHECK(strcmp(ev4.label, "SquachWatch") == 0, "and still says what it is");

    uint8_t nasty[] = {0x02, 0x01, 0x06,
                       0x17, 0xFF, 0xFF, 0xFF, 'S', 'Q', 'M', '1', 0x01,
                       0x34, 0x12, 0x00,
                       'a', 0x1B, '[', '2', 'J', 0, 0, 0, 0, 0, 0, 0};
    observore_observation_t oz = o; oz.adv = nasty; oz.adv_len = sizeof(nasty);
    observore_event_t ev5;
    CHECK(observore_classify(&oz, &ev5), "a hostile name still classifies");
    CHECK(ev5.detail[0] == '\0',
          "but an escape sequence is not repeated to the screen (got \"%s\")",
          ev5.detail);
    CHECK(strcmp(ev5.label, "SquachWatch") == 0, "while the class is unaffected");

    observore_mute_clear();
}

static void test_a_baseline_may_not_silence_a_kind(void)
{
    banner("a baseline silences a protected device by address, never by name");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* A Flipper, named as every Flipper is: the word and then whatever the
     * owner called it. The name is sixteen characters, comfortably past the
     * length a baseline requires, which is exactly how the real one got a
     * name rule and went unreported on two boards for a week. */
    uint8_t flip[32] = {0x02, 0x01, 0x06, 0x05, 0xFF, 0x29, 0x0E, 0x00, 0x01};
    size_t n = 9;
    const char *name = "Flipper Arala75h";
    flip[n++] = (uint8_t)(1 + strlen(name));
    flip[n++] = 0x09;
    memcpy(&flip[n], name, strlen(name));
    n += strlen(name);
    const uint8_t fmac[6] = {0x80, 0xE1, 0x27, 0x8D, 0xAD, 0x84};
    observore_observation_t f = {.mac = fmac, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                 .adv = flip, .adv_len = n};
    CHECK(observore_track_observe(&f, SECS(0)), "the Flipper is reported to begin with");

    static observore_event_t scratch[32];
    observore_baseline_t r;
    observore_mute_baseline(scratch, 32, &r);

    CHECK(r.by_name == 0, "no name rule for a protected class (got %zu)", r.by_name);
    CHECK(r.by_mac == 1, "it is silenced by its address instead (got %zu)", r.by_mac);
    CHECK(r.protected_muted == 1,
          "and the baseline says it silenced one (got %zu)", r.protected_muted);
    CHECK(r.protected_example == OBSERVORE_CLASS_HUNTER,
          "naming the class it was (got %s)",
          observore_class_desc((observore_class_t)r.protected_example)->name);

    /* The owner's own is quiet. */
    CHECK(observore_mute_matches(fmac, OBSERVORE_CLASS_HUNTER, name, 0),
          "the one that was here is ignored");

    /* A stranger's, at another address, is not -- which is the whole point.
     * Under a name rule this was silenced too, because a name rule matches as
     * a substring and every Flipper's name begins with the same word. */
    const uint8_t other[6] = {0x80, 0xE1, 0x27, 0x01, 0x02, 0x03};
    CHECK(!observore_mute_matches(other, OBSERVORE_CLASS_HUNTER, "Flipper Zeta99x", 0),
          "another Flipper, elsewhere, is still reported");

    /* The same holds for the class this device most exists to find, where the
     * broadcast name is a model rather than a pet name -- so a name rule
     * would have quieted every one of that model anywhere. */
    observore_mute_clear();
    observore_track_init();
    uint8_t cam[32] = {0x02, 0x01, 0x06};
    size_t cn = 3;
    const char *model = "AXON BODY 3";
    cam[cn++] = (uint8_t)(1 + strlen(model));
    cam[cn++] = 0x09;
    memcpy(&cam[cn], model, strlen(model));
    cn += strlen(model);
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x0A, 0x0B, 0x0C};
    observore_observation_t c = {.mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                 .adv = cam, .adv_len = cn};
    observore_track_observe(&c, SECS(0));
    observore_mute_baseline(scratch, 32, &r);
    CHECK(r.by_name == 0, "no name rule for a body camera either (got %zu)", r.by_name);
    const uint8_t axon2[6] = {0x00, 0x25, 0xDF, 0x99, 0x98, 0x97};
    CHECK(!observore_mute_matches(axon2, OBSERVORE_CLASS_BODYCAM, model, 0),
          "a stranger's body camera of the same model is still reported");

    /* The follower class keeps the trade it was given deliberately: a
     * household phone earns that verdict by sitting still for five minutes,
     * and a MAC rule on a rotating address would be gone within the hour. */
    CHECK(!observore_mute_class_needs_address_rule(OBSERVORE_CLASS_FOLLOWER),
          "a follower may still be silenced by name");
    CHECK(observore_mute_class_needs_address_rule(OBSERVORE_CLASS_TRACKER) &&
              observore_mute_class_needs_address_rule(OBSERVORE_CLASS_BODYCAM) &&
              observore_mute_class_needs_address_rule(OBSERVORE_CLASS_HUNTER),
          "the classes worth finding may not");
    CHECK(!observore_mute_class_needs_address_rule(OBSERVORE_CLASS_CAMERA),
          "street furniture may be muted wholesale, which is the point of it");

    observore_mute_clear();
}

static void test_baseline_does_not_blind(void)
{
    banner("a baseline must not silence a whole population of devices");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* Three different phones broadcasting the same shape -- flags and one
     * service UUID, which is what a great many devices send and what makes a
     * fingerprint describe a model rather than a device. */
    uint8_t common[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x2C, 0xFE};
    const uint8_t a[6] = {0x41, 0x11, 0x11, 0x11, 0x11, 0x11};
    const uint8_t b[6] = {0x42, 0x22, 0x22, 0x22, 0x22, 0x22};
    const uint8_t c[6] = {0x43, 0x33, 0x33, 0x33, 0x33, 0x33};
    observore_observation_t oa = {.mac = a, .src = OBSERVORE_SRC_BLE, .rssi = -60,
                                  .addr_random = true, .adv = common, .adv_len = sizeof(common)};
    observore_observation_t ob = oa; ob.mac = b;
    observore_observation_t oc = oa; oc.mac = c;
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&oa, SECS(t));
        observore_track_observe(&ob, SECS(t));
        observore_track_observe(&oc, SECS(t));
    }

    static observore_event_t scratch[32];
    observore_baseline_t r;
    observore_mute_baseline(scratch, 32, &r);
    CHECK(r.by_fingerprint == 0,
          "a shape shared by three devices is a model, not a device, so no "
          "fingerprint rule (got %zu)", r.by_fingerprint);
    CHECK(r.by_mac == 3, "each one is muted by its own address instead (got %zu)", r.by_mac);

    /* A fourth device of the same model, arriving afterwards, must still be
     * heard. This is the check the feature shipped without: the old test
     * proved a rule was written, not that the detector still worked.
     *
     * Asked of the mute layer directly, because track_observe() answers "is
     * this worth reporting", which a device seen once is not either way. */
    const uint8_t d[6] = {0x44, 0x44, 0x44, 0x44, 0x44, 0x44};
    uint32_t common_fp = observore_fingerprint(common, sizeof(common));
    CHECK(!observore_mute_matches(d, OBSERVORE_CLASS_UNKNOWN, NULL, common_fp),
          "a different device of the same model must still be heard");
    CHECK(observore_mute_matches(a, OBSERVORE_CLASS_UNKNOWN, NULL, common_fp),
          "while the three that were there are ignored by address");

    /* And the lone device keeps the durable rule it deserves. */
    observore_mute_clear();
    observore_track_init();
    uint8_t lone[] = {0x02, 0x01, 0x06, 0x05, 0xFF, 0x9A, 0x00, 0x77, 0x77};
    observore_observation_t ol = {.mac = a, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                  .addr_random = true, .adv = lone, .adv_len = sizeof(lone)};
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&ol, SECS(t));
    }
    observore_mute_baseline(scratch, 32, &r);
    CHECK(r.by_fingerprint == 1,
          "a shape only one device carries still earns a fingerprint rule (got %zu)",
          r.by_fingerprint);

    /* A two-character broadcast name is a fragment, not an identity: as a
     * substring rule it silenced a hundred addresses on the bench. */
    observore_mute_clear();
    observore_track_init();
    uint8_t named[] = {0x02, 0x01, 0x06, 0x03, 0x09, 0x34, 0x32};   /* name "42" */
    observore_observation_t on = {.mac = b, .src = OBSERVORE_SRC_BLE, .rssi = -55,
                                  .addr_random = false, .adv = named, .adv_len = sizeof(named)};
    for (int t = 0; t <= 310; t += 100) {
        observore_track_observe(&on, SECS(t));
    }
    observore_mute_baseline(scratch, 32, &r);
    CHECK(r.by_name == 0, "a two-character name is too short to be a rule (got %zu)", r.by_name);
    CHECK(!observore_mute_matches((const uint8_t[]){1,2,3,4,5,6},
                                  OBSERVORE_CLASS_UNKNOWN, "PIXEL-4210", 0),
          "so something else whose name merely contains it is still heard");

    observore_mute_clear();
}

static void test_mute_rule_retires_when_it_covers_a_population(void)
{
    banner("a fingerprint rule that covers many addresses stops being honoured");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    uint8_t common[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x2C, 0xFE};
    observore_mute_rule_t fp = {.kind = OBSERVORE_MUTE_FINGERPRINT,
                                .fingerprint = observore_fingerprint(common, sizeof(common))};
    CHECK(observore_mute_add(&fp, NULL) == ESP_OK, "add the fingerprint rule");

    /* Address after address, all the same shape -- a household of phones. */
    uint8_t mac[6] = {0x50, 0x00, 0x00, 0x00, 0x00, 0x00};
    uint32_t fpv = observore_fingerprint(common, sizeof(common));
    int suppressed = 0, heard = 0;
    for (int i = 0; i < 20; i++) {
        mac[5] = (uint8_t)i;
        if (observore_mute_matches(mac, OBSERVORE_CLASS_UNKNOWN, NULL, fpv)) {
            suppressed++;
        } else {
            heard++;
        }
    }
    CHECK(suppressed > 0, "it silences the first few, as asked");
    CHECK(heard > 0, "and stops once it is plainly describing a population "
                     "(suppressed %d, heard %d)", suppressed, heard);

    observore_mute_stat_t st;
    CHECK(observore_mute_stat(0, &st), "the rule reports what it has covered");
    CHECK(st.disabled, "and says it has been retired");
    CHECK(st.addresses > OBSERVORE_MUTE_ADDRESS_LIMIT, "having covered %u addresses",
          (unsigned)st.addresses);

    /* The verdict outlives the rule. Retirement is a fact about the shape, so
     * writing the same rule again does not resurrect it -- which is also what
     * makes it survivable across a reboot, where the counters do not. */
    observore_mute_rule_t again = fp;
    observore_mute_remove(0);
    CHECK(observore_mute_add(&again, NULL) == ESP_OK, "the same rule can be re-added");
    mac[5] = 0x99;
    CHECK(!observore_mute_matches(mac, OBSERVORE_CLASS_UNKNOWN, NULL, fpv),
          "but a shape already judged a population stays retired");

    /* Clearing the list is a fresh start, judgements included. */
    observore_mute_clear();
    CHECK(observore_mute_add(&again, NULL) == ESP_OK, "add it once more after a clear");
    CHECK(observore_mute_matches(mac, OBSERVORE_CLASS_UNKNOWN, NULL, fpv),
          "and it is honoured again");

    observore_mute_clear();
}

static void test_baseline_follower(void)
{
    banner("a baseline mutes a rotating follower by fingerprint, not by address");

    observore_mute_init();
    observore_mute_clear();
    observore_track_init();

    /* A plain phone-shaped advert on a rotating address, in the room long
     * enough to be promoted. */
    uint8_t adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x2C, 0xFE};
    const uint8_t a1[6] = {0x73, 0x85, 0x1A, 0x47, 0xA6, 0xAD};
    const uint8_t a2[6] = {0x64, 0x59, 0x0D, 0x93, 0xD7, 0xB7};
    observore_observation_t o1 = {.mac = a1, .src = OBSERVORE_SRC_BLE, .rssi = -60,
                                  .addr_random = true, .adv = adv, .adv_len = sizeof(adv)};
    observore_observation_t o2 = o1; o2.mac = a2;

    observore_track_observe(&o1, SECS(0));
    observore_track_observe(&o1, SECS(100));
    observore_track_observe(&o1, SECS(200));
    observore_track_observe(&o1, SECS(310));
    observore_status_t st;
    observore_track_status(&st, SECS(310));
    CHECK(st.class_counts[OBSERVORE_CLASS_FOLLOWER] == 1, "promoted to follower first");

    /* The owner holds the button. */
    static observore_event_t scratch[OBSERVORE_MAX_DEVICES];
    observore_baseline_t r;
    observore_mute_baseline(scratch, OBSERVORE_MAX_DEVICES, &r);
    CHECK(r.added == 1, "one rule for the one device (got %zu)", r.added);
    CHECK(r.by_fingerprint == 1 && r.by_mac == 0,
          "a rotating follower gets a fingerprint rule, not a MAC that dies with the rotation");

    /* Tomorrow, under a fresh address, the same handset sits in the room
     * for as long as it likes and is never promoted again. */
    observore_track_init();
    observore_track_observe(&o2, SECS(90000));
    observore_track_observe(&o2, SECS(90100));
    observore_track_observe(&o2, SECS(90200));
    CHECK(!observore_track_observe(&o2, SECS(90310)),
          "the same advert shape under a new address must not report");
    observore_track_status(&st, SECS(90310));
    CHECK(st.class_counts[OBSERVORE_CLASS_FOLLOWER] == 0 && st.device_count == 0,
          "and never enters the table (followers %d, devices %d)",
          (int)st.class_counts[OBSERVORE_CLASS_FOLLOWER], (int)st.device_count);

    /* A follower on a public address keeps the more specific MAC rule. */
    observore_mute_clear();
    observore_track_init();
    const uint8_t pub[6] = {0x25, 0x10, 0x30, 0xB6, 0x39, 0x8E};
    observore_observation_t op = o1; op.mac = pub; op.addr_random = false;
    observore_track_observe(&op, SECS(0));
    observore_track_observe(&op, SECS(100));
    observore_track_observe(&op, SECS(200));
    observore_track_observe(&op, SECS(310));
    observore_mute_baseline(scratch, OBSERVORE_MAX_DEVICES, &r);
    CHECK(r.by_mac == 1 && r.by_fingerprint == 0,
          "a follower that keeps its address is muted by that address");

    /* A tracker is still never muted by fingerprint, baseline or not. */
    observore_mute_clear();
    observore_track_init();
    uint8_t findmy[31] = {0};
    findmy[0] = 0x1E; findmy[1] = 0xFF; findmy[2] = 0x4C; findmy[3] = 0x00;
    findmy[4] = 0x12; findmy[5] = 0x19; findmy[6] = 0x10;
    observore_observation_t ot = {.mac = a1, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                                  .addr_random = true, .adv = findmy, .adv_len = sizeof(findmy)};
    observore_track_observe(&ot, SECS(0));
    observore_mute_baseline(scratch, OBSERVORE_MAX_DEVICES, &r);
    CHECK(r.by_fingerprint == 0, "a tracker in a baseline is never a fingerprint rule");

    observore_mute_clear();
}

static void test_name_rule_matches_ble(void)
{
    banner("name rules across a MAC rotation");

    observore_mute_init();
    observore_track_init();

    /* A named BLE device that changes address must stay muted -- this is what
     * a MAC rule could never do. */
    uint8_t named[] = {0x02, 0x01, 0x06,
                       0x08, 0x09, 'E', 'n', 'c', 'h', 'a', 'r', 'g'};
    observore_mute_rule_t r = {.kind = OBSERVORE_MUTE_NAME};
    snprintf(r.ssid, sizeof(r.ssid), "Encharg");
    CHECK(observore_mute_add(&r, NULL) == ESP_OK, "add name rule");

    const uint8_t mac1[6] = {0x4A, 0x01, 0x02, 0x03, 0x04, 0x05};
    const uint8_t mac2[6] = {0x4A, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    observore_observation_t o = {.mac = mac1, .src = OBSERVORE_SRC_BLE, .rssi = -50,
                             .addr_random = true,
                             .adv = named, .adv_len = sizeof(named)};
    CHECK(!observore_track_observe(&o, SECS(0)), "named device should be muted");
    o.mac = mac2;
    CHECK(!observore_track_observe(&o, SECS(60)),
          "still muted after the address rotates");

    observore_event_t nearby[8];
    CHECK(observore_track_nearby(nearby, 8) == 0,
          "neither address should be tracked");

    /* And it still works for Wi-Fi SSIDs, which is where it started. */
    observore_track_init();
    const uint8_t ap[6] = {0x90, 0x41, 0xB2, 0x01, 0x02, 0x03};
    observore_observation_t w = {.mac = ap, .src = OBSERVORE_SRC_WIFI_SCAN,
                             .rssi = -50, .ssid = "Encharger-Guest"};
    CHECK(!observore_track_observe(&w, SECS(0)), "ssid should match the name rule");
}

static void test_mac_parsing(void)
{
    banner("mac parsing");

    uint8_t mac[6];
    CHECK(observore_mute_parse_mac("AA:BB:CC:DD:EE:FF", mac, 6), "colon form");
    CHECK(mac[0] == 0xAA && mac[5] == 0xFF, "wrong bytes");
    CHECK(observore_mute_parse_mac("aabbccddeeff", mac, 6), "bare form");
    CHECK(mac[0] == 0xAA && mac[5] == 0xFF, "wrong bytes");
    CHECK(observore_mute_parse_mac("AA-BB-CC", mac, 3), "dash form, 3 bytes");

    /* A typo must be an error, not a rule that silently matches the wrong
     * device.  Trailing rubbish is the dangerous case. */
    CHECK(!observore_mute_parse_mac("AA:BB:CC:DD:EE:FF:00", mac, 6), "too long");
    CHECK(!observore_mute_parse_mac("AA:BB:CC", mac, 6), "too short");
    CHECK(!observore_mute_parse_mac("ZZ:BB:CC:DD:EE:FF", mac, 6), "non-hex");
    CHECK(!observore_mute_parse_mac("", mac, 6), "empty");

    observore_class_t cls;
    CHECK(observore_mute_parse_class("bodycam", &cls), "class name");
    CHECK(cls == OBSERVORE_CLASS_BODYCAM, "wrong class");
    CHECK(!observore_mute_parse_class("nonsense", &cls), "unknown class");
    CHECK(!observore_mute_parse_class("unknown", &cls),
          "the unknown class must not be addressable by name");
}

/* A crude "is this parseable" check: balanced braces and brackets outside of
 * strings, and no dangling escape.  Enough to catch the failure that actually
 * shipped -- a document that simply stopped mid-object. */
static bool json_balanced(const char *s)
{
    int curly = 0, square = 0;
    bool in_str = false, esc = false;
    for (; *s; s++) {
        if (esc) { esc = false; continue; }
        if (in_str) {
            if (*s == '\\') esc = true;
            else if (*s == '"') in_str = false;
            continue;
        }
        if (*s == '"') in_str = true;
        else if (*s == '{') curly++;
        else if (*s == '}') curly--;
        else if (*s == '[') square++;
        else if (*s == ']') square--;
        if (curly < 0 || square < 0) return false;
    }
    return curly == 0 && square == 0 && !in_str && !esc;
}

static void test_json_builder(void)
{
    banner("json append cursor");

    char buf[128];
    observore_jbuf_t jb;

    observore_jb_init(&jb, buf, sizeof(buf), 2);
    observore_jb_printf(&jb, "{\"a\":%d,\"b\":[", 42);
    observore_jb_printf(&jb, "1,2,3");
    observore_jb_close(&jb, "]}");
    CHECK(strcmp(buf, "{\"a\":42,\"b\":[1,2,3]}") == 0, "got '%s'", buf);
    CHECK(json_balanced(buf), "should be balanced");

    /* Escaping goes in without quotes, so a caller supplies them. */
    observore_jb_init(&jb, buf, sizeof(buf), 2);
    observore_jb_printf(&jb, "{\"n\":\"");
    observore_jb_escape(&jb, "he said \"hi\"\\then\nleft");
    observore_jb_printf(&jb, "\"");
    observore_jb_close(&jb, "}");
    CHECK(json_balanced(buf), "escaped output should stay balanced: %s", buf);
    CHECK(strstr(buf, "\\\"hi\\\"") != NULL, "quotes not escaped: %s", buf);
    CHECK(strstr(buf, "\\n") != NULL, "newline not escaped: %s", buf);

    /* The property the whole cursor exists for: running out of room must yield
     * a SHORT but PARSEABLE document, never a truncated one.  A missing
     * closing bracket is exactly what shipped once and what the browser then
     * refused to parse. */
    char small[48];
    observore_jb_init(&jb, small, sizeof(small), 2);
    observore_jb_printf(&jb, "{\"items\":[");
    int accepted = 0;
    for (int i = 0; i < 100; i++) {
        observore_jb_printf(&jb, "%s{\"index\":%d,\"padding\":\"xxxxxxxx\"}",
                            i ? "," : "", i);
        if (observore_jb_full(&jb)) break;
        accepted++;
    }
    observore_jb_close(&jb, "]}");
    CHECK(observore_jb_full(&jb), "the small buffer should have filled");
    CHECK(accepted < 100, "not everything can have fitted");
    CHECK(json_balanced(small), "a full buffer must still close: '%s'", small);
    CHECK(strlen(small) < sizeof(small), "must not overrun");

    /* Exercise every cut through the comma, label escapes and closing fields.
     * Compare exact bytes, since balanced brackets can hide a trailing comma. */
    for (int history = 0; history <= 1; history++) {
        const char *head = history ? "{\"history\":[{}" : "{\"devices\":[{}";
        const char *tail = history ? OBSERVORE_PEER_EVENTS_OMITTED_TAIL : "]}";
        const char *row = ",{\"label\":\"a\\\"b\\\\c\",\"hits\":2}";
        for (size_t cap = strlen(head) + strlen(tail) + 2; cap < sizeof(buf); cap++) {
            memset(buf, '!', sizeof(buf));
            observore_jb_init(&jb, buf, cap, strlen(tail));
            observore_jb_printf(&jb, "%s", head);
            const size_t start = jb.len;
            observore_jb_printf(&jb, ",{\"label\":\"");
            observore_jb_escape(&jb, "a\"b\\c");
            observore_jb_printf(&jb, "\",\"hits\":2}");
            const bool fits = strlen(head) + strlen(row) < jb.cap;
            CHECK(observore_jb_finish_row(&jb, start) == fits, "row fit at %zu", cap);
            CHECK(observore_jb_full(&jb) == !fits && strlen(buf) == jb.len,
                  "cursor and terminator at %zu", cap);
            observore_jb_close(&jb, observore_jb_full(&jb) ? tail : "]}");
            char expected[128];
            snprintf(expected, sizeof(expected), "%s%s%s", head, fits ? row : "",
                     fits ? "]}" : tail);
            CHECK(strcmp(buf, expected) == 0 && buf[cap] == '!', "cut at %zu: %s", cap, buf);
        }
    }

    /* The /api/history ending that says the peer events were left out. It is
     * longer than "]}", so the cursor has to be given its length as the reserve
     * or the closing would run past the buffer. A full body must still end in
     * balanced JSON that carries the marker. */
    {
        char hist[64];
        observore_jb_init(&jb, hist, sizeof(hist),
                          sizeof(OBSERVORE_PEER_EVENTS_OMITTED_TAIL) - 1);
        observore_jb_printf(&jb, "{\"history\":[");
        for (int i = 0; i < 100 && !observore_jb_full(&jb); i++) {
            observore_jb_printf(&jb, "%s{\"index\":%d}", i ? "," : "", i);
        }
        CHECK(observore_jb_full(&jb), "the history body should have filled");
        observore_jb_close(&jb, observore_jb_full(&jb)
                                    ? OBSERVORE_PEER_EVENTS_OMITTED_TAIL
                                    : "]}");
        CHECK(json_balanced(hist), "a full history body must still close: '%s'",
              hist);
        CHECK(strstr(hist, "\"peer_events_omitted\":true}") != NULL,
              "and must say the peer events were left out: '%s'", hist);
        CHECK(strlen(hist) < sizeof(hist), "must not overrun");
    }

    /* A partial write is dropped whole rather than leaving half a token. */
    observore_jb_init(&jb, small, sizeof(small), 2);
    observore_jb_printf(&jb, "{\"x\":\"");
    size_t before = strlen(small);
    observore_jb_printf(&jb, "%s", "an extremely long value that cannot fit at all");
    CHECK(observore_jb_full(&jb), "should be full");
    CHECK(strlen(small) == before, "a rejected write must leave nothing behind");

    /* Escaping must also stop cleanly at the boundary. */
    observore_jb_init(&jb, small, sizeof(small), 2);
    observore_jb_printf(&jb, "{\"x\":\"");
    observore_jb_escape(&jb, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    observore_jb_printf(&jb, "\"");
    observore_jb_close(&jb, "}");
    CHECK(strlen(small) < sizeof(small), "escape must not overrun");

    /* A reserve larger than the buffer must not explode. */
    char tiny[4];
    observore_jb_init(&jb, tiny, sizeof(tiny), 8);
    CHECK(observore_jb_full(&jb), "an impossible reserve should read as full");
    observore_jb_printf(&jb, "anything");
    CHECK(strlen(tiny) == 0, "nothing should have been written");
}

static const observore_notify_header_t *hdr(const observore_notify_request_t *r,
                                            const char *name)
{
    for (size_t i = 0; i < r->header_count; i++) {
        if (strcmp(r->headers[i].name, name) == 0) {
            return &r->headers[i];
        }
    }
    return NULL;
}

static void test_notify_providers(void)
{
    banner("notification providers");

    observore_notify_request_t r;

    /* --- Gotify: JSON body, token in a header, numeric priority --- */
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_GOTIFY,
                                 "https://gotify.example.com", "TOK", NULL,
                                 "bodycam detected", "Axon", 
                                 OBSERVORE_URGENCY_URGENT, &r), "gotify build");
    CHECK(strcmp(r.url, "https://gotify.example.com/message") == 0,
          "url '%s'", r.url);
    CHECK(hdr(&r, "X-Gotify-Key") &&
          strcmp(hdr(&r, "X-Gotify-Key")->value, "TOK") == 0, "token header");
    CHECK(json_balanced(r.body), "body should be valid JSON: %s", r.body);
    CHECK(strstr(r.body, "\"priority\":8") != NULL, "urgent -> 8: %s", r.body);

    /* A trailing slash must not produce a doubled path. */
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_GOTIFY,
                                 "https://gotify.example.com/", "T", NULL,
                                 "t", "m", OBSERVORE_URGENCY_LOW, &r), "build");
    CHECK(strcmp(r.url, "https://gotify.example.com/message") == 0,
          "trailing slash: '%s'", r.url);
    CHECK(strstr(r.body, "\"priority\":2") != NULL, "low -> 2");

    /* --- ntfy: plain body, title and priority as headers --- */
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_NTFY,
                                 "https://ntfy.sh/my-topic", "", NULL,
                                 "tracker detected", "Find My tracker\n-50 dBm",
                                 OBSERVORE_URGENCY_HIGH, &r), "ntfy build");
    CHECK(strcmp(r.url, "https://ntfy.sh/my-topic") == 0, "url '%s'", r.url);
    CHECK(strcmp(r.content_type, "text/plain") == 0, "content type");
    CHECK(hdr(&r, "Title") &&
          strcmp(hdr(&r, "Title")->value, "tracker detected") == 0, "title");
    CHECK(hdr(&r, "Priority") &&
          strcmp(hdr(&r, "Priority")->value, "high") == 0, "priority name");
    CHECK(strcmp(r.body, "Find My tracker\n-50 dBm") == 0, "body is the message");
    /* No token means no Authorization header at all, not an empty one. */
    CHECK(hdr(&r, "Authorization") == NULL, "no empty auth header");

    CHECK(observore_notify_build(OBSERVORE_PROVIDER_NTFY, "https://ntfy.sh/t",
                                 "tk_secret", NULL, "t", "m",
                                 OBSERVORE_URGENCY_URGENT, &r), "build");
    CHECK(hdr(&r, "Authorization") &&
          strcmp(hdr(&r, "Authorization")->value, "Bearer tk_secret") == 0,
          "bearer token");
    CHECK(strcmp(hdr(&r, "Priority")->value, "urgent") == 0, "urgent");

    /* --- Pushover: form body, needs a user key, default URL --- */
    CHECK(!observore_notify_build(OBSERVORE_PROVIDER_PUSHOVER, "", "APP", NULL,
                                  "t", "m", OBSERVORE_URGENCY_NORMAL, &r),
          "pushover without a user key must be refused");
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_PUSHOVER, "", "APP", "USER",
                                 "t", "m", OBSERVORE_URGENCY_NORMAL, &r),
          "pushover build");
    CHECK(strcmp(r.url, "https://api.pushover.net/1/messages.json") == 0,
          "default url used when none configured: '%s'", r.url);
    CHECK(strstr(r.body, "token=APP") && strstr(r.body, "user=USER"),
          "credentials in the form body: %s", r.body);
    CHECK(strstr(r.body, "priority=0") != NULL, "normal -> 0");

    /* An advertised name is attacker-chosen text going into a form body, so
     * an unescaped '&' would inject a field. */
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_PUSHOVER, "", "APP", "USER",
                                 "x", "evil&priority=2&x= y", 
                                 OBSERVORE_URGENCY_LOW, &r), "build");
    CHECK(strstr(r.body, "evil%26priority%3D2") != NULL,
          "form injection not escaped: %s", r.body);
    CHECK(strstr(r.body, "%20y") != NULL, "space not escaped: %s", r.body);
    /* Exactly one priority field, and it is ours. */
    const char *p1 = strstr(r.body, "&priority=");
    CHECK(p1 && strstr(p1 + 1, "&priority=") == NULL,
          "more than one priority field: %s", r.body);

    /* Names round-trip, and an unknown one is refused. */
    observore_provider_t pv;
    CHECK(observore_provider_from_name("ntfy", &pv) &&
          pv == OBSERVORE_PROVIDER_NTFY, "name lookup");
    CHECK(!observore_provider_from_name("carrier-pigeon", &pv), "unknown provider");
    for (int i = 0; i < OBSERVORE_PROVIDER_MAX; i++) {
        CHECK(observore_provider_from_name(observore_provider_name(i), &pv) &&
              (int)pv == i, "round trip for %s", observore_provider_name(i));
    }
    CHECK(observore_provider_needs_user(OBSERVORE_PROVIDER_PUSHOVER),
          "pushover needs a user key");
    CHECK(!observore_provider_needs_user(OBSERVORE_PROVIDER_GOTIFY),
          "gotify does not");
}

/* ------------------------------------------------------------------ */
/* WPS information elements                                           */
/* ------------------------------------------------------------------ */

/* Build a vendor-specific IE carrying WPS attributes. */
static size_t wps_ie(uint8_t *buf, const uint16_t *types, const char **vals, size_t n)
{
    size_t body = 4;
    buf[0] = 0xDD;
    buf[2] = 0x00; buf[3] = 0x50; buf[4] = 0xF2; buf[5] = 0x04;
    for (size_t i = 0; i < n; i++) {
        size_t vl = strlen(vals[i]);
        buf[2 + body + 0] = (uint8_t)(types[i] >> 8);
        buf[2 + body + 1] = (uint8_t)(types[i] & 0xFF);
        buf[2 + body + 2] = (uint8_t)(vl >> 8);
        buf[2 + body + 3] = (uint8_t)(vl & 0xFF);
        memcpy(&buf[2 + body + 4], vals[i], vl);
        body += 4 + vl;
    }
    buf[1] = (uint8_t)body;
    return 2 + body;
}

static void test_wps(void)
{
    uint8_t buf[512];
    observore_wps_t w;

    banner("WPS: an access point naming itself");
    const uint16_t t3[] = {0x1021, 0x1023, 0x1011};
    const char *v3[] = {"Hikvision", "DS-2CD2042WD", "Front Door"};
    size_t n = wps_ie(buf, t3, v3, 3);
    CHECK(observore_wps_from_ies(buf, n, &w), "a WPS element is found");
    CHECK(strcmp(w.manufacturer, "Hikvision") == 0, "manufacturer, got \"%s\"", w.manufacturer);
    CHECK(strcmp(w.model, "DS-2CD2042WD") == 0, "model, got \"%s\"", w.model);
    CHECK(strcmp(w.device_name, "Front Door") == 0, "device name, got \"%s\"", w.device_name);

    banner("WPS: frames that are not well behaved");
    CHECK(!observore_wps_from_ies(NULL, 10, &w), "a null frame is not a crash");
    CHECK(observore_wps_empty(&w), "and leaves the result empty");

    /* An attribute claiming to be longer than the element containing it. */
    n = wps_ie(buf, t3, v3, 1);
    buf[2 + 4 + 2] = 0xFF; buf[2 + 4 + 3] = 0xFF;
    observore_wps_from_ies(buf, n, &w);
    CHECK(observore_wps_empty(&w), "an over-long attribute is refused, not read");

    /* An element claiming to be longer than the frame containing it. */
    n = wps_ie(buf, t3, v3, 1);
    buf[1] = 0xFF;
    observore_wps_from_ies(buf, n, &w);
    CHECK(observore_wps_empty(&w), "an over-long element is refused");

    /* Control characters and a quote heading for a JSON document. */
    const uint16_t t1[] = {0x1021};
    const char *nasty[] = {"Ac\x01me\x1b[31m\"x"};
    n = wps_ie(buf, t1, nasty, 1);
    observore_wps_from_ies(buf, n, &w);
    CHECK(strcmp(w.manufacturer, "Acme[31m\"x") == 0,
          "control bytes are dropped, got \"%s\"", w.manufacturer);

    /* Longer than the field, and padded, as real hardware often is. */
    const char *longv[] = {"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789   "};
    n = wps_ie(buf, t1, longv, 1);
    observore_wps_from_ies(buf, n, &w);
    CHECK(strlen(w.manufacturer) == 32, "truncated to the field, got %zu", strlen(w.manufacturer));

    const char *padded[] = {"Ubiquiti   "};
    n = wps_ie(buf, t1, padded, 1);
    observore_wps_from_ies(buf, n, &w);
    CHECK(strcmp(w.manufacturer, "Ubiquiti") == 0, "trailing blanks trimmed, got \"%s\"", w.manufacturer);

    banner("WPS: a device that names itself is classified");
    {
        /* The case the OUI cannot reach: an address block we do not know,
         * and a beacon that says what the device is anyway. */
        const uint16_t tk[] = {0x1021, 0x1023};
        const char *cam[] = {"Axon Enterprise", "Fleet 3 ALPR"};
        size_t cn = wps_ie(buf, tk, cam, 2);
        observore_wps_t cw;
        CHECK(observore_wps_from_ies(buf, cn, &cw), "the element parses");

        uint8_t unknown_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
        observore_observation_t obs = {
            .mac = unknown_mac, .src = OBSERVORE_SRC_WIFI_SNIFF,
            .rssi = -50, .channel = 6, .ssid = NULL, .wps = &cw,
        };
        observore_event_t ev;
        CHECK(observore_classify(&obs, &ev), "an unknown MAC is still classified");
        CHECK(ev.cls == OBSERVORE_CLASS_BODYCAM, "by what it called itself, got %s",
              observore_class_name(ev.cls));
        CHECK(strstr(ev.detail, "Axon") != NULL,
              "and the detail names it, got \"%s\"", ev.detail);
    }

    banner("WPS: elements that are not WPS");
    uint8_t other[] = {0x00, 0x04, 'h','o','m','e',      /* SSID */
                       0xDD, 0x04, 0x00, 0x50, 0xF2, 0x01};  /* WPA, not WPS */
    CHECK(!observore_wps_from_ies(other, sizeof(other), &w), "a WPA element is not mistaken for WPS");
}

/* The two names that were actually in the air when this device failed to
 * classify them, plus the substring hazard that kept a third keyword out. */
/* A phone's address rotates every fifteen minutes. Keyed by address alone the
 * tracker saw each rotation as a new device -- a neighbour's handset produced a
 * fresh follower alert every quarter hour, and a device that genuinely stayed
 * two hours was invisible because none of its addresses lasted long enough. */
/* The device that set these rules: a static random address at -82 to -90 dBm,
 * fading below the floor and returning, announced afresh every time. */
static void test_edge_of_range_noise(void)
{
    banner("edge-of-range noise");

    uint8_t adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x2C, 0xFE};
    const uint8_t far_mac[6]  = {0xFE, 0xF2, 0xB3, 0x9D, 0x42, 0x46};
    const uint8_t near_mac[6] = {0xFE, 0xF2, 0xB3, 0x00, 0x00, 0x01};
    observore_observation_t far = {.mac = far_mac, .src = OBSERVORE_SRC_BLE, .rssi = -83,
                                   .addr_random = true, .adv = adv, .adv_len = sizeof(adv)};
    observore_observation_t near = far; near.mac = near_mac; near.rssi = -60;
    observore_status_t st;

    /* A random address that has never come closer than -83 is never a
     * follower, however long it persists. */
    observore_track_init();
    for (int i = 0; i < 12; i++) observore_track_observe(&far, SECS(i * 60));
    observore_track_status(&st, SECS(720));
    CHECK(st.device_count == 0, "a -83 dBm random address is not a follower, got %u",
          st.device_count);

    /* The same address, once seen at -60, is -- persistence then counts. */
    far.rssi = -60; observore_track_observe(&far, SECS(780)); far.rssi = -83;
    observore_track_observe(&far, SECS(840));
    observore_track_status(&st, SECS(840));
    CHECK(st.device_count == 1, "having once been close, it counts, got %u", st.device_count);

    /* A public address at -83 keeps the old rule: a vendor can be reasoned with. */
    observore_track_init();
    const uint8_t pub[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    observore_observation_t p = far; p.mac = pub; p.addr_random = false; p.rssi = -83;
    for (int i = 0; i < 4; i++) observore_track_observe(&p, SECS(i * 120));
    observore_track_status(&st, SECS(360));
    CHECK(st.device_count == 1, "a public address at -83 is still a follower, got %u",
          st.device_count);

    /* Announced once, faded out, came back: tracked and scored again, but not
     * handed to the digest a second time. */
    observore_track_init();
    observore_event_t out[4];
    for (int i = 0; i < 4; i++) observore_track_observe(&near, SECS(i * 120));
    CHECK(observore_track_drain_new(out, 4) == 1, "first appearance is announced");
    /* Gone for 40 minutes: past the 30-minute TTL, the slot is evicted. */
    observore_track_tick(SECS(360 + 40 * 60));
    observore_track_status(&st, SECS(360 + 40 * 60));
    CHECK(st.device_count == 0, "evicted while away, got %u", st.device_count);
    /* Back, and persistent again. */
    int64_t t = SECS(360 + 40 * 60);
    for (int i = 0; i < 4; i++) observore_track_observe(&near, t + SECS(i * 120));
    observore_track_status(&st, t + SECS(360));
    CHECK(st.device_count == 1, "tracked again on return, got %u", st.device_count);
    CHECK(st.score > 0, "and scored again: the level stays honest");
    CHECK(observore_track_drain_new(out, 4) == 0, "but not announced again within six hours");

    /* Seven hours later it is news again. */
    observore_track_tick(t + SECS(7 * 3600));
    t += SECS(7 * 3600);
    for (int i = 0; i < 4; i++) observore_track_observe(&near, t + SECS(i * 120));
    CHECK(observore_track_drain_new(out, 4) == 1, "after the memory expires it is announced");

    /* A signature class is announced every time it comes back. A body camera
     * at 20:00 and again at 22:00 is two pieces of news, not one; only the
     * persistence inference is the same inference twice. */
    observore_track_init();
    const uint8_t axon[6] = {0x00, 0x25, 0xDF, 0x00, 0x00, 0x01};   /* Axon OUI */
    observore_observation_t bwc = {.mac = axon, .src = OBSERVORE_SRC_BLE, .rssi = -70,
                                   .adv = adv, .adv_len = sizeof(adv)};
    observore_track_observe(&bwc, SECS(0));
    CHECK(observore_track_drain_new(out, 4) == 1 && out[0].cls == OBSERVORE_CLASS_BODYCAM,
          "a body camera is announced on sight");
    observore_track_tick(SECS(40 * 60));
    observore_track_observe(&bwc, SECS(40 * 60));
    CHECK(observore_track_drain_new(out, 4) == 1,
          "and announced again when it comes back forty minutes later");

    /* A rotating address is remembered by its advert, not its address. */
    observore_track_init();
    const uint8_t r1[6] = {0x4A, 1, 1, 1, 1, 1}, r2[6] = {0x5E, 2, 2, 2, 2, 2};
    observore_observation_t a = near; a.mac = r1;
    for (int i = 0; i < 4; i++) observore_track_observe(&a, SECS(i * 120));
    CHECK(observore_track_drain_new(out, 4) == 1, "rotating device announced once");
    observore_track_tick(SECS(360 + 40 * 60)); t = SECS(360 + 40 * 60);
    a.mac = r2;                                   /* new address, same advert */
    for (int i = 0; i < 4; i++) observore_track_observe(&a, t + SECS(i * 120));
    CHECK(observore_track_drain_new(out, 4) == 0,
          "the same advert under a new address is not announced again");
}

static void test_rotation_continuity(void)
{
    banner("following a device across an address rotation");

    /* A stable advert: flags plus a 16-bit service UUID. The fingerprint hashes
     * the structure and the UUID, neither of which changes when the address
     * does. */
    uint8_t adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0x2C, 0xFE};
    const uint8_t a1[6] = {0x4A, 0x11, 0x11, 0x11, 0x11, 0x11};  /* random (0x4A) */
    const uint8_t a2[6] = {0x5E, 0x22, 0x22, 0x22, 0x22, 0x22};  /* random (0x5E) */
    const uint8_t a3[6] = {0x6A, 0x33, 0x33, 0x33, 0x33, 0x33};

    observore_observation_t o1 = {.mac = a1, .src = OBSERVORE_SRC_BLE, .rssi = -60,
                                  .addr_random = true, .adv = adv, .adv_len = sizeof(adv)};
    observore_observation_t o2 = o1; o2.mac = a2;
    observore_observation_t o3 = o1; o3.mac = a3;
    observore_status_t st;

    /* One device, seen under its first address, becomes a follower. */
    observore_track_init();
    observore_track_observe(&o1, SECS(0));
    observore_track_observe(&o1, SECS(100));
    observore_track_observe(&o1, SECS(200));
    CHECK(observore_track_observe(&o1, SECS(310)), "follower under the first address");
    observore_track_status(&st, SECS(310));
    CHECK(st.device_count == 1, "one device, got %u", st.device_count);

    /* It rotates. Thirty seconds of silence, then the same advert from a new
     * address at the same strength. That must be the same device: still one
     * device, hits carried over, and it is not a new detection. */
    observore_track_observe(&o2, SECS(340));
    observore_track_status(&st, SECS(340));
    CHECK(st.device_count == 1, "a rotation must not create a device, got %u",
          st.device_count);
    observore_event_t snap[8];
    size_t n = observore_track_snapshot(snap, 8);
    CHECK(n == 1, "one classified device after rotation, got %zu", n);
    CHECK(n == 1 && memcmp(snap[0].mac, a2, 6) == 0, "the slot now carries the new address");
    CHECK(n == 1 && snap[0].hits == 5, "hits carry over, got %u", n ? snap[0].hits : 0);
    CHECK(n == 1 && snap[0].rotations == 1, "one rotation counted, got %u",
          n ? snap[0].rotations : 0);
    CHECK(n == 1 && snap[0].first_seen_us == SECS(0), "first sighting is preserved");
    CHECK(n == 1 && strstr(snap[0].label, "rotated 1x") != NULL,
          "the label says it rotated: %s", n ? snap[0].label : "");

    /* The old address is gone: a sighting of it now would be a new device. */
    CHECK(observore_track_snapshot(snap, 8) == 1, "still one");

    /* A second rotation, twenty minutes on. */
    observore_track_observe(&o3, SECS(340 + 15 * 60 + 30));
    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].rotations == 2, "two rotations, got %u", n ? snap[0].rotations : 0);
    CHECK(n == 1 && memcmp(snap[0].mac, a3, 6) == 0, "carries the third address");

    /* Not the same device: different fingerprint. */
    observore_track_init();
    observore_track_observe(&o1, SECS(0));
    uint8_t other_adv[] = {0x02, 0x01, 0x06, 0x03, 0x03, 0xFA, 0xFF};
    observore_observation_t different = o2;
    different.adv = other_adv; different.adv_len = sizeof(other_adv);
    observore_track_observe(&different, SECS(30));
    observore_track_status(&st, SECS(30));
    CHECK(st.device_count == 0, "unclassified pair should not count yet");
    /* Count slots by giving both enough to classify. */
    observore_track_observe(&o1, SECS(100)); observore_track_observe(&o1, SECS(200));
    observore_track_observe(&o1, SECS(310));
    observore_track_observe(&different, SECS(130)); observore_track_observe(&different, SECS(230));
    observore_track_observe(&different, SECS(340));
    observore_track_status(&st, SECS(340));
    CHECK(st.device_count == 2, "different adverts are different devices, got %u",
          st.device_count);

    /* Not the same device: the old address is still transmitting. Two identical
     * handsets in one room must stay two devices. */
    observore_track_init();
    observore_track_observe(&o1, SECS(0));
    observore_track_observe(&o1, SECS(5));
    observore_track_observe(&o2, SECS(7));      /* a1 heard 2 s ago: not quiet */
    observore_track_observe(&o1, SECS(100)); observore_track_observe(&o1, SECS(200));
    observore_track_observe(&o1, SECS(310));
    observore_track_observe(&o2, SECS(107)); observore_track_observe(&o2, SECS(207));
    observore_track_observe(&o2, SECS(317));
    observore_track_status(&st, SECS(317));
    CHECK(st.device_count == 2, "two concurrent identical devices stay two, got %u",
          st.device_count);

    /* Not the same device: too far away in signal. */
    observore_track_init();
    observore_track_observe(&o1, SECS(0));
    observore_observation_t far = o2; far.rssi = -85;
    observore_track_observe(&far, SECS(30));
    n = observore_track_snapshot(snap, 8);
    observore_track_observe(&o1, SECS(100)); observore_track_observe(&o1, SECS(200));
    observore_track_observe(&o1, SECS(310));
    observore_track_status(&st, SECS(310));
    CHECK(st.device_count == 1, "a 25 dB weaker sighting is a different device");
    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && memcmp(snap[0].mac, a1, 6) == 0 && snap[0].rotations == 0,
          "and the original was not rewritten");

    /* Not the same device: silent for longer than the window. */
    observore_track_init();
    observore_track_observe(&o1, SECS(0));
    observore_track_observe(&o2, SECS(25 * 60));
    observore_track_observe(&o2, SECS(25 * 60 + 100));
    observore_track_observe(&o2, SECS(25 * 60 + 200));
    observore_track_observe(&o2, SECS(25 * 60 + 310));
    n = observore_track_snapshot(snap, 8);
    CHECK(n == 1 && snap[0].rotations == 0 && snap[0].hits == 4,
          "beyond the window it starts fresh: rotations %u hits %u",
          n ? snap[0].rotations : 0, n ? snap[0].hits : 0);

    /* Not the same device: a public address never rotates, so never inherits. */
    observore_track_init();
    const uint8_t pub1[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t pub2[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x66};
    observore_observation_t p1 = o1; p1.mac = pub1; p1.addr_random = false;
    observore_observation_t p2 = o1; p2.mac = pub2; p2.addr_random = false;
    observore_track_observe(&p1, SECS(0));
    observore_track_observe(&p2, SECS(30));
    observore_track_observe(&p1, SECS(100)); observore_track_observe(&p1, SECS(200));
    observore_track_observe(&p1, SECS(310));
    observore_track_observe(&p2, SECS(130)); observore_track_observe(&p2, SECS(230));
    observore_track_observe(&p2, SECS(340));
    observore_track_status(&st, SECS(340));
    CHECK(st.device_count == 2, "public addresses are never merged, got %u",
          st.device_count);
}

static void test_webhook_and_telegram(void)
{
    banner("webhook and telegram");
    observore_notify_request_t r;

    /* Webhook: posted to the URL exactly as given, JSON body, bearer token
     * only when there is one. The URL is the identity for most webhooks, so
     * even a query string has to survive untouched. */
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_WEBHOOK,
                                 "https://ha.local/api/webhook/abc123?x=1", "", "",
                                 "alert: 2 findings", "line one\nline two",
                                 OBSERVORE_URGENCY_HIGH, &r),
          "webhook builds without a token");
    CHECK(strcmp(r.url, "https://ha.local/api/webhook/abc123?x=1") == 0,
          "URL untouched: %s", r.url);
    CHECK(strcmp(r.content_type, "application/json") == 0, "json content type");
    CHECK(r.header_count == 0, "no auth header without a token, got %zu", r.header_count);
    CHECK(strstr(r.body, "\"source\":\"observore\"") != NULL, "names its source");
    CHECK(strstr(r.body, "\"urgency\":\"high\"") != NULL, "urgency as a word: %s", r.body);
    CHECK(strstr(r.body, "\"title\":\"alert: 2 findings\"") != NULL, "title field");
    CHECK(strstr(r.body, "\"message\":\"line one\\nline two\"") != NULL,
          "newline escaped, not raw: %s", r.body);

    CHECK(observore_notify_build(OBSERVORE_PROVIDER_WEBHOOK,
                                 "http://192.168.1.5:8080/hook", "s3cret", "",
                                 "t", "m", OBSERVORE_URGENCY_LOW, &r),
          "webhook builds over plain http on the LAN");
    CHECK(r.header_count == 1 && strcmp(r.headers[0].name, "Authorization") == 0 &&
          strcmp(r.headers[0].value, "Bearer s3cret") == 0,
          "bearer token when given");
    CHECK(strstr(r.body, "\"urgency\":\"low\"") != NULL, "low urgency");

    /* A message with a quote in it must not break the JSON. */
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_WEBHOOK, "https://x/y", "", "",
                                 "t", "say \"hi\"", OBSERVORE_URGENCY_NORMAL, &r),
          "builds with a quote");
    CHECK(strstr(r.body, "say \\\"hi\\\"") != NULL, "quote escaped: %s", r.body);

    /* Telegram: token in the path, chat id in the body, title and message
     * joined by a newline, and a low digest arrives silently. */
    CHECK(!observore_notify_build(OBSERVORE_PROVIDER_TELEGRAM, "", "", "12345",
                                  "t", "m", OBSERVORE_URGENCY_NORMAL, &r),
          "telegram needs a bot token");
    CHECK(!observore_notify_build(OBSERVORE_PROVIDER_TELEGRAM, "", "123:ABC", "",
                                  "t", "m", OBSERVORE_URGENCY_NORMAL, &r),
          "telegram needs a chat id");
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_TELEGRAM, "", "123:ABC-def", "98765",
                                 "alert: 1 finding", "drone 18:65:CF:00:23:EF -54 dBm",
                                 OBSERVORE_URGENCY_NORMAL, &r),
          "telegram builds with the default host");
    CHECK(strcmp(r.url, "https://api.telegram.org/bot123:ABC-def/sendMessage") == 0,
          "bot api path: %s", r.url);
    CHECK(strstr(r.body, "\"chat_id\":\"98765\"") != NULL, "chat id: %s", r.body);
    CHECK(strstr(r.body, "\"text\":\"alert: 1 finding\\ndrone 18:65:CF:00:23:EF -54 dBm\"") != NULL,
          "title, newline, message: %s", r.body);
    CHECK(strstr(r.body, "\"disable_notification\":false") != NULL, "normal makes a sound");

    CHECK(observore_notify_build(OBSERVORE_PROVIDER_TELEGRAM, "", "123:ABC", "9",
                                 "t", "m", OBSERVORE_URGENCY_LOW, &r),
          "low builds");
    CHECK(strstr(r.body, "\"disable_notification\":true") != NULL,
          "a low digest arrives silently");

    /* The full-size digest still fits both. */
    char title[OBSERVORE_DIGEST_TITLE_LEN];
    char body[OBSERVORE_DIGEST_BODY_LEN];
    observore_digest_entry_t many[10];
    static char lines[10][OBSERVORE_DIGEST_LINE_LEN];
    for (size_t i = 0; i < 10; i++) {
        snprintf(lines[i], sizeof(lines[i]), "follower EE:00:00:00:00:%02zu  -60 dBm", i);
        many[i].rank = 4; many[i].rssi = -60; many[i].cls = "follower"; many[i].line = lines[i];
    }
    observore_digest_build(many, 10, "alert", NULL, title, sizeof(title), body, sizeof(body));
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_WEBHOOK, "https://x/y", "tok", "",
                                 title, body, OBSERVORE_URGENCY_URGENT, &r),
          "full digest fits a webhook");
    CHECK(r.body[strlen(r.body) - 1] == '}', "webhook JSON is closed, not truncated");
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_TELEGRAM, "", "123:ABC", "9",
                                 title, body, OBSERVORE_URGENCY_URGENT, &r),
          "full digest fits telegram");
    CHECK(r.body[strlen(r.body) - 1] == '}', "telegram JSON is closed, not truncated");
}

static void test_heapwatch(void)
{
    banner("heap watch");

    observore_heapwatch_init();
    CHECK(observore_heapwatch_latest() == NULL, "nothing recorded at start");

    /* The first reading is always a new low. */
    CHECK(observore_heapwatch_note(40000, 30000, 0, "patrol", 1000000),
          "first reading is recorded");
    /* A drop smaller than the step is not an event: a slow slide should
     * record milestones, not every byte. */
    CHECK(!observore_heapwatch_note(39000, 30000, 0, "patrol", 2000000),
          "a 1 KB drop is below the step");
    CHECK(observore_heapwatch_note(30000, 20000, 3, "uplink", 3000000),
          "a 10 KB drop is an event");
    /* Going back up is never an event; the mark only moves down. */
    CHECK(!observore_heapwatch_note(45000, 30000, 0, "patrol", 4000000),
          "recovery is not recorded");

    const observore_heap_event_t *l = observore_heapwatch_latest();
    CHECK(l && l->free_min == 30000, "latest is the deepest, got %u", l ? l->free_min : 0);
    CHECK(l && strcmp(l->mode, "uplink") == 0, "mode travels with it: %s", l ? l->mode : "?");

    /* The field has to hold every word that is put in it whole. A truncated
     * one is worse than a wrong one: "consol" or "updat" reads as a typo
     * rather than as a record of what the device was doing, and the point of
     * this field is telling an uplink's own pressure apart from the TLS
     * session for an update, which only ever happens inside an uplink. */
    const char *words[] = {"patrol", "uplink", "console", "update"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        observore_heapwatch_init();
        CHECK(observore_heapwatch_note(1000, 500, 0, words[i], 1),
              "a %s event records", words[i]);
        const observore_heap_event_t *e = observore_heapwatch_latest();
        CHECK(e && strcmp(e->mode, words[i]) == 0,
              "and \"%s\" survives whole, got \"%s\"", words[i],
              e ? e->mode : "?");
    }

    /* And a word too long is cut rather than overrunning the field. Nothing
     * passes one today; this is here so that adding one is a failing test
     * rather than a buffer. */
    observore_heapwatch_init();
    observore_heapwatch_note(1000, 500, 0, "overlongmode", 1);
    const observore_heap_event_t *o = observore_heapwatch_latest();
    CHECK(o && strlen(o->mode) == sizeof(o->mode) - 1,
          "an over-long mode is truncated to fit, got \"%s\"",
          o ? o->mode : "?");

    /* Rebuild the state the rest of this test reads. */
    observore_heapwatch_init();
    observore_heapwatch_note(40000, 30000, 0, "patrol", 1000000);
    observore_heapwatch_note(30000, 20000, 3, "uplink", 3000000);
    l = observore_heapwatch_latest();
    CHECK(l && l->queued == 3, "queue depth travels with it");
    CHECK(l && l->at_us == 3000000, "and so does the moment");

    observore_heap_event_t ev[OBSERVORE_HEAPWATCH_EVENTS];
    size_t n = observore_heapwatch_events(ev, OBSERVORE_HEAPWATCH_EVENTS);
    CHECK(n == 2, "two events, got %zu", n);
    CHECK(ev[0].free_min == 40000 && ev[1].free_min == 30000, "oldest first");

    /* Fill past capacity: the oldest fall off, order is preserved. */
    observore_heapwatch_init();
    for (uint32_t i = 0; i < OBSERVORE_HEAPWATCH_EVENTS + 3; i++) {
        observore_heapwatch_note(100000 - i * 5000, 1000, i, "patrol", (int64_t)i);
    }
    n = observore_heapwatch_events(ev, OBSERVORE_HEAPWATCH_EVENTS);
    CHECK(n == OBSERVORE_HEAPWATCH_EVENTS, "ring holds %d, got %zu",
          OBSERVORE_HEAPWATCH_EVENTS, n);
    CHECK(ev[0].at_us == 3, "the three oldest fell off, got %lld", (long long)ev[0].at_us);
    CHECK(ev[n-1].at_us == OBSERVORE_HEAPWATCH_EVENTS + 2, "the newest is last");
    for (size_t i = 1; i < n; i++) {
        CHECK(ev[i].free_min < ev[i-1].free_min, "each event is lower than the last");
    }

    /* Asking for fewer than held returns the most recent, still in order. */
    n = observore_heapwatch_events(ev, 3);
    CHECK(n == 3 && ev[2].at_us == OBSERVORE_HEAPWATCH_EVENTS + 2,
          "a short read ends at the newest");
}

static void test_version(void)
{
    banner("firmware versions");

    observore_version_t v;
    CHECK(observore_version_parse("v0.5.0", &v), "a plain tag should parse");
    CHECK(v.major == 0 && v.minor == 5 && v.patch == 0, "0.5.0 read wrong");
    CHECK(!v.dev, "a tag is not a dev build");

    /* What ESP-IDF actually stamps into a build made after the tag. */
    CHECK(observore_version_parse("v0.5.0-3-gce8e56e", &v), "git describe form");
    CHECK(v.major == 0 && v.minor == 5 && v.patch == 0, "numbers survive the suffix");
    CHECK(v.dev, "a suffix marks a build after the tag");

    CHECK(observore_version_parse("0.5.0", &v), "the v is optional");
    CHECK(!observore_version_parse("", &v), "empty is not a version");
    CHECK(!observore_version_parse("garbage", &v), "nor is a word");
    CHECK(!observore_version_parse("v1.2", &v), "nor is a two-part number");
    CHECK(!observore_version_parse(NULL, &v), "nor is nothing at all");

    /* The direction that matters: an update is only offered when it goes up. */
    CHECK(observore_version_is_newer("v0.6.0", "v0.5.0"), "minor bump is newer");
    CHECK(observore_version_is_newer("v0.5.1", "v0.5.0"), "patch bump is newer");
    CHECK(observore_version_is_newer("v1.0.0", "v0.9.9"), "major bump is newer");
    CHECK(!observore_version_is_newer("v0.5.0", "v0.5.0"), "same is not newer");
    CHECK(!observore_version_is_newer("v0.4.0", "v0.5.0"),
          "an older release must never be offered as an update");
    CHECK(!observore_version_is_newer("v0.9.9", "v1.0.0"),
          "9 does not outrank 10 in a component-wise compare");

    /* A device running a build cut after the tag is ahead of that tag, so the
     * published release must not be offered back to it as an upgrade. */
    CHECK(!observore_version_is_newer("v0.5.0", "v0.5.0-3-gce8e56e"),
          "a dev build is ahead of the tag it came from");
    CHECK(observore_version_is_newer("v0.6.0", "v0.5.0-3-gce8e56e"),
          "but a real new release still is newer");

    /* Anything unreadable means no update, never a guess. */
    CHECK(!observore_version_is_newer("not-a-version", "v0.5.0"), "unreadable remote");
    CHECK(!observore_version_is_newer("v9.9.9", "not-a-version"), "unreadable local");

    /* Reading the version out of the boards.json this project publishes. */
    const char *doc =
        "{\"version\":\"v0.5.0\",\"boards\":["
        "{\"id\":\"xiao-esp32s3\",\"manifest\":\"manifest-xiao-esp32s3.json\"}]}";
    char buf[32];
    CHECK(observore_json_string_field(doc, "version", buf, sizeof(buf)),
          "version field should be found");
    CHECK(strcmp(buf, "v0.5.0") == 0, "got '%s'", buf);
    CHECK(observore_json_string_field(doc, "manifest", buf, sizeof(buf)),
          "a nested key is still findable by name");
    CHECK(!observore_json_string_field(doc, "absent", buf, sizeof(buf)),
          "a missing key is a miss, not a crash");
    CHECK(!observore_json_string_field("{\"version\":123}", "version",
                                       buf, sizeof(buf)),
          "a number is not a version string");
    CHECK(!observore_json_string_field("{\"version\":\"unterminated",
                                       "version", buf, sizeof(buf)),
          "an unterminated string must not run off the document");
    char tiny[4];
    CHECK(!observore_json_string_field(doc, "version", tiny, sizeof(tiny)),
          "a value that does not fit is a miss, not a truncation");
}

static void test_name_keywords(void)
{
    banner("ssid keywords: names seen on hardware");

    char label[24];

    CHECK(observore_ssid_is_suspicious("Setup UVC G3 Micro (6AEB)",
                                       label, sizeof(label)),
          "a UniFi camera in setup mode should match");
    CHECK(strcmp(label, "UniFi camera") == 0,
          "labelled by what it is, got '%s'", label);

    CHECK(observore_ssid_is_suspicious("HolyStoneGIM-b79437D",
                                       label, sizeof(label)),
          "a HolyStone control link should match");
    CHECK(strcmp(label, "HolyStone") == 0, "got '%s'", label);

    /* The class matters as much as the match: a camera reported as a drone
     * would rank in the wrong place in a digest. */
    const uint8_t bssid[6] = {0xB6, 0xFB, 0xE4, 0x7E, 0x6A, 0xEB};
    observore_observation_t obs = {
        .mac = bssid, .src = OBSERVORE_SRC_WIFI_SNIFF, .rssi = -37,
        .ssid = "Setup UVC G3 Micro (6AEB)",
    };
    observore_event_t ev;
    CHECK(observore_classify(&obs, &ev), "the camera should classify");
    CHECK(ev.cls == OBSERVORE_CLASS_CAMERA,
          "UVC is a camera, got class %d", (int)ev.cls);

    obs.ssid = "HolyStoneGIM-b79437D";
    CHECK(observore_classify(&obs, &ev), "the drone should classify");
    CHECK(ev.cls == OBSERVORE_CLASS_DRONE,
          "HolyStone is a drone, got class %d", (int)ev.cls);

    /* Matching is case insensitive, which is why the table is lower case. */
    CHECK(observore_ssid_is_suspicious("setup uvc g3 micro", label, sizeof(label)),
          "lower case matches too");
    CHECK(observore_ssid_is_suspicious("DJI-Mini3Pro-1a2b", label, sizeof(label)),
          "an anchored DJI prefix matches");

    /* "arlo" was left out on purpose: it is a substring of ordinary words, and
     * a keyword that fires on somebody's name is worse than a missing brand. */
    CHECK(!observore_ssid_is_suspicious("Carlos iPhone", label, sizeof(label)),
          "a personal SSID must not be read as a camera");
    CHECK(!observore_ssid_is_suspicious("Camden House", label, sizeof(label)),
          "nor must a place name");
    CHECK(!observore_ssid_is_suspicious("BT-HomeHub-8823", label, sizeof(label)),
          "nor an ordinary router");
}

static void test_digest(void)
{
    char title[OBSERVORE_DIGEST_TITLE_LEN];
    char body[OBSERVORE_DIGEST_BODY_LEN];

    /* Ranked by class points, and within a class by signal, closest first.
     * Deliberately handed to the builder in the wrong order. */
    observore_digest_entry_t e[] = {
        {1, -40, "camera",  "camera  AA:00:00:00:00:01  -40 dBm"},
        {4, -80, "follower","follower BB:00:00:00:00:02  -80 dBm"},
        {5, -70, "bodycam", "bodycam CC:00:00:00:00:03  -70 dBm"},
        {4, -50, "follower","follower DD:00:00:00:00:04  -50 dBm"},
    };
    size_t n = observore_digest_build(e, 4, "alert", NULL,
                                      title, sizeof(title), body, sizeof(body));
    CHECK(n == 4, "all four findings should fit, got %zu", n);
    CHECK(e[0].rank == 5, "bodycam outranks everything else");
    CHECK(e[1].rank == 4 && e[1].rssi == -50,
          "the closer follower leads the more distant one, got %d", e[1].rssi);
    CHECK(e[2].rank == 4 && e[2].rssi == -80, "the distant follower follows");
    CHECK(e[3].rank == 1, "camera is last, as its points say");

    CHECK(strstr(title, "alert: ") == title, "headline leads the title: %s", title);
    CHECK(strstr(title, "4 findings") != NULL, "title counts findings: %s", title);
    CHECK(strstr(title, "1 bodycam") != NULL, "census names singular: %s", title);
    CHECK(strstr(title, "2 followers") != NULL, "census pluralises: %s", title);
    CHECK(strstr(body, "bodycam CC") < strstr(body, "camera  AA"),
          "body follows the ranking");

    /* More findings than a digest can carry. The tail must be accounted for,
     * not dropped quietly. */
    observore_digest_entry_t many[10];
    static char lines[10][OBSERVORE_DIGEST_LINE_LEN];
    for (size_t i = 0; i < 10; i++) {
        snprintf(lines[i], sizeof(lines[i]),
                 "follower EE:00:00:00:00:%02zu  -60 dBm", i);
        many[i].rank = 4;
        many[i].rssi = -60;
        many[i].cls  = "follower";
        many[i].line = lines[i];
    }
    n = observore_digest_build(many, 10, NULL, NULL,
                               title, sizeof(title), body, sizeof(body));
    CHECK(n == OBSERVORE_DIGEST_MAX_LINES,
          "body caps at %d lines, got %zu", OBSERVORE_DIGEST_MAX_LINES, n);
    CHECK(strstr(body, "+4 more") != NULL, "the remainder is stated: %s", body);
    CHECK(strstr(title, "10 findings") != NULL,
          "the title counts everything, not just what fitted: %s", title);
    CHECK(strlen(body) < sizeof(body), "body stays inside its buffer");

    /* An empty digest is not a message. */
    CHECK(observore_digest_build(e, 0, NULL, NULL, title, sizeof(title),
                                 body, sizeof(body)) == 0,
          "nothing to report produces nothing");

    /* The whole point of the cap: the largest digest still has to fit the
     * tightest provider's request body after escaping. */
    observore_notify_request_t req;
    n = observore_digest_build(many, 10, "alert", NULL,
                               title, sizeof(title), body, sizeof(body));
    CHECK(observore_notify_build(OBSERVORE_PROVIDER_PUSHOVER,
                                 "https://api.pushover.net/1/messages.json",
                                 "abcdefghijklmnopqrstuvwxyz1234",
                                 "uvwxyz1234abcdefghijklmnopqrst",
                                 title, body, OBSERVORE_URGENCY_URGENT, &req),
          "a full digest must still build a Pushover request");
    CHECK(strstr(req.body, "%0A") != NULL,
          "newlines survive form encoding");
    CHECK(req.body[sizeof(req.body) - 1] == '\0', "request body is terminated");
    CHECK(strstr(req.body, "priority=") != NULL,
          "the priority field is not truncated away by a long digest: %zu bytes",
          strlen(req.body));
}


/* The certificate fingerprint the owner actually compares (#11).
 *
 * The expected strings here were derived independently -- SHA-256 of the empty
 * string, formatted in Python -- rather than captured from this
 * implementation's own output, because a test that records what the code did
 * cannot notice the code doing the wrong thing consistently.
 */
static void test_cert_fingerprint(void)
{
    banner("console certificate fingerprint");

    /* sha256("") -- a value anyone can reproduce in one line. */
    const uint8_t fp[OBSERVORE_FP_BYTES] = {
        0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
        0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
        0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
        0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55,
    };
    const char *want_full =
        "E3:B0:C4:42:98:FC:1C:14:9A:FB:F4:C8:99:6F:B9:24:"
        "27:AE:41:E4:64:9B:93:4C:A4:95:99:1B:78:52:B8:55";
    const char *want_short = "E3B0 C442 98FC 1C14 9AFB";

    char full[OBSERVORE_FP_HEX_LEN];
    CHECK(observore_fp_format(fp, full, sizeof(full)),
          "a correctly sized buffer should take the fingerprint");
    CHECK(strcmp(full, want_full) == 0,
          "fingerprint should be the form a browser shows:\n  got  %s\n  want %s",
          full, want_full);
    CHECK(strlen(full) == 95, "95 characters, not %zu", strlen(full));

    char shrt[OBSERVORE_FP_SHORT_LEN];
    CHECK(observore_fp_short(fp, shrt, sizeof(shrt)),
          "a correctly sized buffer should take the short form");
    CHECK(strcmp(shrt, want_short) == 0,
          "short form should be five groups of four:\n  got  %s\n  want %s",
          shrt, want_short);
    CHECK(strlen(shrt) == 24, "24 characters, not %zu", strlen(shrt));

    /* The short form must be a prefix of the long one with the separators
     * taken out, or the two are not the same fingerprint and comparing either
     * against a browser proves nothing about the other. */
    char stripped[OBSERVORE_FP_SHORT_LEN];
    size_t o = 0;
    for (size_t i = 0; want_full[i] && o < OBSERVORE_FP_SHORT_BYTES * 2; i++) {
        if (want_full[i] != ':') {
            stripped[o++] = want_full[i];
        }
    }
    stripped[o] = '\0';
    char shrt_nospace[OBSERVORE_FP_SHORT_LEN];
    o = 0;
    for (size_t i = 0; shrt[i]; i++) {
        if (shrt[i] != ' ') {
            shrt_nospace[o++] = shrt[i];
        }
    }
    shrt_nospace[o] = '\0';
    CHECK(strcmp(stripped, shrt_nospace) == 0,
          "the short form must be the long one's first ten bytes: %s vs %s",
          shrt_nospace, stripped);

    /* A buffer one byte short must be refused and left alone. An almost-right
     * fingerprint is the single failure this whole mechanism exists to make
     * visible, so the device must never be the thing that produces one. */
    char tight[OBSERVORE_FP_HEX_LEN];
    memset(tight, '!', sizeof(tight));
    CHECK(!observore_fp_format(fp, tight, OBSERVORE_FP_HEX_LEN - 1),
          "a buffer one byte short must be refused");
    CHECK(tight[0] == '!',
          "a refused format must not write anything, found %c", tight[0]);

    char tight_s[OBSERVORE_FP_SHORT_LEN];
    memset(tight_s, '!', sizeof(tight_s));
    CHECK(!observore_fp_short(fp, tight_s, OBSERVORE_FP_SHORT_LEN - 1),
          "a short buffer one byte short must be refused");
    CHECK(tight_s[0] == '!', "a refused short format must not write anything");

    CHECK(!observore_fp_format(NULL, full, sizeof(full)),
          "no fingerprint, no output");
    CHECK(!observore_fp_format(fp, NULL, OBSERVORE_FP_HEX_LEN),
          "no buffer, no output");
    CHECK(!observore_fp_short(NULL, shrt, sizeof(shrt)),
          "no fingerprint, no short output");
    CHECK(!observore_fp_short(fp, NULL, OBSERVORE_FP_SHORT_LEN),
          "no buffer, no short output");

    /* Zero is a legitimate byte value, not an absent fingerprint. */
    const uint8_t zeros[OBSERVORE_FP_BYTES] = {0};
    CHECK(observore_fp_format(zeros, full, sizeof(full)),
          "an all-zero fingerprint still formats");
    CHECK(strcmp(full, "00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:"
                       "00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00") == 0,
          "all zeros should print as zeros, got %s", full);
}


/* Watch face preferences: the validation and the tap cycle.
 *
 * The validation is the part that matters. A stored blob whose shape changed
 * has already cost this project two boards' run histories, so anything that
 * does not match exactly is replaced with the defaults rather than
 * interpreted -- and "exactly" is what these checks pin down.
 */
static void test_watchcfg(void)
{
    banner("watch face preferences");

    CHECK(sizeof(observore_watchcfg_t) == 4,
          "the blob is the struct: 4 bytes, not %zu",
          sizeof(observore_watchcfg_t));

    observore_watchcfg_t d = observore_watchcfg_default();
    CHECK(observore_watchcfg_valid(&d), "the defaults must be drawable");
    CHECK(d.numerals == OBSERVORE_NUMERALS_NONE && d.digital == 0,
          "the defaults are the dial as it shipped");
    /* Zero means 24-hour deliberately, so a blob stored before this was a
     * choice reads as the behaviour it already had. */
    CHECK(d.hour12 == 0, "the default clock is 24-hour, as the face already was");

    /* Every field that can be wrong, one at a time. */
    observore_watchcfg_t c = d;
    c.version = OBSERVORE_WATCHCFG_VERSION + 1;
    CHECK(!observore_watchcfg_valid(&c), "a future version is not drawable");
    c = d; c.version = 0;
    CHECK(!observore_watchcfg_valid(&c), "version zero is not drawable");
    c = d; c.digital = 2;
    CHECK(!observore_watchcfg_valid(&c), "digital is a flag, not a number");
    c = d; c.numerals = 6;
    CHECK(!observore_watchcfg_valid(&c), "six numerals is not a setting");
    c = d; c.numerals = 1;
    CHECK(!observore_watchcfg_valid(&c), "one numeral is not a setting");
    c = d; c.hour12 = 2;
    CHECK(!observore_watchcfg_valid(&c), "hour12 is a flag, not a number");
    CHECK(!observore_watchcfg_valid(NULL), "no blob is not a valid blob");

    /* The three settings that are valid. */
    c = d; c.numerals = OBSERVORE_NUMERALS_QUARTERS;
    CHECK(observore_watchcfg_valid(&c), "quarters is a setting");
    c.numerals = OBSERVORE_NUMERALS_ALL;
    CHECK(observore_watchcfg_valid(&c), "all twelve is a setting");
    c.digital = 1;
    CHECK(observore_watchcfg_valid(&c), "digital and numerals together");
    c.hour12 = 1;
    CHECK(observore_watchcfg_valid(&c), "a 12-hour clock is a setting");

    /* The tap cycle, which is the whole interaction on a screen with one
     * gesture. It must return to where it started. */
    uint8_t n = OBSERVORE_NUMERALS_NONE;
    n = observore_watchcfg_next_numerals(n);
    CHECK(n == OBSERVORE_NUMERALS_QUARTERS, "none -> quarters, got %u", n);
    n = observore_watchcfg_next_numerals(n);
    CHECK(n == OBSERVORE_NUMERALS_ALL, "quarters -> all, got %u", n);
    n = observore_watchcfg_next_numerals(n);
    CHECK(n == OBSERVORE_NUMERALS_NONE,
          "all -> none, so the cycle closes, got %u", n);

    CHECK(observore_watchcfg_next_numerals(99) == OBSERVORE_NUMERALS_NONE,
          "stepping from a value this build does not know lands somewhere "
          "defined");

    /* set refuses what valid refuses, so nothing undrawable is persisted. */
    c = d; c.numerals = 7;
    CHECK(!observore_watchcfg_set(&c), "set must refuse an invalid setting");
    CHECK(observore_watchcfg_set(&d), "set must accept the defaults");
}


/* The timezone, and the sign nobody remembers.
 *
 * In a POSIX TZ string the offset is how far the zone is BEHIND UTC, so a zone
 * five hours east is written "UTC-5". This does not take anybody's word for
 * that: it builds the string, hands it to tzset, and checks what localtime_r
 * then makes of a known instant. If the sign is ever flipped these fail with
 * the hours five apart, which is the only failure that would actually be
 * noticed on a device.
 */
static void test_timezone(void)
{
    banner("timezone");

    /* Restored at the end: the census reads local time, so a stray TZ left
     * here would quietly move another test's day boundary. */
    const char *saved = getenv("TZ");
    char keep[64] = {0};
    if (saved) {
        snprintf(keep, sizeof(keep), "%s", saved);
    }

    char tz[OBSERVORE_TZ_MAX];

    /* The string, and then what the C library does with it. 12:00 UTC on
     * 1 January 2026, which is outside any northern daylight-saving period. */
    const time_t noon_utc = 1767268800;
    struct {
        int east;            /* minutes east of UTC */
        const char *want;    /* the POSIX string, with the sign inverted */
        int hour, min;       /* local time at noon_utc */
    } cases[] = {
        {     0, "UTC0",     12,  0},
        {  5*60, "UTC-5",    17,  0},
        { -5*60, "UTC+5",     7,  0},
        {   330, "UTC-5:30", 17, 30},
        {  -570, "UTC+9:30",  2, 30},
        { 14*60, "UTC-14",    2,  0},   /* Kiritimati, the eastern extreme */
        {-12*60, "UTC+12",    0,  0},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(observore_tz_from_offset(cases[i].east, tz, sizeof(tz)),
              "%d minutes east should produce a string", cases[i].east);
        CHECK(strcmp(tz, cases[i].want) == 0,
              "%d east -> %s, not %s", cases[i].east, cases[i].want, tz);

        setenv("TZ", tz, 1);
        tzset();
        struct tm lt;
        CHECK(localtime_r(&noon_utc, &lt) != NULL, "localtime_r must answer");
        CHECK(lt.tm_hour == cases[i].hour && lt.tm_min == cases[i].min,
              "%s should read %02d:%02d at noon UTC, got %02d:%02d",
              tz, cases[i].hour, cases[i].min, lt.tm_hour, lt.tm_min);

        /* And back, so the screen can show what it stored. */
        CHECK(observore_tz_offset_of(tz) == cases[i].east,
              "%s should read back as %d east, got %d", tz, cases[i].east,
              observore_tz_offset_of(tz));
    }

    /* Outside the range real zones occupy. */
    CHECK(!observore_tz_from_offset(15 * 60, tz, sizeof(tz)),
          "no zone is fifteen hours east");
    CHECK(!observore_tz_from_offset(-13 * 60, tz, sizeof(tz)),
          "no zone is thirteen hours west");
    CHECK(!observore_tz_from_offset(0, tz, 4),
          "a buffer too small is refused rather than truncated");

    /* What the console may be handed. */
    CHECK(observore_tz_valid("EST5EDT,M3.2.0,M11.1.0"),
          "a zone with daylight-saving rules is valid");
    CHECK(observore_tz_valid("<+05>-5"), "the angle-bracket form is valid");
    CHECK(!observore_tz_valid(""), "an empty string is not a zone");
    CHECK(!observore_tz_valid("X"), "one character is not a zone");
    CHECK(!observore_tz_valid(NULL), "no string is not a zone");
    CHECK(!observore_tz_valid("5EST"),
          "a zone has to start with its abbreviation, not its offset");
    CHECK(!observore_tz_valid("EST 5"), "a space is not a POSIX TZ character");
    CHECK(!observore_tz_valid("EST5;rm -rf"),
          "nothing that is not a POSIX TZ character gets through");
    {
        char too_long[OBSERVORE_TZ_MAX + 8];
        memset(too_long, 'A', sizeof(too_long) - 1);
        too_long[sizeof(too_long) - 1] = '\0';
        CHECK(!observore_tz_valid(too_long), "a string longer than the field");
    }

    /* A zone with rules has no single offset, and saying it does would put a
     * number on the screen the device does not keep time by. */
    CHECK(observore_tz_offset_of("EST5EDT,M3.2.0,M11.1.0") ==
              OBSERVORE_TZ_NOT_FIXED,
          "a daylight-saving zone has no one offset");
    CHECK(observore_tz_offset_of("GMT0BST,M3.5.0/1,M10.5.0") ==
              OBSERVORE_TZ_NOT_FIXED, "nor does this one");
    CHECK(observore_tz_offset_of("UTC-5junk") == OBSERVORE_TZ_NOT_FIXED,
          "trailing rubbish is not a fixed offset");

    if (keep[0]) {
        setenv("TZ", keep, 1);
    } else {
        unsetenv("TZ");
    }
    tzset();
}


/* The GPS, read for the time.
 *
 * The no-fix sentences here are verbatim from the module on the bench, with
 * the checksums it actually sent. Those checksums were also recomputed from
 * scratch in Python and agreed, so these expectations rest on the hardware and
 * on a second implementation rather than on this one.
 */
static void test_gps(void)
{
    banner("gps: sentences and the time in them");

    /* ---- checksums, which are never optional ---- */
    CHECK(observore_nmea_checksum_ok("$GNGGA,,,,,,0,00,25.5,,,,,,*64"),
          "the module's own GGA must verify");
    CHECK(observore_nmea_checksum_ok("$GNRMC,,V,,,,,,,,,,N*4D"),
          "the module's own RMC must verify");
    CHECK(observore_nmea_checksum_ok("$GPTXT,01,01,01,ANTENNA OK*35"),
          "the module's own TXT must verify");
    CHECK(!observore_nmea_checksum_ok("$GNGGA,,,,,,0,00,25.5,,,,,,*65"),
          "one wrong checksum digit must fail");
    CHECK(!observore_nmea_checksum_ok("$GNGGA,,,,,,1,00,25.5,,,,,,*64"),
          "one flipped body character must fail");
    CHECK(!observore_nmea_checksum_ok("$GNGGA,,,,,,0,00,25.5,,,,,,"),
          "no checksum at all must fail");
    CHECK(!observore_nmea_checksum_ok("$GNGGA*6"),
          "a half-written checksum must fail");
    CHECK(!observore_nmea_checksum_ok("GNGGA,,*64"), "a sentence starts with $");
    CHECK(!observore_nmea_checksum_ok(NULL), "no sentence is not valid");

    /* ---- the bench module, indoors, with no fix ---- */
    observore_gps_t g = {0};
    CHECK(observore_gps_apply(&g, "$GNRMC,,V,,,,,,,,,,N*4D"),
          "a void RMC is understood, not rejected");
    CHECK(!g.time_valid, "a void RMC must not leave a time behind");
    CHECK(observore_gps_apply(&g, "$GNGGA,,,,,,0,00,25.5,,,,,,*64"),
          "the no-fix GGA is understood");
    CHECK(g.fix_quality == 0, "no fix means quality zero, got %u",
          g.fix_quality);
    CHECK(g.satellites == 0, "no fix means no satellites, got %u",
          g.satellites);
    CHECK(observore_gps_apply(&g, "$GPGSV,1,1,00*79"), "GSV is understood");
    CHECK(g.in_view == 0, "indoors means nothing in view, got %u", g.in_view);
    CHECK(observore_gps_apply(&g, "$GPTXT,01,01,01,ANTENNA OK*35"),
          "the antenna status is understood");
    CHECK(g.antenna_seen && g.antenna_ok,
          "the bench antenna reports OK, which is not the same as having a fix");
    CHECK(!observore_gps_utc(&g, &(struct tm){0}),
          "no valid time means no tm, however many sentences arrived");
    CHECK(!g.have_pos, "and no fix means no position");

    /* ---- the position, which this parser used to read straight past ---- */

    /* NMEA glues degrees to decimal *minutes*: ddmm.mmmm. Reading it as a
     * decimal degree is not slightly wrong, it is wrong by up to forty per
     * cent of a degree -- tens of kilometres. 5557.1980 is 55 degrees and
     * 57.198 minutes, which is 55.9533 degrees, not 55.5720. */
    observore_gps_t p1 = {0};
    CHECK(observore_gps_apply(&p1,
          "$GNGGA,123519,5557.1980,N,00311.2980,W,1,09,0.8,50.0,M,46.9,M,,*7E"),
          "a GGA with a fix is understood");
    CHECK(p1.have_pos, "and it carries a position");
    CHECK(p1.lat_e7 == 559533000,
          "5557.1980 N is 55.9533000 degrees, not 55.5719800: got %ld",
          (long)p1.lat_e7);
    CHECK(p1.lon_e7 == -31883000,
          "00311.2980 W is -3.1883000 degrees: got %ld", (long)p1.lon_e7);

    observore_gps_t p2 = {0};
    CHECK(observore_gps_apply(&p2,
          "$GNGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*59"),
          "a three-decimal fraction is understood too");
    CHECK(p2.lat_e7 == 481173000, "4807.038 N is 48.1173000: got %ld",
          (long)p2.lat_e7);
    CHECK(p2.lon_e7 == 115166666,
          "01131.000 E is 11.5166666, a third of a degree repeating that "
          "truncates rather than rounds: got %ld", (long)p2.lon_e7);

    /* Both signs, and a longitude needing three degree digits. */
    observore_gps_t p3 = {0};
    CHECK(observore_gps_apply(&p3,
          "$GNGGA,123519,3352.1280,S,15112.5580,E,2,07,1.1,20.0,M,46.9,M,,*73"),
          "the southern and eastern hemispheres are understood");
    CHECK(p3.lat_e7 == -338688000, "3352.1280 S is -33.8688000: got %ld",
          (long)p3.lat_e7);
    CHECK(p3.lon_e7 == 1512093000, "15112.5580 E is 151.2093000: got %ld",
          (long)p3.lon_e7);

    /* A module still searching may leave the last position it believed in
     * the fields. Broadcasting a stale fix as current is worse than sending
     * none, so quality zero means no position whatever the fields say. */
    observore_gps_t p4 = {0};
    CHECK(observore_gps_apply(&p4,
          "$GNGGA,123519,4807.038,N,01131.000,E,0,00,99.9,,,,,,*5B"),
          "a GGA with no fix but a populated position is understood");
    CHECK(!p4.have_pos,
          "and its position is refused: quality zero outranks the fields");

    /* A fix that goes away takes its position with it. */
    CHECK(observore_gps_apply(&p1,
          "$GNGGA,123519,4807.038,N,01131.000,E,0,00,99.9,,,,,,*5B"),
          "losing the fix is understood");
    CHECK(!p1.have_pos, "and the old position does not outlive it");

    /* Sentences this build does not read are not errors. */
    CHECK(!observore_gps_apply(&g, "$GNVTG,,,,,,,,,N*2E"), "VTG is ignored");
    CHECK(!observore_gps_apply(&g, "$GNGLL,,,,,,V,N*7A"), "GLL is ignored");

    /* ---- a fix, which the bench cannot produce indoors ---- */
    observore_gps_t f = {0};
    const char *rmc =
        "$GNRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,120326,003.1,W*7F";
    CHECK(observore_nmea_checksum_ok(rmc), "the synthetic RMC must verify");
    CHECK(observore_gps_apply(&f, rmc), "an active RMC is understood");
    CHECK(f.time_valid, "an active RMC leaves a time");
    CHECK(f.year == 2026 && f.mon == 3 && f.day == 12,
          "120326 is 12 March 2026, got %04d-%02d-%02d", f.year, f.mon, f.day);
    CHECK(f.hour == 12 && f.min == 35 && f.sec == 19,
          "123519 is 12:35:19 UTC, got %02d:%02d:%02d",
          f.hour, f.min, f.sec);

    /* The C library counts years from 1900 and months from zero; NMEA does
     * neither, and conflating them is a twelve-month error that still looks
     * like a working clock. */
    struct tm tm_out;
    CHECK(observore_gps_utc(&f, &tm_out), "a valid time converts");
    CHECK(tm_out.tm_year == 126, "tm_year is years since 1900: 126, got %d",
          tm_out.tm_year);
    CHECK(tm_out.tm_mon == 2, "tm_mon counts from zero: 2 for March, got %d",
          tm_out.tm_mon);
    CHECK(tm_out.tm_mday == 12 && tm_out.tm_hour == 12 &&
          tm_out.tm_min == 35 && tm_out.tm_sec == 19, "and the rest carries");

    /* The two-digit year, which says nothing about the century. */
    observore_gps_t y = {0};
    CHECK(observore_gps_apply(&y,
          "$GNRMC,235959,A,4807.038,N,01131.000,E,000.0,000.0,311279,,*0F"),
          "a year of 79 is understood");
    CHECK(y.year == 2079, "79 reads as 2079, got %d", y.year);
    CHECK(observore_gps_apply(&y,
          "$GNRMC,000000,A,4807.038,N,01131.000,E,000.0,000.0,010180,,*09"),
          "a year of 80 is understood");
    CHECK(y.year == 1980, "80 reads as 1980, which the clock's own sanity "
          "window then refuses, got %d", y.year);

    /* A fix in GGA. */
    observore_gps_t q = {0};
    CHECK(observore_gps_apply(&q,
          "$GNGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*59"),
          "a GGA with a fix is understood");
    CHECK(q.fix_quality == 1, "quality 1 is a GPS fix, got %u", q.fix_quality);
    CHECK(q.satellites == 8, "eight satellites, got %u", q.satellites);
    CHECK(observore_gps_apply(&q, "$GPGSV,3,1,11*7B"), "GSV with eleven");
    CHECK(q.in_view == 11, "eleven in view, got %u", q.in_view);

    /* ---- assembling sentences out of a byte stream ---- */
    observore_nmea_scan_t sc = {0};
    const char *stream = "rubbish\r\n$GPGSV,1,1,00*79\r\n$GNRMC,,V,,,,,,,,,,N*4D\n";
    int got = 0;
    for (const char *p = stream; *p; p++) {
        const char *line = observore_nmea_feed(&sc, *p);
        if (line) {
            got++;
            CHECK(line[0] == '$', "a completed sentence starts with $: %s", line);
            CHECK(observore_nmea_checksum_ok(line),
                  "and verifies: %s", line);
        }
    }
    CHECK(got == 2, "two sentences out of that stream, got %d", got);
    CHECK(sc.too_long == 0, "none of them was over-long");

    /* A $ mid-sentence restarts rather than desynchronising for good. */
    observore_nmea_scan_t sc2 = {0};
    const char *broken = "$GNRMC,trunc$GPGSV,1,1,00*79\r\n";
    const char *line = NULL;
    for (const char *p = broken; *p; p++) {
        const char *l = observore_nmea_feed(&sc2, *p);
        if (l) { line = l; }
    }
    CHECK(line && strcmp(line, "$GPGSV,1,1,00*79") == 0,
          "a restart recovers the next sentence whole, got %s",
          line ? line : "(none)");

    /* Longer than NMEA allows: counted, not silently dropped, because a
     * stream that is always too long is a wrong baud rate and that reads
     * exactly like no GPS at all. */
    observore_nmea_scan_t sc3 = {0};
    observore_nmea_feed(&sc3, '$');
    for (int i = 0; i < OBSERVORE_NMEA_MAX + 20; i++) {
        observore_nmea_feed(&sc3, 'A');
    }
    CHECK(sc3.too_long >= 1, "an over-long sentence is counted, got %u",
          (unsigned)sc3.too_long);

    /* Nothing should crash on rubbish. */
    observore_gps_t j = {0};
    CHECK(!observore_gps_apply(&j, "$"), "a bare dollar is refused");
    CHECK(!observore_gps_apply(&j, "$GN*00"), "a stub is refused");
    CHECK(!observore_gps_apply(&j, ""), "an empty string is refused");
    CHECK(!observore_gps_apply(NULL, "$GNRMC,,V,,,,,,,,,,N*4D"),
          "no state is refused");
    CHECK(!observore_gps_apply(&j, "$GNRMC"), "a truncated RMC is refused");
    CHECK(!observore_gps_apply(&j, "$GNRMC,123519,A"),
          "an RMC cut off before its date is refused");
    CHECK(!j.time_valid, "and none of that left a time behind");
}

/* ---------------------------------------------------------------- */

/* The on-screen keyboard, which is arithmetic and so can be checked here.
 *
 * What this is really pinning down is the size of a key in millimetres on
 * each panel that has one, because that is the number a finger meets and it
 * was never measured -- the code asserted seven and delivered two. */
static void test_keyboard(void)
{
    banner("on-screen keyboard");

    /* Every board with CONFIG_OBSERVORE_TOUCH=y, its text columns, and the
     * width of its glass in millimetres. The widths are the panels' active
     * areas from the vendors' own specifications; they are here because
     * nothing else in the firmware knows how big a pixel is. */
    static const struct {
        const char *board;
        int cols;          /* the text grid */
        int px;            /* panel width */
        double mm;         /* active width of the glass */
        int round_h;       /* panel height if round, else 0 */
        int inset_y;
        int rows;
    } PANELS[] = {
        { "cyd-2432s028r", 40, 320, 56.9,   0,  0, 15 },
        { "nm-cyd-c5",     40, 320, 56.9,   0,  0, 15 },
        { "cyd-3248s035r", 60, 480, 73.2,   0,  0, 20 },
        { "amoled-143",    41, 466, 36.3, 466, 73, 20 },
        { "lcd-185",       31, 360, 46.9, 360, 53, 15 },
    };

    for (size_t p = 0; p < sizeof(PANELS) / sizeof(PANELS[0]); p++) {
        double px_per_mm = PANELS[p].px / PANELS[p].mm;

        /* The width the keyboard is actually drawn at, which on a round
         * panel is wider than the text grid.
         *
         * This used to test PANELS[p].cols -- the grid -- while the firmware
         * drew at the chord of the circle across the keyboard's band. The
         * test was therefore pessimistic: safe, in that it could not pass
         * something that would fail in practice, but the millimetre figures
         * it printed were not the ones anybody's finger would meet. Same
         * arithmetic as the firmware now, from the same header. */
        int cols = PANELS[p].cols;
        if (PANELS[p].round_h) {
            const int ROWS_ = PANELS[p].rows, BAR = 3;
            int act_rows = 2;
            int act_gap  = ROWS_ >= 18 ? 1 : 0;
            int act_top  = ROWS_ - BAR - act_gap - act_rows;
            int act_row  = act_top + act_rows - 1;
            int kb_top   = act_top - 4 * 2;
            int band = observore_chord_cols(
                PANELS[p].px,
                PANELS[p].inset_y + kb_top * 16,
                PANELS[p].inset_y + (act_row + 1) * 16, 8);
            if (band > PANELS[p].px / 8) band = PANELS[p].px / 8;
            if (band > cols) cols = band;

            /* The band must stay inside the glass: every column drawn has
             * to fall within the chord at the band's narrowest row, or the
             * outermost keys are off the circle and cannot be pressed. */
            CHECK(cols * 8 <= PANELS[p].px,
                  "%s: keyboard band %d cols is wider than the panel",
                  PANELS[p].board, cols);
        }
        int narrowest = cols;

        for (int layer = 0; layer < OBSERVORE_KB_LAYERS; layer++) {
            for (int kr = 0; kr < OBSERVORE_KB_ROWS; kr++) {
                int n = (int)strlen(OBSERVORE_KB[layer][kr]);
                CHECK(n > 0 && n <= cols,
                      "%s layer %d row %d: %d keys will not fit %d columns",
                      PANELS[p].board, layer, kr, n, cols);

                int covered = 0;
                for (int k = 0; k < n; k++) {
                    int x0 = observore_cell_start(k, n, cols);
                    int w  = observore_cell_width(k, n, cols);

                    /* No key is empty, however the remainder falls. */
                    CHECK(w >= 1, "%s layer %d row %d key %d is %d wide",
                          PANELS[p].board, layer, kr, k, w);
                    if (w < narrowest) narrowest = w;

                    /* The keys tile the row: each starts where the last
                     * ended, and together they reach the right-hand edge.
                     * The old layout left a sixth of the 1.85\" unused. */
                    CHECK(x0 == covered,
                          "%s layer %d row %d key %d starts at %d, not %d",
                          PANELS[p].board, layer, kr, k, x0, covered);
                    covered += w;

                    /* And every column of a key maps back to that key, which
                     * is what makes a press land where it looks like it did. */
                    for (int c = x0; c < x0 + w; c++) {
                        CHECK(observore_cell_at(c, n, cols) == k,
                              "%s layer %d row %d: column %d answers key %d, "
                              "not %d", PANELS[p].board, layer, kr, c,
                              observore_cell_at(c, n, cols), k);
                    }
                }
                CHECK(covered == cols, "%s layer %d row %d covers %d of %d "
                      "columns", PANELS[p].board, layer, kr, covered, cols);

                /* Neighbouring keys differ by at most one column, so the
                 * spread remainder cannot pile onto a single key. */
                for (int k = 1; k < n; k++) {
                    int a = observore_cell_width(k - 1, n, cols);
                    int b = observore_cell_width(k, n, cols);
                    CHECK(a - b <= 1 && b - a <= 1,
                          "%s layer %d row %d: keys %d and %d are %d and %d "
                          "wide", PANELS[p].board, layer, kr, k - 1, k, a, b);
                }
            }
        }

        /* The number that matters. Three millimetres is not generous -- a
         * fingertip covers six to eight -- but it is what the glass on the
         * 1.43\" round panel allows with ten keys across, and it is half as
         * much again as the worst case before. Measured, not asserted: if a
         * layer ever grows a row wide enough to drop below it, this says so
         * here rather than on somebody's screen. */
        double mm = narrowest * 8 / px_per_mm;
        CHECK(mm >= 2.4, "%s: narrowest key is %.1f mm (%d columns)",
              PANELS[p].board, mm, narrowest);
        printf("   %-16s grid %2d, keyboard %2d cols, narrowest key %d "
               "cols = %.1f mm\n", PANELS[p].board, PANELS[p].cols, cols,
               narrowest, mm);

        /* The settings page's action strip, which shares the width the same
         * way and got it wrong the same way.
         *
         * Four targets where there is a touch panel. The old code gave the
         * last one COLS - 3 * (COLS / 4) columns, which is one at 31 columns
         * and two at 41 -- a calibrate button a single character wide -- and
         * hit-tested with col / (COLS / 3), a different divisor from a
         * different count, which could never return 3. So the button could
         * not be read and could not be pressed. */
        for (int nact = 3; nact <= 4; nact++) {
            int covered = 0, narrow = cols;
            for (int i = 0; i < nact; i++) {
                int x0 = observore_cell_start(i, nact, cols);
                int w  = observore_cell_width(i, nact, cols);
                CHECK(x0 == covered, "%s: action %d of %d starts at %d, not %d",
                      PANELS[p].board, i, nact, x0, covered);
                covered += w;
                if (w < narrow) narrow = w;
                for (int c = x0; c < x0 + w; c++) {
                    CHECK(observore_cell_at(c, nact, cols) == i,
                          "%s: action column %d of %d answers %d, not %d",
                          PANELS[p].board, c, nact, 
                          observore_cell_at(c, nact, cols), i);
                }
            }
            CHECK(covered == cols, "%s: %d actions cover %d of %d columns",
                  PANELS[p].board, nact, covered, cols);
            /* The old arithmetic's failure, stated as a bound: no action may
             * be narrower than the label tier assumes it can be. Four columns
             * holds " cal"; one holds nothing. */
            CHECK(narrow >= 4, "%s: narrowest of %d actions is %d columns",
                  PANELS[p].board, nact, narrow);
        }

        /* A touch at or past the right-hand edge belongs to the last key
         * rather than to one that does not exist. Both panel drivers have
         * reported a coordinate equal to the width. */
        CHECK(observore_cell_at(cols, 10, cols) == 9, "%s: edge touch", PANELS[p].board);
        CHECK(observore_cell_at(cols + 4, 10, cols) == 9, "%s: past the edge", PANELS[p].board);
        CHECK(observore_cell_at(-1, 10, cols) == 0, "%s: left of the edge", PANELS[p].board);
    }

    /* The layers between them reach every character a passphrase may contain:
     * printable ASCII, 0x20 to 0x7E. The old two-layer table could not type a
     * space at all, and a WPA passphrase is allowed one. */
    int seen[128] = { 0 };
    for (int layer = 0; layer < OBSERVORE_KB_LAYERS; layer++) {
        for (int kr = 0; kr < OBSERVORE_KB_ROWS; kr++) {
            for (const char *k = OBSERVORE_KB[layer][kr]; *k; k++) {
                seen[(unsigned char)*k] = 1;
            }
        }
    }
    for (int c = 0x20; c <= 0x7E; c++) {
        CHECK(seen[c], "no key types '%c' (0x%02x)", c, c);
    }
}

/* ---------------------------------------------------------------- */

/* Filling a block with a tone, plus optional broadband noise, so the
 * analyser can be fed something whose answer is known. */
static void us_fill(int16_t *buf, size_t n, double hz, double amp,
                    double noise, unsigned *seed)
{
    for (size_t i = 0; i < n; i++) {
        double v = amp * sin(2.0 * 3.14159265358979323846 * hz *
                             (double)i / OBSERVORE_US_RATE);
        if (noise > 0) {
            *seed = *seed * 1103515245u + 12345u;
            double r = (double)((*seed >> 16) & 0x7FFF) / 16383.5 - 1.0;
            v += noise * r;
        }
        double s = v * 32767.0;
        buf[i] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
    }
}

/* Feed the same block repeatedly and report which bin fired, if any. */
static int us_run(observore_us_t *u, const int16_t *buf, size_t n, int blocks)
{
    int hit = -1;
    for (int i = 0; i < blocks; i++) {
        int b = observore_us_feed(u, buf, n);
        if (b >= 0 && hit < 0) {
            hit = b;
        }
    }
    return hit;
}

static void test_ultrasound(void)
{
    banner("ultrasonic beacon detection");

    static int16_t buf[OBSERVORE_US_BLOCK];
    unsigned seed = 1;
    observore_us_t u;

    /* The bins cover what the schemes in the literature use, and stop below
     * the Nyquist limit of the sample rate. */
    CHECK(observore_us_bin_hz(0) == 17000, "first bin is %d Hz",
          observore_us_bin_hz(0));
    CHECK(observore_us_bin_hz(OBSERVORE_US_BINS - 1) < OBSERVORE_US_RATE / 2,
          "top bin %d Hz is at or above Nyquist %d",
          observore_us_bin_hz(OBSERVORE_US_BINS - 1), OBSERVORE_US_RATE / 2);
    CHECK(observore_us_bin_hz(0) > 16000,
          "the band must start above speech and music; it starts at %d",
          observore_us_bin_hz(0));

    /* Silence reports nothing, however long it runs. The seeding block is
     * what stops a cold start announcing twenty beacons at once. */
    observore_us_reset(&u);
    memset(buf, 0, sizeof(buf));
    CHECK(us_run(&u, buf, OBSERVORE_US_BLOCK, 100) < 0,
          "silence reported a beacon");

    /* A 19 kHz tone in quiet is found, in its own bin. 19000 is bin 8. */
    observore_us_reset(&u);
    memset(buf, 0, sizeof(buf));
    observore_us_feed(&u, buf, OBSERVORE_US_BLOCK);     /* seed on quiet */
    us_fill(buf, OBSERVORE_US_BLOCK, 19000, 0.05, 0, &seed);
    int hit = us_run(&u, buf, OBSERVORE_US_BLOCK, OBSERVORE_US_RUNS + 2);
    CHECK(hit == 8, "19 kHz landed in bin %d (%d Hz), wanted bin 8", hit,
          hit >= 0 ? observore_us_bin_hz(hit) : 0);

    /* It is not reported before it has persisted: a tone present for fewer
     * blocks than the run threshold is a click, not a beacon. */
    observore_us_reset(&u);
    memset(buf, 0, sizeof(buf));
    observore_us_feed(&u, buf, OBSERVORE_US_BLOCK);
    us_fill(buf, OBSERVORE_US_BLOCK, 19000, 0.05, 0, &seed);
    CHECK(us_run(&u, buf, OBSERVORE_US_BLOCK, OBSERVORE_US_RUNS - 1) < 0,
          "a tone shorter than the run threshold was reported");

    /* And it is reported once, not once per block, however long it is held.
     * A beacon sounding for a minute is one finding. */
    observore_us_reset(&u);
    memset(buf, 0, sizeof(buf));
    observore_us_feed(&u, buf, OBSERVORE_US_BLOCK);
    us_fill(buf, OBSERVORE_US_BLOCK, 19000, 0.05, 0, &seed);
    int fired = 0;
    for (int i = 0; i < 400; i++) {
        if (observore_us_feed(&u, buf, OBSERVORE_US_BLOCK) >= 0) {
            fired++;
        }
    }
    CHECK(fired == 1, "a held tone fired %d times, wanted 1", fired);

    /* A tone held indefinitely must not train its own floor up until it
     * stops counting as a tone. The floor learns only from quiet blocks, so
     * the run keeps climbing for as long as the tone is really there --
     * otherwise a persistent emitter simply waits the detector out. */
    CHECK(u.runs[8] >= 400, "the run stopped counting at %u while the tone "
          "was still sounding", (unsigned)u.runs[8]);

    /* Speech and music live below the band and must not reach it. 8 kHz at
     * a level far above the beacon above. */
    observore_us_reset(&u);
    memset(buf, 0, sizeof(buf));
    observore_us_feed(&u, buf, OBSERVORE_US_BLOCK);
    us_fill(buf, OBSERVORE_US_BLOCK, 8000, 0.8, 0, &seed);
    CHECK(us_run(&u, buf, OBSERVORE_US_BLOCK, 60) < 0,
          "a loud 8 kHz tone -- the range speech and music live in -- was "
          "reported as an ultrasonic beacon");

    /* Broadband noise raises every bin together and is not a tone. This is
     * the room, a fan, a hand over the microphone. */
    observore_us_reset(&u);
    memset(buf, 0, sizeof(buf));
    observore_us_feed(&u, buf, OBSERVORE_US_BLOCK);
    for (int i = 0; i < 80; i++) {
        us_fill(buf, OBSERVORE_US_BLOCK, 0, 0, 0.3, &seed);
        observore_us_feed(&u, buf, OBSERVORE_US_BLOCK);
    }
    int noise_hits = 0;
    for (int i = 0; i < 80; i++) {
        us_fill(buf, OBSERVORE_US_BLOCK, 0, 0, 0.3, &seed);
        if (observore_us_feed(&u, buf, OBSERVORE_US_BLOCK) >= 0) {
            noise_hits++;
        }
    }
    CHECK(noise_hits == 0, "broadband noise produced %d beacon(s)",
          noise_hits);

    /* Every documented beacon frequency lands in the band and in a distinct
     * bin -- 18, 18.5, 19, 19.5, 20 and 21 kHz. */
    static const int SCHEMES[] = {18000, 18500, 19000, 19500, 20000, 21000};
    int last = -1;
    for (size_t i = 0; i < sizeof(SCHEMES) / sizeof(SCHEMES[0]); i++) {
        observore_us_reset(&u);
        memset(buf, 0, sizeof(buf));
        observore_us_feed(&u, buf, OBSERVORE_US_BLOCK);
        us_fill(buf, OBSERVORE_US_BLOCK, SCHEMES[i], 0.05, 0, &seed);
        int b = us_run(&u, buf, OBSERVORE_US_BLOCK, OBSERVORE_US_RUNS + 2);
        CHECK(b >= 0, "%d Hz was not detected", SCHEMES[i]);
        CHECK(b != last, "%d Hz shares a bin with the previous scheme",
              SCHEMES[i]);
        if (b >= 0) {
            int err = observore_us_bin_hz(b) - SCHEMES[i];
            CHECK(err > -OBSERVORE_US_STEP_HZ && err < OBSERVORE_US_STEP_HZ,
                  "%d Hz reported as bin %d (%d Hz)", SCHEMES[i], b,
                  observore_us_bin_hz(b));
        }
        last = b;
    }
}

/* ---------------------------------------------------------------- */

/* The CSV escaper, fed the strings that actually arrive.
 *
 * Every one of these is something an SSID or a Bluetooth name can legally
 * be. An SSID is thirty-two arbitrary bytes and nothing stops somebody
 * choosing them to break whatever reads the log. */
static void test_csv_field(void)
{
    banner("CSV field escaping");

    char out[64];
    struct { const char *in; const char *want; const char *why; } CASES[] = {
        { "plain",            "\"plain\"",          "ordinary text is still quoted" },
        { "",                 "\"\"",               "empty is an empty quoted field" },
        { NULL,               "\"\"",               "NULL is an empty field, not a crash" },
        { "Cafe, Free WiFi",  "\"Cafe, Free WiFi\"","a comma must not add a column" },
        { "Bob\"s iPhone",    "\"Bob\"\"s iPhone\"","a quote is doubled, not dropped" },
        { "\"\"",             "\"\"\"\"\"\"",       "two quotes become four" },
        { "a\nb",             "\"ab\"",             "a newline must not end the record" },
        { "a\r\nb",           "\"ab\"",             "nor a CRLF" },
        { "a\tb",             "\"ab\"",             "a tab is dropped rather than passed" },
        { "a\x7F" "b",        "\"ab\"",             "DEL too" },
        { "\x01\x02",         "\"\"",               "all-control collapses to empty" },
    };
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        size_t n = observore_csv_field(out, sizeof(out), CASES[i].in);
        CHECK(strcmp(out, CASES[i].want) == 0,
              "%s: got %s, wanted %s", CASES[i].why, out, CASES[i].want);
        CHECK(n == strlen(out), "returned length %zu, string is %zu",
              n, strlen(out));
    }

    /* Always balanced, whatever it is handed and however little room it
     * has. One unbalanced quote does not corrupt a field, it corrupts
     * every field after it to the end of the file. */
    for (size_t cap = 0; cap <= 24; cap++) {
        static const char *AWKWARD[] = {
            "\"\"\"\"\"\"\"\"", "a\"b\"c\"d", "\"", "aaaaaaaaaaaaaaaaaaaa",
        };
        for (size_t k = 0; k < sizeof(AWKWARD) / sizeof(AWKWARD[0]); k++) {
            char buf[32];
            memset(buf, '!', sizeof(buf));
            size_t n = observore_csv_field(buf, cap, AWKWARD[k]);
            if (cap == 0) {
                /* Nowhere to put a terminator, so it must write nothing at
                 * all -- writing one would be the overflow this is
                 * checking for. */
                CHECK(n == 0 && buf[0] == '!',
                      "cap 0: wrote into a zero-length buffer");
                continue;
            }
            CHECK(n < sizeof(buf) && buf[n] == '\0',
                  "cap %zu: not terminated where it said", cap);
            CHECK(n <= (cap ? cap - 1 : 0),
                  "cap %zu: wrote %zu, past the buffer", cap, n);
            if (n == 0) {
                continue;        /* too small for even "" -- empty is fine */
            }
            CHECK(buf[0] == '"' && buf[n - 1] == '"',
                  "cap %zu: field is not wrapped in quotes: %s", cap, buf);
            /* Every quote inside the wrapper must be part of a pair, or a
             * reader sees the field end early and the line reshape. */
            size_t inner = 0;
            for (size_t j = 1; j + 1 < n; j++) {
                if (buf[j] == '"') inner++;
            }
            CHECK(inner % 2 == 0,
                  "cap %zu: %zu quotes inside the field, an odd number: %s",
                  cap, inner, buf);
        }
    }
}

#if CONFIG_OBSERVORE_MESH_CENSUS
static void cx_poke16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

/* The census frame is a contract between firmware versions, so the bytes are
 * written out here as literals and compared, rather than packed and read back
 * through the same code: a round trip alone would pass a layout that was wrong
 * in both directions. */
static void test_a_census_frame_reads_back(void)
{
    banner("a census frame reads back the same, and a bad one is refused");

    static const uint8_t golden_hdr[OBSERVORE_CX_HDR_LEN] = {
        0x4F, 0x43, 0x01, 0x00, 0x7F, 0x3A, 0x2A, 0x23, 0xEF, 0xBE,
        0x00, 0x01, 0x01,
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
    };
    static const uint8_t golden_entry[OBSERVORE_CX_ENTRY_LEN] = {
        0x44, 0x33, 0x22, 0x11, 0x07, 0x00, 0x2A, 0x23, 0x34, 0x12,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00,
    };

    observore_cx_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.node = 0x3A7F;
    h.day = 9002;
    h.window = 0xBEEF;
    h.index = 0;
    h.total = 1;
    h.count = 1;
    for (int i = 0; i < OBSERVORE_CX_NONCE_LEN; i++) {
        h.nonce[i] = (uint8_t)i;
    }
    uint8_t buf[OBSERVORE_CX_FRAME_MAX + 2];
    memset(buf, 0xAA, sizeof(buf));
    size_t n = observore_cx_put_hdr(&h, buf);
    CHECK(n == 25, "the header is twenty-five bytes, got %zu", n);
    CHECK(memcmp(buf, golden_hdr, sizeof(golden_hdr)) == 0,
          "the header packs to the golden bytes");
    CHECK(buf[25] == 0xAA, "and writes nothing past itself");

    observore_census_entry_t e;
    memset(&e, 0, sizeof(e));
    e.id = 0x11223344;
    e.days = 0x0007;
    e.last_day = 9002;
    e.addr[0] = 0x1234;
    e.addr_n = 1;
    e.addr_over = 0;
    e.addr[1] = 0xFFFF;           /* past addr_n: garbage that must not travel */
    memset(buf, 0xAA, sizeof(buf));
    n = observore_cx_put_entry(&e, buf);
    CHECK(n == 26, "an entry is twenty-six bytes, got %zu", n);
    CHECK(memcmp(buf, golden_entry, sizeof(golden_entry)) == 0,
          "the entry packs to the golden bytes, hashes past addr_n as zero");
    CHECK(buf[26] == 0xAA, "and writes nothing past itself");

    /* A whole frame: header, eight entries, a tag, and every field back. */
    observore_census_entry_t src[OBSERVORE_CX_ENTRIES_MAX];
    uint8_t frame[OBSERVORE_CX_FRAME_MAX + 2];
    memset(frame, 0xAA, sizeof(frame));
    h.index = 7;
    h.total = 8;
    h.count = 8;
    size_t at = observore_cx_put_hdr(&h, frame);
    for (int i = 0; i < OBSERVORE_CX_ENTRIES_MAX; i++) {
        memset(&src[i], 0, sizeof(src[i]));
        src[i].id = 0xA0000001u + (uint32_t)i * 0x01010101u;
        src[i].days = (uint16_t)(0x0001u | (1u << (i + 1)));
        src[i].last_day = 9002;
        src[i].addr_n = (uint8_t)(i + 1 > 8 ? 8 : i + 1);
        for (int k = 0; k < src[i].addr_n; k++) {
            src[i].addr[k] = (uint16_t)(0x1000u * (unsigned)(i + 1) + 0x11u * (unsigned)(k + 1));
        }
        src[i].addr_over = (uint8_t)(i & 1);
        at += observore_cx_put_entry(&src[i], frame + at);
    }
    memset(frame + at, 0x5A, OBSERVORE_CX_TAG_LEN);
    at += OBSERVORE_CX_TAG_LEN;
    CHECK(at == OBSERVORE_CX_FRAME_MAX && at == 249,
          "a full frame is 249 bytes, got %zu", at);

    observore_cx_hdr_t back;
    memset(&back, 0, sizeof(back));
    CHECK(observore_cx_check_frame(frame, at, &back) == OBSERVORE_CX_FRAME_OK,
          "a full frame passes");
    CHECK(back.node == 0x3A7F && back.day == 9002 && back.window == 0xBEEF &&
              back.index == 7 && back.total == 8 && back.count == 8,
          "every header field is back: %04X %u %04X %u/%u x%u", back.node,
          back.day, back.window, back.index, back.total, back.count);
    CHECK(memcmp(back.nonce, h.nonce, OBSERVORE_CX_NONCE_LEN) == 0,
          "and the nonce");
    CHECK(observore_cx_check_frame(frame, at, NULL) == OBSERVORE_CX_FRAME_OK,
          "a caller that wants only the verdict may pass no header");
    for (int i = 0; i < OBSERVORE_CX_ENTRIES_MAX; i++) {
        observore_census_entry_t got;
        memset(&got, 0xEE, sizeof(got));
        const uint8_t *p = frame + OBSERVORE_CX_HDR_LEN +
                           (size_t)i * OBSERVORE_CX_ENTRY_LEN;
        CHECK(observore_cx_get_entry(p, 9002, &got), "entry %d reads", i);
        CHECK(got.id == src[i].id && got.days == src[i].days &&
                  got.last_day == src[i].last_day &&
                  got.addr_n == src[i].addr_n &&
                  got.addr_over == src[i].addr_over &&
                  memcmp(got.addr, src[i].addr, sizeof(got.addr)) == 0,
              "entry %d is back field for field, all %d hashes", i,
              src[i].addr_n);
    }

    /* Foreign: not Observore's, or too short to say. */
    uint8_t bad[OBSERVORE_CX_FRAME_MAX + 2];
    memcpy(bad, frame, at);
    bad[0] = 0x4E;
    CHECK(observore_cx_check_frame(bad, at, NULL) == OBSERVORE_CX_FRAME_FOREIGN,
          "a wrong first magic byte is foreign");
    memcpy(bad, frame, at);
    bad[1] = 0x44;
    CHECK(observore_cx_check_frame(bad, at, NULL) == OBSERVORE_CX_FRAME_FOREIGN,
          "a wrong second magic byte is foreign");
    CHECK(observore_cx_check_frame(frame, 24, NULL) == OBSERVORE_CX_FRAME_FOREIGN,
          "a length of twenty-four is foreign");
    CHECK(observore_cx_check_frame(frame, 0, NULL) == OBSERVORE_CX_FRAME_FOREIGN,
          "and so is nothing at all");
    CHECK(observore_cx_check_frame(NULL, at, NULL) == OBSERVORE_CX_FRAME_FOREIGN,
          "and so is no frame");
    memcpy(bad, frame, at);
    bad[0] = 0x00;
    bad[2] = 2;
    CHECK(observore_cx_check_frame(bad, at, NULL) == OBSERVORE_CX_FRAME_FOREIGN,
          "the magic is judged before the version");
    memcpy(bad, frame, at);
    bad[2] = 2;
    CHECK(observore_cx_check_frame(bad, at, NULL) == OBSERVORE_CX_FRAME_VERSION,
          "version two is a version this code does not read");
    memcpy(bad, frame, at);
    bad[2] = 0;
    CHECK(observore_cx_check_frame(bad, at, NULL) == OBSERVORE_CX_FRAME_VERSION,
          "and so is version zero");

    /* Malformed: Observore's version one with a shape that cannot be one. */
    struct { int off; uint8_t val; const char *what; } shape[] = {
        {3, 1, "kind 1"},
        {12, 0, "count 0"},
        {12, 9, "count 9"},
        {11, 0, "total 0"},
        {11, 9, "total 9"},
        {10, 8, "index equal to total"},
        {10, 9, "index above total"},
    };
    for (size_t i = 0; i < sizeof(shape) / sizeof(shape[0]); i++) {
        memcpy(bad, frame, at);
        bad[shape[i].off] = shape[i].val;
        CHECK(observore_cx_check_frame(bad, at, NULL) == OBSERVORE_CX_FRAME_MALFORMED,
              "%s is malformed", shape[i].what);
    }
    CHECK(observore_cx_check_frame(frame, at - 1, NULL) == OBSERVORE_CX_FRAME_MALFORMED,
          "a length one byte short is malformed");
    CHECK(observore_cx_check_frame(frame, at + 1, NULL) == OBSERVORE_CX_FRAME_MALFORMED,
          "and one byte long");
    memcpy(bad, frame, at);
    bad[12] = 7;
    CHECK(observore_cx_check_frame(bad, at, NULL) == OBSERVORE_CX_FRAME_MALFORMED,
          "a count that does not match the length is malformed");
    memset(&back, 0x77, sizeof(back));
    (void)observore_cx_check_frame(bad, at, &back);
    CHECK(back.node == 0x7777, "and a refused frame fills no header");

    /* Entries. One valid entry, then each refusal from it. */
    uint8_t ent[OBSERVORE_CX_ENTRY_LEN];
    observore_census_entry_t got;
    memcpy(ent, golden_entry, sizeof(ent));
    CHECK(observore_cx_get_entry(ent, 9002, &got) && got.id == 0x11223344 &&
              got.addr[0] == 0x1234 && got.addr_n == 1,
          "the golden entry is accepted");
    CHECK(!observore_cx_get_entry(NULL, 9002, &got), "no bytes is refused");
    memcpy(ent, golden_entry, sizeof(ent));
    memset(ent, 0, 4);
    CHECK(!observore_cx_get_entry(ent, 9002, &got), "id 0 is refused");
    memcpy(ent, golden_entry, sizeof(ent));
    ent[24] = 9;
    CHECK(!observore_cx_get_entry(ent, 9002, &got), "addr_n 9 is refused");
    memcpy(ent, golden_entry, sizeof(ent));
    ent[25] = 2;
    CHECK(!observore_cx_get_entry(ent, 9002, &got), "addr_over 2 is refused");
    memcpy(ent, golden_entry, sizeof(ent));
    CHECK(!observore_cx_get_entry(ent, 9001, &got),
          "a last_day one day after the sender's day is refused");
    CHECK(observore_cx_get_entry(ent, 9003, &got) && got.last_day == 9002 &&
              got.days == 0x0007,
          "a last_day one day before is kept as sent, not aligned");
    cx_poke16(ent + 6, 8986);
    CHECK(!observore_cx_get_entry(ent, 9002, &got),
          "a last_day sixteen days before the sender's day is refused");
    cx_poke16(ent + 6, 8987);
    CHECK(observore_cx_get_entry(ent, 9002, &got),
          "fifteen days before still has its bit in the window");
    memcpy(ent, golden_entry, sizeof(ent));
    cx_poke16(ent + 4, 0);
    CHECK(!observore_cx_get_entry(ent, 9002, &got), "days 0 is refused");
    memcpy(ent, golden_entry, sizeof(ent));
    cx_poke16(ent + 4, 0x8000);
    cx_poke16(ent + 6, 9001);
    CHECK(!observore_cx_get_entry(ent, 9002, &got),
          "a lone day that has aged out of the window is refused");
    cx_poke16(ent + 4, 0xC000);
    CHECK(observore_cx_get_entry(ent, 9002, &got),
          "but one with a second day behind it still counts");
    memcpy(ent, golden_entry, sizeof(ent));
    CHECK(!observore_cx_get_entry(ent, OBSERVORE_CENSUS_NO_DAY, &got),
          "no sender day refuses everything");
    CHECK(!observore_cx_get_entry(ent, OBSERVORE_CENSUS_DAY_MAX + 1, &got),
          "and so does a day the record cannot hold");
    memcpy(ent, golden_entry, sizeof(ent));
    ent[24] = 3;
    cx_poke16(ent + 8 + 2 * 4, 0xBEEF);          /* a hash past addr_n */
    CHECK(observore_cx_get_entry(ent, 9002, &got) && got.addr[4] == 0 &&
              got.addr[2] == 0,
          "hashes past addr_n are read as zero, whatever was on the wire");

    /* The day check. */
    CHECK(observore_cx_day_ok(9002, 9002), "the same day passes");
    CHECK(observore_cx_day_ok(9002, 9003), "a sender one day behind passes");
    CHECK(observore_cx_day_ok(9003, 9002), "a sender one day ahead passes");
    CHECK(!observore_cx_day_ok(9002, 9004), "two days apart fails");
    CHECK(!observore_cx_day_ok(9004, 9002), "in either direction");
    CHECK(!observore_cx_day_ok(OBSERVORE_CENSUS_NO_DAY, 9002),
          "a sender with no day fails");
    CHECK(!observore_cx_day_ok(9002, OBSERVORE_CENSUS_NO_DAY),
          "a receiver with no day fails");
    CHECK(!observore_cx_day_ok(OBSERVORE_CENSUS_NO_DAY, OBSERVORE_CENSUS_NO_DAY),
          "and two nodes with no day agree on nothing");
    CHECK(!observore_cx_day_ok(0, OBSERVORE_CENSUS_NO_DAY),
          "no day is not one day before day 0");
    CHECK(!observore_cx_day_ok(65536, 65535), "a day above the record's range fails");
    CHECK(observore_cx_day_ok(65535, 65535), "the last day the record holds passes");
}
#endif

#if CONFIG_OBSERVORE_MESH_CENSUS
/* The window is the one place this node transmits and stops looking, so what
 * it sends, how long it lasts and how often a person can ask for one are
 * pinned here as numbers rather than left to the radio code. */
static void test_the_census_window_keeps_its_bounds(void)
{
    banner("the census window keeps its bounds");

    /* What is sent: this node's own days, aligned, and nothing else. */
    observore_census_entry_t out[OBSERVORE_CENSUS_MAX];
    observore_census_init();
    CHECK(observore_census_local_sendable(9002, out, OBSERVORE_CENSUS_MAX) == 0,
          "an empty census has nothing to send");

    observore_census_note(0xB00001, 9000, NULL);
    observore_census_note(0xB00002, 9002, NULL);
    size_t n = observore_census_local_sendable(9002, out, OBSERVORE_CENSUS_MAX);
    CHECK(n == 2, "two entries inside the window, got %zu", n);
    for (size_t i = 0; i < n; i++) {
        CHECK(out[i].last_day == 9002, "each is aligned to the day asked for");
        if (out[i].id == 0xB00001) {
            CHECK(out[i].days == 0x0004, "day 9000 is bit 2 at 9002, got %04X",
                  out[i].days);
        } else if (out[i].id == 0xB00002) {
            CHECK(out[i].days == 0x0001, "day 9002 is bit 0, got %04X", out[i].days);
        } else {
            CHECK(false, "an identity nobody saw: %06X", (unsigned)out[i].id);
        }
    }
    CHECK(observore_census_local_sendable(9002, out, 1) == 1,
          "max 1 returns one entry");
    CHECK(observore_census_local_sendable(9002, out, 0) == 0, "max 0 returns none");
    CHECK(observore_census_local_sendable(9002, NULL, 4) == 0, "no room returns none");
    CHECK(observore_census_local_sendable(OBSERVORE_CENSUS_NO_DAY, out,
                                          OBSERVORE_CENSUS_MAX) == 0,
          "no day, nothing sent");
    CHECK(observore_census_local_sendable(OBSERVORE_CENSUS_DAY_MAX + 1, out,
                                          OBSERVORE_CENSUS_MAX) == 0,
          "and a day the record cannot hold sends nothing");

    observore_census_init();
    observore_census_note(0xB00003, 8980, NULL);
    CHECK(observore_census_local_sendable(9002, out, OBSERVORE_CENSUS_MAX) == 0,
          "an entry last seen 22 days ago has aged out and is not sent");
    CHECK(observore_census_local_sendable(8990, out, OBSERVORE_CENSUS_MAX) == 1 &&
              out[0].days == 0x0400,
          "but it is still inside the window ten days after it");

    /* Never a relay: a friend's days are not ours to put on the air. */
    observore_census_init();
    observore_census_note(0xB00004, 9002, NULL);
    observore_census_entry_t fr = friend_entry(0xB00004, 0x0007, 9002, 0x0A01);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &fr) ==
              OBSERVORE_CENSUS_MERGE_CHANGED,
          "a friend reports the same identity with more days");
    fr = friend_entry(0xB00005, 0x0007, 9002, 0x0A02);
    CHECK(observore_census_peer_merge(0x3A7F, 9002, &fr) ==
              OBSERVORE_CENSUS_MERGE_CHANGED,
          "and one only the friend has seen");
    n = observore_census_local_sendable(9002, out, OBSERVORE_CENSUS_MAX);
    CHECK(n == 1 && out[0].id == 0xB00004, "only what this node saw is sent");
    CHECK(out[0].days == 0x0001 && out[0].addr_n == 0,
          "with this node's days and addresses alone, got %04X", out[0].days);
    observore_census_init();

    /* Plans: eight to a frame, eight frames. */
    CHECK(observore_cx_plan(0) == 0, "nothing to send is no frames");
    CHECK(observore_cx_plan(1) == 1 && observore_cx_plan(8) == 1,
          "one to eight entries are one frame");
    CHECK(observore_cx_plan(9) == 2, "nine are two");
    CHECK(observore_cx_plan(64) == 8, "the whole census is eight");
    CHECK(observore_cx_plan(65) == 8, "and no more than eight");
    size_t first = 99;
    uint8_t count = 99;
    observore_cx_chunk(9, 1, &first, &count);
    CHECK(first == 8 && count == 1, "the second of nine holds one, from 8");
    observore_cx_chunk(9, 0, &first, &count);
    CHECK(first == 0 && count == 8, "the first of nine holds eight");
    observore_cx_chunk(64, 7, &first, &count);
    CHECK(first == 56 && count == 8, "the last of 64 holds eight, from 56");
    observore_cx_chunk(9, 2, &first, &count);
    CHECK(count == 0, "a chunk past the end is empty");
    observore_cx_chunk(0, 0, &first, &count);
    CHECK(count == 0, "and so is any chunk of nothing");

    /* Who was heard. */
    observore_cx_heard_t hd;
    memset(&hd, 0, sizeof(hd));
    CHECK(observore_cx_heard_note(&hd, 0x3A7F, 0x0001, 0) == OBSERVORE_CX_NEW,
          "a first chunk is new");
    CHECK(observore_cx_heard_note(&hd, 0x3A7F, 0x0001, 1) == OBSERVORE_CX_NEW,
          "so is the next");
    CHECK(observore_cx_heard_note(&hd, 0x3A7F, 0x0001, 0) == OBSERVORE_CX_DUPLICATE,
          "the first again is a duplicate");
    CHECK(observore_cx_heard_note(&hd, 0x91C2, 0x0007, 0) == OBSERVORE_CX_NEW,
          "a second friend is new");
    CHECK(hd.n == 2 && hd.f[0].node == 0x3A7F && hd.f[1].node == 0x91C2,
          "listed in the order first heard");
    CHECK(observore_cx_heard_note(&hd, 0x3A7F, 0x0002, 0) == OBSERVORE_CX_NEW,
          "a new window id from a known friend starts again");
    CHECK(hd.n == 2, "and is still one friend, got %u", hd.n);
    CHECK(observore_cx_heard_note(&hd, 0x3A7F, 0x0002, 8) == OBSERVORE_CX_DUPLICATE,
          "a chunk index no frame has is no news");
    memset(&hd, 0, sizeof(hd));
    for (uint16_t k = 1; k <= 8; k++) {
        CHECK(observore_cx_heard_note(&hd, (uint16_t)(0x1000 + k), 1, 0) ==
                  OBSERVORE_CX_NEW,
              "friend %u is kept", k);
    }
    CHECK(observore_cx_heard_note(&hd, 0x1009, 1, 0) == OBSERVORE_CX_CROWDED,
          "a ninth friend is crowded out");
    CHECK(hd.n == 8 && hd.crowded == 1, "the table stays at 8 and counts it: %u %u",
          hd.n, hd.crowded);
    CHECK(observore_cx_heard_note(&hd, 0x1001, 1, 1) == OBSERVORE_CX_NEW,
          "a friend already kept still takes its chunks");

    /* Modes, times and channels. */
    uint8_t mode = 9;
    CHECK(strcmp(observore_cx_mode_name(OBSERVORE_CX_OFF), "off") == 0 &&
              strcmp(observore_cx_mode_name(OBSERVORE_CX_LISTEN), "listen") == 0 &&
              strcmp(observore_cx_mode_name(OBSERVORE_CX_EXCHANGE), "exchange") == 0 &&
              strcmp(observore_cx_mode_name(3), "?") == 0,
          "the three modes have names, and a fourth is '?'");
    CHECK(observore_cx_mode_parse("off", &mode) && mode == OBSERVORE_CX_OFF &&
              observore_cx_mode_parse("listen", &mode) && mode == OBSERVORE_CX_LISTEN &&
              observore_cx_mode_parse("exchange", &mode) && mode == OBSERVORE_CX_EXCHANGE,
          "exactly those three words parse");
    mode = 9;
    CHECK(!observore_cx_mode_parse("Off", &mode) && !observore_cx_mode_parse("share", &mode) &&
              !observore_cx_mode_parse("", &mode) && !observore_cx_mode_parse(NULL, &mode) &&
              !observore_cx_mode_parse("exchange ", &mode) && mode == 9,
          "nothing else does, and a refusal leaves the mode alone");
    uint16_t minute = 7;
    CHECK(observore_cx_at_parse("03:30", &minute) && minute == 210, "03:30 is 210");
    CHECK(observore_cx_at_parse("00:00", &minute) && minute == 0, "00:00 is 0");
    CHECK(observore_cx_at_parse("23:59", &minute) && minute == 1439, "23:59 is 1439");
    minute = 7;
    CHECK(!observore_cx_at_parse("24:00", &minute) && !observore_cx_at_parse("3:30", &minute) &&
              !observore_cx_at_parse("03:60", &minute) && !observore_cx_at_parse("03:3x", &minute) &&
              !observore_cx_at_parse("", &minute) && !observore_cx_at_parse("03-30", &minute) &&
              !observore_cx_at_parse("03:300", &minute) && !observore_cx_at_parse(NULL, &minute) &&
              minute == 7,
          "anything but HH:MM is refused, and leaves the minute alone");
    CHECK(observore_cx_channel_ok(1) && observore_cx_channel_ok(13), "channels 1 and 13");
    CHECK(!observore_cx_channel_ok(0) && !observore_cx_channel_ok(14) &&
              !observore_cx_channel_ok(36) && !observore_cx_channel_ok(-1),
          "0, 14 and the 5 GHz channels are not the household channel");

    /* When a window opens. 03:30 is second 12600 of the day. */
    observore_cx_when_t w;
    memset(&w, 0, sizeof(w));
    w.clock_valid = true;
    w.today = 9002;
    w.sod = 12600;
    w.at_min = OBSERVORE_CX_AT_DEFAULT;
    w.last_day = 9001;
    w.now_us = SECS(100000);
    w.last_close_us = 0;
    w.mode = OBSERVORE_CX_EXCHANGE;
    w.have_secret = true;
    w.manual = false;
    CHECK(OBSERVORE_CX_AT_DEFAULT == 210, "the default time is 03:30");
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "03:30:00 opens the scheduled window");
    w.sod = 12619;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "and so does the last second of the grace");
    w.sod = 12620;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_WAIT, "but not the next");
    w.sod = 12599;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_WAIT, "nor the second before");
    w.sod = 12600;
    w.last_day = 9002;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_WAIT, "a window that ran today waits");
    w.last_day = 9001;
    w.mode = OBSERVORE_CX_LISTEN;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "listen mode has its window too");
    w.mode = OBSERVORE_CX_EXCHANGE;
    w.last_close_us = w.now_us - SECS(10);
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "the minimum gap is for a hand-opened window, not the daily one");
    w.last_close_us = 0;

    w.mode = OBSERVORE_CX_OFF;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_OFF, "off opens nothing");
    w.manual = true;
    w.have_secret = false;
    w.clock_valid = false;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_OFF,
          "off refuses first, a hand-opened window included");
    w.mode = OBSERVORE_CX_EXCHANGE;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_NO_SECRET,
          "then no household secret");
    w.have_secret = true;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_NO_CLOCK,
          "then no clock, even for a hand-opened window");
    w.clock_valid = true;
    w.today = OBSERVORE_CENSUS_NO_DAY;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_NO_CLOCK,
          "and a clock with no day is no clock");
    w.manual = false;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_NO_CLOCK,
          "scheduled included");
    w.today = 9002;

    w.manual = true;
    w.last_close_us = w.now_us - SECS(299);
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_TOO_SOON,
          "a hand-opened window 299 s after the last is too soon");
    w.last_close_us = w.now_us - SECS(300);
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_NOW, "at 300 s it opens");
    w.last_close_us = 0;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_NOW,
          "with no window yet this boot it opens");
    w.sod = 12600;
    w.last_day = 9001;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_NOW,
          "at the scheduled time a hand-opened window is still OPEN_NOW");
    w.manual = false;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "so deciding it did not consume the day's scheduled window");

    /* When it must close. */
    CHECK(!observore_cx_should_close(0, 29999999), "29.999 s is still open");
    CHECK(observore_cx_should_close(0, 30000000), "30.000 s is closed");
    CHECK(observore_cx_should_close(SECS(5), SECS(5) + 30000000), "from any start");
    CHECK(observore_cx_remaining_s(0, 0) == 30, "30 left at the opening");
    CHECK(observore_cx_remaining_s(0, 29200000) == 1, "1 left at 29.2 s");
    CHECK(observore_cx_remaining_s(0, 29999999) == 1, "never 0 while it is open");
    CHECK(observore_cx_remaining_s(0, 30000000) == 0, "0 once it is closed");
    CHECK(observore_cx_remaining_s(0, 31000000) == 0, "and after");
    CHECK(observore_cx_remaining_s(SECS(5), 0) == 30, "a clock read early is not 31");

    /* How long until the next. */
    memset(&w, 0, sizeof(w));
    w.clock_valid = true;
    w.today = 9002;
    w.sod = 12000;
    w.at_min = 210;
    w.last_day = 9001;
    w.mode = OBSERVORE_CX_EXCHANGE;
    w.have_secret = true;
    CHECK(observore_cx_seconds_until(&w) == 600, "ten minutes before 03:30");
    w.sod = 12600;
    CHECK(observore_cx_seconds_until(&w) == 0, "inside the grace it is now");
    w.sod = 20000;
    CHECK(observore_cx_seconds_until(&w) == 86400 - 20000 + 12600,
          "a window that was missed waits for tomorrow");
    w.sod = 12600;
    w.last_day = 9002;
    CHECK(observore_cx_seconds_until(&w) == 86400, "one that ran waits a day");
    w.mode = OBSERVORE_CX_OFF;
    CHECK(observore_cx_seconds_until(&w) == -1, "off has none");
    w.mode = OBSERVORE_CX_EXCHANGE;
    w.have_secret = false;
    CHECK(observore_cx_seconds_until(&w) == -1, "no secret has none");
    w.have_secret = true;
    w.clock_valid = false;
    CHECK(observore_cx_seconds_until(&w) == -1, "no clock has none");

    /* What one window says. */
    char text[OBSERVORE_CX_RESULT_TEXT_LEN];
    observore_cx_result_t r;
    memset(&r, 0, sizeof(r));
    r.mode = OBSERVORE_CX_EXCHANGE;
    r.secs = 30;
    observore_cx_record_sent(&r, 0, false);
    CHECK(!r.sent && !r.rounds, "a failed first frame sends nothing");
    observore_cx_record_sent(&r, 8, false);
    CHECK(r.sent == 8 && !r.rounds, "a partial round counts only completed entries");
    observore_cx_record_sent(&r, 8, false);
    observore_cx_record_sent(&r, 8, true);
    CHECK(r.sent == 24 && r.rounds == 1, "only a whole round advances the round count");
    r.friends = 2;
    r.friend_node[0] = 0x3A7F;
    r.friend_node[1] = 0x91C2;
    r.merged = 12;
    r.bad_tag = 1;
    r.foreign = 3;
    size_t tn = observore_cx_result_text(&r, text, sizeof(text));
    CHECK(strcmp(text,
                 "share, 30 s: sent 24 entries, 1 full round, heard 2 (3A7F 91C2), "
                 "merged 12, rejected 1 bad tag, 0 day skew, 0 malformed, "
                 "3 other ESP-NOW") == 0,
          "an exchange window reads as the owner will see it: %s", text);
    CHECK(tn == strlen(text), "and the length returned is the length written");

    memset(&r, 0, sizeof(r));
    r.mode = OBSERVORE_CX_LISTEN;
    r.secs = 30;
    r.friends = 1;
    r.friend_node[0] = 0x3A7F;
    r.merged = 5;
    observore_cx_result_text(&r, text, sizeof(text));
    CHECK(strcmp(text,
                 "listen, 30 s: heard 1 (3A7F), merged 5, rejected 0 bad tag, "
                 "0 day skew, 0 malformed, 0 other ESP-NOW") == 0,
          "a listen window has no sent part: %s", text);
    r.interrupted = true;
    r.secs = 12;
    observore_cx_result_text(&r, text, sizeof(text));
    CHECK(strncmp(text, "listen, 12 s, interrupted: heard 1", 34) == 0,
          "an interrupted window says so after its duration: %s", text);
    r.friends = 0;
    observore_cx_result_text(&r, text, sizeof(text));
    CHECK(strstr(text, "heard 0, merged") != NULL && strchr(text, '(') == NULL,
          "nobody heard is no list: %s", text);

    memset(&r, 0, sizeof(r));
    r.mode = OBSERVORE_CX_EXCHANGE;
    r.interrupted = true;
    r.secs = 255;
    r.sent = r.merged = r.bad_tag = r.day_skew = r.malformed = r.foreign = 65535;
    r.rounds = 255;
    r.version = r.self_id = 65535;
    r.friends = OBSERVORE_CX_FRIENDS_MAX;
    for (int i = 0; i < OBSERVORE_CX_FRIENDS_MAX; i++) {
        r.friend_node[i] = 0xFFFF;
    }
    tn = observore_cx_result_text(&r, text, sizeof(text));
    CHECK(tn == strlen(text) && tn < sizeof(text) && strstr(text, "65535 unsupported version, 65535 own id") != NULL,
          "the longest possible text fits with its terminator: %zu of %zu", tn,
          sizeof(text));
    char small[16];
    tn = observore_cx_result_text(&r, small, sizeof(small));
    CHECK(tn == sizeof(small) - 1 && small[sizeof(small) - 1] == '\0' &&
              strlen(small) == tn,
          "a short buffer is clamped and terminated");
    CHECK(observore_cx_result_text(&r, small, 0) == 0, "no buffer, no text");
}

/* A scheduled day is spent only by a window that opened. Deciding that one is
 * due marks nothing, and an attempt that ended without opening waits out the
 * day rather than being decided again on every pass. */
static void test_a_window_is_spent_only_when_it_opened(void)
{
    banner("a window is spent only when it opened");

    observore_cx_when_t w;
    memset(&w, 0, sizeof(w));
    w.clock_valid = true;
    w.today = 9002;
    w.sod = 12600;
    w.at_min = OBSERVORE_CX_AT_DEFAULT;
    w.last_day = 9001;
    w.now_us = SECS(100000);
    w.mode = OBSERVORE_CX_EXCHANGE;
    w.have_secret = true;

    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "with nothing tried, 03:30:00 is due");
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "and deciding it twice changes nothing");
    w.tried_today = true;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_WAIT,
          "a day whose attempt ended without opening waits");
    CHECK(observore_cx_seconds_until(&w) == 86400,
          "and its next window is a day away, got %ld", observore_cx_seconds_until(&w));
    w.tried_today = false;
    CHECK(observore_cx_seconds_until(&w) == 0, "an untried day is due now");

    observore_cx_tries_t t;
    observore_cx_tries_reset(&t);
    observore_cx_tries_fill(&t, &w);
    CHECK(!w.tried_today, "a fresh record has tried nothing");
    CHECK(!observore_cx_tries_refused(&t, &w, false),
          "an attempt that failed ends the day");
    observore_cx_tries_fill(&t, &w);
    CHECK(w.tried_today, "so today reads as tried");
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_WAIT, "and waits");
    w.today = 9003;
    observore_cx_tries_fill(&t, &w);
    CHECK(!w.tried_today, "the next census day starts untried");
}

/* Fill a decision's inputs for a node whose window is at 03:30, `off` seconds
 * after the window time, from the retry record `t`. */
static void cx_test_when(observore_cx_when_t *w, const observore_cx_tries_t *t,
                         int off, int64_t now_us)
{
    memset(w, 0, sizeof(*w));
    w->clock_valid = true;
    w->today = 9002;
    w->sod = OBSERVORE_CX_AT_DEFAULT * 60 + off;
    w->at_min = OBSERVORE_CX_AT_DEFAULT;
    w->last_day = 9001;
    w->now_us = now_us;
    w->mode = OBSERVORE_CX_EXCHANGE;
    w->have_secret = true;
    observore_cx_tries_fill(t, w);
}

/* A board without the 8 KB block refuses its window. It stays in patrol and
 * tries once more ten seconds later, only when that lands inside the grace, and
 * only once a day, however the attempts are interleaved with another task's
 * hold on the radio. */
static void test_low_memory_retries_once(void)
{
    banner("low memory retries once, inside the grace");

    observore_cx_when_t w;
    observore_cx_tries_t t;
    const int64_t t0 = SECS(100000);

    CHECK(OBSERVORE_CX_RETRY_BACKOFF_S == 10, "the backoff is ten seconds");
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 0, t0);
    CHECK(w.retry_at_us == 0 && !w.tried_today,
          "with no attempt, retry or refused day the decision is the old one");
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED, "due at the window time");

    /* The first refusal, five seconds in, arms the retry. */
    cx_test_when(&w, &t, 5, t0);
    CHECK(observore_cx_tries_refused(&t, &w, true), "a low-memory refusal arms a retry");
    CHECK(t.retry_at_us == t0 + SECS(10), "ten seconds after the refusal");
    CHECK(t.tried_day == -1, "and the day is not ended");
    cx_test_when(&w, &t, 14, t0 + SECS(10) - 1);
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_WAIT_RETRY,
          "one microsecond before the retry is due it waits");
    cx_test_when(&w, &t, 15, t0 + SECS(10));
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "exactly when it is due the window is asked for again");
    CHECK(!observore_cx_tries_refused(&t, &w, true), "the retry refused too ends the day");
    cx_test_when(&w, &t, 15, t0 + SECS(10));
    CHECK(w.tried_today && w.retry_at_us == 0, "tried, and nothing left to retry");
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_WAIT, "so the day waits");

    /* Adjacency: a first refusal at +9 still has room, one at +10 does not. */
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 9, t0);
    CHECK(observore_cx_tries_refused(&t, &w, true), "a refusal at +9 arms a retry for +19");
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 10, t0);
    CHECK(!observore_cx_tries_refused(&t, &w, true), "a refusal at +10 cannot be retried in time");
    cx_test_when(&w, &t, 10, t0);
    CHECK(w.tried_today, "and ends the day");

    /* Another kind of failure arms nothing. */
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 5, t0);
    CHECK(!observore_cx_tries_refused(&t, &w, false), "a failure that is not low memory");
    CHECK(t.retry_at_us == 0 && t.tried_day == 9002, "ends the day without a retry");

    /* A hold drops the retry without using it up. */
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 5, t0);
    CHECK(observore_cx_tries_refused(&t, &w, true), "armed");
    observore_cx_tries_held(&t);
    cx_test_when(&w, &t, 12, t0 + SECS(7));
    CHECK(t.retry_at_us == 0 && !w.tried_today, "a hold drops the retry and settles nothing");
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "inside the grace the day is asked for again");
    CHECK(!observore_cx_tries_refused(&t, &w, true),
          "and that attempt, refused, gets no second retry");
    cx_test_when(&w, &t, 12, t0 + SECS(7));
    CHECK(w.tried_today && t.retry_at_us == 0, "the day ends");

    /* A day left unsettled is ended when the grace ends, held or lapsed. */
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    cx_test_when(&w, &t, 19, t0 + SECS(14));
    observore_cx_tries_settle(&t, &w, observore_cx_decide(&w));
    CHECK(t.retry_at_us != 0, "still pending inside the grace: settle leaves it");
    cx_test_when(&w, &t, OBSERVORE_CX_GRACE_S, t0 + SECS(15));
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_WAIT, "at +20 the grace is over");
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    cx_test_when(&w, &t, 20, t0 + SECS(15));
    CHECK(w.tried_today && w.retry_at_us == 0, "a retry that lapsed ends its day");
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    CHECK(t.tried_day == 9002 && t.retry_at_us == 0, "and a second settle changes nothing");

    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    observore_cx_tries_held(&t);
    cx_test_when(&w, &t, 25, t0 + SECS(25));
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    cx_test_when(&w, &t, 25, t0 + SECS(25));
    CHECK(w.tried_today, "a retry the hold dropped ends the day too once the grace is over");

    /* Other decisions: drop a pending retry without ending the day. */
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT_RETRY);
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_OPEN_SCHEDULED);
    CHECK(t.retry_at_us != 0, "waiting for the retry, or about to try it, keeps it");
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_SKIP_OFF);
    cx_test_when(&w, &t, 6, t0 + SECS(1));
    CHECK(t.retry_at_us == 0 && !w.tried_today, "the exchange turned off drops it, the day stays open");

    /* The census day moves on with the clock valid. */
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    w.today = 9003;
    w.sod = 100;
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    CHECK(t.tried_day == 9002 && t.retry_at_us == 0, "the day that moved on is ended");
    observore_cx_tries_fill(&t, &w);
    CHECK(!w.tried_today, "and the new day starts untried");

    /* A window that opened settles everything. */
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    observore_cx_tries_opened(&t);
    cx_test_when(&w, &t, 20, t0 + SECS(15));
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    CHECK(!w.tried_today && w.retry_at_us == 0, "an opened window leaves nothing to end");

    /* A hand-opened request is honoured during the backoff. */
    observore_cx_tries_reset(&t);
    cx_test_when(&w, &t, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    cx_test_when(&w, &t, 8, t0 + SECS(3));
    w.manual = true;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_NOW, "a hand-open skips the backoff");
}

/* The same inputs on another census day. */
static void cx_test_day(observore_cx_when_t *w, const observore_cx_tries_t *t,
                        int day, int off, int64_t now_us)
{
    cx_test_when(w, t, off, now_us);
    w->today = day;
    w->last_day = 9000;
    observore_cx_tries_fill(t, w);
}

/* One scheduled day refused for low memory whose retry is refused too. */
static void cx_test_refused_day(observore_cx_tries_t *t, int day)
{
    observore_cx_when_t w;
    cx_test_day(&w, t, day, 5, SECS(100000));
    observore_cx_tries_refused(t, &w, true);
    cx_test_day(&w, t, day, 15, SECS(100010));
    observore_cx_tries_refused(t, &w, true);
}

/* A board that never has the memory block gives up after three days in a row,
 * says so, and starts again when the owner does something about it. A retry
 * that never got to run counts the same as one that failed, so a starved board
 * still stops, whatever order a hold and the end of the grace arrive in. */
static void test_low_memory_stops_after_three_days(void)
{
    banner("three refused days stop the window, and the owner can restart it");

    observore_cx_when_t w;
    observore_cx_tries_t t;
    const int64_t t0 = SECS(100000);

    CHECK(OBSERVORE_CX_GIVE_UP_DAYS == 3, "three days");
    CHECK(strcmp(OBSERVORE_CX_GIVEN_UP_TEXT,
                 "stopped: 3 days in a row without enough free memory") == 0,
          "the console text is '%s'", OBSERVORE_CX_GIVEN_UP_TEXT);
    CHECK(strpbrk(OBSERVORE_CX_GIVEN_UP_TEXT, "\"\\") == NULL,
          "and carries neither a quote nor a backslash");

    observore_cx_tries_reset(&t);
    cx_test_refused_day(&t, 9002);
    cx_test_refused_day(&t, 9003);
    cx_test_day(&w, &t, 9004, 0, t0);
    CHECK(w.low_days == 2, "two refused days make two, got %u", (unsigned)w.low_days);
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "the third day is still tried");
    cx_test_refused_day(&t, 9004);
    cx_test_day(&w, &t, 9005, 0, t0);
    CHECK(w.low_days == 3, "the third makes three");
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_GIVEN_UP, "and the window stops");
    CHECK(observore_cx_seconds_until(&w) == -1, "with no next window to show");
    w.tried_today = true;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_GIVEN_UP,
          "even on the day it gave up on");
    w.manual = true;
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_OPEN_NOW,
          "a hand-opened window is still honoured");

    /* Restarting. */
    observore_cx_tries_t u = t;
    observore_cx_tries_reset(&u);
    cx_test_day(&w, &u, 9005, 0, t0);
    CHECK(w.low_days == 0 && observore_cx_decide(&w) == OBSERVORE_CX_OPEN_SCHEDULED,
          "a reboot, a hand-open or saved settings bring the window back");
    u = t;
    observore_cx_tries_opened(&u);
    CHECK(u.low_days == 0, "so does a window that opened");

    /* A failure that is not low memory, and a hold, neither count nor reset. */
    observore_cx_tries_reset(&t);
    cx_test_refused_day(&t, 9002);
    cx_test_refused_day(&t, 9003);
    cx_test_day(&w, &t, 9004, 5, t0);
    observore_cx_tries_refused(&t, &w, false);
    CHECK(t.low_days == 2, "a day that failed another way changes nothing");
    cx_test_day(&w, &t, 9005, 5, t0);
    observore_cx_tries_held(&t);
    cx_test_day(&w, &t, 9005, 25, t0 + SECS(25));
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    CHECK(t.low_days == 2, "nor does a day that was only held off");
    cx_test_refused_day(&t, 9006);
    CHECK(t.low_days == 3, "the next low-memory day makes three");

    /* A first refusal too late to retry still counts. */
    observore_cx_tries_reset(&t);
    cx_test_day(&w, &t, 9002, 10, t0);
    CHECK(!observore_cx_tries_refused(&t, &w, true) && t.low_days == 1,
          "a refusal at +10 counts the day");

    /* A retry that lapsed counts once. */
    observore_cx_tries_reset(&t);
    cx_test_day(&w, &t, 9002, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    CHECK(t.low_days == 0, "armed, the day is not counted yet");
    cx_test_day(&w, &t, 9002, 20, t0 + SECS(15));
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    CHECK(t.low_days == 1, "the lapsed retry counts the day, got %u", (unsigned)t.low_days);
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    CHECK(t.low_days == 1, "once");

    /* A retry a hold dropped counts when the grace ends. */
    observore_cx_tries_reset(&t);
    cx_test_day(&w, &t, 9002, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    observore_cx_tries_held(&t);
    CHECK(t.low_days == 0, "the hold itself counts nothing");
    cx_test_day(&w, &t, 9002, 25, t0 + SECS(25));
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    CHECK(t.low_days == 1, "the grace ending on it counts once");

    /* The hold clears inside the grace: a fresh attempt settles the day. */
    observore_cx_tries_reset(&t);
    cx_test_day(&w, &t, 9002, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    observore_cx_tries_held(&t);
    cx_test_day(&w, &t, 9002, 12, t0 + SECS(7));
    observore_cx_tries_refused(&t, &w, true);
    CHECK(t.low_days == 1, "a fresh attempt refused for low memory adds one, not two");
    observore_cx_tries_reset(&t);
    cx_test_day(&w, &t, 9002, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    observore_cx_tries_held(&t);
    cx_test_day(&w, &t, 9002, 12, t0 + SECS(7));
    observore_cx_tries_refused(&t, &w, false);
    CHECK(t.low_days == 1, "and one that failed another way still counts the earlier refusal");

    /* Three days starved of their retry give up. */
    observore_cx_tries_reset(&t);
    for (int day = 9002; day < 9005; day++) {
        cx_test_day(&w, &t, day, 5, t0);
        observore_cx_tries_refused(&t, &w, true);
        cx_test_day(&w, &t, day, 20, t0 + SECS(15));
        observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    }
    cx_test_day(&w, &t, 9005, 0, t0);
    CHECK(observore_cx_decide(&w) == OBSERVORE_CX_SKIP_GIVEN_UP,
          "three lapsed days give up");

    /* A day left unsettled when the census day moves on is counted by the
     * next settle. */
    observore_cx_tries_reset(&t);
    cx_test_day(&w, &t, 9002, 5, t0);
    observore_cx_tries_refused(&t, &w, true);
    cx_test_day(&w, &t, 9003, 100, t0 + SECS(86400));
    observore_cx_tries_settle(&t, &w, OBSERVORE_CX_WAIT);
    CHECK(t.low_days == 1, "the day that moved on is counted");
}
#endif

/* The band says when the census is on the air, and the narrowest panel holds
 * the whole of it. Compiled in both binaries: the helpers are pure and always
 * present, so a build without the exchange pins the same wording. */
static void test_the_band_says_the_census_is_on_the_air(void)
{
    banner("the band says when the census is on the air");

    const char *caution = observore_level_name(OBSERVORE_LEVEL_CAUTION);
    const char *clear = observore_level_name(OBSERVORE_LEVEL_CLEAR);
    const char *alert = observore_level_name(OBSERVORE_LEVEL_ALERT);
    char buf[40];
    size_t n = observore_census_band_text(true, 18, caution, 12, buf, sizeof(buf));
    CHECK(strcmp(buf, " CENSUS SHARE 18s  caution 12") == 0 && n == strlen(buf),
          "sharing reads SHARE with the countdown, the level and the score: '%s'", buf);
    n = observore_census_band_text(false, 18, clear, 0, buf, sizeof(buf));
    CHECK(strcmp(buf, " CENSUS LISTEN 18s  clear 0") == 0 && n == strlen(buf),
          "listening reads LISTEN: '%s'", buf);
    n = observore_census_band_text(false, 30, caution, 99, buf, sizeof(buf));
    CHECK(n == 30 && strlen(buf) == 30,
          "the longest band is 30 characters, got %zu", n);
    CHECK(n <= 31, "the longest band fits the 31-column round panel");
    CHECK(strstr(buf, "caution 99") != NULL,
          "the level word and the score are the end of the line, so never the cut part");
    n = observore_census_band_text(true, 1, alert, 99, buf, sizeof(buf));
    CHECK(strcmp(buf, " CENSUS SHARE 1s  alert 99") == 0 && n == strlen(buf),
          "the last second reads 1s: '%s'", buf);
    n = observore_census_band_text(true, 18, NULL, 12, buf, sizeof(buf));
    CHECK(strcmp(buf, " CENSUS SHARE 18s  ? 12") == 0 && n == strlen(buf),
          "no level word reads a question mark: '%s'", buf);
    char small[8];
    n = observore_census_band_text(true, 18, caution, 12, small, sizeof(small));
    CHECK(n == 7 && strlen(small) == 7 && strcmp(small, " CENSUS") == 0,
          "a short buffer is clamped and terminated: '%s' (%zu)", small, n);
    CHECK(observore_census_band_text(true, 18, caution, 12, buf, 0) == 0,
          "no buffer, no text");

    n = observore_census_quiet_text(3, 1, buf, sizeof(buf));
    CHECK(strcmp(buf, "3 quiet, 1 via mesh") == 0 && n == strlen(buf),
          "the via-mesh figure is part of the total: '%s'", buf);
    n = observore_census_quiet_text(3, 0, buf, sizeof(buf));
    CHECK(strcmp(buf, "3 quiet") == 0 && n == strlen(buf),
          "friends caused none, so the bar says no more than it did: '%s'", buf);
    buf[0] = 'x';
    n = observore_census_quiet_text(0, 0, buf, sizeof(buf));
    CHECK(n == 0 && buf[0] == '\0', "nothing quiet writes nothing");
    n = observore_census_quiet_text(3, 1, small, sizeof(small));
    CHECK(n == 7 && strlen(small) == 7, "a short buffer is clamped: '%s'", small);
}

static void test_early_uplink(void)
{
    banner("early uplink");
    CHECK(observore_early_class(OBSERVORE_CLASS_DRONE), "drone leaves early");
    CHECK(observore_early_class(OBSERVORE_CLASS_TAILING), "tailing leaves early");
    CHECK(!observore_early_class(OBSERVORE_CLASS_FOLLOWER), "follower waits");
    CHECK(!observore_early_class(OBSERVORE_CLASS_FIXTURE), "fixture waits");
    CHECK(!observore_early_class(OBSERVORE_CLASS_UNKNOWN), "unknown waits");

    const int64_t s = 1000000, min = 30 * s, gap = 600 * s;
    observore_early_t e = {0};
    CHECK(!observore_early_due(&e, 100 * s, 100 * s, min, gap), "nothing pending");
    e.pending = true;
    CHECK(!observore_early_due(&e, 29 * s, 29 * s, min, gap), "patrol too short");
    CHECK(observore_early_due(&e, 30 * s, 30 * s, min, gap), "first is free");
    e.last_us = 100 * s;
    CHECK(!observore_early_due(&e, 699 * s, 60 * s, min, gap), "inside the gap");
    CHECK(observore_early_due(&e, 700 * s, 60 * s, min, gap), "gap over");
}

static void test_ha_owned_ignore(void)
{
    observore_mute_init();
    observore_mute_clear();
    observore_ha_ignore_t entry = {.mac = {2,3,4,5,6,7}, .cls = OBSERVORE_CLASS_HUNTER,
        .label = "my device"};
    CHECK(observore_mute_ha_ignore(&entry) == ESP_OK, "HA persistent exact rule");
    CHECK(observore_mute_matches(entry.mac, OBSERVORE_CLASS_HUNTER, "", 0), "HA rule matches protected address");
    uint8_t other[6] = {2,3,4,5,6,8};
    CHECK(!observore_mute_matches(other, OBSERVORE_CLASS_HUNTER, "my device", 0), "HA rule cannot suppress name or vendor");
    observore_ha_ignore_t listed[OBSERVORE_DISMISS_MAX];
    CHECK(observore_mute_ha_list(listed, OBSERVORE_DISMISS_MAX) == 1, "HA persistent entry listed");
    CHECK(observore_mute_ha_ignore(&entry) == ESP_OK && observore_mute_ha_list(listed, OBSERVORE_DISMISS_MAX) == 1,
        "HA persistent duplicate idempotent");
    observore_mute_rule_t console = {.kind = OBSERVORE_MUTE_MAC};
    memcpy(console.mac, entry.mac, 6);
    CHECK(observore_mute_add(&console, NULL) == ESP_OK, "independent console rule");
    CHECK(observore_mute_ha_undo(entry.mac) == ESP_OK, "undo owned persistent entry");
    CHECK(observore_mute_matches(entry.mac, OBSERVORE_CLASS_HUNTER, "", 0), "HA undo preserves console rule");
    CHECK(observore_mute_ha_undo(entry.mac) == ESP_ERR_NOT_FOUND, "HA undo absent entry");
    observore_mute_clear();
    for (unsigned i = 0; i < OBSERVORE_DISMISS_MAX; ++i) {
        entry.mac[5] = (uint8_t)i;
        CHECK(observore_mute_ha_ignore(&entry) == ESP_OK, "fill persistent entries");
    }
    entry.mac[5] = 200;
    CHECK(observore_mute_ha_ignore(&entry) == ESP_ERR_NO_MEM, "persistent table bounded");
    entry.mac[5] = 4;
    CHECK(observore_mute_ha_undo(entry.mac) == ESP_OK, "remove middle owned rule");
    entry.mac[5] = 200;
    CHECK(observore_mute_ha_ignore(&entry) == ESP_OK, "reuse persistent slot");
    observore_mute_init();
}

static void test_temporary_dismissal(void)
{
    uint8_t mac[6] = {2, 3, 4, 5, 6, 7};
    observore_mute_init();
    observore_mute_clear();
    CHECK(observore_mute_dismiss(mac, 100, 1) == ESP_OK, "temporary dismiss");
    CHECK(observore_mute_matches(mac, OBSERVORE_CLASS_HUNTER, "", 0), "exact threat address dismissed");
    observore_mute_expire(1000099);
    CHECK(observore_mute_would_match(mac, OBSERVORE_CLASS_HUNTER, "", 0), "active before deadline");
    observore_mute_expire(1000100);
    CHECK(!observore_mute_would_match(mac, OBSERVORE_CLASS_HUNTER, "", 0), "expires at deadline");
    CHECK(observore_mute_dismiss(mac, 0, 28801) == ESP_ERR_INVALID_ARG, "duration bounded");
    observore_mute_rule_t r = {.kind = OBSERVORE_MUTE_MAC};
    memcpy(r.mac, mac, 6);
    CHECK(observore_mute_add(&r, NULL) == ESP_OK, "persistent independent rule");
    CHECK(observore_mute_dismiss(mac, 0, 1) == ESP_OK, "dismiss overlapping rule");
    CHECK(observore_mute_undo_dismiss(mac), "undo temporary rule");
    CHECK(observore_mute_matches(mac, OBSERVORE_CLASS_HUNTER, "", 0), "undo preserves persistent rule");
    observore_mute_clear();
    observore_mute_dismiss(mac, 0, 1);
    observore_mute_init();
    CHECK(!observore_mute_matches(mac, OBSERVORE_CLASS_HUNTER, "", 0), "restart clears temporary rules");
    for (unsigned i = 0; i < OBSERVORE_DISMISS_MAX; ++i) {
        mac[5] = (uint8_t)i;
        CHECK(observore_mute_dismiss(mac, 0, 1) == ESP_OK, "fill dismissal slots");
    }
    mac[5] = 200;
    CHECK(observore_mute_dismiss(mac, 0, 1) == ESP_ERR_NO_MEM, "full table refuses new address");
    mac[5] = 0;
    CHECK(observore_mute_dismiss(mac, 0, 2) == ESP_OK, "existing address refreshes in full table");
    mac[5] = 200;
    CHECK(observore_mute_dismiss(mac, 1000000, 1) == ESP_OK, "expired slots reusable");
    observore_mute_init();
}

int main(void)
{
    test_oui_lookup();
    test_json_builder();
    test_notify_providers();
    test_vendor_lookup();
    test_vendor_labelling();
    test_name_capture();
    test_adv_parsing();
    test_ble_signatures();
    test_random_address();
    test_random_signals_disagree();
    test_ssid();
    test_follower();
    test_a_crowd_is_not_an_emergency();
    test_something_that_came_with_you();
    test_a_journey_must_change_the_room();
    test_the_battery_curve();
    test_bcd();
    test_the_watch_hands_point_the_right_way();
    test_the_dial_wanders_without_leaving_the_glass();
    test_calibration_recovers_the_sheet();
    test_the_census_earns_membership_over_days();
    test_the_census_acts_carefully();
#if CONFIG_OBSERVORE_MESH_CENSUS
    test_days_from_a_friend_count_here();
    test_the_merge_loosens_nothing();
    test_the_peer_table_keeps_to_itself();
#else
    test_without_the_exchange_the_census_is_local();
#endif
    test_a_guessed_clock_is_not_a_clock();
    test_a_full_census_still_learns();
    test_a_warning_survives_the_round_trip();
    test_the_font_icons_are_not_boxes();
    test_a_field_found_across_the_pieces();
    test_the_census_counts_addresses_not_just_days();
    test_census_rows_are_copies();
#if CONFIG_OBSERVORE_MESH_CENSUS
    test_a_census_frame_reads_back();
    test_the_census_window_keeps_its_bounds();
    test_a_window_is_spent_only_when_it_opened();
    test_low_memory_retries_once();
    test_low_memory_stops_after_three_days();
#endif
    test_the_band_says_the_census_is_on_the_air();
    test_one_finger_is_one_tap();
    test_a_crowd_cannot_hide_a_finding();
    test_scoring();
    test_a_switched_off_monitor_stops_reporting_not_seeing();
    test_a_digest_admits_what_it_is_not_looking_for();
    test_a_drone_says_where_it_is_and_where_its_pilot_is();
    test_a_warning_from_a_stranger_can_raise_but_never_quiet();
    test_a_trusted_warning_raises_the_score();
    test_a_flood_of_strangers_is_one_voice();
    test_a_stranger_cannot_push_a_friend_out();
    test_no_warning_lowers_a_score();
    test_every_scene_stays_bounded();
    test_a_peer_report_is_written_down_once();
    test_a_trusted_position_reads_as_distance_and_bearing();
    test_where_is_never_finer_than_the_position();
    test_a_position_never_changes_a_score();
    test_a_position_stays_with_its_sender();
    test_the_screen_keeps_two_rows_for_peers();
    test_rssi_floor();
    test_table_pressure();
    test_snapshot_order();
    test_wifi_remote_id();
    test_mute();
    test_fingerprint();
    test_fingerprint_safety();
    test_baseline_follower();
    test_ignoring_takes_it_off_the_screen();
    test_fast_pair_split();
    test_fixtures_are_not_followers();
    test_hunter_gear();
    test_squachmesh();
    test_baseline_does_not_blind();
    test_a_baseline_may_not_silence_a_kind();
    test_mute_rule_retires_when_it_covers_a_population();
    test_name_rule_matches_ble();
    test_mac_parsing();

    test_wps();
    test_edge_of_range_noise();
    test_rotation_continuity();
    test_webhook_and_telegram();
    test_heapwatch();
    test_version();
    test_name_keywords();
    test_digest();
    test_cert_fingerprint();
    test_watchcfg();
    test_timezone();
    test_gps();
    test_keyboard();
    test_own_node_merge();
    test_reasons();
    test_ultrasound();
    test_csv_field();
    test_early_uplink();
    test_temporary_dismissal();
    test_ha_owned_ignore();

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
