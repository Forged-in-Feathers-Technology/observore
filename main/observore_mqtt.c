#include "observore_mqtt.h"
#include "observore_mqtt_control.h"
#if CONFIG_OBSERVORE_HA_MQTT
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_random.h"
#include "mqtt_client.h"
#include "observore_nvs.h"
#include "observore_peer.h"
#include "observore_wifi.h"
#include "observore_battery.h"
#include "observore_census.h"
#include "observore_clock.h"
#include "observore_update.h"

typedef struct {
    char host[128], prefix[48], username[80], password[128];
    uint16_t port;
    bool tls;
    uint32_t id;
} settings_t;

static settings_t settings;
static atomic_bool reload = true;
static atomic_bool connected;
static esp_mqtt_client_handle_t client;

static bool field(cJSON *json, const char *name, char *dst, size_t size)
{
    const char *v = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, name));
    if (!v || strlen(v) >= size) return false;
    strcpy(dst, v);
    return true;
}

bool observore_mqtt_save(const char *body)
{
    cJSON *json = cJSON_ParseWithOpts(body, NULL, true);
    if (!json) return false;
    settings_t cfg = {0};
    observore_nvs_item_t item = {
        .key = "ha_mqtt", .type = OBSERVORE_NVS_BLOB,
        .buf = &cfg, .len = sizeof(cfg),
    };
    bool ok = false;
    if (observore_nvs_read(&item, 1) != ESP_OK) goto done;
    uint32_t id = cfg.id;
    memset(&cfg, 0, sizeof(cfg));
    cfg.id = id ? id : esp_random();
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "disable"))) {
        cJSON *port = cJSON_GetObjectItemCaseSensitive(json, "port");
        cJSON *tls = cJSON_GetObjectItemCaseSensitive(json, "tls");
        const char *safe = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
        if (!cJSON_IsBool(tls) || !cJSON_IsNumber(port) ||
            port->valueint < 1 || port->valueint > 65535 || port->valuedouble != port->valueint ||
            !field(json, "host", cfg.host, sizeof(cfg.host)) || !cfg.host[0] ||
            strspn(cfg.host, safe) != strlen(cfg.host) ||
            !field(json, "prefix", cfg.prefix, sizeof(cfg.prefix)) || !cfg.prefix[0] ||
            strspn(cfg.prefix, safe) != strlen(cfg.prefix) ||
            !field(json, "username", cfg.username, sizeof(cfg.username)) ||
            !field(json, "password", cfg.password, sizeof(cfg.password)) ||
            (!cfg.username[0] && cfg.password[0])) goto done;
        cfg.tls = cJSON_IsTrue(tls);
        cfg.port = port->valueint;
    }
    item.len = sizeof(cfg);
    ok = observore_nvs_write(&item, 1) == ESP_OK;
    if (ok) atomic_store(&reload, true);
done:
    cJSON_Delete(json);
    return ok;
}

static void event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
#if CONFIG_OBSERVORE_HA_CONTROL
    observore_mqtt_control_event(id, data);
#endif
    if (id == MQTT_EVENT_CONNECTED) atomic_store(&connected, true);
    if (id == MQTT_EVENT_DISCONNECTED) atomic_store(&connected, false);
}

// Advance only after enqueue succeeds. A full QoS outbox must not cause the
// first few sensors to starve all subsequent discovery records.
typedef struct {
    const char *key;
    const char *name;
    const char *icon;       // NULL leaves the choice to the device class
    const char *attributes;
} sensor_t;

// A state class is what makes Home Assistant graph a number as a line and keep
// long-term statistics for it. Diagnostic entries are listed apart from the
// threat readings on the device page.
#define COUNT "\"state_class\":\"measurement\","
#define DIAG  "\"entity_category\":\"diagnostic\","
#define LEVEL "\"device_class\":\"enum\",\"options\":[\"clear\",\"caution\",\"alert\"],"

static const sensor_t fields[] = {
    {"score", "Score", "mdi:gauge", COUNT},
    {"level", "Alert level", "mdi:shield-alert", LEVEL},
    {"reason", "Reason", "mdi:help-circle-outline", ""},
    {"devices", "Devices", "mdi:radar", COUNT},
    {"trusted", "Trusted warnings", "mdi:shield-check", COUNT DIAG},
    {"peers", "Warning sources", "mdi:access-point-network", COUNT DIAG},
    {"warnings", "Active warnings", "mdi:alert", COUNT DIAG},
    {"peer_points", "Score from peers", "mdi:plus-circle-outline", COUNT DIAG},
    {"known", "Census entries", "mdi:clipboard-list", COUNT DIAG},
    {"household", "Household identities", "mdi:home-account", COUNT DIAG},
    {"quieted", "Quieted devices", "mdi:volume-off", COUNT DIAG},
    {"dampened", "Dampened devices", "mdi:volume-medium", COUNT DIAG},
    {"disabled", "Disabled monitors", "mdi:eye-off", COUNT DIAG},
    {"uptime", "Uptime", "mdi:timer-outline", "\"device_class\":\"duration\",\"unit_of_measurement\":\"s\"," DIAG},
    {"firmware", "Firmware", "mdi:chip", DIAG},
    {"update", "Update available", "mdi:update", DIAG},
#if CONFIG_OBSERVORE_BATTERY
    {"battery", "Battery", NULL, "\"device_class\":\"battery\",\"unit_of_measurement\":\"%\"," COUNT},
#endif
};

// Stable topic suffixes are independent of display labels and enum order.
static const sensor_t classes[OBSERVORE_CLASS_MAX] = {
    [OBSERVORE_CLASS_CAMERA] = {"camera", "Cameras", "mdi:cctv", COUNT},
    [OBSERVORE_CLASS_FLEET_TELEMATICS] = {"fleet", "Fleet telematics", "mdi:truck", COUNT},
    [OBSERVORE_CLASS_TRACKER] = {"tracker", "Trackers", "mdi:tag", COUNT},
    [OBSERVORE_CLASS_SMARTGLASSES] = {"glasses", "Smart glasses", "mdi:glasses", COUNT},
    [OBSERVORE_CLASS_DRONE] = {"drone", "Drones", "mdi:quadcopter", COUNT},
    [OBSERVORE_CLASS_ALPR] = {"alpr", "Plate readers", "mdi:car-search", COUNT},
    [OBSERVORE_CLASS_BODYCAM] = {"bodycam", "Body cameras", "mdi:video-account", COUNT},
    [OBSERVORE_CLASS_FOLLOWER] = {"follower", "Followers", "mdi:walk", COUNT},
    [OBSERVORE_CLASS_PEER_DETECTOR] = {"detector", "Peer detectors", "mdi:access-point", COUNT},
    [OBSERVORE_CLASS_DEAUTH] = {"deauth", "Deauthentication floods", "mdi:wifi-off", COUNT},
    [OBSERVORE_CLASS_HUNTER] = {"hunter", "Hunter devices", "mdi:crosshairs", COUNT},
    [OBSERVORE_CLASS_FIXTURE] = {"fixture", "Fixtures", "mdi:office-building", COUNT},
    [OBSERVORE_CLASS_ACCESSORY] = {"accessory", "Accessories", "mdi:headphones", COUNT},
    [OBSERVORE_CLASS_TAILING] = {"tailing", "Tailing devices", "mdi:account-eye", COUNT},
};

#define SENSOR_COUNT (OBSERVORE_ARRLEN(fields) + OBSERVORE_CLASS_MAX - 1)

static bool discover(const char *node, size_t i)
{
    const sensor_t *field = i < OBSERVORE_ARRLEN(fields) ? &fields[i] :
                            &classes[i - OBSERVORE_ARRLEN(fields) + 1];
    static char body[768];
    char topic[128];
    int n = snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config", settings.prefix, node, field->key);
    if (n < 0 || n >= sizeof(topic)) return false;
    int len = snprintf(body, sizeof(body),
        "{%s%s%s%s\"name\":\"%s\",\"unique_id\":\"%s_%s\",\"state_topic\":\"observore/%s/state\","
        "\"value_template\":\"{{ value_json.%s }}\",\"expire_after\":%d,"
        "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"Observore %08lx\","
        "\"manufacturer\":\"Observore\",\"model\":\"%s\",\"sw_version\":\"%s\"}}",
        field->attributes, field->icon ? "\"icon\":\"" : "",
        field->icon ? field->icon : "", field->icon ? "\"," : "", field->name, node, field->key, node, field->key,
        3 * (CONFIG_OBSERVORE_PATROL_WINDOW_S + CONFIG_OBSERVORE_UPLINK_WINDOW_S),
        node, (unsigned long)settings.id, CONFIG_OBSERVORE_BOARD,
        observore_update_running_version());
    return len > 0 && len < sizeof(body) &&
           esp_mqtt_client_enqueue(client, topic, body, len, 1, 1, true) >= 0;
}

static bool sample(const char *node, int64_t now, const observore_status_t *st)
{
    int peers, warnings, known, household;
    observore_peer_counts(now, &peers, &warnings);
    observore_census_counts(observore_clock_day(), &household, &known);
    const char *update = observore_update_age_s() < 0 ? "unknown" :
                         observore_update_available() ? "yes" : "no";
    char topic[64];
    static char body[960];
    snprintf(topic, sizeof(topic), "observore/%s/state", node);
    char why[96], reason[128];
    observore_track_reasons(why, sizeof(why));
    // Warnings from other nodes add to the score without being devices here,
    // and can be what tips it over a level, so they are named beside the rest.
    snprintf(reason, sizeof(reason), "%s%s%s", why,
             why[0] && st->peer_points ? ", " : "",
             st->peer_points ? "warnings from nearby nodes" : why[0] ? "" : "nothing scoring");
    int n = snprintf(body, sizeof(body),
        "{\"reason\":\"%s\",\"score\":%u,\"level\":\"%s\",\"devices\":%u,\"trusted\":%d,"
        "\"peers\":%d,\"warnings\":%d,\"peer_points\":%u,\"known\":%d,\"household\":%d,"
        "\"quieted\":%d,\"dampened\":%d,\"disabled\":%d,\"uptime\":%lld,"
        "\"firmware\":\"%s\",\"update\":\"%s\"",
        reason, st->score, observore_level_name(st->level), st->device_count, observore_peer_trusted(now),
        peers, warnings, st->peer_points, known, household, st->census_quieted,
        st->census_dampened, st->monitors_off, (long long)(now / 1000000),
        observore_update_running_version(), update);
    if (n < 0 || n >= sizeof(body)) return false;
    size_t used = n;
#if CONFIG_OBSERVORE_BATTERY
    int mv = observore_battery_mv();
    n = observore_battery_available() && mv > 0
        ? snprintf(body + used, sizeof(body) - used, ",\"battery\":%d", observore_battery_pct_from_mv(mv))
        : snprintf(body + used, sizeof(body) - used, ",\"battery\":null");
    if (n < 0 || n >= sizeof(body) - used) return false;
    used += n;
#endif
    for (int i = 1; i < OBSERVORE_CLASS_MAX; ++i) {
        n = snprintf(body + used, sizeof(body) - used, ",\"%s\":%lu",
                     classes[i].key, (unsigned long)st->class_counts[i]);
        if (n < 0 || n >= sizeof(body) - used) return false;
        used += n;
    }
    body[used++] = '}';
    return esp_mqtt_client_enqueue(client, topic, body, used, 1, 0, true) >= 0;
}

void observore_mqtt_tick(int64_t now, const observore_status_t *st)
{
    static int64_t next;
    static size_t cursor;
    static int64_t refresh;
    static char node[28];
    bool change = atomic_exchange(&reload, false);
    bool online = observore_wifi_uplink_connected();
    if (client && (change || !online)) {
        esp_mqtt_client_destroy(client);
        client = NULL;
        atomic_store(&connected, false);
        next = 0;
    }
    if (change) {
        refresh = 0;
        cursor = 0;
        observore_nvs_item_t item = {
            .key = "ha_mqtt", .type = OBSERVORE_NVS_BLOB,
            .buf = &settings, .len = sizeof(settings),
        };
        if (observore_nvs_read(&item, 1) != ESP_OK || !item.found) settings.port = 0;
        snprintf(node, sizeof(node), "observore_%08lx", (unsigned long)settings.id);
    }
    if (!settings.port || !online) return;
    if (!client && now < next) return;
    if (!client) {
        next = now + 10000000;
        esp_mqtt_client_config_t cfg = {
            .broker.address.hostname = settings.host,
            .broker.address.port = settings.port,
            .broker.address.transport = settings.tls ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP,
            .broker.verification.crt_bundle_attach = settings.tls ? esp_crt_bundle_attach : NULL,
            .credentials.client_id = node,
            .credentials.username = settings.username[0] ? settings.username : NULL,
            .credentials.authentication.password = settings.password[0] ? settings.password : NULL,
            .network.timeout_ms = 3000,
#if CONFIG_OBSERVORE_HA_CONTROL
            .outbox.limit = 16384,
#else
            .outbox.limit = 4096,
#endif
        };
        client = esp_mqtt_client_init(&cfg);
        if (!client) return;
#if CONFIG_OBSERVORE_HA_CONTROL
        observore_mqtt_control_init(client, node, settings.prefix);
#endif
        if (esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, event, NULL) != ESP_OK ||
            esp_mqtt_client_start(client) != ESP_OK) {
            esp_mqtt_client_destroy(client);
            client = NULL;
            return;
        }
        next = 0;
    }
    if (!atomic_load(&connected)) return;
#if CONFIG_OBSERVORE_HA_CONTROL
    observore_mqtt_control_tick(now);
#endif
    if (now < next) return;
    if (now >= refresh && cursor == SENSOR_COUNT) cursor = 0;
    while (cursor < SENSOR_COUNT) {
        if (!discover(node, cursor)) return;
        if (++cursor == SENSOR_COUNT) refresh = now + 3600LL * 1000000;
    }
    if (sample(node, now, st)) next = now + 30000000;
}
#endif
