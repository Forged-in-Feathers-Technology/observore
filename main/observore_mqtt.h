#pragma once
#include "sdkconfig.h"
#if CONFIG_OBSERVORE_HA_MQTT
#include <stdbool.h>
#include <stdint.h>
bool observore_mqtt_save(const char *body);
void observore_mqtt_tick(int64_t now, int score, const char *level, int devices);
#endif
