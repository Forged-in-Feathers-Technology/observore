#pragma once
#include "sdkconfig.h"
#if CONFIG_OBSERVORE_HA_MQTT
#include <stdbool.h>
#include <stdint.h>
#include "observore_track.h"
bool observore_mqtt_save(const char *body);
void observore_mqtt_tick(int64_t now, const observore_status_t *st);
#endif
