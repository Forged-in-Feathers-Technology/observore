#include "observore_mqtt.h"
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
    if (id == MQTT_EVENT_CONNECTED) atomic_store(&connected, true);
    if (id == MQTT_EVENT_DISCONNECTED) atomic_store(&connected, false);
}

// One retained discovery record per sensor. No observations or credentials
// in retained messages. The shared live sample expires across missed visits.
static bool discover(const char *node)
{
    static const char *const fields[][2] = {
        {"score", "Score"}, {"level", "Alert level"},
        {"devices", "Devices"}, {"trusted", "Trusted warnings"},
    };
    static char body[640];
    char topic[128];
    for (size_t i = 0; i < sizeof(fields)/sizeof(fields[0]); ++i) {
        const char *key = fields[i][0];
        snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config", settings.prefix, node, key);
        int len = snprintf(body, sizeof(body),
            "{\"name\":\"%s\",\"unique_id\":\"%s_%s\",\"state_topic\":\"observore/%s/state\","
            "\"value_template\":\"{{ value_json.%s }}\",\"expire_after\":%d,"
            "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"Observore %08lx\","
            "\"manufacturer\":\"Observore\",\"model\":\"%s\"}}",
            fields[i][1], node, key, node, key,
            3 * (CONFIG_OBSERVORE_PATROL_WINDOW_S + CONFIG_OBSERVORE_UPLINK_WINDOW_S),
            node, (unsigned long)settings.id, CONFIG_OBSERVORE_BOARD);
        if (len < 0 || len >= sizeof(body) ||
            esp_mqtt_client_enqueue(client, topic, body, len, 1, 1, true) < 0) return false;
    }
    return true;
}

void observore_mqtt_tick(int64_t now, int score, const char *level, int devices)
{
    static int64_t next;
    static bool announced;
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
        observore_nvs_item_t item = {
            .key = "ha_mqtt", .type = OBSERVORE_NVS_BLOB,
            .buf = &settings, .len = sizeof(settings),
        };
        if (observore_nvs_read(&item, 1) != ESP_OK || !item.found) settings.port = 0;
        snprintf(node, sizeof(node), "observore_%08lx", (unsigned long)settings.id);
    }
    if (!settings.port || !online || now < next) return;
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
            .network.timeout_ms = 3000, .outbox.limit = 4096,
        };
        client = esp_mqtt_client_init(&cfg);
        if (!client) return;
        if (esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, event, NULL) != ESP_OK ||
            esp_mqtt_client_start(client) != ESP_OK) {
            esp_mqtt_client_destroy(client);
            client = NULL;
            return;
        }
        announced = false;
        next = 0;
    }
    if (!atomic_load(&connected)) return;
    next = now + 5000000;
    if (!announced && !discover(node)) return;
    announced = true;
    char topic[64], body[160];
    snprintf(topic, sizeof(topic), "observore/%s/state", node);
    snprintf(body, sizeof(body),
             "{\"score\":%d,\"level\":\"%s\",\"devices\":%d,\"trusted\":%d}",
             score, level, devices, observore_peer_trusted(now));
    if (esp_mqtt_client_enqueue(client, topic, body, 0, 1, 0, true) >= 0)
        next = now + 30000000;
}
#endif
