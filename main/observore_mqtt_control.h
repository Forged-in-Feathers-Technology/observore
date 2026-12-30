#pragma once
#include "sdkconfig.h"
#if CONFIG_OBSERVORE_HA_CONTROL
#include "mqtt_client.h"
void observore_mqtt_control_init(esp_mqtt_client_handle_t client, const char *node,
                                 const char *prefix);
void observore_mqtt_control_event(int32_t id, esp_mqtt_event_handle_t event);
void observore_mqtt_control_tick(int64_t now);
#endif
