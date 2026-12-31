/* Observore -- a passive counter-surveillance detector for the XIAO ESP32S3.
 *
 * It listens, and it never transmits while listening: BLE scanning is passive
 * (no SCAN_REQ leaves the radio) and Wi-Fi sniffing is receive-only.  The one
 * time it transmits is when you ask it to, by holding the button to raise the
 * console SoftAP and read what it has seen.
 */

#include <inttypes.h>

#include "esp_ota_ops.h"

#include "observore_auth.h"
#include "observore_httpscert.h"
#include "observore_tz.h"
#include "observore_gps.h"
#include "observore_ioexp.h"
#include "observore_ble.h"
#include <limits.h>

#include "observore_census.h"
#include "observore_clock.h"
#include "observore_crashlog.h"
#include "observore_early.h"
#include "observore_history.h"
#include "observore_improv.h"
#include "observore_led.h"
#include "observore_audio.h"
#include "observore_mic.h"
#include "observore_power.h"
#include "observore_sd.h"
#include "observore_sdlog.h"
#include "observore_battery.h"
#include "observore_motion.h"
#include "observore_rtc.h"
#include "observore_mute.h"
#include "observore_monitors.h"
#include "observore_meshkey.h"
#include "observore_modelock.h"
#include "observore_espnow.h"
#include "observore_peer.h"
#include "observore_mqtt.h"
#include "observore_nodepos.h"
#include "observore_netcfg.h"
#include "observore_nvs.h"
#include "observore_util.h"
#include "observore_notify.h"
#include "observore_update.h"
#include "observore_heapwatch.h"
#include "observore_runs.h"
#include "observore_touch.h"
#include "observore_rotary.h"
#include "observore_display.h"
#include "observore_track.h"
#include "observore_web.h"
#include "observore_wifi.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "observore";

#define BUTTON_GPIO        ((gpio_num_t)CONFIG_OBSERVORE_BUTTON_GPIO)
/* A short hold alternates the two modes you actually live in.  A long hold
 * raises the SoftAP, which is only needed for first-time setup or when you are
 * away from the configured network -- so it should not be in the way the rest
 * of the time. */
#define BUTTON_HOLD_MS     1500
#define BUTTON_CONSOLE_MS  4000
#define BUTTON_POLL_MS     50
#define HEARTBEAT_US       (15 * 1000000LL)

/* Observore alternates between patrolling and being on the network.  All
 * Wi-Fi detection -- the access-point scan and the promiscuous sniff both --
 * runs only while patrolling, so a device parked permanently on the uplink is
 * a BLE-only detector.  Alternating keeps the full sensor and still delivers
 * notifications and a reachable console. */
static void enter_mode(observore_mode_t next);

static int64_t s_mode_since_us;
static int64_t s_next_uplink_try_us;
#if CONFIG_OBSERVORE_EARLY_UPLINK
static observore_early_t s_early;
#endif
/* Set by the button task, acted on by the main loop, which has the heap for
 * the snapshot a baseline needs. */
static volatile bool s_baseline_requested;
/* Set once this boot has actually patrolled, which is half of what a new image
 * has to do before its rollback is cancelled. */
static bool    s_patrolled_since_boot;
static bool    s_image_confirmed;
static observore_level_t s_last_level = OBSERVORE_LEVEL_CLEAR;

#if CONFIG_OBSERVORE_MESH_CENSUS
/* The census window and the radio modes.
 *
 * A window runs from patrol, so main.c moves the radio there and back, and the
 * button task can ask for a mode change at any moment. ESP-NOW must not be up
 * while Wi-Fi is stopped and restarted, so every mode change takes this lock,
 * and one asked for from another task while a window is open is not applied: it
 * is kept in s_mode_request, and the main loop closes the window and applies it
 * the moment it has. The owner's gesture wins, a few seconds late at worst.
 *
 * Recursive because the window orchestration calls enter_mode() while holding
 * it, and enter_mode() calls itself when a join fails and falls back to
 * patrol. Improv takes it too, for the join it makes over the cable, through
 * observore_mode_lock() and observore_mode_unlock() below. */
static TaskHandle_t         s_main_task;
static SemaphoreHandle_t    s_mode_lock;
static volatile int         s_mode_request = -1;
static observore_mode_t     s_cx_prior;

/* True while the node waits in patrol for the one retry after a window was
 * refused for want of memory. Going back to the uplink for ten seconds and
 * leaving it again would bounce the network twice for one day's window, so the
 * node stays, and the main loop idles in short passes instead of an eight second
 * patrol cycle, which would land the retry outside the grace about half the
 * time. Wi-Fi patrol is skipped for up to the backoff and then the window, at
 * most forty seconds, a bound a static assert in observore_census_wire.h holds;
 * the owner accepted that gap, which a census window already causes. BLE
 * scanning, classification, publishing and warnings run on every pass. */
static bool                 s_cx_staying;

bool observore_mode_lock(uint32_t wait_ms)
{
    return s_mode_lock != NULL &&
           xSemaphoreTakeRecursive(s_mode_lock, pdMS_TO_TICKS(wait_ms)) == pdTRUE;
}

void observore_mode_unlock(void)
{
    xSemaphoreGiveRecursive(s_mode_lock);
}
#endif

/* Say when the internal-heap low-water mark moves, not just what it ended up
 * at -- and keep it, so the next morning's check can read when it happened
 * and during what, instead of just how far it fell.
 *
 * Two overnight runs each came back with a number and no lead: one at 1,072
 * bytes, one at 2,932, both logged at the moment they happened to a serial
 * port nobody was reading. The watermark alone is a puzzle; the moment, the
 * mode and the queue depth are a lead.
 *
 * The loop samples this once a heartbeat, which is ~35 s on patrol, so a dip
 * in the last seconds of an uplink window used to be found by the first patrol
 * heartbeat and filed under "patrol" -- the one mode in which it cannot have
 * happened, since the console and the station are both down. It is therefore
 * also sampled at the moment the uplink is left, before anything is torn down,
 * so a dip on the uplink is filed under the uplink. */
static void note_heap_low_water(int64_t now)
{
    uint32_t low     = heap_caps_get_minimum_free_size(OBSERVORE_HEAP_CAPS);
    uint32_t largest = heap_caps_get_largest_free_block(OBSERVORE_HEAP_CAPS);
    /* What the device was doing, not merely which radio mode it was in.
     *
     * A TLS session for an update is the single hungriest thing here, and it
     * only ever happens inside an uplink window -- so recording the window
     * labelled every one of its dips "uplink", indistinguishable from the
     * ordinary pressure of being associated. On the 2.8" CYD the difference is
     * 22 KB against 1,468 bytes. A number that cannot say which activity took
     * the memory sends the next person looking in the wrong place, which is
     * the whole lesson of the heap caps being measured against the wrong pool.
     *
     * Asked as a latch, because the session blocks this loop: by the time
     * execution gets back here it is over, and a flag asking "is one open"
     * answered false every time. The first sample after a session is that
     * session's. */
    const char *what = observore_update_take_tls_mark()
                           ? "update"
#if CONFIG_OBSERVORE_MESH_CENSUS
                           /* A census window holds its queue and its ESP-NOW
                            * buffers for up to thirty seconds, so a dip while
                            * one is open is the window's, not the mode's. */
                           : observore_espnow_is_open()
                                 ? "census"
#endif
                                 : observore_mode_name(observore_wifi_mode());
    if (observore_heapwatch_note(low, largest,
                                 (uint32_t)observore_notify_pending(),
                                 what, now)) {
        ESP_LOGW(TAG, "internal heap low-water fell to %" PRIu32 " bytes "
                      "(%s, %zu queued, largest block %" PRIu32 ")",
                 low, what, observore_notify_pending(), largest);
    }
}

#if CONFIG_OBSERVORE_MESH_CENSUS
static void enter_mode_locked(observore_mode_t next);

static void enter_mode(observore_mode_t next)
{
    xSemaphoreTakeRecursive(s_mode_lock, portMAX_DELAY);
    if (observore_espnow_is_open() && xTaskGetCurrentTaskHandle() != s_main_task) {
        /* Not the radio's to switch from here while ESP-NOW is up. The main
         * loop closes the window and applies this. */
        s_mode_request = (int)next;
        ESP_LOGI(TAG, "mode change waits for the census window to close");
        xSemaphoreGiveRecursive(s_mode_lock);
        return;
    }
    enter_mode_locked(next);
    xSemaphoreGiveRecursive(s_mode_lock);
}

static void enter_mode_locked(observore_mode_t next)
#else
static void enter_mode(observore_mode_t next)
#endif
{
    s_mode_since_us = esp_timer_get_time();

#if CONFIG_OBSERVORE_EARLY_UPLINK
    /* This visit carries whatever was waiting. Something that arrives while
     * it is under way stays pending, since the readings may already be sent. */
    if (next == OBSERVORE_MODE_UPLINK) {
        s_early.pending = false;
    }
#endif

    if (next == OBSERVORE_MODE_PATROL) {
        note_heap_low_water(s_mode_since_us);
        observore_web_stop();
        /* Patrol is the fallback, so there is nowhere further to fall back to
         * and nothing to decide -- but it must not fail silently. The mode is
         * left unapplied, so the next cycle retries from a stopped driver;
         * saying so is what stops a device that has quietly gone deaf from
         * looking like a quiet neighbourhood. */
        esp_err_t err = observore_wifi_set_mode(OBSERVORE_MODE_PATROL);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "could not enter patrol (%s) -- retrying next cycle",
                     esp_err_to_name(err));
        }
        observore_led_set_console(false);
        ESP_LOGI(TAG, "back on patrol");
        return;
    }

    /* The driver applies exactly what it is asked and reports failure, so the
     * decision about what to do instead is made here, next to the LED, the
     * console and the retry backoff that it affects. */
    esp_err_t err = observore_wifi_set_mode(next);
    if (err != ESP_OK) {
        /* Scheduling the next attempt matters: leaving it unset meant the main
         * loop saw a due time of zero and retried immediately, stalling boot
         * for a second fifteen-second timeout back to back. */
        s_next_uplink_try_us = esp_timer_get_time() +
                               (int64_t)CONFIG_OBSERVORE_UPLINK_RETRY_S * 1000000;
        ESP_LOGW(TAG, "could not join the network (%s) -- patrolling, "
                      "retrying in %ds",
                 esp_err_to_name(err), CONFIG_OBSERVORE_UPLINK_RETRY_S);
        enter_mode(OBSERVORE_MODE_PATROL);
        return;
    }

    /* Somebody is about to read this, so make sure what they see is also what
     * survives the next power cut. Forced rather than rate limited: opening
     * the console is a deliberate act, not a timer. */
    observore_history_flush(true);

    observore_web_start();
    observore_led_set_console(true);
    if (next == OBSERVORE_MODE_UPLINK) {
        /* The scheme that is actually in use, not the one that was asked
         * for: serving TLS can be refused at runtime, and printing https
         * for a plain server would be the one lie this console must not
         * tell. */
        const char *scheme = observore_web_is_tls() ? "https" : "http";
        ESP_LOGI(TAG, "console at %s://%s/ or %s://%s/ on your network",
                 scheme, observore_wifi_uplink_ip(),
                 scheme, observore_wifi_hostname());
    } else {
        ESP_LOGI(TAG, "console up: join \"%s\" (password \"%s\"), "
                      "then open http://192.168.4.1/",
                 observore_wifi_ap_ssid(), observore_wifi_ap_password());
    }
}

#if !CONFIG_OBSERVORE_DISPLAY
/* Short hold: alternate the two working modes.  With no network configured
 * there is only one sensible destination, the console, since that is where a
 * network gets configured.  On a board with a screen the short hold sets the
 * baseline instead, so this is only compiled where it still switches modes. */
static void toggle_mode(void)
{
    if (!observore_netcfg_is_set()) {
        enter_mode(observore_wifi_mode() == OBSERVORE_MODE_CONSOLE ? OBSERVORE_MODE_PATROL
                                                           : OBSERVORE_MODE_CONSOLE);
        return;
    }
    /* The button means "switch now"; alternation carries on from there rather
     * than being disabled, so one press can never strand the device in a mode
     * it will not leave. */
    if (observore_wifi_mode() == OBSERVORE_MODE_UPLINK) {
        enter_mode(OBSERVORE_MODE_PATROL);
    } else {
        s_next_uplink_try_us = 0;   /* an explicit ask clears any backoff */
        enter_mode(OBSERVORE_MODE_UPLINK);
    }
}
#endif

/* Report whatever has been found: the serial log, the notifier queue and the
 * LED.  Called from the main loop and again between patrol channel dwells, so a
 * detection reaches the LED and the push queue within a few hundred
 * milliseconds instead of waiting out the eight-second sweep. */
static observore_status_t publish(void)
{
    static observore_event_t found[16];
    int64_t now = esp_timer_get_time();

    /* Each detection is reported once, when first identified.  Repeat
     * sightings are counted but not reprinted, or one beacon would bury
     * everything else. */
    size_t n = observore_track_drain_new(found, OBSERVORE_ARRLEN(found));
    for (size_t i = 0; i < n; i++) {
        const observore_event_t *e = &found[i];
        observore_history_note(e);
        observore_sdlog_note(e);
        observore_notify_event(e);
#if CONFIG_OBSERVORE_EARLY_UPLINK
        if (observore_early_class(e->cls)) {
            s_early.pending = true;
        }
#endif
        char macbuf[OBSERVORE_MAC_STR_LEN];
        ESP_LOGW(TAG, "%-16s %s %4d dBm  via %-10s %-13s  %s%s%s",
                 observore_class_name(e->cls),
                 observore_mac_str(e->mac, macbuf),
                 e->rssi, observore_source_name(e->src),
                 observore_evidence_name(e->evidence), e->label,
                 e->detail[0] ? " / " : "", e->detail);
    }

    observore_status_t st;
    observore_track_status(&st, now);
    observore_led_set_level(st.level);

    /* What the peers added, written down once. Static, not on the stack: the
     * main task has little of it to spare (see mesh_warn()), and a weight is
     * 164 bytes. Each share that starts counting is logged when it starts,
     * the same once-per-change rule a detection follows, so a score that rose
     * because another node spoke has the node, its trust and the class in
     * the log next to the rise, and where it is when it said. */
    static observore_peer_weight_t s_pw;
    static uint8_t s_started[OBSERVORE_PEER_MAX];
    static char s_peer_text[96];     /* longest counting text: 65 characters */
    /* The reading beside it, static for the same stack reason. */
    static char s_peer_where[OBSERVORE_PEER_WHERE_LEN];
    observore_track_peer_weight(&s_pw, now);
    size_t started = observore_peer_events_update(&s_pw, now, s_started,
                                                  OBSERVORE_PEER_MAX);
    int32_t own_lat = 0, own_lon = 0;
    bool have_own = observore_nodepos_get(&own_lat, &own_lon);
    for (size_t i = 0; i < started; i++) {
        observore_peer_share_text(&s_pw.share[s_started[i]], s_peer_text,
                                  sizeof(s_peer_text));
        observore_peer_share_where(&s_pw.share[s_started[i]], have_own, own_lat,
                                   own_lon, false, s_peer_where,
                                   sizeof(s_peer_where));
        ESP_LOGW(TAG, "peer report: %s%s%s", s_peer_text,
                 s_peer_where[0] ? " " : "", s_peer_where);
        /* The card gets a friend's report and never a stranger's: a source
         * anyone can broadcast must not be able to fill it. */
        if (s_pw.share[s_started[i]].trusted) {
            observore_sdlog_peer(&s_pw.share[s_started[i]], now);
        }
    }

    if (st.level != s_last_level) {
        if (st.peer_points > 0) {
            /* Every counting share, whole. Each counts for at least one point
             * and peer points stop at OBSERVORE_PEER_TOTAL_CAP, so at most
             * that many texts follow; one text plus its separator is at most
             * 67 characters, so 72 apiece holds them all and no node is cut
             * off the line. The join still clamps and never overruns. */
            static char s_peer_line[OBSERVORE_PEER_TOTAL_CAP * 72];
            size_t used = 0;
            s_peer_line[0] = '\0';
            for (size_t i = 0; i < s_pw.n && i < OBSERVORE_PEER_MAX; i++) {
                if (s_pw.share[i].points == 0) {
                    continue;
                }
                if (used && used + 2 < sizeof(s_peer_line)) {
                    s_peer_line[used++] = ';';
                    s_peer_line[used++] = ' ';
                    s_peer_line[used] = '\0';
                }
                used += observore_peer_share_text(&s_pw.share[i],
                                                  &s_peer_line[used],
                                                  sizeof(s_peer_line) - used);
            }
            ESP_LOGW(TAG, "%s -> %s (score %u, %u devices, %u from peers: %s)",
                     observore_level_name(s_last_level),
                     observore_level_name(st.level), st.score,
                     st.device_count, (unsigned)st.peer_points, s_peer_line);
        } else {
            ESP_LOGW(TAG, "%s -> %s (score %u, %u devices)",
                     observore_level_name(s_last_level),
                     observore_level_name(st.level), st.score,
                     st.device_count);
        }
        observore_notify_level(s_last_level, st.level, st.score);
#if CONFIG_OBSERVORE_EARLY_UPLINK
        if (st.level > s_last_level) {
            s_early.pending = true;
        }
#endif
        /* Sound only on the way up, and only if somebody turned it on. */
        observore_audio_level(s_last_level, st.level);
        s_last_level = st.level;
    }
    return st;
}

static void publish_void(void)
{
    (void)publish();
}

static void button_task(void *arg)
{
    (void)arg;

    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,   /* BOOT is active low */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);

    uint32_t held_ms = 0;
    bool acted = false;

    for (;;) {
        bool down = gpio_get_level(BUTTON_GPIO) == 0;

        if (!down) {
            /* The short gesture fires on release, because a hold has to be
             * allowed to continue into the long gesture before it can be
             * judged short. */
            if (!acted && held_ms >= BUTTON_HOLD_MS) {
#if CONFIG_OBSERVORE_DISPLAY
                /* On a board with a screen the short hold sets the baseline:
                 * it is the one action a person standing at the device needs,
                 * and the screen can say what it did. Swapping patrol and
                 * uplink by hand mattered when the console was the only way
                 * to see anything; here it is not. */
                ESP_LOGI(TAG, "button held %" PRIu32 " ms -- baseline", held_ms);
                s_baseline_requested = true;
#else
                ESP_LOGI(TAG, "button held %" PRIu32 " ms -- switching mode",
                         held_ms);
                toggle_mode();
#endif
            } else if (!acted && held_ms > 150) {
                /* Say what was actually seen.  A press a shade too short is
                 * otherwise indistinguishable from a button that is not wired
                 * up, and the only recourse is to guess and try again. */
                ESP_LOGW(TAG, "button held %" PRIu32 " ms -- %d ms needed",
                         held_ms, BUTTON_HOLD_MS);
            }
            held_ms = 0;
            acted = false;
        } else {
            held_ms += BUTTON_POLL_MS;
            /* The long gesture fires while still held, so you can feel that it
             * took without having to guess how long to keep holding. */
            if (held_ms >= BUTTON_CONSOLE_MS && !acted) {
                acted = true;
                ESP_LOGI(TAG, "button held %" PRIu32 " ms -- console", held_ms);
                enter_mode(OBSERVORE_MODE_CONSOLE);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
    }
}

/* Note everything currently tracked against today, once a minute.
 *
 * A sweep rather than a hook on each sighting. Three reasons, in order of how
 * much they mattered:
 *
 *   The sighting path is the hot one -- every advert, every beacon -- and the
 *   census only ever needs to learn one thing per device per day. Writing to
 *   it from there would be thousands of calls to record a fact that stopped
 *   changing at breakfast.
 *
 *   The sighting path has no clock. It is handed a monotonic microsecond
 *   count, correctly, because nothing in classification should depend on
 *   whether SNTP has answered. The census needs a date, so it is fed from
 *   here, where the clock is already a consideration.
 *
 *   A device has to still be there when the sweep comes round, which biases
 *   the census towards things that are present rather than things that
 *   flickered past. That is a second rule arriving by accident, so it is
 *   written down rather than left in the cadence: a minute of presence, not a
 *   single frame, is what gets a device a day.
 *
 * The sweep also hands the tracker the day it is recording against, which is
 * what allows the scoring to quiet anything at all. Before the first sweep
 * with a clock the tracker has no day and the census is inert -- a board that
 * cannot tell one day from another cannot know what is furniture.
 */
static void census_sweep(int64_t now_us)
{
    static int64_t s_last_us;
    if (s_last_us != 0 && now_us - s_last_us < 60 * 1000000LL) {
        return;
    }
    s_last_us = now_us;

    int day = observore_clock_day();
    if (day == OBSERVORE_CENSUS_NO_DAY) {
        return;      /* no date yet; the first uplink will bring one */
    }

    /* The scoring needs the same day the sweep is recording against, and
     * handing it over here is what turns the census on: before the first
     * sweep with a clock, the tracker's day is NO_DAY and nothing is
     * quieted. */
    observore_track_set_day(day);

    /* The household figures, once there is a clock to judge them against.
     *
     * The load-time log reports the address spread, which needs no date
     * because addresses do not decay. It cannot report how many of those
     * identities have become household, nor how many of the ambiguous ones
     * have -- those are questions about *now*, and at load time the device
     * does not know when now is. The clock arrives with the first uplink, or
     * at boot from the hardware clock on the one board that has one.
     *
     * The alternative would be giving the census a clock earlier, and both
     * ways of doing that are worse. Trusting the newest day already in the
     * table would read "today" off a device that might have been in a drawer
     * for a fortnight, and overstate membership in a way nothing would
     * contradict. Waiting for the network before reading flash would delay
     * every stored setting behind an uplink that may never come.
     *
     * So the part that needs a date is simply reported when it has one. Once
     * per boot, on the first sweep with a day in hand. */
    static bool s_said_household;
    if (!s_said_household) {
        s_said_household = true;
        /* Only the ceiling bucket is wanted here; the full spread is already
         * in the load-time line, which needs no date. */
        int many = 0;
        observore_census_addr_spread(NULL, NULL, &many);
        int household = 0, known = 0;
        observore_census_counts(day, &household, &known);
        ESP_LOGI(TAG, "census: %d known%s, %d household", known,
                 observore_census_full() ? " (full -- a new identity now costs "
                                           "an old one its place)" : "",
                 household);
        if (many > 0) {
            /* The overlap, said plainly, because it is the finding that
             * decides what the census may do rather than a statistic. */
            int risky = observore_census_household_at_ceiling(day);
            ESP_LOGW(TAG, "census: %d of %d identities at the %d-address "
                          "ceiling %s household -- quieting those by advert "
                          "shape would risk a whole kind of device",
                     risky, many, OBSERVORE_CENSUS_ADDRS,
                     risky == 1 ? "is" : "are");
        }
    }

    /* Chunked, like the baseline: a snapshot of all 192 slots is ~23 KB and
     * the boards that most need this have no PSRAM to put it in. */
    observore_event_t chunk[16];
    size_t cursor = 0, n;
    while ((n = observore_track_all_from(chunk, sizeof(chunk) / sizeof(chunk[0]),
                                         &cursor)) > 0) {
        for (size_t i = 0; i < n; i++) {
            uint32_t id = observore_census_id(&chunk[i]);
            if (id != 0) {
                observore_census_note(id, day, chunk[i].mac);
            }
        }
    }
}

/* Telling the neighbours, on the builds that can (#132).
 *
 * One finding per burst, and only the heaviest thing currently in front of
 * the radio. A node that warned about everything it could see would be
 * transmitting most of the time, which spends the whole of the property this
 * device is built on for the sake of repeating what a neighbour can see
 * anyway. The useful message is "the worst thing here is a drone", once.
 *
 * What is deliberately not warned about:
 *
 *   Anything with its monitor switched off, because the owner said stop
 *   reporting this and a warning is a report that leaves the box.
 *
 *   Anything the census quieted, for the same reason and with an extra one:
 *   household furniture is household *here*, and broadcasting it would ask
 *   the neighbours to carry a judgement about a room they cannot see.
 *
 *   Anything worth no points. A peer detector or a fixture is a fact about
 *   the room, not a threat in it, and the cheapest attack on a mesh is to
 *   fill it with true but useless statements.
 *
 * The interval is randomised within a window rather than fixed. A fixed
 * cadence is itself a fingerprint: something listening for a beacon every
 * ninety seconds exactly has an easier job than something listening for one
 * every ninety to a hundred and fifty.
 *
 * No position is sent. The format carries one, the decoder reads one, and
 * this device has no fix to put in it -- a GPS node is the point at which
 * that field starts being filled, and sending zeroes would be refused by the
 * encoder anyway. */
#define WARN_MIN_GAP_US (90LL * 1000000)
#define WARN_MAX_GAP_US (150LL * 1000000)

static void mesh_warn(int64_t now_us)
{
    if (!observore_ble_can_warn()) {
        return;
    }

    static int64_t s_next_us;
    if (s_next_us != 0 && now_us < s_next_us) {
        return;
    }

    /* The findings are already filtered by the monitors and by the census --
     * observore_track_snapshot leaves out a switched-off class and anything
     * the census quieted -- so the heaviest entry here is the heaviest thing
     * this node would report to its owner. Warning about exactly that keeps
     * the two consistent: a node never tells a neighbour something it would
     * not tell the person holding it.
     *
     * With the census exchange the census verdict may include days the owner's
     * other nodes reported. That is still the owner's own household, so a
     * device a friend helped quiet is left out of a warning for the same
     * reason as one this node quieted alone: it is furniture, and a warning
     * about furniture is the cheapest noise a mesh can be filled with. */
    /* Static, not on the stack. An observore_event_t is 136 bytes and the
     * main task's stack is 1,536: putting one here was a stack protection
     * fault on the first burst, and the board boot-looped. The draw call two
     * lines below this already keeps its snapshot static for the same reason,
     * and the display task logs its own headroom at 976 bytes of 3,072 --
     * stack on this device is not a resource with slack in it.
     *
     * Safe as a static because the main loop is the only caller and there is
     * one of it. */
    static observore_event_t top[1];
    if (observore_track_snapshot(top, 1) == 0) {
        return;
    }
    if (observore_class_points(top[0].cls) == 0) {
        return;
    }

    int64_t ago_us = now_us - top[0].last_seen_us;
    if (ago_us < 0) {
        ago_us = 0;
    }

    /* Read once: the base MAC does not change, and the id derived from it is
     * what a neighbour groups our warnings by. */
    static uint16_t s_node_id;
    if (s_node_id == 0) {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_BT);
        s_node_id = observore_peer_node_id(mac);
    }

    observore_peer_warning_t w = {
        .node  = s_node_id,
        .cls   = (uint8_t)top[0].cls,
        .age_s = (uint16_t)(ago_us / 1000000),
    };
    /* A position if the owner has given this node one. The format has
     * carried the field since the first version and nothing ever filled it,
     * so every warning sent until now said what was seen and not where. */
    w.have_pos = observore_nodepos_get(&w.lat_e7, &w.lon_e7);
    if (observore_ble_warn(&w)) {
        /* Said once per burst, because an emission is the one thing about
         * this device that a person should be able to find in the log
         * afterwards. */
        ESP_LOGI(TAG, "warned the neighbours: %s, seen %us ago%s",
                 observore_class_desc(top[0].cls)->name, (unsigned)w.age_s,
                 w.have_pos ? ", with this node's position" : "");
    }

    uint32_t span = (uint32_t)(WARN_MAX_GAP_US - WARN_MIN_GAP_US);
    s_next_us = now_us + WARN_MIN_GAP_US + (int64_t)(esp_random() % span);
}

#if CONFIG_OBSERVORE_MESH_CENSUS
/* Give up waiting in patrol for a retry, with the mode lock held. Back to the
 * mode the node left, but only if the radio is still in patrol and that was not
 * patrol: Improv may already have moved it, and its move stands. */
static void census_window_unstay(void)
{
    if (!s_cx_staying) {
        return;
    }
    s_cx_staying = false;
    if (observore_wifi_mode() == OBSERVORE_MODE_PATROL && s_cx_prior != OBSERVORE_MODE_PATROL) {
        enter_mode(s_cx_prior);
    }
}

/* The census window, from the main loop's side: the one place that moves the
 * radio for it and puts it back. observore_espnow.c opens, steps and closes a
 * window and never switches a Wi-Fi mode; what mode to be in, and what to return
 * to, is this file's to decide.
 *
 * Returns whether a window is open, which is how the loop knows to skip the
 * patrol cycle and the patrol and uplink alternation for the pass.
 *
 * The decision to open is asked twice, once outside the mode lock to find out
 * whether it is worth taking, and once under it, with a fresh clock, to see
 * whether the answer survived the wait. */
static bool census_window_pass(int64_t now)
{
    if (observore_espnow_is_open()) {
        /* Closed at once when the mode moved underneath it, and when somebody
         * asked for another one: the owner's gesture wins. Otherwise the step
         * decides, and says no when the time is up, the clock is lost, the
         * secret is cleared or the exchange is set to off. */
        bool stop = s_mode_request >= 0 || observore_wifi_mode() != OBSERVORE_MODE_PATROL ||
                    !observore_espnow_step(now);
        if (!stop) {
            return true;
        }
        xSemaphoreTakeRecursive(s_mode_lock, portMAX_DELAY);
        int request = s_mode_request;
        s_mode_request = -1;
        bool in_patrol = observore_wifi_mode() == OBSERVORE_MODE_PATROL;
        /* While the window still holds its memory, so a dip is the window's. */
        note_heap_low_water(now);
        bool closed = observore_espnow_close(now, request >= 0 || !in_patrol);
        if (request >= 0) {
            enter_mode((observore_mode_t)request);
        } else if (in_patrol && s_cx_prior != OBSERVORE_MODE_PATROL) {
            /* Back to where the node was: uplink rejoins the network, and a
             * node the owner put in console mode returns to console, because
             * that was a deliberate choice. */
            enter_mode(s_cx_prior);
        }
        xSemaphoreGiveRecursive(s_mode_lock);
        if (closed) {
            observore_espnow_save_result();
        }
        return false;
    }

    if (!observore_espnow_should_open(now)) {
        if (!s_cx_staying) {
            return false;
        }
        if (observore_espnow_retry_pending()) {
            return true;
        }
        /* The retry ended without an attempt: held off, lapsed, or the exchange
         * changed. Nothing is left to wait for. */
        xSemaphoreTakeRecursive(s_mode_lock, portMAX_DELAY);
        census_window_unstay();
        xSemaphoreGiveRecursive(s_mode_lock);
        return false;
    }
    xSemaphoreTakeRecursive(s_mode_lock, portMAX_DELAY);
    /* Asked again, with a fresh clock, now that the lock is ours. The wait for it
     * can be as long as Improv's join, and the answer from before it is stale:
     * Improv may have taken the radio and raised its hold, the grace may have
     * passed, or the secret or the mode may have changed. Deciding is cheap and
     * marks nothing, so asking twice costs only a few instructions, and nothing
     * is moved on an answer that did not survive the wait. */
    if (!observore_espnow_should_open(esp_timer_get_time())) {
        census_window_unstay();
        xSemaphoreGiveRecursive(s_mode_lock);
        return false;
    }
    now = esp_timer_get_time();
    /* At a retry the radio is in patrol on purpose and the node still has the
     * mode it left, so that stays what it returns to. If something else moved
     * the radio meanwhile (the owner's button), the owner's choice is what the
     * node returns to, so it is taken again. */
    if (!s_cx_staying || observore_wifi_mode() != OBSERVORE_MODE_PATROL) {
        s_cx_prior = observore_wifi_mode();
    }
    /* Entering patrol is what stops the web server and leaves the radio in an
     * unassociated station, the only mode in which ESP-NOW receive is documented
     * to coexist stably with the BLE scan. A window is never run from the
     * SoftAP or while associated. */
    if (observore_wifi_mode() != OBSERVORE_MODE_PATROL) {
        enter_mode(OBSERVORE_MODE_PATROL);
    }
    /* open() checks for patrol itself, so it is always asked. */
    const observore_espnow_open_t res = observore_espnow_open(now, (uint8_t)s_cx_prior);
    if (res == OBSERVORE_ESPNOW_LOW_MEM && observore_espnow_retry_pending()) {
        /* One uplink bounce a day, not two: stay in patrol for the retry. */
        s_cx_staying = true;
        xSemaphoreGiveRecursive(s_mode_lock);
        return true;
    }
    s_cx_staying = false;
    /* Anything but a window opening takes the node back to where it was: a
     * held-off window must not leave the uplink behind. */
    if (res != OBSERVORE_ESPNOW_OPENED && s_cx_prior != OBSERVORE_MODE_PATROL) {
        enter_mode(s_cx_prior);
    }
    xSemaphoreGiveRecursive(s_mode_lock);
    return res == OBSERVORE_ESPNOW_OPENED;
}
#endif

/* Whether a scheduled census window is about to open. A visit to the uplink
 * can take a join of fifteen seconds with the loop held, and one that straddled
 * the window would miss the grace; staying on patrol for the forty-five seconds
 * before it costs a delayed visit and nothing else. */
static bool census_window_soon(int64_t now)
{
#if CONFIG_OBSERVORE_MESH_CENSUS
    return observore_espnow_soon(now, 45);
#else
    (void)now;
    return false;
#endif
}

void app_main(void)
{
    /* Before anything else, including the banner.
     *
     * On a board whose battery is behind a soft latch, this is the only
     * instruction that matters until it has run: the power button connects
     * the cell while it is held, and if nothing asserts the hold before the
     * finger lifts, the board switches off mid-boot. Everything below --
     * the radio, the panel, the buses -- takes long enough that a person
     * would have let go.
     *
     * It does nothing at all on the nine boards that hold their own power
     * up, so it costs them a function call. */
    observore_power_hold();

#if CONFIG_OBSERVORE_MESH_CENSUS
    /* Before anything can call enter_mode(): the lock every mode change takes,
     * and the identity of the one task allowed to switch the radio while a
     * census window is open. */
    s_main_task = xTaskGetCurrentTaskHandle();
    s_mode_lock = xSemaphoreCreateRecursiveMutex();
#endif

    /* The banner names the build, not just the program.
     *
     * "Observore starting" was all it said, which meant the only ways to ask a
     * running device what it was running were the HTTP API -- which needs the
     * network up and the console password to hand -- and reading the app
     * descriptor back out of flash with esptool.  Both were used, on a board
     * sitting on the desk with a serial cable already attached to it, because
     * the one place that should have answered did not.
     *
     * The partition is here for the same reason the version is.  Images built
     * on ESP-IDF v5.5 hung between the PSRAM memory test and user code when
     * booted from ota_1, so every over-the-air update rolled back and none
     * ever took (see #79).  A device that has quietly fallen back to its
     * previous slot looks identical to one that was never updated, and this
     * line is the difference.
     */
    const esp_partition_t *running = esp_ota_get_running_partition();
    ESP_LOGI(TAG, "Observore %s starting -- board %s, booted from %s",
             observore_update_running_version(),
             CONFIG_OBSERVORE_BOARD[0] ? CONFIG_OBSERVORE_BOARD : "default",
             running ? running->label : "unknown");

    observore_track_init();
    observore_led_init();
    observore_audio_init();
    observore_mic_init();
    /* The other half of the latch: a way to let go of it. */
    observore_power_start();
#if CONFIG_OBSERVORE_MIC_SELFTEST
    observore_mic_selftest();
#endif
#if CONFIG_OBSERVORE_AUDIO_SELFTEST
    observore_audio_selftest();
#endif

    /* NVS is brought up by observore_wifi_init(); the mute store reads from it. */
    ESP_ERROR_CHECK(observore_wifi_init());
    /* Before anything reads its settings: the project was called Argus once,
     * and a device flashed with an older build keeps everything under that
     * name. */
    observore_nvs_migrate();
    /* Before the census and the clock both: a day is counted in local time,
     * so the zone has to be the owner's before anything asks what day it is. */
#if CONFIG_OBSERVORE_GPS
    /* Before the clock, like the zone: it is a clock source, and the sooner it
     * starts the sooner it has something to say. */
    observore_gps_init();
#endif
#if CONFIG_OBSERVORE_IOEXP
    /* Before anything that needs a reset line, and after NVS because the bus
     * it sits on is shared with the clock. On the 1.85 the panel cannot be
     * reset until this has been written to. */
    observore_ioexp_init();
#endif
    observore_tz_init();
    /* Before the clock, deliberately: the table is read from flash here, and
     * what it holds is days rather than anything relative to this boot. */
    observore_census_init();
    observore_monitors_init();
    observore_peer_init();
    observore_meshkey_init();
    /* After the key it derives from: the exchange reads the household secret
     * that call has just loaded. */
    observore_espnow_init();
    /* Started here rather than on the first uplink: it renews its servers on
     * every new IP, so one init covers every window the device is associated
     * for, and the times it hands back are retroactive anyway. */
    observore_clock_init();
    observore_mute_init();
    observore_history_init();
    observore_netcfg_init();
    observore_auth_init();
#if CONFIG_OBSERVORE_CONSOLE_HTTPS
    /* Before the console can be asked for, and while the heap is at its
     * emptiest: generating a key is the one expensive thing this does, and it
     * happens once in the device's life. */
    observore_httpscert_init();
#endif
    observore_notify_init();
    observore_update_init();
    /* Before the radios start, so the previous run's panic is near the top of
     * the log rather than buried under Wi-Fi's own chatter. */
    observore_crashlog_init();
    observore_heapwatch_init();
    observore_runs_init();
    observore_display_init();
    observore_touch_init();
    observore_rotary_init();
    observore_nodepos_init();
    observore_motion_init();
    observore_battery_init();
    /* After observore_ioexp_init, and the ordering is load-bearing: this
     * card's chip select is an expander line, so mounting before the
     * expander exists fails every time. It did, on the first try -- the
     * slot sat two dozen lines too early in this function and reported
     * "could not pull the card's select line low", which is true and says
     * nothing about the card. */
    observore_sd_init();
    observore_sdlog_init();
    /* Before the network, so a device restarted away from one still knows
     * what time it is and its findings are dated. */
    observore_rtc_init();
    observore_rtc_read();
    ESP_LOGI(TAG, "%zu mute rules loaded", observore_mute_count());
    /* Printed at boot, not only when the console comes up: you need it before
     * you can join, and the serial log is the one place it is safe to put it.
     * It is deliberately NOT exposed over the network -- serving the console's
     * own password from the console would turn "someone was on the LAN once"
     * into "someone can join the SoftAP in range, indefinitely". */
    ESP_LOGW(TAG, "console SoftAP: \"%s\"  password: %s",
             observore_wifi_ap_ssid(), observore_wifi_ap_password());
    ESP_ERROR_CHECK(observore_ble_start());

    xTaskCreate(button_task, "observore_btn", 3072, NULL, 3, NULL);

    /* Started even when a network is already configured: re-provisioning a
     * device that has moved house is the same problem as provisioning a new
     * one, and it only listens on a cable somebody has physically attached. */
    observore_improv_init();

#if CONFIG_OBSERVORE_WIFI_AUTOJOIN
    if (observore_netcfg_is_set()) {
        char ssid[OBSERVORE_SSID_LEN];
        observore_netcfg_ssid(ssid, sizeof(ssid));
        ESP_LOGI(TAG, "joining \"%s\"", ssid);
        enter_mode(OBSERVORE_MODE_UPLINK);
    }
#endif

#if CONFIG_OBSERVORE_DISPLAY
    ESP_LOGI(TAG, "hold %d ms to set the baseline, %d ms for the console.",
#else
    ESP_LOGI(TAG, "hold %d ms to swap patrol/uplink, %d ms for the console.",
#endif
             BUTTON_HOLD_MS, BUTTON_CONSOLE_MS);

    int64_t last_heartbeat_us = 0;
    int64_t uplink_lost_us = 0;

    for (;;) {
        int64_t now = esp_timer_get_time();
        observore_mute_expire(now);
        observore_track_tick(now);
        /* What the accelerometer has counted, handed to the tracker as a
         * number so it never has to know a sensor exists. */
        observore_track_set_at_far_end(observore_motion_at_far_end());
        observore_track_set_journeys(observore_motion_journeys());
        census_sweep(now);

        if (observore_display_take_baseline_request()) {
            s_baseline_requested = true;
        }
        if (s_baseline_requested) {
            s_baseline_requested = false;
            /* A few-KB scratch, not a snapshot of every slot: observore_mute_baseline
             * walks the table in chunks of this many, so it no longer needs a ~23 KB
             * block -- which a board with no PSRAM has none of once the heap is a
             * little fragmented, and whose malloc failing is what used to put
             * "baseline failed: out of memory" on the 3.5" CYD's screen. */
            const size_t chunk = 32;
            observore_event_t *snap = malloc(sizeof(*snap) * chunk);
            if (snap) {
                observore_baseline_t b;
                observore_mute_baseline(snap, chunk, &b);
                free(snap);
                char msg[64];
                if (b.protected_muted > 0) {
                    /* Named on the glass, because this is the case where a
                     * baseline has just silenced the kind of thing the device
                     * is for. A Flipper went unreported for a week that way,
                     * and nothing on screen had said so. */
                    snprintf(msg, sizeof(msg), "baseline: %zu ignored, incl %zu %s",
                             b.added, b.protected_muted,
                             observore_class_desc((observore_class_t)b.protected_example)->name);
                } else {
                    snprintf(msg, sizeof(msg), "baseline set: %zu now ignored", b.added);
                }
                observore_display_notice(msg, 6);
                ESP_LOGI(TAG, "baseline from the button: %zu seen, %zu muted, "
                              "%zu of a protected class",
                         b.seen, b.added, b.protected_muted);
            } else {
                observore_display_notice("baseline failed: out of memory", 6);
            }
        }

        observore_status_t st = publish();

        /* After publish(), so a warning describes the same state the rest of
         * the device has just agreed on. */
        mesh_warn(now);
#if CONFIG_OBSERVORE_HA_MQTT
        observore_mqtt_tick(now, &st);
#endif

        /* The screen, on boards that have one. Rate limited here rather than
         * inside, so the snapshot it needs is only taken when it will be used. */
        {
            static int64_t s_last_draw_us;
            if (now - s_last_draw_us >= 2 * 1000000) {
                s_last_draw_us = now;
                static observore_event_t s_top[12];
                size_t n = observore_track_snapshot(s_top, 12);
                observore_display_render(&st, s_top, n, now);
            }
        }

        note_heap_low_water(now);
        /* The cell reading goes in before the tick, so whichever write the
         * tick decides to make carries the current voltage rather than the
         * one from five minutes ago.
         *
         * observore_battery_mv() returns -1 when there is no sense pin, and
         * casting that straight to uint16_t gave 65535 -- which the record
         * accepted, because it only refuses zero. The 3.5" CYD has no battery
         * sense and spent a 12-hour run claiming a 65.5 volt cell. A negative
         * reading is "not measured", which is what zero means here. */
        int mv = observore_battery_mv();
        observore_runs_note_mv(mv > 0 ? (uint16_t)mv : 0);
        observore_runs_tick();

        /* Confirm a freshly installed image once it has completed a patrol
         * cycle: it booted, brought up the radio, scanned, swept the channels
         * and came back. An image that panics or hangs never gets here, and the
         * RTC watchdog the bootloader armed resets it into the old one.
         *
         * Deliberately not waiting for the uplink, for two reasons. The first
         * is timing: the watchdog window is bounded at 120 seconds and the
         * first uplink is a patrol window away, so requiring it would roll back
         * every update including the good ones -- which is exactly what
         * happened the first time this was tested on hardware.
         *
         * The second is that reaching the network is a fact about the network,
         * not about the image. An access point that is down for five minutes
         * would revert a perfectly good update and leave the device on the old
         * one, having learned nothing about either. */
        if (!s_image_confirmed && s_patrolled_since_boot) {
            observore_update_confirm();
            s_image_confirmed = true;
            ESP_LOGI(TAG, "image confirmed after %llds", (long long)(now / 1000000));
        }

        /* Queued notices go out here, so a detection made while patrolling is
         * delivered the next time the uplink is up rather than lost. */
        observore_notify_pump();
        /* After the pump, not before: a findings digest should never wait
         * behind a version check for the heap or the window. */
        observore_update_check();
        /* Blocks for the whole download when one was asked for, which is
         * deliberate: holding this loop is what stops the uplink window being
         * torn down underneath it. */
        observore_update_service();

        /* Rate limited inside, and a no-op unless something structural
         * changed -- a new classification, not another sighting of a device
         * already recorded. Called every pass so the limiter, rather than this
         * loop, decides when a write is due. */
        observore_history_flush(false);

        if (now - last_heartbeat_us >= HEARTBEAT_US) {
            last_heartbeat_us = now;
            ESP_LOGI(TAG, "%s | %s | score %u | %u devices | %" PRIu32
                          " sightings | %" PRIu32 "/%" PRIu32 " frames | "
                          "%zu queued | heap %u free, %u min, %u largest",
                     observore_mode_name(observore_wifi_mode()),
                     observore_level_name(st.level), st.score, st.device_count,
                     st.total_sightings, observore_wifi_sniffed_frames(),
                     observore_wifi_sniffer_calls(), observore_notify_pending(),
                     (unsigned)heap_caps_get_free_size(OBSERVORE_HEAP_CAPS),
                     (unsigned)heap_caps_get_minimum_free_size(OBSERVORE_HEAP_CAPS),
                     (unsigned)heap_caps_get_largest_free_block(OBSERVORE_HEAP_CAPS));
        }

#if CONFIG_OBSERVORE_MESH_CENSUS
        /* A census window takes the radio for up to thirty seconds. While one is
         * open the patrol cycle and the alternation are skipped and nothing else:
         * publishing, the BLE warning, the screen and the heartbeat all ran
         * above, and BLE scanning is never touched. The clock is read afresh,
         * because the passes above can take a while and the window's cap is
         * measured against real time. */
        now = esp_timer_get_time();
        if (census_window_pass(now)) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
#endif

        /* Alternate patrol and uplink.  Console mode is never alternated out
         * of: it is chosen deliberately, usually because the network is not
         * reachable and the SoftAP is the only way in. */
        if (observore_netcfg_is_set() &&
            observore_wifi_mode() != OBSERVORE_MODE_CONSOLE) {
            int64_t in_mode = now - s_mode_since_us;

            if (observore_wifi_mode() == OBSERVORE_MODE_UPLINK) {
                if (!observore_wifi_uplink_connected()) {
                    if (uplink_lost_us == 0) {
                        uplink_lost_us = now;
                    } else if (now - uplink_lost_us >
                               (int64_t)CONFIG_OBSERVORE_UPLINK_GRACE_S * 1000000) {
                        ESP_LOGW(TAG, "uplink down for %ds -- patrolling",
                                 CONFIG_OBSERVORE_UPLINK_GRACE_S);
                        uplink_lost_us = 0;
                        s_next_uplink_try_us =
                            now + (int64_t)CONFIG_OBSERVORE_UPLINK_RETRY_S * 1000000;
                        enter_mode(OBSERVORE_MODE_PATROL);
                    }
                } else {
                    uplink_lost_us = 0;
                    int64_t idle = now - observore_web_last_request_us();
                    bool console_in_use =
                        observore_web_last_request_us() != 0 &&
                        idle < (int64_t)CONFIG_OBSERVORE_CONSOLE_IDLE_S * 1000000;
                    /* Hold the window open while the console is being read,
                     * but only so far.  The page polls every two seconds, so
                     * a tab left open would otherwise keep the device on the
                     * uplink forever -- and on the uplink it does no Wi-Fi
                     * detection at all.  A user interface must not be able to
                     * blind the detector indefinitely, so the hold has a hard
                     * ceiling. */
                    bool overdue =
                        in_mode >= (int64_t)CONFIG_OBSERVORE_UPLINK_MAX_S * 1000000;
                    bool window_done =
                        in_mode >= (int64_t)CONFIG_OBSERVORE_UPLINK_WINDOW_S * 1000000;

                    if (overdue || (window_done && !console_in_use &&
                                    observore_notify_pending() == 0)) {
                        ESP_LOGI(TAG, "uplink window done (%llds%s) -- patrolling",
                                 (long long)(in_mode / 1000000),
                                 overdue ? ", capped" : "");
                        enter_mode(OBSERVORE_MODE_PATROL);
                    }
                }
            } else if (now >= s_next_uplink_try_us && !census_window_soon(now)) {
                bool due = in_mode >=
                    (int64_t)CONFIG_OBSERVORE_PATROL_WINDOW_S * 1000000;
#if CONFIG_OBSERVORE_EARLY_UPLINK
                if (!due && observore_early_due(&s_early, now, in_mode,
                        (int64_t)CONFIG_OBSERVORE_EARLY_UPLINK_MIN_PATROL_S * 1000000,
                        (int64_t)CONFIG_OBSERVORE_EARLY_UPLINK_GAP_S * 1000000)) {
                    ESP_LOGI(TAG, "something to report -- visiting the uplink early");
                    s_early.last_us = now;
                    enter_mode(OBSERVORE_MODE_UPLINK);
                } else
#endif
                if (due) {
                    ESP_LOGI(TAG, "patrol window done -- visiting the uplink");
                    enter_mode(OBSERVORE_MODE_UPLINK);
                }
            }
        }

        if (observore_wifi_mode() == OBSERVORE_MODE_PATROL) {
            /* Blocks for the scan plus the sniff sweep.  BLE keeps running
             * underneath on the NimBLE host task throughout. */
            observore_wifi_patrol_cycle(publish_void);
            s_patrolled_since_boot = true;
        } else {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}
