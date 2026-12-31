/* Exercise the actual callback, queue and main-loop executor with a fake broker.
 * cJSON is the same dependency used by the firmware. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../main/observore_mqtt_control.c"
static unsigned qhead, qcount, apply_count, save_count;
static message_t messages[4];
static bool active = true, temporary, persistent;
static char published[8000];
static observore_event_t device = {.mac = {2,3,4,5,6,7},
    .cls = OBSERVORE_CLASS_HUNTER, .detail = "test device", .rssi = -42};
uint32_t esp_random(void) { static uint32_t value = 100; return ++value; }
QueueHandle_t xQueueCreate(unsigned n, size_t size) {
    assert(n == 4 && size == sizeof(message_t)); return messages;
}
int xQueueSend(QueueHandle_t q, const void *m, unsigned timeout) {
    (void)q; (void)timeout;
    if (qcount == 4) return 0;
    messages[(qhead + qcount++) % 4] = *(const message_t *)m; return 1;
}
int xQueueReceive(QueueHandle_t q, void *m, unsigned timeout) {
    (void)q; (void)timeout;
    if (!qcount) return 0;
    *(message_t *)m = messages[qhead++ % 4]; --qcount; return 1;
}
int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t c, const char *t, int qos) {
    (void)c; assert(!strcmp(t, command_topic) && qos == 1); return 1;
}
int esp_mqtt_client_enqueue(esp_mqtt_client_handle_t c, const char *t,
    const char *b, int n, int qos, int retain, bool store) {
    (void)c; (void)n; (void)qos; (void)store;
    if (!strcmp(t, state_topic)) { assert(!retain); snprintf(published, sizeof(published), "%s", b); }
    return 1;
}
size_t observore_track_all_from(observore_event_t *out, size_t max, size_t *cursor) {
    (void)max;
    if (!active || *cursor) return 0;
    *out = device; ++*cursor; return 1;
}
size_t observore_track_forget_muted(void) { if (temporary || persistent) active = false; return 1; }
const char *observore_class_name(observore_class_t cls) { (void)cls; return "hunter"; }
bool observore_mute_dismissed(const uint8_t mac[OBSERVORE_MAC_LEN]) { (void)mac; return temporary; }
esp_err_t observore_mute_dismiss(const uint8_t mac[OBSERVORE_MAC_LEN], int64_t now, uint32_t duration) {
    (void)mac; (void)now; assert(duration == 3600); ++apply_count; temporary = true; return ESP_OK;
}
bool observore_mute_undo_dismiss(const uint8_t mac[OBSERVORE_MAC_LEN]) { (void)mac; bool old = temporary; temporary = false; return old; }
size_t observore_mute_ha_list(observore_ha_ignore_t *out, size_t max) {
    (void)max;
    if (!persistent) return 0;
    memset(out, 0, sizeof(*out)); memcpy(out->mac, device.mac, 6);
    out->cls = device.cls; snprintf(out->label, sizeof(out->label), "%s", device.detail); return 1;
}
esp_err_t observore_mute_ha_ignore(const observore_ha_ignore_t *entry) {
    assert(!memcmp(entry->mac, device.mac, 6)); persistent = true; ++save_count; return ESP_OK;
}
esp_err_t observore_mute_ha_undo(const uint8_t mac[OBSERVORE_MAC_LEN]) {
    (void)mac; if (!persistent) return ESP_ERR_NOT_FOUND; persistent = false; return ESP_OK;
}
static void send_body(const char *body, bool retained) {
    esp_mqtt_event_t e = {.topic = command_topic, .topic_len = strlen(command_topic),
        .data = (char *)body, .data_len = strlen(body), .total_data_len = strlen(body), .retain = retained};
    observore_mqtt_control_event(MQTT_EVENT_DATA, &e);
}
static void command(const char *action, uint32_t id, uint32_t seq, uint32_t token, bool retained) {
    char body[256];
    snprintf(body, sizeof(body), "{\"session\":%lu,\"sequence\":%lu,\"selection\":%lu,\"action\":\"%s\",\"duration\":%u,\"confirmation\":%lu}",
        (unsigned long)session, (unsigned long)seq, (unsigned long)id, action,
        !strcmp(action, "dismiss") ? 3600 : 0, (unsigned long)token);
    send_body(body, retained);
}
static void connect_now(void) {
    esp_mqtt_event_t e = {0}; observore_mqtt_control_event(MQTT_EVENT_CONNECTED, &e);
    observore_mqtt_control_tick(0);
}
int main(void) {
    observore_mqtt_control_init((void *)1, "observore_test", "homeassistant");
    connect_now();
    uint32_t id = choices[0].id, old_session = session;
    assert(id && strstr(published, "test device"));
    assert(!strstr(published, "02:03:04"));
    command("dismiss", id, 1, 0, true); observore_mqtt_control_tick(0);
    assert(!apply_count);
    command("dismiss", id, 1, 0, false); observore_mqtt_control_tick(0);
    assert(apply_count == 1 && temporary && !strcmp(result, "dismissed"));
    command("dismiss", id, 1, 0, false); observore_mqtt_control_tick(0);
    assert(apply_count == 1 && !strcmp(result, "dismissed"));
    command("undo", id, 1, 0, false); observore_mqtt_control_tick(0);
    assert(temporary && result_sequence == 0); /* same sequence, different operation */
    command("dismiss", id, 1, 0, false); observore_mqtt_control_tick(0);
    assert(result_sequence == 1 && !strcmp(result, "dismissed"));
    connect_now(); assert(session != old_session && choices[0].id != id);
    id = choices[0].id; assert(choices[0].dismissed);
    command("undo", id, 1, 0, false); observore_mqtt_control_tick(0); assert(!temporary);
    active = true; observore_mqtt_control_tick(0); id = choices[0].id;
    command("confirm", id, 2, 1, false); observore_mqtt_control_tick(0); assert(!save_count);
    command("prepare", id, 3, 0, false); observore_mqtt_control_tick(0);
    uint32_t token = confirm_token; assert(token);
    command("confirm", id, 4, token, false); observore_mqtt_control_tick(30000000);
    assert(!save_count);
    device.last_seen_us = 31000000; active = true;
    observore_mqtt_control_tick(31000000); id = choices[0].id;
    command("prepare", id, 5, 0, false); observore_mqtt_control_tick(31000000); token = confirm_token;
    command("confirm", id, 6, token, false); observore_mqtt_control_tick(31000000);
    assert(save_count == 1 && persistent);
    connect_now(); id = choices[0].id; assert(choices[0].persistent);
    command("undo", id, 1, 0, false); observore_mqtt_control_tick(0); assert(!persistent);
    active = true; device.last_seen_us = 0; observore_mqtt_control_tick(0); id = choices[0].id;
    command("dismiss", id, 2, 0, false);
    connect_now(); assert(apply_count == 1); /* queued command from old connection */
    send_body("{bad json", false); observore_mqtt_control_tick(0); assert(apply_count == 1);
    send_body("{\"session\":1e999}", false); observore_mqtt_control_tick(0); assert(apply_count == 1);
    active = false; command("dismiss", choices[0].id, 1, 0, false);
    observore_mqtt_control_tick(0); assert(apply_count == 1); /* vanished selection */
    cJSON *bad = cJSON_Parse("{\"session\":1,\"session\":2,\"sequence\":1,\"selection\":1,\"duration\":0,\"action\":\"undo\"}");
    assert(!schema(bad)); cJSON_Delete(bad);
    bad = cJSON_Parse("{\"session\":1,\"sequence\":1,\"selection\":1,\"duration\":0,\"action\":\"undo\",\"extra\":1}");
    assert(!schema(bad)); cJSON_Delete(bad);
    active = true; observore_mqtt_control_tick(0); id = choices[0].id;
    for (unsigned i = 0; i < 5; ++i) command("dismiss", id, sequence + 1, 0, false);
    assert(qcount == 4);
    observore_mqtt_control_tick(0);
    assert(apply_count == 2 && !qcount); /* full queue and duplicates stay bounded */
    puts("MQTT control callback/executor tests passed");
}
