#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "observore_battery.h"
#include "observore_sd.h"
#include "observore_sdlog.h"
#include "observore_nodepos.h"
#include "observore_census.h"
#include "observore_census_wire.h"
#include "observore_espnow.h"
#include "observore_monitors.h"
#include "observore_peer.h"
#include "observore_motion.h"
#include "observore_mute.h"
#include "observore_netcfg.h"
#include "observore_auth.h"
#include "observore_ble.h"
#include "observore_clock.h"
#include "observore_crashlog.h"
#include "observore_meshkey.h"
#include "observore_mqtt.h"
#include "observore_history.h"
#include "observore_notify.h"
#include "observore_util.h"
#include "observore_track.h"
#include "observore_tz.h"
#include "observore_update.h"
#include "observore_display.h"
#include "observore_audio.h"
#include "observore_mic.h"
#include "observore_ultrasound.h"
#include "observore_heapwatch.h"
#include "observore_runs.h"
#include "observore_web.h"
#include "observore_wifi.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_http_server.h"
#if CONFIG_OBSERVORE_CONSOLE_HTTPS
#include "esp_https_server.h"
#include "observore_httpscert.h"
#endif
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "observore.web";

static httpd_handle_t s_server;
static bool           s_tls;
static int64_t        s_last_request_us;

int64_t observore_web_last_request_us(void)
{
    return s_last_request_us;
}

extern const uint8_t index_html_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_gz_end");

/* Scratch space for building responses.
 *
 * It MUST NOT be static internal RAM. It was originally two static snapshots
 * plus two static JSON buffers -- 84 KB of a part that has about 180 KB of
 * DRAM, on top of the 20 KB device table. Wi-Fi and lwip allocate from that
 * same pool, so under a few rounds of traffic free internal heap fell to
 * 1.4 KB with a largest free block of 768 bytes, and the SoftAP could still
 * beacon but could no longer allocate a buffer to answer an ARP request. The
 * console loaded once after boot and then went dead, looking for all the world
 * like a network fault.
 *
 * PSRAM is therefore the preferred home. But only some targets have any: the
 * C3, C5 and C6 have none, and demanding it there meant the firmware ran with
 * the console silently refusing to start. So a smaller budget is taken from
 * internal memory when there is no PSRAM, and the console reports fewer
 * devices per request rather than not existing.
 *
 * The buffers are shared between handlers, which is safe because
 * esp_http_server dispatches requests from a single task. */
#define JSON_BUF_PSRAM    (32 * 1024)
/* Half of what this was, because on a board with no PSRAM it is held for the
 * whole uplink window and competes with the TLS handshake behind the update
 * check -- which on the CYD it beat, leaving the device unable to see a new
 * release at all. The console pages itself anyway; a shorter list per request
 * is a smaller cost than a device that cannot update. */
#define JSON_BUF_INTERNAL (4 * 1024)
/* Enough for the nearby list in full, and a useful slice of the device list. */
#define SNAP_INTERNAL     24

static observore_event_t *s_snap;
static size_t             s_snap_cap;
static char              *s_body;
static size_t             s_body_cap;
#if CONFIG_OBSERVORE_MESH_CENSUS
/* The exchange's status, about three hundred bytes, for the two handlers that
 * report it (the history listing and the census page). One copy serves both
 * for the reason s_body is shared: the server dispatches requests from a single
 * task, and there is one server instance, plain or TLS, never both. Each
 * handler fills it in full before it reads a field, and
 * observore_espnow_status() starts by clearing its output, so nothing carries
 * over from the other request. The screen keeps a copy of its own, because
 * ui_task is another task and sharing this one would race. */
static observore_espnow_status_t s_cx_status;
#endif

/* The body buffer, taken on its own.
 *
 * It used to be one decision with the snapshot: both or neither. /api/status
 * needs only the body, and on the 3.5" CYD the pair does not fit while the
 * body alone does -- so the board least able to report on itself was the one
 * that could not serve its own status, which is also the one that has been
 * rebooting. The instrument has to work before the fault can be read.
 *
 * The internal size steps down to what the heap can actually give. With the
 * caps corrected (see observore_heapwatch.h) that board's largest free block
 * is about 4.6 KB and its low-water mark has been under 1.4 KB, so a fixed
 * 4 KB request is a request it cannot always meet. */
static const size_t BODY_STEPS[] = {JSON_BUF_INTERNAL, 3 * 1024, 2 * 1024};

static bool body_alloc(void)
{
    if (s_body) {
        return true;
    }
    s_body = heap_caps_malloc(JSON_BUF_PSRAM, MALLOC_CAP_SPIRAM);
    if (s_body) {
        s_body_cap = JSON_BUF_PSRAM;
        return true;
    }
    for (size_t i = 0; i < sizeof(BODY_STEPS) / sizeof(BODY_STEPS[0]); i++) {
        s_body = malloc(BODY_STEPS[i]);
        if (s_body) {
            s_body_cap = BODY_STEPS[i];
            return true;
        }
    }
    s_body_cap = 0;
    return false;
}

/* The device-table snapshot, likewise. Only the three handlers that walk the
 * table need it, and on a tight board it is the larger half of the pair. */
static bool snap_alloc(void)
{
    if (s_snap) {
        return true;
    }
    s_snap = heap_caps_malloc(sizeof(observore_event_t) * OBSERVORE_MAX_DEVICES,
                              MALLOC_CAP_SPIRAM);
    if (s_snap) {
        s_snap_cap = OBSERVORE_MAX_DEVICES;
        return true;
    }
    s_snap = malloc(sizeof(observore_event_t) * SNAP_INTERNAL);
    if (s_snap) {
        s_snap_cap = SNAP_INTERNAL;
        return true;
    }
    s_snap_cap = 0;
    return false;
}

/* Said once, not once per uplink window: a warning repeated every few minutes
 * for the life of the device -- 536 times in one night on a board that has
 * never had PSRAM -- is not a warning any more, just the log getting harder
 * to read. */
static void say_budget_once(void)
{
    static bool s_said;
    if (s_said || s_body_cap == 0 || s_body_cap == JSON_BUF_PSRAM) {
        return;
    }
    s_said = true;
    /* The body only. The snapshot is a separate allocation now and may not
     * have been attempted yet, so naming its capacity here reported "at most
     * 0 devices" on a board whose snapshot was simply not asked for -- a
     * number about nothing, which is the kind this project has just spent a
     * day removing. */
    ESP_LOGW(TAG, "no PSRAM: console body buffer is %u bytes of internal RAM",
             (unsigned)s_body_cap);
}

static void scratch_free(void)
{
    free(s_snap);
    free(s_body);
    s_snap = NULL;
    s_body = NULL;
    s_snap_cap = 0;
    s_body_cap = 0;
}

static esp_err_t send_json(httpd_req_t *req, const char *body)
{
    s_last_request_us = esp_timer_get_time();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t index_handler(httpd_req_t *req)
{
    s_last_request_us = esp_timer_get_time();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    /* Served compressed unconditionally rather than sniffing Accept-Encoding,
     * because holding an uncompressed copy as well would spend the flash this
     * saves. Every browser has accepted gzip for two decades; a command-line
     * client needs --compressed or equivalent, which the README says.
     *
     * No -1 on the length here: that belonged to the NUL the text embed added,
     * and a BINARY embed has none. Taking a byte off a gzip stream truncates
     * the CRC and the browser rejects the whole page. */
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)index_html_start,
                           index_html_end - index_html_start);
}

/* The console's scratch, or NULL with a 503 already sent.
 *
 * Asked for by the handlers that need a buffer, rather than taken for every
 * request by the dispatcher. That arrangement cost the one thing the console
 * is for on a board that has just booted: at 3.5 seconds the device announces
 * `console at http://...` while Wi-Fi and BLE are still starting, internal
 * heap is at twelve kilobytes with a ten-kilobyte largest block, and the
 * scratch does not fit. /api/login was then refused with 503 -- a login that
 * writes `{"ok":true}` and needs no buffer at all.
 *
 * That is the worst possible moment to be locked out, because a board with no
 * RTC chip is undated for those first seconds and setting the clock by hand
 * is exactly what somebody would be logging in to do.
 *
 * A helper rather than a flag in the route table, so the rule is kept by
 * construction: a handler that uses the buffer has to obtain it here, and one
 * that does not never asks. A flag can be forgotten by the next route, and
 * forgetting it would mean writing into a null pointer. */
static esp_err_t no_room(httpd_req_t *req)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    return send_json(req,
        "{\"ok\":false,\"error\":\"not enough memory right now\"}");
}

static char *scratch_body(httpd_req_t *req)
{
    if (body_alloc()) {
        say_budget_once();
        return s_body;
    }
    no_room(req);
    return NULL;
}

/* The snapshot, for the three handlers that walk the device table. Separate
 * from the body so a handler asks for what it uses and no more. */
static observore_event_t *scratch_snap(httpd_req_t *req)
{
    if (snap_alloc()) {
        return s_snap;
    }
    no_room(req);
    return NULL;
}

/* The one write that cannot be allowed to be dropped.
 *
 * The buffer drops a write whole rather than truncating it, which keeps a
 * *list* parseable: the elements that fitted, then the closing bracket from
 * the reserve. It does not keep a single large object parseable. /api/status
 * is one printf, so a body too small loses the whole thing, and the reserve
 * then closes a document that never opened -- the response is `}}`.
 *
 * observore_jb_full() has existed all along and nothing read it, so this was
 * waiting to happen the first time the buffer got smaller. Checked right
 * after a document's opening write, where it means there is no document. */
static bool opened(observore_jbuf_t *jb)
{
    return !observore_jb_full(jb);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    int64_t now = esp_timer_get_time();
    observore_status_t st;
    observore_track_status(&st, now);

    /* Zero on the nine boards with no slot, which is also what an empty
     * slot reports -- "mounted" is what tells those apart. */
    uint32_t sd_total = 0, sd_free = 0;
    observore_sd_space(&sd_total, &sd_free);
    /* Both numbers, because "logged 400" and "logged 400, dropped 12" are
     * different claims and only the second one is honest. A card that
     * started refusing writes an hour ago should say so here rather than
     * being discovered when somebody reads it. */
    uint32_t sd_logged = 0, sd_dropped = 0;
    observore_sdlog_counts(&sd_logged, &sd_dropped);

    /* Empty until the clock has been set. Reported rather than faked so the
     * console can say "times are relative to boot" instead of rendering an
     * uptime as though it were a date. */
    char now_iso[24];
    observore_clock_iso(now, now_iso, sizeof(now_iso));
    const observore_heap_event_t *latest = observore_heapwatch_latest();

    /* What other nodes have warned about. A receive-only node emits nothing
     * and still benefits from every warning in range, so this is the number
     * that says whether that is working. */
    int peer_nodes = 0, peer_warnings = 0;
    observore_peer_counts(now, &peer_nodes, &peer_warnings);
    int peer_trusted = observore_peer_trusted(now);

    /* What the census has learned, and what it is doing about it. "known"
     * climbing while "household" stays at nothing would mean the rule is
     * never being satisfied, and there is no other way to see that from
     * outside. `quieted` and `dampened` are the live half: how many of the
     * devices in front of the radio right now are having weight taken off
     * the score, which is the only thing that explains the number. */
    int census_known = 0, census_household = 0;
    observore_census_counts(observore_clock_day(),
                            &census_household, &census_known);

    char crash[96];
    observore_crashlog_line(crash, sizeof(crash));

    /* The last check's error, escaped: it can carry an esp-tls string. */
    char cerr[96];
    observore_json_escape(observore_update_error(), cerr, sizeof(cerr));

    /* The shared scratch rather than the stack: the status grew past what a
     * handler's stack frame should carry once it started listing runs, and
     * esp_http_server serves one request at a time, so nothing else is in it. */
    char *body = scratch_body(req);
    if (!body) {
        return ESP_OK;
    }
    observore_jbuf_t jb;
    observore_jb_init(&jb, body, s_body_cap, 2);   /* room for "}}" */

    observore_jb_printf(&jb,
        "{\"score\":%u,\"level\":\"%s\",\"devices\":%u,"
        "\"sightings\":%" PRIu32 ",\"uptime_s\":%" PRId64
        ",\"mode\":\"%s\",\"muted\":%zu,\"suppressed\":%" PRIu32
        ",\"time_valid\":%s,\"now\":\"%s\",\"clock\":\"%s\""
        ",\"version\":\"%s\",\"board\":\"%s\""
        ",\"latest\":\"%s\",\"update\":%s"
        ",\"update_state\":\"%s\",\"update_pct\":%d"
        ",\"checked_s\":%ld,\"checking\":%s,\"check_error\":\"%s\""
        ",\"heap\":{\"free\":%u,\"min\":%u,\"largest\":%u"
        ",\"min_at_s\":%lld,\"min_mode\":\"%s\",\"min_queued\":%u}"
        ",\"reset_reason\":\"%s\",\"crash\":\"%s\",\"notifier\":%s"
        ",\"bright\":%d,\"bright_now\":%d,\"bright_steps\":%d"
        ",\"motion\":{\"sensor\":%s,\"carried\":%s,\"journeys\":%u"
        ",\"last_overlap_pct\":%d,\"last_faded_db\":%d}"
        ",\"battery\":{\"sense\":%s,\"mv\":%d,\"pct\":%d}"
        ",\"card\":{\"mounted\":%s,\"name\":\"%.20s\","
        "\"total_mb\":%u,\"free_mb\":%u"
        ",\"logged\":%u,\"dropped\":%u}"
        ",\"taps\":%u"
        ",\"monitors\":{\"off\":%d,\"off_mask\":%lu}"
        ",\"peers\":{\"nodes\":%d,\"warnings\":%d,\"tx\":%s"
        ",\"trusted\":%d,\"key\":%s"
        ",\"points\":%u,\"trusted_points\":%u,\"stranger_points\":%u}"
        ",\"census\":{\"known\":%d,\"household\":%d,\"days\":%d"
        ",\"quieted\":%d,\"dampened\":%d"
        ",\"quieted_mesh\":%d,\"dampened_mesh\":%d}"
        ",\"counts\":{",
        st.score, observore_level_name(st.level), st.device_count,
        st.total_sightings, now / 1000000,
        observore_mode_name(observore_wifi_mode()),
        observore_mute_count(), observore_mute_suppressed(),
        observore_clock_valid() ? "true" : "false", now_iso,
        observore_clock_source_name(observore_clock_source()),
        observore_update_running_version(),
        CONFIG_OBSERVORE_BOARD,
        observore_update_latest_version(),
        observore_update_available() ? "true" : "false",
        observore_update_state_name(observore_update_state()),
        observore_update_progress(),
        observore_update_age_s(),
        observore_update_check_pending() ? "true" : "false",
        cerr,
        (unsigned)heap_caps_get_free_size(OBSERVORE_HEAP_CAPS),
        (unsigned)heap_caps_get_minimum_free_size(OBSERVORE_HEAP_CAPS),
        (unsigned)heap_caps_get_largest_free_block(OBSERVORE_HEAP_CAPS),
        latest ? (long long)(latest->at_us / 1000000) : -1LL,
        latest ? latest->mode : "",
        latest ? (unsigned)latest->queued : 0u,
        observore_reset_reason_name(esp_reset_reason()),
        /* The previous panic, if the device kept one. Empty when there is
         * none -- including on a board flashed before the coredump partition
         * existed, which has nowhere to write one. */
        crash,
#if CONFIG_OBSERVORE_NOTIFIER
        "true"
#else
        "false"
#endif
        , observore_display_brightness(),
        observore_display_brightness_effective(),
        observore_display_has_light_sensor() ? OBSERVORE_BRIGHT_STEPS + 1
                                            : OBSERVORE_BRIGHT_STEPS,
        observore_motion_available() ? "true" : "false",
        observore_motion_moving() ? "true" : "false",
        (unsigned)observore_motion_journeys(),
        observore_motion_last_overlap_pct(),
        observore_motion_last_faded_db(),
        observore_battery_available() ? "true" : "false",
        observore_battery_mv(),
        observore_battery_pct_from_mv(observore_battery_mv()),
        observore_sd_ready() ? "true" : "false",
        observore_sd_name(),
        (unsigned)sd_total, (unsigned)sd_free,
        (unsigned)sd_logged, (unsigned)sd_dropped,
        (unsigned)observore_display_taps(),
        st.monitors_off, (unsigned long)observore_monitors_off_mask(),
        peer_nodes, peer_warnings,
        /* Whether this build can transmit at all. Asked of the radio layer
         * rather than read from the config, so what is reported and what is
         * possible cannot drift: without CONFIG_OBSERVORE_MESH_TX the
         * advertising code is not compiled and this is false by
         * construction. */
        observore_ble_can_warn() ? "true" : "false",
        /* How many standing warnings came from a node sharing the household
         * key, and whether this node has that key at all. Never the key. */
        peer_trusted, observore_meshkey_present() ? "true" : "false",
        /* What the peers added to the score, from the score's own fields
         * rather than a second sum, so this and the number above cannot
         * disagree. */
        (unsigned)st.peer_points, (unsigned)st.peer_trusted_points,
        (unsigned)st.peer_stranger_points,
        census_known, census_household, OBSERVORE_CENSUS_MIN_DAYS,
        /* The totals, and the part of each the owner's other nodes caused: the
         * split is of the total, so "quieted" keeps its meaning and the mesh
         * figure is the share of it that came from friends. */
        st.census_quieted, st.census_dampened,
        st.census_quieted_mesh, st.census_dampened_mesh);

    /* Everything above is one write, so if it did not fit there is nothing
     * to send: the reserve would close a document that never opened and the
     * reply would be `}}`. An error is the honest answer, and the body
     * stepping down to what a tight board can give is what makes this
     * reachable rather than theoretical. */
    if (!opened(&jb)) {
        ESP_LOGW(TAG, "the status did not fit a %u-byte body",
                 (unsigned)s_body_cap);
        return no_room(req);
    }

    for (int c = 1; c < OBSERVORE_CLASS_MAX; c++) {
        observore_jb_printf(&jb, "%s\"%s\":%" PRIu32, c > 1 ? "," : "",
                            observore_class_name(c), st.class_counts[c]);
    }

    /* Completed runs, newest first: how long each lasted and how it ended.
     * On battery, a run that ended in a brownout or a power-on is the
     * battery's actual life, measured rather than guessed. */
    observore_run_t runs[OBSERVORE_RUNS_MAX];
    size_t nruns = observore_runs_list(runs, OBSERVORE_RUNS_MAX);
    observore_jb_printf(&jb, "},\"runs\":[");
    for (size_t i = 0; i < nruns; i++) {
        /* The voltages are reported as zero when the board cannot measure
         * its own supply, and the console says nothing rather than drawing a
         * flat cell. Only the round AMOLED board has the sense pin; the CYDs
         * and the devkit have theirs taken by the display and touch. */
        observore_jb_printf(&jb,
            "%s{\"up_s\":%" PRIu32 ",\"end\":\"%s\""
            ",\"mv_start\":%u,\"mv_end\":%u}",
            i ? "," : "", runs[i].up_s,
            observore_reset_reason_name((esp_reset_reason_t)runs[i].end),
            (unsigned)runs[i].mv_start, (unsigned)runs[i].mv_end);
    }
    observore_jb_close(&jb, "]}");
    return send_json(req, body);
}

static esp_err_t devices_handler(httpd_req_t *req)
{
    if (!scratch_body(req) || !scratch_snap(req)) {
        return ESP_OK;
    }
    observore_event_t *snap = s_snap;
    int64_t now = esp_timer_get_time();
    size_t count = observore_track_snapshot(snap, s_snap_cap);

    /* The day the score judges against, read once: a row's census mark must
     * agree with the points that row carries, and the score used the day the
     * tracker was given, not whatever the clock says a moment later. */
    const int census_day = observore_track_day();

    observore_jbuf_t jb;
    observore_jb_init(&jb, s_body, s_body_cap, 2);
    observore_jb_printf(&jb, "{\"devices\":[");

    size_t written = 0;
    for (size_t i = 0; i < count; i++) {
        const size_t row = jb.len;
        const observore_event_t *e = &snap[i];
        char macbuf[OBSERVORE_MAC_STR_LEN];

        /* Empty when the clock has never been set, which the client reads as
         * "relative only" rather than being handed a timestamp from 1970. */
        char first_iso[24], last_iso[24];
        observore_clock_iso(e->first_seen_us, first_iso, sizeof(first_iso));
        observore_clock_iso(e->last_seen_us, last_iso, sizeof(last_iso));

        observore_jb_printf(&jb, "%s{\"mac\":\"%s\",\"class\":\"%s\",\"label\":\"",
                            i ? "," : "", observore_mac_str(e->mac, macbuf),
                            observore_class_name(e->cls));
        observore_jb_escape(&jb, e->label);
        observore_jb_printf(&jb, "\",\"vendor\":\"%s\",\"random\":%s,\"detail\":\"",
                            e->vendor ? e->vendor : "",
                            e->addr_random ? "true" : "false");
        observore_jb_escape(&jb, e->detail);
        observore_jb_printf(&jb,
            "\",\"evidence\":\"%s\",\"source\":\"%s\",\"rssi\":%d,"
            "\"channel\":%u,\"hits\":%" PRIu32 ",\"rotations\":%u,\"first_seen_s\":%" PRId64
            ",\"last_seen_s\":%" PRId64
            ",\"first_seen\":\"%s\",\"last_seen\":\"%s\"",
            observore_evidence_name(e->evidence), observore_source_name(e->src),
            e->rssi, e->channel, e->hits, (unsigned)e->rotations,
            (now - e->first_seen_us) / 1000000,
            (now - e->last_seen_us) / 1000000,
            first_iso, last_iso);

        /* What the census does to this row, from the same explanation the score
         * used. "half" is a device whose points are halved; census_mesh says
         * the owner's other nodes are why, and census_from names them. A
         * quieted device is not listed (it contributes nothing), so only the
         * half-weight case reaches a person here. */
        const char *census = "";
        bool census_mesh = false;
        char census_from[OBSERVORE_CENSUS_FROM * 5 + 1] = "";
        const uint32_t cid = observore_census_id(e);
        if (cid != 0) {
            observore_census_why_t why;
            observore_census_explain(cid, census_day, e->cls, &why);
            if (why.merged == OBSERVORE_CENSUS_DAMPEN) {
                census = "half";
            }
            census_mesh = why.via_mesh;
            size_t at = 0;
            for (uint8_t k = 0; k < why.from_n && k < OBSERVORE_CENSUS_FROM; k++) {
                at += (size_t)snprintf(census_from + at, sizeof(census_from) - at,
                                       "%s%04X", k ? " " : "", (unsigned)why.from[k]);
            }
        }
        observore_jb_printf(&jb, ",\"census\":\"%s\",\"census_mesh\":%s"
                                 ",\"census_from\":\"%s\"}",
                            census, census_mesh ? "true" : "false", census_from);

        if (!observore_jb_finish_row(&jb, row)) {
            ESP_LOGW(TAG, "device list truncated at %zu of %zu", written, count);
            break;
        }
        written++;
    }
    observore_jb_close(&jb, "]}");
    return send_json(req, s_body);
}

/* Preserve the distinction between a missing field and a truncated one. */
static esp_err_t read_param(httpd_req_t *req, const char *key, char *out, size_t len)
{
    char query[256];
    esp_err_t err = httpd_req_get_url_query_str(req, query, sizeof(query));
    if (err == ESP_OK) {
        err = httpd_query_key_value(query, key, out, len);
    }
    if (err != ESP_OK) {
        return err;
    }
    /* Values arrive percent-encoded; SSIDs routinely contain spaces. */
    char *w = out;
    for (char *r = out; *r; r++) {
        if (*r == '+') {
            *w++ = ' ';
        } else if (*r == '%' && r[1] && r[2]) {
            int hi = (r[1] <= '9') ? r[1] - '0' : (r[1] | 0x20) - 'a' + 10;
            int lo = (r[2] <= '9') ? r[2] - '0' : (r[2] | 0x20) - 'a' + 10;
            if (hi >= 0 && hi < 16 && lo >= 0 && lo < 16) {
                *w++ = (char)((hi << 4) | lo);
                r += 2;
            } else {
                *w++ = *r;
            }
        } else {
            *w++ = *r;
        }
    }
    *w = '\0';
    return ESP_OK;
}

static bool query_param(httpd_req_t *req, const char *key, char *out, size_t len)
{
    return read_param(req, key, out, len) == ESP_OK;
}

static esp_err_t ok(httpd_req_t *req)
{
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t fail(httpd_req_t *req, const char *why)
{
    httpd_resp_set_status(req, "400 Bad Request");
    char body[160];
    /* Ninety-five characters of reason, and a longer one is cut where it
     * reaches the limit -- which on the first attempt at the timezone message
     * ended it mid-word, at "so fi". Escaping a quote costs two of those
     * characters, so a message with quotes in it has less room than it looks.
     * Keep them short enough to survive. */
    char safe[96];
    observore_json_escape(why, safe, sizeof(safe));
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", safe);
    return send_json(req, body);
}

static esp_err_t mutes_handler(httpd_req_t *req)
{
    if (!scratch_body(req)) {
        return ESP_OK;
    }
    /* Walked by index into the PSRAM scratch.  A static copy of the whole rule
     * table was 6 KB of internal RAM duplicating observore_mute's own, resident
     * even while the server is stopped. */
    size_t n = observore_mute_count();

    observore_jbuf_t jb;
    observore_jb_init(&jb, s_body, s_body_cap, 2);
    observore_jb_printf(&jb, "{\"suppressed\":%" PRIu32 ",\"rules\":[",
                        observore_mute_suppressed());

    for (size_t i = 0; i < n; i++) {
        const size_t row = jb.len;
        observore_mute_rule_t r;
        if (!observore_mute_get(i, &r)) {
            break;   /* the list shrank under us */
        }
        observore_jb_printf(&jb, "%s{\"index\":%zu,\"kind\":\"%s\",\"value\":\"",
                            i ? "," : "", i, observore_mute_kind_name(r.kind));
        switch (r.kind) {
            case OBSERVORE_MUTE_MAC: {
                char macbuf[OBSERVORE_MAC_STR_LEN];
                observore_jb_printf(&jb, "%s", observore_mac_str(r.mac, macbuf));
                break;
            }
            case OBSERVORE_MUTE_OUI:
                observore_jb_printf(&jb, "%02X:%02X:%02X", r.mac[0], r.mac[1],
                                    r.mac[2]);
                break;
            case OBSERVORE_MUTE_CLASS:
                observore_jb_printf(&jb, "%s", observore_class_name(r.cls));
                break;
            case OBSERVORE_MUTE_FINGERPRINT:
                observore_jb_printf(&jb, "%08" PRIx32, r.fingerprint);
                break;
            case OBSERVORE_MUTE_NAME:
                observore_jb_escape(&jb, r.ssid);
                break;
            default:
                /* A kind added without extending this switch should be
                 * visible, not silently blank. */
                observore_jb_printf(&jb, "unrenderable kind %u", r.kind);
                break;
        }
        /* What the rule has actually done, not just what it says. A rule
         * silencing a whole population reads exactly like a quiet room from
         * outside; this is what makes the difference visible. */
        observore_mute_stat_t st = {0};
        observore_mute_stat(i, &st);
        if (st.suppressed == 0 && !st.disabled) {
            /* Said only of the rules it is true of. Most rules have never
             * fired, and on a board with no PSRAM the whole list has to fit in
             * a four-kilobyte buffer -- spending thirty bytes a rule on three
             * zeroes truncated the list instead. */
            observore_jb_printf(&jb, "\"}");
        } else {
            observore_jb_printf(&jb, "\",\"suppressed\":%" PRIu32
                                     ",\"addresses\":%u,\"disabled\":%s}",
                                st.suppressed, (unsigned)st.addresses,
                                st.disabled ? "true" : "false");
        }
        if (!observore_jb_finish_row(&jb, row)) {
            ESP_LOGW(TAG, "mute list truncated at %zu of %zu", i, n);
            break;
        }
    }
    observore_jb_close(&jb, "]}");
    return send_json(req, s_body);
}

static esp_err_t mute_handler(httpd_req_t *req)
{
    observore_mute_rule_t rule;
    memset(&rule, 0, sizeof(rule));
    char value[OBSERVORE_MUTE_SSID_LEN];

    if (query_param(req, "mac", value, sizeof(value))) {
        if (!observore_mute_parse_mac(value, rule.mac, OBSERVORE_MAC_LEN)) {
            return fail(req, "mac must be AA:BB:CC:DD:EE:FF");
        }
        rule.kind = OBSERVORE_MUTE_MAC;
    } else if (query_param(req, "oui", value, sizeof(value))) {
        if (!observore_mute_parse_mac(value, rule.mac, 3)) {
            return fail(req, "oui must be AA:BB:CC");
        }
        rule.kind = OBSERVORE_MUTE_OUI;
    } else if (query_param(req, "class", value, sizeof(value))) {
        observore_class_t cls;
        if (!observore_mute_parse_class(value, &cls)) {
            return fail(req, "unknown class");
        }
        rule.kind = OBSERVORE_MUTE_CLASS;
        rule.cls = (uint8_t)cls;
    } else if (query_param(req, "name", value, sizeof(value)) ||
               query_param(req, "ssid", value, sizeof(value))) {
        rule.kind = OBSERVORE_MUTE_NAME;
        snprintf(rule.ssid, sizeof(rule.ssid), "%s", value);
    } else if (query_param(req, "fingerprint", value, sizeof(value))) {
        unsigned long fp = strtoul(value, NULL, 16);
        if (fp == 0 || fp > 0xFFFFFFFFUL) {
            return fail(req, "fingerprint must be non-zero hex");
        }
        rule.kind = OBSERVORE_MUTE_FINGERPRINT;
        rule.fingerprint = (uint32_t)fp;
    } else {
        return fail(req, "expected one of mac, oui, class, name, fingerprint");
    }

    esp_err_t err = observore_mute_add(&rule, NULL);
    if (err == ESP_OK) {
        /* So the list the console is about to redraw agrees with the rule it
         * was just given. */
        observore_track_forget_muted();
    }
    if (err == ESP_ERR_NO_MEM) {
        return fail(req, "mute list is full");
    }
    if (err != ESP_OK) {
        return fail(req, "invalid rule");
    }
    ESP_LOGI(TAG, "muted %s", observore_mute_kind_name(rule.kind));
    return ok(req);
}

static esp_err_t unmute_handler(httpd_req_t *req)
{
    char value[16];
    if (query_param(req, "all", value, sizeof(value))) {
        observore_mute_clear();
        return ok(req);
    }
    if (!query_param(req, "index", value, sizeof(value))) {
        return fail(req, "expected index or all=1");
    }
    if (observore_mute_remove((size_t)strtoul(value, NULL, 10)) != ESP_OK) {
        return fail(req, "no such rule");
    }
    return ok(req);
}

static esp_err_t netcfg_get_handler(httpd_req_t *req)
{
    char ssid[OBSERVORE_SSID_LEN] = {0};
    bool set = observore_netcfg_ssid(ssid, sizeof(ssid));
    char escaped[OBSERVORE_SSID_LEN * 2];
    observore_json_escape(ssid, escaped, sizeof(escaped));

    char werr[224];
    observore_json_escape(observore_wifi_uplink_error(), werr, sizeof(werr));

    char body[OBSERVORE_SSID_LEN * 2 + sizeof(werr) + 160];
    /* The password is deliberately absent and there is no endpoint that can
     * read it back.  It is write-only from outside the device. */
    snprintf(body, sizeof(body),
             "{\"configured\":%s,\"ssid\":\"%s\",\"has_password\":%s,"
             "\"mode\":\"%s\","
             "\"ip\":\"%s\",\"hostname\":\"%s\",\"error\":\"%s\"}",
             set ? "true" : "false", escaped,
             observore_netcfg_has_password() ? "true" : "false",
             observore_mode_name(observore_wifi_mode()),
             observore_wifi_uplink_ip(), observore_wifi_hostname(), werr);
    return send_json(req, body);
}

static esp_err_t netcfg_set_handler(httpd_req_t *req)
{
    char value[16];
    if (query_param(req, "clear", value, sizeof(value))) {
        observore_netcfg_clear();
        ESP_LOGI(TAG, "network credentials cleared");
        return ok(req);
    }

    char ssid[OBSERVORE_SSID_LEN] = {0};
    char password[OBSERVORE_PASSWORD_LEN] = {0};
    if (!query_param(req, "ssid", ssid, sizeof(ssid))) {
        return fail(req, "ssid is required");
    }
    /* An absent password parameter keeps the stored one; an explicitly empty
     * one is a deliberate request for an open network. */
    bool have_password = query_param(req, "password", password,
                                     sizeof(password));

    if (have_password) {
        const char *why = NULL;
        if (!observore_netcfg_valid(ssid, password, &why)) {
            return fail(req, why);
        }
    }
    esp_err_t err = observore_netcfg_set(ssid, have_password ? password : NULL);
    /* Do not leave the password sitting on this task's stack. */
    memset(password, 0, sizeof(password));
    if (err != ESP_OK) {
        return fail(req, "could not store credentials");
    }
    ESP_LOGI(TAG, "network set to \"%s\"", ssid);
    return ok(req);
}

/* Unclassified devices, so known gear can be recognised and muted before it
 * ever trips the follower heuristic. */
#define NEARBY_MAX 40

/* Discarding history is a POST, not a GET with a parameter.  A browser will
 * prefetch, preload and retry a GET on its own, and none of those should be
 * able to throw away the record. */
static esp_err_t history_clear_handler(httpd_req_t *req)
{
    observore_history_clear();
    return ok(req);
}

/* Room the last census window needs in the history body, with margin for
 * escapes in its text: the fixed keys, eight node ids and the 255-character
 * result come to about 500. Below this the key is left out whole. */
#define HISTORY_CENSUS_WINDOW_ROOM 640

static void jb_node_ids(observore_jbuf_t *jb, const uint16_t *ids, size_t n);

/* What the device saw before the last restart, and since.
 *
 * Deliberately separate from /api/devices: that reports the live table, which
 * is working state and empties on reboot. This is the part with lasting value,
 * and rows restored from flash are marked so the console does not present a
 * detection from three days ago as though it were happening now. */
static esp_err_t history_handler(httpd_req_t *req)
{
    if (!scratch_body(req)) {
        return ESP_OK;
    }
    /* Borrowed, not copied. A second array the size of the history itself was
     * 3,456 bytes held permanently for a page nobody may ever open -- a fifth
     * of what the 3.5" CYD has left during an uplink window, on the board
     * that cannot currently finish an update handshake for want of about
     * 3 KB. See observore_history_entries() for the one caveat. */
    const observore_history_entry_t *rows = NULL;
    size_t count = observore_history_entries(&rows);

    observore_jbuf_t jb;
    /* The reserve holds back room for the longest way this body can end, so
     * the omitted-peers marker below always fits. */
    observore_jb_init(&jb, s_body, s_body_cap,
                      sizeof(OBSERVORE_PEER_EVENTS_OMITTED_TAIL) - 1);
    observore_jb_printf(&jb, "{\"history\":[");

    for (size_t i = 0; i < count; i++) {
        const size_t row = jb.len;
        const observore_history_entry_t *e = &rows[i];
        char macbuf[OBSERVORE_MAC_STR_LEN];
        char first[24] = {0}, last[24] = {0};
        if (e->first_epoch) {
            struct tm t;
            time_t v = (time_t)e->first_epoch;
            gmtime_r(&v, &t);
            strftime(first, sizeof(first), "%Y-%m-%dT%H:%M:%SZ", &t);
        }
        if (e->last_epoch) {
            struct tm t;
            time_t v = (time_t)e->last_epoch;
            gmtime_r(&v, &t);
            strftime(last, sizeof(last), "%Y-%m-%dT%H:%M:%SZ", &t);
        }

        observore_jb_printf(&jb, "%s{\"mac\":\"%s\",\"class\":\"%s\",\"label\":\"",
                            i ? "," : "", observore_mac_str(e->mac, macbuf),
                            observore_class_name(e->cls));
        observore_jb_escape(&jb, e->label);
        observore_jb_printf(&jb,
            "\",\"rssi\":%d,\"hits\":%" PRIu32 ",\"first_seen\":\"%s\","
            "\"last_seen\":\"%s\",\"this_boot\":%s}",
            e->rssi, e->hits, first, last,
            e->last_us ? "true" : "false");

        if (!observore_jb_finish_row(&jb, row)) {
            break;
        }
    }

    /* What peers added during this boot, after the persisted history and only
     * when that was written whole. A body that filled on the record leaves
     * peer_events out rather than cutting the record short: a source strangers
     * can feed must never push a real detection out of this listing. The
     * tail below closes whichever array is open, so the document is valid
     * either way, and when the body filled it says so with
     * "peer_events_omitted": absence of the list must never read as "no peer
     * reports", which is a different and false statement. */
    if (!observore_jb_full(&jb)) {
        observore_peer_event_t ev[OBSERVORE_PEER_EVENTS_MAX];
        size_t ne = observore_peer_events_copy(ev, OBSERVORE_PEER_EVENTS_MAX);
        /* The events keep the sender's coordinates, and only the reading
         * leaves here, computed when the history is read: if this node's own
         * position has been cleared since, a distance reads "position known"
         * from then on. No coordinate is written into this listing. */
        int32_t own_lat = 0, own_lon = 0;
        bool have_own = observore_nodepos_get(&own_lat, &own_lon);
        observore_jb_printf(&jb, "],\"peer_events\":[");
        for (size_t i = 0; i < ne && !observore_jb_full(&jb); i++) {
            const observore_peer_event_t *p = &ev[i];
            char first[24] = "", last[24] = "";
            char where[OBSERVORE_PEER_WHERE_LEN];
            observore_peer_share_where(&p->share, have_own, own_lat, own_lon,
                                       false, where, sizeof(where));
            observore_clock_iso(p->first_us, first, sizeof(first));
            observore_clock_iso(p->last_us, last, sizeof(last));
            observore_jb_printf(&jb,
                "%s{\"node\":%u,\"trusted\":%s,\"class\":\"%s\","
                "\"points\":%u,\"seen_here\":%s,\"voices\":%u,"
                "\"where\":\"%s\","
                "\"first_s\":%lld,\"last_s\":%lld,"
                "\"first_seen\":\"%s\",\"last_seen\":\"%s\","
                "\"open\":%s,\"this_boot\":true}",
                i ? "," : "", (unsigned)p->share.node,
                p->share.trusted ? "true" : "false",
                observore_class_name((observore_class_t)p->share.cls),
                (unsigned)p->share.points,
                p->share.seen_here ? "true" : "false",
                (unsigned)p->share.voices, where,
                (long long)(p->first_us / 1000000),
                (long long)(p->last_us / 1000000), first, last,
                p->open ? "true" : "false");
        }
    }
    /* The last census window, after the peer events and under the same rule:
     * only when there is room. A body that filled before it leaves the key out,
     * because a source strangers can feed must never push a real detection out
     * of this listing. It is null before the first window of this boot, and
     * always null in a build without the exchange. The result is kept in RAM
     * and the card; a board without a card forgets it at a reboot, which is
     * the form the owner chose. Room is checked for the whole object first, so
     * it is never left half written; the text is counts and node ids, never an
     * address, and still goes through the escaper. */
    bool window_written = false;
    if (!observore_jb_full(&jb) && jb.cap - jb.len > HISTORY_CENSUS_WINDOW_ROOM) {
        const size_t start = jb.len;
#if CONFIG_OBSERVORE_MESH_CENSUS
        const int64_t now_us = esp_timer_get_time();
        observore_espnow_status(now_us, &s_cx_status);
        const observore_espnow_status_t *cx = &s_cx_status;
        if (cx->have_last) {
            int64_t ago = (now_us - cx->last_closed_us) / 1000000;
            observore_jb_printf(&jb,
                "],\"census_window\":{\"share\":%s,\"interrupted\":%s,\"secs\":%u"
                ",\"ago_s\":%lld,\"sent\":%u,\"rounds\":%u,\"friends\":[",
                cx->last_share ? "true" : "false",
                cx->last_interrupted ? "true" : "false", (unsigned)cx->last_secs,
                (long long)(ago < 0 ? 0 : ago), (unsigned)cx->last_sent, (unsigned)cx->last_rounds);
            jb_node_ids(&jb, cx->last_friend, cx->last_friends);
            observore_jb_printf(&jb,
                "],\"merged\":%u,\"rejected\":%u,\"version\":%u,\"self_id\":%u,\"text\":\"",
                (unsigned)cx->last_merged,
                (unsigned)cx->last_bad_tag + (unsigned)cx->last_day_skew +
                    (unsigned)cx->last_malformed + cx->last_version + cx->last_self_id,
                (unsigned)cx->last_version, (unsigned)cx->last_self_id);
            observore_jb_escape(&jb, cx->last_text);
            observore_jb_printf(&jb, "\"}");
            window_written = true;
        }
#endif
        if (!window_written) {
            observore_jb_printf(&jb, "],\"census_window\":null");
            window_written = true;
        }
        observore_jb_finish_row(&jb, start);
    }
    observore_jb_close(&jb, observore_jb_full(&jb)
                               ? OBSERVORE_PEER_EVENTS_OMITTED_TAIL
                               : window_written ? "}" : "]}");
    return send_json(req, s_body);
}

static esp_err_t nearby_handler(httpd_req_t *req)
{
    if (!scratch_body(req) || !scratch_snap(req)) {
        return ESP_OK;
    }
    observore_event_t *snap = s_snap;
    int64_t now = esp_timer_get_time();
    size_t count = observore_track_nearby(snap,
                                          s_snap_cap < NEARBY_MAX
                                              ? s_snap_cap : NEARBY_MAX);

    observore_jbuf_t jb;
    observore_jb_init(&jb, s_body, s_body_cap, 2);
    observore_jb_printf(&jb, "{\"nearby\":[");

    size_t written = 0;
    for (size_t i = 0; i < count; i++) {
        const size_t row = jb.len;
        const observore_event_t *e = &snap[i];
        char macbuf[OBSERVORE_MAC_STR_LEN];
        char last_iso[24];
        observore_clock_iso(e->last_seen_us, last_iso, sizeof(last_iso));

        observore_jb_printf(&jb, "%s{\"mac\":\"%s\",\"vendor\":\"%s\",\"name\":\"",
                            i ? "," : "", observore_mac_str(e->mac, macbuf),
                            e->vendor ? e->vendor : "");
        /* The name is chosen by whoever owns the radio, so it is escaped on
         * the way out exactly like every other remote-controlled string. */
        observore_jb_escape(&jb, e->detail);
        observore_jb_printf(&jb,
            "\",\"random\":%s,\"source\":\"%s\",\"fingerprint\":\"%08" PRIx32 "\","
            "\"rssi\":%d,\"hits\":%" PRIu32 ",\"last_seen_s\":%" PRId64
            ",\"last_seen\":\"%s\"}",
            e->addr_random ? "true" : "false", observore_source_name(e->src),
            e->fingerprint, e->rssi, e->hits,
            (now - e->last_seen_us) / 1000000, last_iso);

        if (!observore_jb_finish_row(&jb, row)) {
            ESP_LOGW(TAG, "nearby list truncated at %zu of %zu", written, count);
            break;
        }
        written++;
    }
    observore_jb_close(&jb, "]}");
    return send_json(req, s_body);
}

/* Mark everything currently in range as known, then start watching for what
 * changes from here.  Both classified and unclassified devices are muted: at
 * home your own doorbell camera is exactly the thing you want silenced, and
 * the action is fully reversible from the same panel. */
static esp_err_t baseline_handler(httpd_req_t *req)
{
    /* The snapshot only: this one answers from a stack buffer, so asking for
     * the JSON body as well would be asking a tight board for memory the
     * reply never touches. */
    if (!scratch_snap(req)) {
        return ESP_OK;
    }
    observore_baseline_t b;
    observore_mute_baseline(s_snap, s_snap_cap, &b);

    char body[256];
    snprintf(body, sizeof(body),
             "{\"ok\":true,\"seen\":%zu,\"added\":%zu,\"already\":%zu,"
             "\"by_name\":%zu,\"by_fingerprint\":%zu,\"by_mac\":%zu,"
             "\"temporary\":%zu,\"no_room\":%zu,\"protected\":%zu,"
             "\"protected_class\":\"%s\",\"rules\":%zu}",
             b.seen, b.added, b.already, b.by_name, b.by_fingerprint, b.by_mac,
             b.temporary, b.no_room, b.protected_muted,
             b.protected_muted ? observore_class_desc(
                 (observore_class_t)b.protected_example)->name : "",
             observore_mute_count());
    ESP_LOGI(TAG, "baseline: %zu seen, %zu muted (%zu by name, %zu by "
                  "fingerprint, %zu by MAC of which %zu temporary), %zu no "
                  "room, %zu of a protected class",
             b.seen, b.added, b.by_name, b.by_fingerprint, b.by_mac,
             b.temporary, b.no_room, b.protected_muted);
    return send_json(req, body);
}

static esp_err_t notify_get_handler(httpd_req_t *req)
{
    char url[OBSERVORE_NOTIFY_URL_LEN] = {0};
    bool set = observore_notify_url(url, sizeof(url));
    char escaped[OBSERVORE_NOTIFY_URL_LEN * 2];
    observore_json_escape(url, escaped, sizeof(escaped));
    char err[144];
    observore_json_escape(observore_notify_last_error(), err, sizeof(err));

    char body[OBSERVORE_NOTIFY_URL_LEN * 2 + sizeof(err) + 256];
    /* The token is absent by design, exactly like the Wi-Fi password. */
    snprintf(body, sizeof(body),
             "{\"configured\":%s,\"url\":\"%s\",\"provider\":\"%s\","
             "\"needs_user\":%s,\"has_user\":%s,\"url_hint\":\"%s\","
             "\"retry_in_s\":%" PRIu32 ","
             "\"sent\":%" PRIu32 ","
             "\"failed\":%" PRIu32 ",\"dropped\":%" PRIu32 ",\"queued\":%zu,"
             "\"can_send\":%s,\"error\":\"%s\"}",
             set ? "true" : "false", escaped,
             observore_provider_name(observore_notify_provider()),
             observore_provider_needs_user(observore_notify_provider())
                 ? "true" : "false",
             observore_notify_has_user() ? "true" : "false",
             observore_provider_url_hint(observore_notify_provider()),
             observore_notify_retry_in_s(),
             observore_notify_sent(),
             observore_notify_failed(), observore_notify_dropped(),
             observore_notify_pending(),
             observore_wifi_mode() == OBSERVORE_MODE_UPLINK ? "true" : "false", err);
    return send_json(req, body);
}

static esp_err_t notify_set_handler(httpd_req_t *req)
{
    char value[16];
    if (query_param(req, "clear", value, sizeof(value))) {
        observore_notify_clear();
        return ok(req);
    }
    if (query_param(req, "test", value, sizeof(value))) {
        if (observore_wifi_mode() != OBSERVORE_MODE_UPLINK) {
            return fail(req, "a test needs the uplink -- the SoftAP has no "
                             "route to your server");
        }
        esp_err_t err = observore_notify_test();
        if (err == ESP_ERR_INVALID_STATE) {
            return fail(req, "no server configured");
        }
        if (err != ESP_OK) {
            return fail(req, observore_notify_last_error());
        }
        return ok(req);
    }

    char url[OBSERVORE_NOTIFY_URL_LEN] = {0};
    char token[OBSERVORE_NOTIFY_TOKEN_LEN] = {0};
    char user[OBSERVORE_NOTIFY_USER_LEN] = {0};
    char provname[16] = {0};

    observore_provider_t provider = OBSERVORE_PROVIDER_GOTIFY;
    if (query_param(req, "provider", provname, sizeof(provname))) {
        if (!observore_provider_from_name(provname, &provider)) {
            return fail(req, "unknown provider -- expected gotify, ntfy, "
                             "pushover, webhook or telegram");
        }
    } else {
        provider = observore_notify_provider();
    }
    query_param(req, "url", url, sizeof(url));
    query_param(req, "token", token, sizeof(token));
    query_param(req, "user", user, sizeof(user));

    /* Decided before the buffers are wiped, because they are wiped before the
     * error is reported and the old check ran on the empty buffer -- so it
     * could never be true and the message it guarded was never shown. */
    bool same_provider = (provider == observore_notify_provider());
    bool blank_token   = !*token;
    bool blank_user    = !*user;

    esp_err_t err = observore_notify_set(provider, url, token, user);
    memset(token, 0, sizeof(token));
    memset(user, 0, sizeof(user));
    if (err == ESP_ERR_INVALID_ARG) {
        if (observore_provider_needs_user(provider) && blank_user) {
            return fail(req, "this provider needs a second credential -- a "
                             "user key or chat id -- as well as a token");
        }
        return fail(req, "a url is required, starting with http:// or https://");
    }
    if (err == ESP_ERR_INVALID_SIZE) {
        return fail(req, "url or token is too long");
    }
    if (err == ESP_ERR_NOT_SUPPORTED) {
        return fail(req, "this build has no notifier");
    }
    if (err != ESP_OK) {
        return fail(req, "could not store the notifier settings");
    }
    /* Provider only. The URL can be the credential -- a webhook usually is --
     * and this line ends up in bug reports. */
    ESP_LOGI(TAG, "notifier set to %s", observore_provider_name(provider));

    /* Tell the page what happened to the credentials, so it can say "token
     * kept" or "token cleared" instead of leaving the user to find out at the
     * next send. */
    char body[96];
    snprintf(body, sizeof(body),
             "{\"ok\":true,\"kept_token\":%s,\"kept_user\":%s}",
             (same_provider && blank_token) ? "true" : "false",
             (same_provider && blank_user)  ? "true" : "false");
    return send_json(req, body);
}

/* Every recorded drop, oldest first. Small enough to build in one buffer:
 * eight events at under sixty characters each. */
static esp_err_t heap_handler(httpd_req_t *req)
{
    observore_heap_event_t ev[OBSERVORE_HEAPWATCH_EVENTS];
    size_t n = observore_heapwatch_events(ev, OBSERVORE_HEAPWATCH_EVENTS);

    char body[640];
    observore_jbuf_t jb;
    observore_jb_init(&jb, body, sizeof(body), 2);
    observore_jb_printf(&jb, "{\"events\":[");
    for (size_t i = 0; i < n; i++) {
        observore_jb_printf(&jb,
            "%s{\"at_s\":%lld,\"min\":%" PRIu32 ",\"largest\":%" PRIu32
            ",\"queued\":%" PRIu32 ",\"mode\":\"%s\"}",
            i ? "," : "", (long long)(ev[i].at_us / 1000000),
            ev[i].free_min, ev[i].largest, ev[i].queued, ev[i].mode);
    }
    observore_jb_close(&jb, "]}");
    return send_json(req, body);
}

/* Node ids as a JSON array body: each as four hex digits in quotes, in the
 * order given. The ids are the sender's own, formatted here, so nothing a
 * stranger wrote reaches the page as anything but hex. */
static void jb_node_ids(observore_jbuf_t *jb, const uint16_t *ids, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        observore_jb_printf(jb, "%s\"%04X\"", i ? "," : "", (unsigned)ids[i]);
    }
}

static esp_err_t census_handler(httpd_req_t *req)
{
    if (!scratch_body(req)) {
        return ESP_OK;
    }
    /* What the census knows, so that it can be judged before it is trusted.
     *
     * The address count is the number this exists to show. An identity seen
     * under many addresses is ambiguous -- one device rotating, or several
     * identical ones sharing an advert shape -- and nothing here can tell
     * those apart. How often that happens is what decides whether suppression
     * keyed on a fingerprint is viable at all, and it is invisible without
     * this. */
    int day = observore_clock_day();

    /* Static, not on the stack: esp_http_server serves one request at a time,
     * so nothing else is in it, and the struct is about three hundred bytes of
     * a stack that is already carrying the JSON builder. It is the one the
     * history listing uses too (s_cx_status).
     *
     * Without the exchange the answer never changes, so it is a constant that
     * lives in flash: a build that cannot use the exchange does not pay three
     * hundred bytes of RAM to say so. It is what observore_espnow_status()
     * reports in that build. */
    const int64_t now_us = esp_timer_get_time();
#if CONFIG_OBSERVORE_MESH_CENSUS
    observore_espnow_status(now_us, &s_cx_status);
    const observore_espnow_status_t *cx = &s_cx_status;
#else
    static const observore_espnow_status_t cx_none = {.blocked = "", .next_s = -1};
    const observore_espnow_status_t *cx = &cx_none;
#endif

    char *body = s_body;
    observore_jbuf_t jb;
    observore_jb_init(&jb, body, s_body_cap, 2);
    observore_jb_printf(&jb,
        "{\"day\":%d,\"min_days\":%d,\"window\":%d,\"addr_limit\":%d"
        ",\"max\":%d,\"full\":%s",
        day, OBSERVORE_CENSUS_MIN_DAYS, OBSERVORE_CENSUS_WINDOW,
        OBSERVORE_CENSUS_ADDRS, OBSERVORE_CENSUS_MAX,
        observore_census_full() ? "true" : "false");

    /* The exchange comes before the members, not after: on a board with only a
     * few kilobytes of body the member list is what gets cut, and the panel
     * that says whether a window is coming and what the last one did must not
     * be. Only whether a secret is set is reported -- never the secret, the key
     * derived from it or the check on the peer table. */
    static const char *const FORGOT[] = {"", "owner", "secret", "no secret"};
    const char *mode_name =
#if CONFIG_OBSERVORE_MESH_CENSUS
        observore_cx_mode_name(cx->mode);
#else
        "off";
#endif
    observore_jb_printf(&jb,
        ",\"exchange\":{\"available\":%s,\"mode\":\"%s\",\"at\":\"%02u:%02u\""
        ",\"channel\":%u,\"secret\":%s,\"next_s\":%ld,\"blocked\":\"%s\""
        ",\"clock\":\"%s\",\"tz\":\"",
        cx->available ? "true" : "false", mode_name,
        (unsigned)(cx->at_min / 60), (unsigned)(cx->at_min % 60), (unsigned)cx->channel,
        cx->secret ? "true" : "false", cx->next_s, cx->blocked,
        observore_clock_source_name(observore_clock_source()));
    observore_jb_escape(&jb, observore_tz_get());
    observore_jb_printf(&jb,
        "\",\"peer_entries\":%u,\"peer_max\":%u,\"forgot\":\"%s\""
        ",\"low_mem\":%u,\"min_heap\":%u,\"last\":",
        cx->peer_entries, cx->peer_max, FORGOT[cx->forgot < 4 ? cx->forgot : 0],
        (unsigned)cx->low_mem, (unsigned)OBSERVORE_ESPNOW_MIN_HEAP);
    if (!cx->have_last) {
        observore_jb_printf(&jb, "null");
    } else {
        int64_t ago = (now_us - cx->last_closed_us) / 1000000;
        observore_jb_printf(&jb,
            "{\"share\":%s,\"interrupted\":%s,\"secs\":%u,\"ago_s\":%lld"
            ",\"left\":\"%s\",\"sent\":%u,\"rounds\":%u,\"friends\":[",
            cx->last_share ? "true" : "false", cx->last_interrupted ? "true" : "false",
            (unsigned)cx->last_secs, (long long)(ago < 0 ? 0 : ago),
            observore_mode_name((observore_mode_t)cx->last_left), (unsigned)cx->last_sent, (unsigned)cx->last_rounds);
        jb_node_ids(&jb, cx->last_friend, cx->last_friends);
        observore_jb_printf(&jb,
            "],\"merged\":%u,\"bad_tag\":%u,\"day_skew\":%u,\"malformed\":%u"
            ",\"foreign\":%u,\"version\":%u,\"self_id\":%u,\"text\":\"",
            (unsigned)cx->last_merged, (unsigned)cx->last_bad_tag, (unsigned)cx->last_day_skew,
            (unsigned)cx->last_malformed, (unsigned)cx->last_foreign,
            (unsigned)cx->last_version, (unsigned)cx->last_self_id);
        observore_jb_escape(&jb, cx->last_text);
        observore_jb_printf(&jb, "\"}");
    }
    observore_jb_printf(&jb, "},\"members\":[");

    /* Each row is a copy taken under the census lock, and the lock is never
     * held while the body is sent, so a table that grows mid-listing yields
     * rows that are each consistent with themselves. */
    observore_census_row_t r;
    for (size_t i = 0; observore_census_row(i, day, &r); i++) {
        const size_t row = jb.len;
        observore_jb_printf(&jb,
            "%s{\"id\":\"%08lx\",\"days\":%d,\"household\":%s"
            ",\"addresses\":%d,\"more\":%s,\"last_day\":%u"
            ",\"here\":%s,\"local_days\":%d,\"via_mesh\":%s,\"from\":[",
            i ? "," : "", (unsigned long)r.id, r.days,
            r.household ? "true" : "false",
            r.addrs, r.more ? "true" : "false", (unsigned)r.last_day,
            r.here ? "true" : "false", r.local_days, r.via_mesh ? "true" : "false");
        jb_node_ids(&jb, r.from, r.from_n < OBSERVORE_CENSUS_FROM ? r.from_n
                                                                  : OBSERVORE_CENSUS_FROM);
        observore_jb_printf(&jb, "]}");
        if (!observore_jb_finish_row(&jb, row)) {
            break;
        }
    }
    observore_jb_close(&jb, "]}");
    return send_json(req, body);
}

/* Change the census exchange, or act on it. One route with an action parameter
 * rather than three: the server's handler table is sized from the routes, and
 * every route is one more to audit behind the same authentication dispatcher.
 *
 * Nothing here switches the radio. "now" only raises a flag that the main loop
 * takes within about a second, and the settings are read by the same loop; a
 * handler that moved the radio between modes would block the HTTP task and
 * would do it from outside main.c, which is the one place that knows what is
 * safe. */
static esp_err_t census_set_handler(httpd_req_t *req)
{
    char value[16], mode[16], at[8], channel[8];
    const esp_err_t action_result = read_param(req, "action", value, sizeof(value));
    const esp_err_t mode_result = read_param(req, "mode", mode, sizeof(mode));
    const esp_err_t at_result = read_param(req, "at", at, sizeof(at));
    const esp_err_t channel_result = read_param(req, "channel", channel, sizeof(channel));
    if (action_result == ESP_ERR_HTTPD_RESULT_TRUNC ||
        mode_result == ESP_ERR_HTTPD_RESULT_TRUNC ||
        at_result == ESP_ERR_HTTPD_RESULT_TRUNC ||
        channel_result == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return fail(req, "value too long");
    }
    if (action_result == ESP_OK) {
        const char *why;
        if (strcmp(value, "now") == 0) {
            why = observore_espnow_request_now(esp_timer_get_time());
        } else if (strcmp(value, "forget") == 0) {
            why = observore_espnow_forget();
        } else {
            return fail(req, "action is now or forget");
        }
        return why ? fail(req, why) : ok(req);
    }

    const bool have_mode = mode_result == ESP_OK;
    const bool have_at = at_result == ESP_OK;
    const bool have_channel = channel_result == ESP_OK;
    if (!have_mode && !have_at && !have_channel) {
        return fail(req, "nothing to change: mode, at or channel");
    }
    const char *why = observore_espnow_configure(have_mode ? mode : NULL,
                                                 have_at ? at : NULL,
                                                 have_channel ? channel : NULL);
    return why ? fail(req, why) : ok(req);
}

/* The time, from the browser asking.
 *
 * Most of these boards have no RTC chip, and the places this device is worth
 * carrying are routinely places where no NTP server is reachable -- a camera
 * VLAN with no route out, a field with no uplink at all. Those boards cold
 * boot into 1970 and stay there, which means findings with no date on them
 * and a census that cannot count a single day.
 *
 * The browser on the other end of this request knows the time to the
 * millisecond. It is a worse clock than SNTP and a far better one than none,
 * so it is accepted and recorded as what it is: set by a person. A later SNTP
 * reply replaces it without being asked.
 *
 * Behind the console password like everything else here. That is not about
 * the time being secret -- it is that a clock is now load-bearing for what
 * the census suppresses, and an unauthenticated endpoint that moves the date
 * is an unauthenticated endpoint that decides what the device stops
 * reporting. */
static esp_err_t time_handler(httpd_req_t *req)
{
    char value[24];
    if (!query_param(req, "epoch", value, sizeof(value))) {
        return fail(req, "epoch is required");
    }
    /* Seconds, parsed as 64-bit: time_t is 64-bit here and a 32-bit parse
     * would turn a date past 2038 into one in the past, which is the exact
     * class of mistake the sane window exists to catch. */
    char *end = NULL;
    long long epoch = strtoll(value, &end, 10);
    if (end == value || (end && *end)) {
        return fail(req, "epoch must be a whole number of seconds");
    }
    /* Which refusal it was, because they are different things to tell a
     * person: a time outside the window is theirs to correct, and a clock
     * already set from somewhere better is not a problem at all. The first
     * version of this said both at once and could not say which, which the
     * bench promptly demonstrated. */
    switch (observore_clock_set((time_t)epoch, OBSERVORE_CLOCK_PERSON)) {
    case OBSERVORE_CLOCK_OUT_OF_RANGE:
        return fail(req, "that time is outside the window a running device "
                         "can be in");
    case OBSERVORE_CLOCK_WORSE:
        return fail(req, "the clock is already set from a better source");
    case OBSERVORE_CLOCK_TAKE:
        break;
    }
    return ok(req);
}

/* The household mesh key.
 *
 * Write-only, like the notifier tokens: it goes in and is never served back.
 * The status reports only whether one is set, because a key served over the
 * LAN is a key on the LAN, and until #11 that LAN is plain HTTP -- which is
 * also why the help text asks for a key the owner already has rather than
 * offering to generate one here.
 *
 * An empty key clears it, which is the revocation story for a shared secret:
 * change it on the nodes you still trust. */
static esp_err_t mesh_handler(httpd_req_t *req)
{
    char value[OBSERVORE_MESHKEY_HEX + 2];
    if (!query_param(req, "key", value, sizeof(value))) {
        return fail(req, "key is required (64 hex characters, or empty to clear)");
    }
    if (!observore_meshkey_set(value)) {
        /* The length is named because that is the mistake people make, and
         * the alternative message -- "invalid key" -- sends somebody looking
         * for a typo in something that is simply the wrong size. */
        return fail(req, "a mesh key is exactly 64 hex characters");
    }
    /* A changed or cleared secret empties what friends reported now, rather
     * than at the next window, so the console's next read already says why. */
    observore_espnow_secret_changed();
    return ok(req);
}

/* The stored crash report, and the only way to be rid of it.
 *
 * Kept rather than erased on read: a dump is worth more than its summary --
 * espcoredump.py turns it into a backtrace with line numbers -- and a report
 * that vanished when somebody glanced at the console would be the worst of
 * both. */
static esp_err_t crash_handler(httpd_req_t *req)
{
    char value[8];
    if (query_param(req, "clear", value, sizeof(value))) {
        if (!observore_crashlog_clear()) {
            return fail(req, "there was nothing stored, or it could not be erased");
        }
        return ok(req);
    }
    return fail(req, "clear=1 is the only thing this does; the summary is in "
                     "/api/status");
}

static esp_err_t monitors_get_handler(httpd_req_t *req)
{
    char body[768];
    observore_jbuf_t jb;
    observore_jb_init(&jb, body, sizeof(body), 2);
    observore_jb_printf(&jb, "{\"off\":%d,\"monitors\":[",
                        observore_monitors_off_count());
    bool first = true;
    for (int c = 1; c < OBSERVORE_CLASS_MAX; c++) {
        if (!observore_monitors_can_toggle((observore_class_t)c)) {
            continue;
        }
        observore_jb_printf(&jb, "%s{\"class\":\"%s\",\"on\":%s,\"protected\":%s}",
            first ? "" : ",", observore_class_name(c),
            observore_monitors_enabled((observore_class_t)c) ? "true" : "false",
            observore_mute_class_needs_address_rule((observore_class_t)c)
                ? "true" : "false");
        first = false;
    }
    observore_jb_close(&jb, "]}");
    return send_json(req, body);
}

/* Switching a monitor off is a deliberate human act and this is the only way
 * to do it. Nothing automatic -- not a baseline, not the census -- has a path
 * to observore_monitors_set(), and that is the rule being kept by keeping it
 * that way. */
static esp_err_t monitors_set_handler(httpd_req_t *req)
{
    char q[96], name[32], onv[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "class", name, sizeof(name)) != ESP_OK ||
        httpd_query_key_value(q, "on", onv, sizeof(onv)) != ESP_OK) {
        return fail(req, "need class= and on=");
    }
    bool on = (onv[0] == '1' || onv[0] == 't' || onv[0] == 'y');

    for (int c = 1; c < OBSERVORE_CLASS_MAX; c++) {
        if (strcmp(name, observore_class_name(c)) != 0) {
            continue;
        }
        if (!observore_monitors_set((observore_class_t)c, on)) {
            return fail(req, "that monitor cannot be switched");
        }
        /* Said in the log as well as answered, because switching a monitor
         * off is the kind of change somebody should be able to find later
         * without having thought to look at the time. */
        ESP_LOGW(TAG, "monitor %s switched %s by the console",
                 observore_class_name(c), on ? "on" : "off");
        return send_json(req, "{\"ok\":true}");
    }
    return fail(req, "no such monitor");
}

static esp_err_t update_handler(httpd_req_t *req)
{
    esp_err_t err = observore_update_install();
    if (err != ESP_OK) {
        /* The reason is the useful part -- "nothing newer", "this build does
         * not name its board" and "already running" are different problems. */
        return fail(req, observore_update_error()[0]
                         ? observore_update_error()
                         : esp_err_to_name(err));
    }
    return ok(req);
}

/* Ask for a version check now. The check runs from the main loop on the
 * uplink, so this only queues it; the page watches `checking` and `checked_s`
 * in the status for the answer. Cheap enough not to rate-limit: one small
 * document over a connection the device is already holding open. */
/* The backlight, for a board with a panel and no touch to reach. Refused
 * rather than ignored where there is no panel, so a console that offers the
 * control is a console whose device has one. */
static esp_err_t bright_handler(httpd_req_t *req)
{
    char value[8];
    if (!query_param(req, "step", value, sizeof(value))) {
        return fail(req, "step is required");
    }
    if (observore_display_brightness() < 0) {
        return fail(req, "this build has no screen");
    }
    int step = atoi(value);
    int top = observore_display_has_light_sensor() ? OBSERVORE_BRIGHT_AUTO
                                                   : OBSERVORE_BRIGHT_STEPS - 1;
    if (step < 0 || step > top) {
        return fail(req, "step is out of range");
    }
    observore_display_set_brightness(step);
    return ok(req);
}

/* Sound on or off, and whether this board can make any.
 *
 * A POST rather than a build option because the answer changes with where the
 * device is standing: the same unit wants to be silent in a cafe and audible
 * two rooms away at home. It persists, and it starts off. */
static esp_err_t audio_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        char body[128];
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"sounding\":%s,\"volume\":%d}",
                 observore_audio_enabled() ? "true" : "false",
                 observore_audio_volume());
        return send_json(req, body);
    }

    char value[8];
    if (!query_param(req, "on", value, sizeof(value))) {
        return fail(req, "on is required (1 or 0)");
    }
    bool want = value[0] == '1' || value[0] == 't' || value[0] == 'y';
    /* Volume is optional and clamped by the driver; -1 leaves it alone. */
    int volume = -1;
    char vol[8];
    if (query_param(req, "vol", vol, sizeof(vol))) {
        volume = atoi(vol);
        if (volume < 1 || volume > 100) {
            return fail(req, "vol is 1 to 100");
        }
    }
    observore_audio_set(want, volume);
    /* Reports what actually happened rather than what was asked: a board
     * with no speaker accepts the setting and still cannot sound, and a
     * caller that is told "ok" either way has learned nothing. */
    if (want && !observore_audio_enabled()) {
        return fail(req, "this board has no speaker");
    }
    return ok(req);
}

/* The microphone: on or off, and what it has heard.
 *
 * A GET as well as a POST, unlike the speaker, because "is this thing
 * listening" is a question the owner of a counter-surveillance device is
 * entitled to ask it directly rather than infer from a build. */
static esp_err_t mic_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        static char body[1600];
        int  hz = 0;
        int64_t ago = 0;
        bool seen = observore_mic_last(&hz, &ago);
        int n = snprintf(body, sizeof(body),
                 "{\"ok\":true,\"listening\":%s,\"episodes\":%u,"
                 "\"last_hz\":%d,\"last_seconds_ago\":%lld,"
                 "\"band_hz\":[%d,%d],\"ratio\":%.0f,\"bands\":[",
                 observore_mic_enabled() ? "true" : "false",
                 (unsigned)observore_mic_count(), seen ? hz : 0,
                 seen ? (long long)ago : -1,
                 OBSERVORE_US_BASE_HZ,
                 OBSERVORE_US_BASE_HZ +
                     (OBSERVORE_US_BINS - 1) * OBSERVORE_US_STEP_HZ,
                 (double)OBSERVORE_US_RATIO);

        /* The live levels, because "it detected nothing" has several very
         * different causes and they are indistinguishable without them: a
         * microphone that is not wired reads all zeros, a quiet room reads
         * a sensible floor with nothing above it, and a source too faint to
         * matter reads a raised bin that never clears the ratio. */
        float power[OBSERVORE_US_BINS], floor_[OBSERVORE_US_BINS];
        int bins = observore_mic_bands(power, floor_, OBSERVORE_US_BINS);
        for (int b = 0; b < bins && n > 0 && n < (int)sizeof(body) - 64; b++) {
            n += snprintf(body + n, sizeof(body) - n,
                          "%s{\"hz\":%d,\"power\":%.3e,\"floor\":%.3e}",
                          b ? "," : "",
                          OBSERVORE_US_BASE_HZ + b * OBSERVORE_US_STEP_HZ,
                          (double)power[b], (double)floor_[b]);
        }
        if (n > 0 && n < (int)sizeof(body) - 3) {
            snprintf(body + n, sizeof(body) - n, "]}");
        }
        return send_json(req, body);
    }

    char value[8];

    /* The self-test, which is why this is a POST with two different jobs:
     * "prove the detector" belongs next to "turn the detector on", and a
     * separate route for it would be a separate thing to find. */
    if (query_param(req, "selftest", value, sizeof(value))) {
        int heard = observore_mic_selftest();
        char body[160];
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"heard\":%d,\"note\":\"tones emitted by "
                 "this board's own speaker and heard back on its microphone; "
                 "see the log for the per-band levels\"}", heard);
        return send_json(req, body);
    }

    if (!query_param(req, "on", value, sizeof(value))) {
        return fail(req, "on is required (1 or 0), or selftest=1");
    }
    bool want = value[0] == '1' || value[0] == 't' || value[0] == 'y';
    observore_mic_set_enabled(want);
    if (want && !observore_mic_enabled()) {
        return fail(req, "this board has no microphone");
    }
    return ok(req);
}

static esp_err_t update_check_handler(httpd_req_t *req)
{
    observore_update_check_now();
    return ok(req);
}

static esp_err_t unauthorized(httpd_req_t *req)
{
    httpd_resp_set_status(req, "401 Unauthorized");
    return send_json(req, "{\"ok\":false,\"error\":\"authentication required\"}");
}

#if CONFIG_OBSERVORE_HA_MQTT
static esp_err_t mqtt_handler(httpd_req_t *req)
{
    char body[768];
    if (!req->content_len || req->content_len >= sizeof(body)) return fail(req, "invalid length");
    size_t used = 0;
    while (used < req->content_len) {
        int n = httpd_req_recv(req, body + used, req->content_len - used);
        if (n <= 0) return ESP_FAIL;
        used += n;
    }
    body[used] = 0;
    bool saved = strlen(body) == used && observore_mqtt_save(body);
    memset(body, 0, sizeof(body));
    return saved ? ok(req) : fail(req, "invalid MQTT settings or storage error");
}
#endif

static esp_err_t login_handler(httpd_req_t *req)
{
    char password[OBSERVORE_PASSWORD_LEN] = {0};
    if (!query_param(req, "password", password, sizeof(password))) {
        return fail(req, "password is required");
    }
    esp_err_t err = observore_auth_login(req, password);
    memset(password, 0, sizeof(password));
    if (err != ESP_OK) {
        /* Deliberately says nothing about which part was wrong. */
        httpd_resp_set_status(req, "401 Unauthorized");
        return send_json(req, "{\"ok\":false,\"error\":\"wrong password\"}");
    }
    return ok(req);
}

static esp_err_t logout_handler(httpd_req_t *req)
{
    observore_auth_logout(req);
    return ok(req);
}

/* Reports whether a login is needed, so the console can show the form instead
 * of guessing from a failed fetch. Open by design: it reveals nothing. */
static esp_err_t authstate_handler(httpd_req_t *req)
{
    char body[96];
    snprintf(body, sizeof(body), "{\"required\":%s,\"authenticated\":%s}",
             observore_auth_enforced() ? "true" : "false",
             observore_auth_ok(req) ? "true" : "false");
    return send_json(req, body);
}

static esp_err_t clear_handler(httpd_req_t *req)
{
    observore_track_clear();
    ESP_LOGI(TAG, "log cleared by console");
    return ok(req);
}

typedef struct {
    const char     *uri;
    httpd_method_t  method;
    esp_err_t     (*fn)(httpd_req_t *);
    bool            open_route;   /* reachable without a session */
} observore_route_t;

static esp_err_t dispatch(httpd_req_t *req)
{
    /* The httpd task's own headroom, reported only when it drops.
     *
     * This runs on that task, so it is the one place that can say what the
     * request handlers and -- on the TLS path -- the handshake behind them
     * actually cost. It exists because the alternative is adding two guesses
     * together: 8,192 for the JSON handlers and whatever a handshake wants.
     * observore_httpscert.c already records what guessing a stack costs.
     *
     * Rate limited by the same trick observore_touch.c uses: only a new low is
     * worth a line, so a busy console does not fill the log. */
    {
        static size_t reported = SIZE_MAX;
        size_t spare = uxTaskGetStackHighWaterMark(NULL);
        if (spare + 256 < reported) {
            reported = spare;
            ESP_LOGI(TAG, "httpd stack headroom: %u bytes (%s)",
                     (unsigned)spare, s_tls ? "tls" : "plain");
        }
    }

    const observore_route_t *r = req->user_ctx;
    if (!r->open_route && !observore_auth_ok(req)) {
        return unauthorized(req);
    }
    /* The scratch is taken by whichever handler needs it -- see
     * scratch_body() -- and not here. It is still taken on a request rather
     * than when the server starts, and released when the window closes: the
     * server is up for every uplink window whether or not anybody is looking,
     * and on a board with no PSRAM its scratch is the largest single block in
     * the heap. Held from the start of the window, it left no contiguous room
     * for the certificate check behind the daily update request: 31 KB free,
     * and a 4,437-byte allocation for an RSA signature failing anyway. A
     * console nobody opens costs nothing, and a console somebody is using is
     * worth more than a version check that can wait for the next window. */
    return r->fn(req);
}

/* The socket settings this project has paid for, in one place, because the
 * plain and the TLS server both need every one of them and a setting that
 * applied to only one of them would be a bug nobody could see.
 *
 * stack_size is deliberately not here: the two paths need different amounts
 * and each states its own. */
static void tune(httpd_config_t *h, size_t n_routes)
{
    h->lru_purge_enable = true;
    /* Close with a reset, not a FIN that waits for a reply.
     *
     * Three overnight runs ended with the internal heap at a few hundred bytes
     * and the console unable to start, and the serial log of the third showed
     * why: a browser tab left open on the console reconnects each uplink
     * window, asks for the history, and stops reading. The send fails with
     * EAGAIN, the handler gives up, the server is stopped when the device
     * leaves the uplink -- and lwIP keeps the unsent 9 KB queued behind a FIN
     * it retransmits for minutes to a client that is not there, then does it
     * again next window. Three windows cost 26 KB for good.
     *
     * A zero linger turns close into a reset: the connection and everything
     * queued on it are freed at once. Nothing is lost that was going to arrive
     * anyway, since the client had stopped reading. */
    h->enable_so_linger = true;
    h->linger_timeout = 0;
    /* And fewer of them, purged sooner. A browser opens about six connections
     * and a backgrounded tab stops reading on all of them; with the default
     * seven allowed and five seconds before a blocked send gives up, six
     * stalled responses sit in lwIP's send buffers at once and the heap is
     * gone before the reset above ever gets its chance. Three sockets is
     * plenty for one person reading a page, LRU purge evicts the oldest the
     * moment a fourth arrives, and a send that cannot make progress in two
     * seconds is to a client that has stopped listening. */
    h->max_open_sockets = 3;
    h->send_wait_timeout = 2;
    h->recv_wait_timeout = 2;
    /* Sized from the table rather than left at the default of 8.  Overflowing
     * it makes httpd_register_uri_handler fail and the route simply not exist,
     * which surfaces as a 405 on a route that is plainly in the source. */
    h->max_uri_handlers = n_routes;
}

/* The TLS task stack, and the heap the server refuses to start below.
 *
 * These two live together because the second is derived from the first. The
 * previous attempt put a flat 32 KB in the certificate module, which refused
 * to serve on the one board class the option exists for -- at 31,255 bytes
 * free, 1,513 short -- because the number was chosen rather than derived.
 *
 * What actually costs internal RAM here is this one task stack. Espressif's
 * note that "one socket uses ~40kB RAM with SSL" is about mbedTLS's session
 * buffers, and this project sets CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC, so on a
 * board with PSRAM those come out of PSRAM. httpd runs a single task for every
 * socket, so the stack is paid once rather than per connection.
 *
 * The handshake and the JSON handlers share that stack sequentially, so it
 * needs the larger of the two and not their sum -- which is the mistake
 * waiting to be made here, and would have cost 6 KB of internal RAM on a board
 * that runs with about 13 KB free while serving.
 *
 * It is the same 8,192 as the plain server, because the measurement said the
 * TLS path does not want more. Run at 12,288 first and asked what it used, the
 * httpd task reported 8,976 bytes still free -- 3,312 used -- with a TLS 1.2
 * ECDHE-ECDSA handshake behind an authenticated /api/history returning 8,992
 * bytes and /api/census returning 5,692. The handlers are cheap on stack
 * because they build their JSON in a PSRAM scratch buffer rather than on it,
 * which is what the comment in dispatch() is about.
 *
 * Not trimmed to the 3,312 measured. 8,192 leaves 59% headroom over it, and
 * what is unmeasured is named rather than assumed away: this was TLS 1.2 with
 * one self-signed P-256 certificate and no client certificate, and a longer
 * chain or a 1.3 handshake has not been put through it. Cutting to the first
 * number that fitted is what observore_touch.c carries a comment about.
 *
 * The floor is the stack plus the same 8 KB again, so the server refuses
 * rather than starting and then running the heap into the ground -- which this
 * project has done before, at 1.4 KB free, when the SoftAP stopped answering
 * ARP. */
#define TLS_STACK      8192
#define TLS_HEAP_FLOOR (TLS_STACK + 8192)

static esp_err_t tz_get_handler(httpd_req_t *req)
{
    /* Both forms, because they answer different questions. The POSIX string is
     * what the device actually keeps time by and what to send back to set it;
     * the offset is what a person recognises, and it is absent for a zone with
     * daylight-saving rules because such a zone has no one offset. */
    const char *tz = observore_tz_get();
    int east = observore_tz_offset_of(tz);
    char body[128];
    if (east == OBSERVORE_TZ_NOT_FIXED) {
        snprintf(body, sizeof(body),
                 "{\"tz\":\"%s\",\"fixed\":false}", tz);
    } else {
        snprintf(body, sizeof(body),
                 "{\"tz\":\"%s\",\"fixed\":true,\"offset_minutes\":%d}",
                 tz, east);
    }
    return send_json(req, body);
}

static esp_err_t tz_set_handler(httpd_req_t *req)
{
    char value[OBSERVORE_TZ_MAX + 2];
    if (!query_param(req, "tz", value, sizeof(value))) {
        return fail(req, "tz is required, as a POSIX TZ string such as "
                         "UTC0, UTC-5 or EST5EDT,M3.2.0,M11.1.0");
    }
    if (!observore_tz_set(value)) {
        /* The sign is named because it is the mistake everybody makes once: a
         * POSIX string counts how far the zone is behind UTC, so five hours
         * east of UTC is written with a minus. */
        return fail(req, "not a POSIX TZ string. It counts hours WEST of "
                         "UTC: five hours east is UTC-5");
    }
    return ok(req);
}

/* The warnings themselves, not just how many.
 *
 * observore_peer_recent() existed, was host-tested, and had no caller in the
 * firmware: a node could say "three neighbours are warning" and nothing could
 * say what about, from where, or how long ago. Counting is not reporting, and
 * a positioned warning is worth nothing if the position cannot be read back.
 *
 * This list is also where an owner reads what each warning added to the score
 * and why it added no more (counts, points, seen_here, voices, why). The
 * shares are computed over the very snapshot the list shows, so share i
 * describes warning i, and the totals at the end are the score's own peer
 * points for that snapshot. Each warning also says where its sender is from
 * this node, through the same reading every surface uses.
 */
static esp_err_t peers_handler(httpd_req_t *req)
{
    observore_peer_warning_t w[OBSERVORE_PEER_MAX];
    observore_peer_weight_t pw;
    uint32_t mask = 0;
    uint16_t base = 0;
    int64_t now = esp_timer_get_time();
    size_t n = observore_peer_recent(w, OBSERVORE_PEER_MAX, now);

    observore_track_local(&mask, &base);
    observore_peer_weigh(w, n, mask, observore_monitors_off_mask(), base, now,
                         &pw);

    /* This node's own position, read once so every row of one response is
     * measured from the same point. */
    int32_t own_lat = 0, own_lon = 0;
    bool have_own = observore_nodepos_get(&own_lat, &own_lon);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"warnings\":[");
    for (size_t i = 0; i < n; i++) {
        char item[256];
        char extra[112];
        char pos[64] = "";
        if (w[i].have_pos) {
            snprintf(pos, sizeof(pos), ",\"lat_e7\":%ld,\"lon_e7\":%ld",
                     (long)w[i].lat_e7, (long)w[i].lon_e7);
        }
        snprintf(item, sizeof(item),
                 "%s{\"node\":%u,\"class\":\"%s\",\"seq\":%u"
                 ",\"age_s\":%u,\"heard_s\":%lld,\"trusted\":%s"
                 ",\"positioned\":%s%s",
                 i ? "," : "", (unsigned)w[i].node,
                 observore_class_desc((observore_class_t)w[i].cls)->name,
                 (unsigned)w[i].seq, (unsigned)w[i].age_s,
                 (long long)((now - w[i].heard_us) / 1000000),
                 w[i].trusted ? "true" : "false",
                 w[i].have_pos ? "true" : "false", pos);
        httpd_resp_sendstr_chunk(req, item);

        /* Where this warning's sender is, from the warning itself and not
         * from its share: this list shows every warning one by one, stale,
         * folded and zero-point ones included, and a stranger's individual
         * claim stays visible here (worded as a claim). These stay on the
         * stack on purpose: the one 8,192-byte httpd task serves every
         * request and exists only while the console is up, whereas a static
         * would be BSS that every board pays for its whole uptime. The
         * reading is built from fixed words and digits, so it needs no
         * escaping. loc holds the worst case of 120 bytes. */
        observore_peer_reading_t r;
        char where[OBSERVORE_PEER_WHERE_LEN];
        char dist[48] = "";
        char dir[16] = "";
        char loc[128];
        observore_peer_locate(have_own, own_lat, own_lon, w[i].have_pos,
                              w[i].lat_e7, w[i].lon_e7, &r);
        observore_peer_reading_text(&r, w[i].trusted, false, where,
                                    sizeof(where));
        if (r.kind == OBSERVORE_PEER_READ_NEARBY ||
            r.kind == OBSERVORE_PEER_READ_BEARING) {
            snprintf(dist, sizeof(dist), ",\"dist_m\":%lu,\"far\":%s",
                     (unsigned long)r.dist_m, r.far ? "true" : "false");
        }
        if (r.kind == OBSERVORE_PEER_READ_BEARING) {
            snprintf(dir, sizeof(dir), ",\"dir\":\"%s\"",
                     observore_peer_sector_name(r.sector));
        }
        snprintf(loc, sizeof(loc), ",\"where\":\"%s\"%s%s", where, dist, dir);
        httpd_resp_sendstr_chunk(req, loc);

        snprintf(extra, sizeof(extra),
                 ",\"counts\":%s,\"points\":%u,\"seen_here\":%s"
                 ",\"voices\":%u,\"why\":\"%s\"}",
                 pw.share[i].points > 0 ? "true" : "false",
                 (unsigned)pw.share[i].points,
                 pw.share[i].seen_here ? "true" : "false",
                 (unsigned)pw.share[i].voices,
                 observore_peer_why_name(
                     (observore_peer_why_t)pw.share[i].why));
        httpd_resp_sendstr_chunk(req, extra);
    }
    {
        char tail[96];
        snprintf(tail, sizeof(tail),
                 "],\"points\":%u,\"trusted_points\":%u,\"stranger_points\":%u}",
                 (unsigned)pw.total, (unsigned)pw.trusted,
                 (unsigned)pw.stranger);
        httpd_resp_sendstr_chunk(req, tail);
    }
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t nodepos_get_handler(httpd_req_t *req)
{
    int32_t lat = 0, lon = 0;
    char body[96];
    if (observore_nodepos_get(&lat, &lon)) {
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"set\":true,\"lat_e7\":%ld,\"lon_e7\":%ld}",
                 (long)lat, (long)lon);
    } else {
        snprintf(body, sizeof(body), "{\"ok\":true,\"set\":false}");
    }
    return send_json(req, body);
}

static esp_err_t nodepos_set_handler(httpd_req_t *req)
{
    char clear[8] = {0};
    if (query_param(req, "clear", clear, sizeof(clear))) {
        observore_nodepos_clear();
        return ok(req);
    }

    char lat_s[20] = {0}, lon_s[20] = {0};
    if (!query_param(req, "lat_e7", lat_s, sizeof(lat_s)) ||
        !query_param(req, "lon_e7", lon_s, sizeof(lon_s))) {
        /* The unit is named because degrees and degrees-times-ten-million
         * look alike in a URL and one of them is wrong by seven orders of
         * magnitude. 51.5074 is 515074000. */
        return fail(req, "lat_e7 and lon_e7 are required, in degrees times "
                         "ten million -- 51.5074 is 515074000. Or clear=1");
    }
    if (!observore_nodepos_set(strtol(lat_s, NULL, 10),
                               strtol(lon_s, NULL, 10))) {
        return fail(req, "not a usable position. Latitude within +-90 and "
                         "longitude within +-180 degrees, times ten million, "
                         "and not exactly 0,0");
    }
    return ok(req);
}

esp_err_t observore_web_start(void)
{
    if (s_server) {
        return ESP_OK;
    }

    /* The flag lives in the table and one dispatcher enforces it, so a route
     * added later cannot quietly forget to check. Only the page itself and the
     * two login endpoints are open -- the page carries no data, and the rest
     * is the detection log and the device's own configuration. */
    static observore_route_t routes[] = {
        {"/",              HTTP_GET,  index_handler,      true },
        {"/api/auth",      HTTP_GET,  authstate_handler,  true },
        {"/api/login",     HTTP_POST, login_handler,      true },
        {"/api/logout",    HTTP_POST, logout_handler,     true },
        {"/api/status",    HTTP_GET,  status_handler,     false},
        {"/api/devices",   HTTP_GET,  devices_handler,    false},
        {"/api/nearby",    HTTP_GET,  nearby_handler,     false},
        {"/api/history",   HTTP_GET,  history_handler,    false},
        {"/api/history",   HTTP_POST, history_clear_handler, false},
        {"/api/clear",     HTTP_POST, clear_handler,      false},
        {"/api/mutes",     HTTP_GET,  mutes_handler,      false},
        {"/api/mute",      HTTP_POST, mute_handler,       false},
        {"/api/unmute",    HTTP_POST, unmute_handler,     false},
        {"/api/baseline",  HTTP_POST, baseline_handler,   false},
        {"/api/update",    HTTP_POST, update_handler,     false},
        {"/api/update/check", HTTP_POST, update_check_handler, false},
        {"/api/bright",    HTTP_POST, bright_handler,     false},
        {"/api/audio",     HTTP_POST, audio_handler,      false},
        {"/api/audio",     HTTP_GET,  audio_handler,      false},
        {"/api/mic",       HTTP_POST, mic_handler,        false},
        {"/api/mic",       HTTP_GET,  mic_handler,        false},
        {"/api/heap",      HTTP_GET,  heap_handler,       false},
        {"/api/census",    HTTP_GET,  census_handler,     false},
        {"/api/census",    HTTP_POST, census_set_handler, false},
        {"/api/time",      HTTP_POST, time_handler,       false},
        {"/api/tz",        HTTP_GET,  tz_get_handler,     false},
        {"/api/tz",        HTTP_POST, tz_set_handler,     false},
#if CONFIG_OBSERVORE_HA_MQTT
        {"/api/mqtt", HTTP_POST, mqtt_handler, false},
#endif
        {"/api/mesh",      HTTP_POST, mesh_handler,       false},
        {"/api/crash",     HTTP_POST, crash_handler,      false},
        {"/api/monitors",  HTTP_GET,  monitors_get_handler, false},
        {"/api/monitors",  HTTP_POST, monitors_set_handler, false},
        {"/api/netcfg",    HTTP_GET,  netcfg_get_handler, false},
        {"/api/netcfg",    HTTP_POST, netcfg_set_handler, false},
        {"/api/notify",    HTTP_GET,  notify_get_handler, false},
        {"/api/notify",    HTTP_POST, notify_set_handler, false},
        {"/api/peers",     HTTP_GET,  peers_handler,      false},
        {"/api/nodepos",   HTTP_GET,  nodepos_get_handler, false},
        {"/api/nodepos",   HTTP_POST, nodepos_set_handler, false},
    };
    const size_t n_routes = sizeof(routes) / sizeof(routes[0]);

#if CONFIG_OBSERVORE_CONSOLE_HTTPS
    /* TLS, but only where it is both wanted and affordable, and never on the
     * SoftAP -- see observore_httpscert.h for why that link stays plain.
     *
     * Each decision is logged with its reason. A console that silently came up
     * plain when the owner believed it was encrypted is worse than one that
     * says it could not. */
    if (observore_wifi_mode() == OBSERVORE_MODE_UPLINK) {
        uint32_t free_heap = heap_caps_get_free_size(OBSERVORE_HEAP_CAPS);
        if (!observore_httpscert_present()) {
            ESP_LOGW(TAG, "serving plain HTTP: no certificate was generated");
        } else if (free_heap < TLS_HEAP_FLOOR) {
            ESP_LOGW(TAG, "serving plain HTTP: %" PRIu32 " bytes of internal "
                     "heap free, below the %d this needs to serve TLS",
                     free_heap, TLS_HEAP_FLOOR);
        } else {
            httpd_ssl_config_t scfg = HTTPD_SSL_CONFIG_DEFAULT();
            /* Only the fields this project has earned, applied onto the TLS
             * defaults rather than over them: HTTPD_SSL_CONFIG_DEFAULT uses a
             * different ctrl_port and a larger task stack than the plain
             * config, and overwriting its httpd block wholesale would quietly
             * undo both. */
            tune(&scfg.httpd, n_routes);
            scfg.httpd.stack_size = TLS_STACK;
            /* The device is associated for about thirty seconds in every two
             * and a half minutes, so a browser renegotiates almost every
             * window. Tickets take the asymmetric work off every visit after
             * the first.
             *
             * Asked for only when the build can actually provide them. The
             * Kconfig option selects ESP_TLS_SERVER_SESSION_TICKETS, but
             * asking for tickets in a build without it does not degrade --
             * httpd_ssl_start fails with ESP_ERR_NOT_SUPPORTED and the console
             * comes up plain, reporting a TLS failure whose cause is nowhere
             * near the message. That cost an hour; the guard costs two
             * lines. */
#if CONFIG_ESP_TLS_SERVER_SESSION_TICKETS
            scfg.session_tickets = true;
#else
            ESP_LOGW(TAG, "serving TLS without session tickets: every visit "
                          "will pay a full handshake");
#endif

            const char *cert = NULL, *key = NULL;
            size_t cert_len = 0, key_len = 0;
            if (observore_httpscert_get(&cert, &cert_len, &key, &key_len)) {
                scfg.servercert     = (const uint8_t *)cert;
                scfg.servercert_len = cert_len;
                scfg.prvtkey_pem    = (const uint8_t *)key;
                scfg.prvtkey_len    = key_len;

                uint32_t before = heap_caps_get_free_size(OBSERVORE_HEAP_CAPS);
                esp_err_t serr = httpd_ssl_start(&s_server, &scfg);
                if (serr == ESP_OK) {
                    s_tls = true;
                    ESP_LOGI(TAG, "console is HTTPS on port %d; internal heap "
                             "%" PRIu32 " -> %" PRIu32,
                             scfg.port_secure, before,
                             heap_caps_get_free_size(OBSERVORE_HEAP_CAPS));
                } else {
                    /* Not fatal. Fall through to plain HTTP below, because a
                     * console that answers is worth more than one that was
                     * meant to be encrypted and is not there. */
                    s_server = NULL;
                    ESP_LOGW(TAG, "could not start HTTPS (%s); serving plain "
                             "HTTP", esp_err_to_name(serr));
                }
            }
        }
    }
#endif /* CONFIG_OBSERVORE_CONSOLE_HTTPS */

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    tune(&cfg, n_routes);
    cfg.stack_size = 8192;   /* the JSON handlers are not frugal */

    if (!s_server) {
        esp_err_t err = httpd_start(&s_server, &cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    esp_err_t err = ESP_OK;

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        const httpd_uri_t u = {
            .uri      = routes[i].uri,
            .method   = routes[i].method,
            .handler  = dispatch,
            .user_ctx = &routes[i],
        };
        err = httpd_register_uri_handler(s_server, &u);
        if (err != ESP_OK) {
            /* Never silently serve a partial API. */
            ESP_LOGE(TAG, "could not register %s: %s", routes[i].uri,
                     esp_err_to_name(err));
            observore_web_stop();
            return err;
        }
    }

    return ESP_OK;
}

esp_err_t observore_web_stop(void)
{
    if (!s_server) {
        return ESP_OK;
    }
    esp_err_t err;
#if CONFIG_OBSERVORE_CONSOLE_HTTPS
    if (s_tls) {
        err = httpd_ssl_stop(s_server);
        s_tls = false;
    } else {
        err = httpd_stop(s_server);
    }
#else
    err = httpd_stop(s_server);
#endif
    s_server = NULL;
    scratch_free();
    return err;
}

bool observore_web_is_tls(void)
{
    return s_tls;
}
