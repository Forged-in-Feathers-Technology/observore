#include "observore_mqtt_control.h"
#if CONFIG_OBSERVORE_HA_CONTROL
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "observore_command.h"
#include "observore_mute.h"
#include "observore_track.h"

#define CHOICES 16
#define RECENT_US (30LL * 1000000)
typedef struct {
    observore_ha_ignore_t device;
    uint32_t id;
    bool persistent, dismissed, present;
    int rssi;
    int64_t seen;
} choice_t;
typedef struct { unsigned epoch; char body[OBSERVORE_COMMAND_BYTES]; } message_t;
static choice_t choices[CHOICES];
static observore_event_t snapshot[8];
static observore_ha_ignore_t saved[OBSERVORE_DISMISS_MAX];
static QueueHandle_t queue;
static observore_command_rx_t rx;
static atomic_uint epoch;
static unsigned current_epoch;
static uint32_t session, sequence, next_id;
static uint32_t confirm_id, confirm_token;
static int64_t confirm_until, next_publish;
static char command_topic[80], state_topic[80], discovery_topic[160], node_id[28];
static esp_mqtt_client_handle_t client;
static bool discovery_sent;
static const char *result = "ready", *accepted_result = "ready";
static uint32_t result_sequence;
static char accepted_body[OBSERVORE_COMMAND_BYTES];

static uint32_t random_nonzero(void)
{
    uint32_t n;
    do { n = esp_random(); } while (!n);
    return n;
}

void observore_mqtt_control_init(esp_mqtt_client_handle_t handle, const char *node,
                                 const char *prefix)
{
    client = handle;
    snprintf(node_id, sizeof(node_id), "%s", node);
    snprintf(command_topic, sizeof(command_topic), "observore/%s/control/set", node);
    snprintf(state_topic, sizeof(state_topic), "observore/%s/control/state", node);
    snprintf(discovery_topic, sizeof(discovery_topic), "%s/sensor/%s/control/config", prefix, node);
    if (!queue) queue = xQueueCreate(4, sizeof(message_t));
    discovery_sent = false;
}

void observore_mqtt_control_event(int32_t id, esp_mqtt_event_handle_t event)
{
    if (id == MQTT_EVENT_CONNECTED || id == MQTT_EVENT_DISCONNECTED) {
        observore_command_reset(&rx);
        atomic_fetch_add(&epoch, 1);
        if (id == MQTT_EVENT_CONNECTED && queue)
            esp_mqtt_client_subscribe(event->client, command_topic, 1);
        return;
    }
    if (id != MQTT_EVENT_DATA || !queue) return;
    bool topic = event->topic && event->topic_len == strlen(command_topic) &&
                 !memcmp(event->topic, command_topic, event->topic_len);
    if (event->data_len < 0 || event->current_data_offset < 0 || event->total_data_len < 0) {
        observore_command_reset(&rx);
        return;
    }
    if (observore_command_fragment(&rx, event->data, event->data_len,
            event->current_data_offset, event->total_data_len, event->retain, topic)) {
        message_t m = {.epoch = atomic_load(&epoch)};
        memcpy(m.body, rx.body, sizeof(m.body));
        /* Nonblocking: no mutation happens if the bounded queue is full. */
        xQueueSend(queue, &m, 0);
    }
}

static choice_t *find(const uint8_t *mac)
{
    for (size_t i = 0; i < CHOICES; ++i)
        if (choices[i].id && !memcmp(mac, choices[i].device.mac, OBSERVORE_MAC_LEN))
            return &choices[i];
    return NULL;
}
static choice_t *add(const observore_ha_ignore_t *device)
{
    choice_t *c = find(device->mac);
    if (c && c->device.cls == device->cls && !strcmp(c->device.label, device->label)) return c;
    if (c) memset(c, 0, sizeof(*c));
    for (size_t i = 0; i < CHOICES; ++i) {
        if (choices[i].id) continue;
        c = &choices[i];
        memset(c, 0, sizeof(*c));
        c->device = *device;
        if (++next_id == 0) ++next_id;
        c->id = next_id;
        return c;
    }
    return NULL;
}
static void refresh(int64_t now)
{
    for (size_t i = 0; i < CHOICES; ++i) {
        choices[i].present = false;
        choices[i].persistent = false;
        choices[i].dismissed = choices[i].id && observore_mute_dismissed(choices[i].device.mac);
    }
    size_t count = observore_mute_ha_list(saved, OBSERVORE_ARRLEN(saved));
    for (size_t i = 0; i < count; ++i) {
        choice_t *c = add(&saved[i]);
        if (c) c->persistent = true;
    }
    size_t cursor = 0, n;
    do {
        n = observore_track_all_from(snapshot, OBSERVORE_ARRLEN(snapshot), &cursor);
        for (size_t i = 0; i < n; ++i) {
            observore_event_t *e = &snapshot[i];
            if (!e->cls || now - e->last_seen_us > RECENT_US) continue;
            observore_ha_ignore_t d = {.cls = e->cls};
            memcpy(d.mac, e->mac, sizeof(d.mac));
            snprintf(d.label, sizeof(d.label), "%s", e->detail[0] ? e->detail : e->label);
            for (size_t k = 0; d.label[k]; ++k)
                if ((unsigned char)d.label[k] < 32 || (unsigned char)d.label[k] > 126 || d.label[k] == '|')
                    d.label[k] = '?';
            choice_t *c = add(&d);
            if (!c) continue;
            c->device = d;
            c->rssi = e->rssi;
            c->seen = e->last_seen_us;
            c->present = true;
        }
    } while (n == OBSERVORE_ARRLEN(snapshot));
    for (size_t i = 0; i < CHOICES; ++i)
        if (!choices[i].present && !choices[i].persistent && !choices[i].dismissed)
            memset(&choices[i], 0, sizeof(choices[i]));
}
static bool number(cJSON *json, const char *key, uint32_t *out)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(json, key);
    if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > UINT32_MAX) return false;
    uint32_t n = (uint32_t)v->valuedouble;
    if (v->valuedouble != (double)n) return false;
    *out = n;
    return true;
}
static bool schema(cJSON *json)
{
    static const char *keys[] = {"session", "sequence", "selection", "duration", "action", "confirmation"};
    unsigned seen = 0;
    if (!cJSON_IsObject(json)) return false;
    cJSON *field;
    cJSON_ArrayForEach(field, json) {
        size_t i;
        for (i = 0; i < OBSERVORE_ARRLEN(keys); ++i)
            if (field->string && !strcmp(field->string, keys[i])) break;
        if (i == OBSERVORE_ARRLEN(keys) || (seen & (1u << i))) return false;
        seen |= 1u << i;
    }
    return (seen & 31) == 31;
}
static void execute(const char *body, int64_t now)
{
    cJSON *json = cJSON_ParseWithOpts(body, NULL, true);
    observore_command_t cmd = {0};
    const char *action = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "action"));
    bool parsed = schema(json) && number(json, "session", &cmd.session) && number(json, "sequence", &cmd.sequence) &&
        number(json, "selection", &cmd.selection) && number(json, "duration", &cmd.duration_s);
    if (action && !strcmp(action, "dismiss")) cmd.action = OBSERVORE_COMMAND_DISMISS;
    else if (action && !strcmp(action, "undo")) cmd.action = OBSERVORE_COMMAND_UNDO;
    else if (action && !strcmp(action, "prepare")) cmd.action = OBSERVORE_COMMAND_PREPARE;
    else if (action && !strcmp(action, "confirm")) cmd.action = OBSERVORE_COMMAND_CONFIRM;
    else parsed = false;
    if (parsed && cmd.session == session && cmd.sequence == sequence && sequence) {
        /* QoS 1 may redeliver: acknowledge the prior outcome, never reapply. */
        bool same = !strcmp(body, accepted_body);
        result = same ? accepted_result : "rejected: sequence reused for another command";
        result_sequence = same ? sequence : 0;
        cJSON_Delete(json);
        return;
    }
    if (!parsed || !observore_command_valid(&cmd, session, sequence)) {
        result = "rejected: stale or invalid command";
        result_sequence = 0;
        cJSON_Delete(json);
        return;
    }
    sequence = cmd.sequence;
    result_sequence = sequence;
    choice_t *c = NULL;
    for (size_t i = 0; i < CHOICES; ++i)
        if (choices[i].id == cmd.selection) c = &choices[i];
    if (!c) result = "rejected: selection expired";
    else if (cmd.action == OBSERVORE_COMMAND_UNDO) {
        confirm_id = confirm_token = 0;
        esp_err_t err = observore_mute_ha_undo(c->device.mac);
        bool undone = observore_mute_undo_dismiss(c->device.mac);
        result = err == ESP_OK || undone ? "undone" :
                 err == ESP_ERR_NOT_FOUND ? "no owned rule" : "failed to save undo";
    } else if (!c->present || now - c->seen > RECENT_US) result = "rejected: device no longer current";
    else if (cmd.action == OBSERVORE_COMMAND_DISMISS) {
        confirm_id = confirm_token = 0;
        result = observore_mute_dismiss(c->device.mac, now, cmd.duration_s) == ESP_OK ?
            "dismissed" : "dismissal table full";
        observore_track_forget_muted();
    } else if (cmd.action == OBSERVORE_COMMAND_PREPARE) {
        confirm_id = c->id;
        confirm_token = random_nonzero();
        confirm_until = now + 30000000;
        result = "confirm: this address stays ignored until undone";
    } else {
        uint32_t token = 0;
        bool allowed = number(json, "confirmation", &token) && token && token == confirm_token &&
            confirm_id == c->id && now < confirm_until;
        confirm_id = confirm_token = 0;
        result = allowed && observore_mute_ha_ignore(&c->device) == ESP_OK ? "persistently ignored" :
            allowed ? "failed to save persistent rule" : "rejected: confirmation expired or changed";
        if (allowed) observore_track_forget_muted();
    }
    accepted_result = result;
    snprintf(accepted_body, sizeof(accepted_body), "%s", body);
    cJSON_Delete(json);
}
static bool publish(void)
{
    if (!discovery_sent) {
        char discovery[768];
        int n = snprintf(discovery, sizeof(discovery),
            "{\"name\":\"Device controls\",\"unique_id\":\"%s_control\","
            "\"state_topic\":\"%s\",\"value_template\":\"{{ value_json.session }}\","
            "\"json_attributes_topic\":\"%s\",\"expire_after\":180,"
            "\"device\":{\"identifiers\":[\"%s\"]}}", node_id, state_topic, state_topic, node_id);
        if (n < 0 || n >= sizeof(discovery) ||
            esp_mqtt_client_enqueue(client, discovery_topic, discovery, n, 1, 1, true) < 0) return false;
        discovery_sent = true;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddNumberToObject(root, "session", session);
    cJSON_AddNumberToObject(root, "next_sequence", sequence == UINT32_MAX ? 0 : sequence + 1);
    cJSON_AddNumberToObject(root, "result_sequence", result_sequence);
    cJSON_AddStringToObject(root, "result", result);
    cJSON_AddNumberToObject(root, "confirmation", confirm_token);
    cJSON_AddNumberToObject(root, "confirm_selection", confirm_id);
    cJSON_AddStringToObject(root, "command_topic", command_topic);
    cJSON *list = cJSON_AddArrayToObject(root, "choices");
    cJSON *signals = cJSON_AddObjectToObject(root, "signals");
    for (size_t i = 0; i < CHOICES && list; ++i) {
        choice_t *c = &choices[i];
        if (!c->id) continue;
        char option[120];
        snprintf(option, sizeof(option), "%lu | %s | %s | %s", (unsigned long)c->id,
            observore_class_name(c->device.cls), c->device.label,
            c->persistent ? "persistent" : c->dismissed ? "dismissed" : "active");
        cJSON_AddItemToArray(list, cJSON_CreateString(option));
        if (c->present && signals) {
            char key[16];
            snprintf(key, sizeof(key), "%lu", (unsigned long)c->id);
            cJSON_AddNumberToObject(signals, key, c->rssi);
        }
    }
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    bool ok = body && strlen(body) < 7000 &&
        esp_mqtt_client_enqueue(client, state_topic, body, 0, 1, 0, true) >= 0;
    free(body);
    return ok;
}
void observore_mqtt_control_tick(int64_t now)
{
    if (!queue) return;
    unsigned observed = atomic_load(&epoch);
    if (observed != current_epoch) {
        current_epoch = observed;
        session = random_nonzero();
        sequence = result_sequence = 0;
        accepted_body[0] = 0;
        confirm_id = confirm_token = 0;
        next_publish = 0;
        result = accepted_result = "ready";
        for (size_t i = 0; i < CHOICES; ++i) {
            if (!choices[i].id) continue;
            if (observore_mute_dismissed(choices[i].device.mac)) {
                if (++next_id == 0) ++next_id;
                choices[i].id = next_id;
            } else memset(&choices[i], 0, sizeof(choices[i]));
        }
    }
    if (confirm_token && now >= confirm_until) {
        confirm_id = confirm_token = 0;
        next_publish = 0;
    }
    /* Refresh before resolving a handle: slots that disappeared cannot be acted on. */
    refresh(now);
    message_t m;
    for (unsigned i = 0; i < 4 && xQueueReceive(queue, &m, 0) == pdTRUE; ++i) {
        if (m.epoch != current_epoch || current_epoch != atomic_load(&epoch)) continue;
        execute(m.body, now);
        refresh(now);
        next_publish = 0;
    }
    if (now >= next_publish) {
        refresh(now);
        if (publish()) next_publish = now + 5000000;
    }
}
#endif
