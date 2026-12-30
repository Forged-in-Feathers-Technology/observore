#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef void *esp_mqtt_client_handle_t;
typedef struct {
    esp_mqtt_client_handle_t client;
    char *topic, *data;
    int topic_len, data_len, current_data_offset, total_data_len;
    bool retain;
} esp_mqtt_event_t, *esp_mqtt_event_handle_t;
enum { MQTT_EVENT_CONNECTED, MQTT_EVENT_DISCONNECTED, MQTT_EVENT_DATA };
int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t, const char *, int);
int esp_mqtt_client_enqueue(esp_mqtt_client_handle_t, const char *, const char *, int, int, int, bool);
